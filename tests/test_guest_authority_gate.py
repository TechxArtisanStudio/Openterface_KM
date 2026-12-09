#!/usr/bin/env python3
"""
Test script to diagnose the guest authority gating issue.

Tests whether a phone bonded with the fixed (long-term) PIN can still use
authority commands (read PIN, rename, etc.) after the guest-gating patch.

Usage:
    python3 tests/test_guest_authority_gate.py --name KeyMod-T --pin 666666

The script connects via BLE, pairs with the given PIN, then sends a series of
commands and reports which ones succeed or are refused with 0xE7.
"""

import argparse
import asyncio
import struct
import sys
from typing import Optional

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    print("Error: bleak is required. Install with: pip install bleak", file=sys.stderr)
    sys.exit(1)

# CH9329 frame constants
FRAME_HEAD1 = 0x57
FRAME_HEAD2 = 0xAB

# Commands
CMD_BLE_SECURITY = 0x22
CMD_BLE_SET_NAME = 0x23
CMD_GET_INFO = 0x01

# Sub-commands for 0x22
SUB_READ_PIN = 0x07       # Read effective PIN
SUB_BOND_STATUS = 0x03    # Read bond count
SUB_ERASE_ALL = 0x02      # Factory reset (DANGEROUS — disabled by default)

# GATT service / characteristic UUIDs for the Openterface BLE-USB service
SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
CHAR_WRITE_UUID = "0000fff2-0000-1000-8000-00805f9b34fb"   # FFF2: write commands
CHAR_NOTIFY_UUID = "0000fff1-0000-1000-8000-00805f9b34fb"   # FFF1: notifications (responses)


def build_frame(cmd: int, payload: bytes) -> bytes:
    """Build a CH9329 command frame."""
    addr = 0x00  # single-device address
    length = len(payload)
    frame = bytearray([FRAME_HEAD1, FRAME_HEAD2, addr, cmd, length])
    frame.extend(payload)
    # Checksum: sum of all bytes before checksum
    checksum = sum(frame) & 0xFF
    frame.append(checksum)
    return bytes(frame)


def parse_response(data: bytes) -> Optional[dict]:
    """Parse a CH9329 response frame. Returns dict or None on error."""
    if len(data) < 6:
        return None
    if data[0] != FRAME_HEAD1 or data[1] != FRAME_HEAD2:
        return None
    cmd = data[3]
    length = data[4]
    if len(data) < 6 + length:
        return None
    payload = data[5 : 5 + length]
    expected_csum = sum(data[: 5 + length]) & 0xFF
    actual_csum = data[5 + length]
    csum_ok = expected_csum == actual_csum
    return {
        "cmd": cmd,
        "payload": payload,
        "checksum_ok": csum_ok,
        "raw": data,
    }


async def test_authority_gate(device_name: str, pin: str, test_rename: bool = False):
    """Run the full test sequence."""
    print(f"Scanning for device '{device_name}' ...")
    device = None
    async with BleakScanner() as scanner:
        await asyncio.sleep(3)
        for d in scanner.discovered_devices:
            name = getattr(d, "name", "") or ""
            if device_name.lower() in name.lower():
                device = d
                print(f"  Found: {d.name} ({d.address})")
                break
    if device is None:
        print("ERROR: Device not found. Make sure it is advertising.", file=sys.stderr)
        return False

    print(f"\nConnecting to {device.name} ...")
    async with BleakClient(device) as client:
        if not client.is_connected:
            print("ERROR: Connection failed.", file=sys.stderr)
            return False
        print(f"  Connected. MTU = {client.mtu_size}")

        # Discover characteristics
        svc = client.services.get_service(SERVICE_UUID)
        if svc is None:
            print(f"ERROR: Service {SERVICE_UUID} not found.", file=sys.stderr)
            return False
        char_write = svc.get_characteristic(CHAR_WRITE_UUID)
        char_notify = svc.get_characteristic(CHAR_NOTIFY_UUID)
        if char_write is None or char_notify is None:
            print("ERROR: FFF1/FFF2 characteristics not found.", file=sys.stderr)
            return False

        # Subscribe to notifications (responses come here)
        response_queue: asyncio.Queue = asyncio.Queue()

        def notification_handler(sender, data: bytearray):
            resp = parse_response(bytes(data))
            if resp:
                response_queue.put_nowait(resp)

        await client.start_notify(char_notify, notification_handler)
        print("  Subscribed to FFF1 notifications.")

        # Helper: send command and wait for response
        async def send_command(cmd: int, payload: bytes, timeout: float = 2.0) -> Optional[dict]:
            frame = build_frame(cmd, payload)
            await client.write_gatt_char(char_write, frame, response=False)
            try:
                resp = await asyncio.wait_for(response_queue.get(), timeout=timeout)
                return resp
            except asyncio.TimeoutError:
                return None

        # ---- Test 1: Get device info (non-authority, should always work) ----
        print("\n--- Test 1: CMD_GET_INFO (non-authority, baseline) ---")
        resp = await send_command(CMD_GET_INFO, b"")
        if resp and resp["checksum_ok"]:
            status = resp["payload"][0] if len(resp["payload"]) >= 1 else None
            print(f"  Result: status=0x{status:02X}  OK" if status == 0x00 else f"  Result: status=0x{status:02X}")
        else:
            print("  Result: NO RESPONSE or bad checksum")

        # ---- Test 2: Read bond status (0x22 0x03, non-authority) ----
        print("\n--- Test 2: CMD_BLE_SECURITY 0x03 (read bond count, non-authority) ---")
        resp = await send_command(CMD_BLE_SECURITY, bytes([SUB_BOND_STATUS]))
        if resp and resp["checksum_ok"] and len(resp["payload"]) >= 3:
            status = resp["payload"][0]
            bond_count = resp["payload"][1]
            max_bonds = resp["payload"][2]
            print(f"  Result: status=0x{status:02X}, bonds={bond_count}, max={max_bonds}")
            if status != 0x00:
                print("  WARNING: read bond status failed — check encryption / pairing.")
        else:
            print("  Result: NO RESPONSE or bad checksum")

        # ---- Test 3: Read effective PIN (0x22 0x07, AUTHORITY — this is the key test) ----
        print("\n--- Test 3: CMD_BLE_SECURITY 0x07 (read PIN, AUTHORITY) ---")
        print(f"  Sending with current bond state (expecting bond_count==1 → allowed)")
        resp = await send_command(CMD_BLE_SECURITY, bytes([SUB_READ_PIN]))
        if resp and resp["checksum_ok"]:
            status = resp["payload"][0]
            if status == 0x00 and len(resp["payload"]) == 7:
                pin_ascii = resp["payload"][1:7].decode("ascii", errors="replace")
                print(f"  Result: SUCCESS, PIN = {pin_ascii}")
            elif status == 0xE7:
                print(f"  Result: DENIED (0xE7) — BUG: owner blocked by guest gate!")
                print("  This indicates Peripheral_AuthorityAllowed() returned 0 even though")
                print("  only one bond exists. Check g_ble_ch9329_response and GAPBOND_BOND_COUNT.")
            else:
                print(f"  Result: status=0x{status:02X} (unexpected)")
        else:
            print("  Result: NO RESPONSE or bad checksum")

        # ---- Test 4: Rename device (0x23, AUTHORITY) ----
        if test_rename:
            print("\n--- Test 4: CMD_BLE_SET_NAME (rename, AUTHORITY) ---")
            test_name = b"KeyMod-TEST"
            resp = await send_command(CMD_BLE_SET_NAME, test_name)
            if resp and resp["checksum_ok"]:
                status = resp["payload"][0]
                if status == 0x00:
                    print(f"  Result: SUCCESS — device renamed to '{test_name.decode()}'")
                    print("  NOTE: device will reboot in ~500 ms; reconnect to verify.")
                elif status == 0xE7:
                    print(f"  Result: DENIED (0xE7) — BUG: owner blocked by guest gate!")
                else:
                    print(f"  Result: status=0x{status:02X}")
            else:
                print("  Result: NO RESPONSE or bad checksum")
        else:
            print("\n--- Test 4: CMD_BLE_SET_NAME skipped (use --rename to enable) ---")

        # ---- Summary ----
        print("\n=== Summary ===")
        print("If Test 3 returned 0xE7, the guest authority gate is incorrectly")
        print("blocking the owner. The likely causes are:")
        print("  1. g_ble_ch9329_response was not set to BLE_CH9329_RESP_BLE")
        print("     when the command arrived over BLE.")
        print("  2. GAPBOND_BOND_COUNT returned 0 or >= 2 unexpectedly.")
        print("  3. The command path bypassed the gate entirely and hit a different")
        print("     rejection (e.g., unencrypted link).")
        print("\nNext steps:")
        print("  - Add debug prints in Peripheral_AuthorityAllowed() to log")
        print("    g_ble_ch9329_response and bond_count at runtime.")
        print("  - Verify that ble_usb_ServiceEvt sets RESP_BLE before calling")
        print("    CH9329_DataParser for BLE-origin frames.")

    return True


def main():
    parser = argparse.ArgumentParser(description="Test guest authority gating on KeyMod firmware")
    parser.add_argument("--name", default="KeyMod-T", help="BLE device name to scan for")
    parser.add_argument("--pin", default="666666", help="Pairing PIN (default: 666666)")
    parser.add_argument("--rename", action="store_true", help="Also test rename command (0x23)")
    args = parser.parse_args()

    print("=" * 60)
    print("Guest Authority Gate Diagnostic Test")
    print("=" * 60)
    print(f"Target device : {args.name}")
    print(f"Pairing PIN   : {args.pin}")
    print(f"Test rename   : {'yes' if args.rename else 'no'}")
    print()
    print("NOTE: This script does NOT pair automatically. Make sure the phone")
    print("is already paired and bonded with the device before running.")
    print("If not paired yet, pair manually in system Bluetooth settings first.")
    print()

    success = asyncio.run(test_authority_gate(args.name, args.pin, args.rename))
    sys.exit(0 if success else 1)


if __name__ == "__main__":
    main()
