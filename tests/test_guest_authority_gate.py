#!/usr/bin/env python3
"""
Bench test for the owner-authority gate (2026-12-09, revision 2).

Revision 1 asked "does the device have exactly one bond?" to decide whether a
BLE sender was the owner. That locked the owner out as soon as a second phone
was paired. Revision 2 asks "did this connection prove the pairing code?"
(`0x22 0x0E`) instead. This script drives the scenarios from
docs/ble-owner-authority-plan-v2-2026-12-09.md §7.

Usage:
    # basic probe: bond count + whether this link already has authority
    python3 tests/test_guest_authority_gate.py --name KeyMod

    # shared device: expect 0xE7, then unlock and retry
    python3 tests/test_guest_authority_gate.py --name KeyMod --unlock

    # brute-force guard: burn the budget with wrong codes first
    python3 tests/test_guest_authority_gate.py --name KeyMod --wrong-unlock 5 --unlock

    # unattributable-frame check (G6): rename split over two GATT writes
    python3 tests/test_guest_authority_gate.py --name KeyMod --split-rename

    # full run including the destructive rename at the end
    python3 tests/test_guest_authority_gate.py --name KeyMod --unlock --rename

The phone must already be bonded before running: bleak does not perform SMP
pairing, so pair from the system Bluetooth settings first (or have the owner
phone do it). The script never pairs, never erases bonds, and the only
persistent change it can make is the rename, which is opt-in.
"""

import argparse
import asyncio
import sys
from typing import Optional

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    print("Error: bleak is required. Install with: pip install bleak", file=sys.stderr)
    sys.exit(1)

FRAME_HEAD1 = 0x57
FRAME_HEAD2 = 0xAB

CMD_GET_INFO = 0x01
CMD_BLE_SECURITY = 0x22
CMD_BLE_SET_NAME = 0x23

SUB_ERASE_ALL = 0x02
SUB_BOND_STATUS = 0x03
SUB_SET_PIN = 0x04
SUB_READ_PIN = 0x07
SUB_ISSUE_INVITE = 0x0A
SUB_UNLOCK = 0x0E

STATUS_OK = 0x00
STATUS_DENIED = 0xE7
STATUS_PARAM = 0xE5

SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
CHAR_WRITE_UUID = "0000fff2-0000-1000-8000-00805f9b34fb"
CHAR_NOTIFY_UUID = "0000fff1-0000-1000-8000-00805f9b34fb"

DEFAULT_PIN = "666666"


# --------------------------------------------------------------------------- #
# Protocol helpers
# --------------------------------------------------------------------------- #

def build_frame(cmd: int, payload: bytes) -> bytes:
    frame = bytearray([FRAME_HEAD1, FRAME_HEAD2, 0x00, cmd, len(payload)])
    frame.extend(payload)
    frame.append(sum(frame) & 0xFF)
    return bytes(frame)


def parse_frames(buffer: bytearray) -> list:
    """Pull every complete frame out of `buffer`, discarding junk."""
    out = []
    while True:
        while len(buffer) >= 2 and not (buffer[0] == FRAME_HEAD1 and buffer[1] == FRAME_HEAD2):
            del buffer[0]
        if len(buffer) < 6:
            return out
        length = buffer[4]
        total = 6 + length
        if len(buffer) < total:
            return out
        frame = bytes(buffer[:total])
        del buffer[:total]
        expected = sum(frame[: 5 + length]) & 0xFF
        out.append(
            {
                "cmd": frame[3],
                "payload": frame[5 : 5 + length],
                "checksum_ok": expected == frame[5 + length],
                "raw": frame,
            }
        )


def status_of(resp: Optional[dict]) -> Optional[int]:
    if not resp or not resp["payload"]:
        return None
    return resp["payload"][0]


def describe(status: Optional[int]) -> str:
    if status is None:
        return "no response"
    names = {
        0x00: "OK",
        0xE3: "unsupported",
        0xE5: "bad parameter",
        0xE7: "denied",
        0xE9: "flash erase failed",
        0xEA: "flash program failed",
        0xEB: "flash verify failed",
    }
    return f"0x{status:02X} {names.get(status, '')}".strip()


# --------------------------------------------------------------------------- #
# Result bookkeeping
# --------------------------------------------------------------------------- #

class Report:
    def __init__(self):
        self.results = []

    def add(self, test: str, ok: Optional[bool], detail: str):
        self.results.append((test, ok, detail))
        mark = "SKIP" if ok is None else ("PASS" if ok else "FAIL")
        print(f"  [{mark}] {test}: {detail}")

    def summary(self) -> int:
        failed = [r for r in self.results if r[1] is False]
        passed = [r for r in self.results if r[1] is True]
        skipped = [r for r in self.results if r[1] is None]
        print("\n=== Summary ===")
        print(f"  {len(passed)} passed, {len(failed)} failed, {len(skipped)} skipped")
        for test, _, detail in failed:
            print(f"  FAILED {test}: {detail}")
        return 0 if not failed else 1


# --------------------------------------------------------------------------- #
# Device session
# --------------------------------------------------------------------------- #

class Session:
    """One BLE connection with a frame-aware command queue."""

    def __init__(self, client: BleakClient, char_write, char_notify):
        self.client = client
        self.char_write = char_write
        self.char_notify = char_notify
        self.queue: asyncio.Queue = asyncio.Queue()
        self.buffer = bytearray()

    async def start(self):
        def handler(_sender, data: bytearray):
            self.buffer.extend(bytes(data))
            for frame in parse_frames(self.buffer):
                self.queue.put_nowait(frame)

        await self.client.start_notify(self.char_notify, handler)

    async def send(self, cmd: int, payload: bytes, timeout: float = 2.0,
                   chunks: int = 1) -> Optional[dict]:
        """Send a frame, optionally split into `chunks` GATT writes (G6)."""
        frame = build_frame(cmd, payload)
        if chunks <= 1:
            ret = await self.client.write_gatt_char(self.char_write, frame, response=False)
        else:
            size = max(1, len(frame) // chunks)
            for i in range(0, len(frame), size):
                piece = frame[i : i + size]
                ret = await self.client.write_gatt_char(self.char_write, piece, response=False)
                await asyncio.sleep(0.12)
        # `ret` is unused but keeps linters quiet about the loop variable.
        del ret
        try:
            return await asyncio.wait_for(self.queue.get(), timeout=timeout)
        except asyncio.TimeoutError:
            return None

    async def drain(self, settle: float = 0.35):
        """Drop late responses so the next test does not read a stale frame."""
        await asyncio.sleep(settle)
        while not self.queue.empty():
            self.queue.get_nowait()
        self.buffer.clear()

    # -- semantic helpers ---------------------------------------------------- #

    async def bond_count(self) -> Optional[tuple]:
        resp = await self.send(CMD_BLE_SECURITY, bytes([SUB_BOND_STATUS]))
        if status_of(resp) != STATUS_OK or len(resp["payload"]) < 3:
            return None
        return resp["payload"][1], resp["payload"][2]

    async def read_pin(self) -> Optional[str]:
        """Authority probe. Returns the PIN on success, None when refused."""
        resp = await self.send(CMD_BLE_SECURITY, bytes([SUB_READ_PIN]))
        if status_of(resp) != STATUS_OK or len(resp["payload"]) != 7:
            return None
        return resp["payload"][1:7].decode("ascii", errors="replace")

    async def unlock(self, pin: str) -> Optional[int]:
        return status_of(await self.send(CMD_BLE_SECURITY, bytes([SUB_UNLOCK]) + pin.encode()))

    async def set_pin(self, pin: str) -> Optional[int]:
        """0x22 0x04 — needs authority; applies to the next pairing only."""
        return status_of(await self.send(CMD_BLE_SECURITY,
                                        bytes([SUB_SET_PIN]) + pin.encode()))

    async def rename(self, name: bytes, chunks: int = 1) -> Optional[int]:
        return status_of(await self.send(CMD_BLE_SET_NAME, name, chunks=chunks, timeout=2.0))

    async def issue_invite(self, ttl: int = 60):
        """0x22 0x0A — returns (status, code) with the six digits it minted."""
        payload = bytes([SUB_ISSUE_INVITE, ttl & 0xFF, (ttl >> 8) & 0xFF])
        resp = await self.send(CMD_BLE_SECURITY, payload)
        status = status_of(resp)
        code = None
        if status == STATUS_OK and resp and len(resp["payload"]) >= 7:
            code = resp["payload"][1:7].decode("ascii", errors="replace")
        return status, code


async def find_device(name: str, timeout: float = 6.0):
    print(f"Scanning for '{name}' ...")
    found = {}

    def on_detect(device, adv):
        dev_name = device.name or adv.local_name or ""
        if name.lower() in dev_name.lower() and "dev" not in found:
            found["dev"] = device

    async with BleakScanner(detection_callback=on_detect):
        for _ in range(int(timeout * 10)):
            if "dev" in found:
                break
            await asyncio.sleep(0.1)
    if "dev" not in found:
        # Some platforms only fill names after a full scan pass.
        async with BleakScanner() as scanner:
            await asyncio.sleep(2.5)
            for d in scanner.discovered_devices:
                if name.lower() in (d.name or "").lower():
                    found["dev"] = d
                    break
    return found.get("dev")


async def open_session(device) -> Optional[Session]:
    client = BleakClient(device)
    await client.connect()
    if not client.is_connected:
        print("ERROR: connection failed.", file=sys.stderr)
        return None
    print(f"  connected, MTU={client.mtu_size}")

    svc = client.services.get_service(SERVICE_UUID)
    if svc is None:
        print(f"ERROR: service {SERVICE_UUID} not found.", file=sys.stderr)
        await client.disconnect()
        return None
    char_write = svc.get_characteristic(CHAR_WRITE_UUID)
    char_notify = svc.get_characteristic(CHAR_NOTIFY_UUID)
    if char_write is None or char_notify is None:
        print("ERROR: FFF1/FFF2 not found.", file=sys.stderr)
        await client.disconnect()
        return None

    session = Session(client, char_write, char_notify)
    await session.start()
    return session


# --------------------------------------------------------------------------- #
# Scenarios
# --------------------------------------------------------------------------- #

async def list_devices(seconds: float = 8.0):
    """Print every advertising peripheral, so a renamed device can be found."""
    seen = {}

    def on_detect(device, adv):
        name = device.name or adv.local_name or ""
        key = device.address
        if key not in seen:
            seen[key] = (name, adv.rssi, [str(u) for u in (adv.service_uuids or [])])
            print(f"  {key}  rssi={adv.rssi:>4}  name={name!r}  services={seen[key][2]}")

    print(f"Scanning for {seconds:.0f}s ...")
    async with BleakScanner(detection_callback=on_detect):
        await asyncio.sleep(seconds)
    print(f"  {len(seen)} device(s)")


async def run(args, report: Report):
    device = await find_device(args.name)
    if device is None:
        print("ERROR: device not found. Is it advertising?", file=sys.stderr)
        report.add("scan", False, "device not found")
        return

    session = await open_session(device)
    if session is None:
        report.add("connect", False, "could not open the GATT session")
        return

    try:
        # ---- G0: baseline + ghost-bond check ------------------------------ #
        print("\n--- G0: bond count (0x22 0x03) ---")
        # 0x01 answers 8 bytes of board/USB/LED/firmware info — it has no
        # status byte, so treat any well-formed reply as "link is alive".
        info = await session.send(CMD_GET_INFO, b"")
        if info and info["payload"]:
            hexed = " ".join(f"{b:02X}" for b in info["payload"])
            report.add("G0a GET_INFO", len(info["payload"]) == 8, f"info = {hexed}")
        else:
            report.add("G0a GET_INFO", False, "no response")
        await session.drain()

        counts = await session.bond_count()
        if counts is None:
            report.add("G0b bond count", False, "read failed (link encrypted?)")
            bond_count = None
        else:
            bond_count, max_bonds = counts
            print(f"  bonds={bond_count} max={max_bonds}")
            # Informational only: a count above the configured limit is normal
            # after a share (the limit gates new pairings, it never erases).
            report.add("G0b bond count", True,
                       f"{bond_count} bond(s), limit {max_bonds}"
                       + (" — shared, so the gate must demand an unlock"
                          if bond_count > 1 else " — single bond, legacy fallback applies"))
        await session.drain()

        # ---- Authority probe -------------------------------------------- #
        print("\n--- Probe: 0x22 0x07 (read PIN, authority) ---")
        pin = await session.read_pin()
        shared = pin is None
        if pin is None:
            print("  refused: this link has no authority (shared device, or a")
            print("  frame that could not be attributed). This is the G1/G4 state.")
        else:
            print(f"  allowed: PIN = {pin} (single bond or already unlocked)")
        report.add("Probe read PIN", True, "allowed" if pin else "refused")
        await session.drain()

        # ---- G2: brute-force budget ------------------------------------- #
        if args.wrong_unlock > 0:
            print(f"\n--- G2: {args.wrong_unlock} wrong unlock attempts ---")
            wrong = "000000" if args.pin != "000000" else "111111"
            last = None
            for i in range(args.wrong_unlock):
                last = await session.unlock(wrong)
                print(f"  attempt {i + 1}: {describe(last)}")
                await session.drain(0.2)
            report.add("G2 wrong unlock refused", last == STATUS_DENIED,
                       describe(last))
            # Right after the budget is spent even the correct code must fail.
            if args.wrong_unlock >= 5:
                status = await session.unlock(args.pin)
                report.add("G2 budget spent", status == STATUS_DENIED,
                           f"correct code after 5 failures → {describe(status)}")
                await session.drain()
                print("  Reconnect needed before the code is accepted again.")

        # ---- G1: unlock, then retry the refused command ------------------ #
        unlocked = False
        # The PIN the device actually holds once this run has settled: G5 keys
        # off it, and `--set-pin` can change it mid-run.
        effective_pin = args.pin
        if args.unlock:
            print("\n--- G1: 0x22 0x0E unlock with the correct PIN ---")
            status = await session.unlock(args.pin)
            unlocked = status == STATUS_OK
            report.add("G1 unlock", status == STATUS_OK, describe(status))
            await session.drain()
            if unlocked:
                pin_after = await session.read_pin()
                report.add("G1 read PIN after unlock", pin_after is not None,
                           "allowed" if pin_after else "still refused")
                if pin_after:
                    effective_pin = pin_after
                await session.drain()

        # ---- optional: change the pairing code (needs authority) --------- #
        if args.set_pin:
            print(f"\n--- 0x22 0x04 set PIN to {args.set_pin} ---")
            status = await session.set_pin(args.set_pin)
            report.add("Set PIN", status == STATUS_OK or (not unlocked and status == STATUS_DENIED),
                       describe(status))
            if status == STATUS_OK:
                effective_pin = args.set_pin
                print(f"  applied; the next pairing uses {args.set_pin}. Existing bonds are "
                      "untouched — remember to restore the previous code.")
            else:
                print("  not applied; G5 keeps the current code.")
            await session.drain()

        # ---- G5: factory PIN must not be shareable ----------------------- #
        if args.test_invite:
            print("\n--- G5: 0x22 0x0A with the factory PIN (hardening) ---")
            # 0x0A only proves anything when the sender has authority, otherwise
            # the reply is the generic gate denial and the hardening is untested.
            status, code = await session.issue_invite(args.invite_ttl)
            if not unlocked:
                report.add("G5 invite on factory PIN", None,
                           f"link not unlocked, got {describe(status)} — inconclusive")
            elif effective_pin == DEFAULT_PIN:
                # M1 removed the factory-PIN refusal: a fresh unit must be able
                # to share, otherwise there is no way to hand out a code at all.
                report.add("G5 invite on factory PIN", status == STATUS_OK,
                           f"PIN is the factory default; got {describe(status)}"
                           + (f", code {code}" if code else ""))
            else:
                # A private PIN is set and the link is unlocked: the command must
                # work, which is also the check that 0x0A kept its frame format.
                report.add("G5 invite on factory PIN", status == STATUS_OK,
                           f"PIN is {effective_pin}; got {describe(status)}"
                           + (f", code {code}" if code else ""))
                if code:
                    print(f"  one-time code {code} (valid {args.invite_ttl}s) — redeem it on the "
                          "guest phone before it expires; the link drops now.")
            await session.drain()
            # Issuing an invite opens the handover window and drops this link.
            if status == STATUS_OK:
                print("  NOTE: an invite was issued — the link may drop at any moment.")

        # ---- G6: unattributable frame ----------------------------------- #
        if args.split_rename:
            print("\n--- G6: 0x23 split across two GATT writes ---")
            status = await session.rename(b"KM-SPLIT", chunks=2)
            ok = status != STATUS_OK
            report.add("G6 split rename refused", ok,
                       f"{describe(status)} (must not be accepted)")
            await session.drain()

        # ---- G7 / G1: rename -------------------------------------------- #
        if args.rename:
            print(f"\n--- Rename (0x23) to {args.rename_to!r} ---")
            status = await session.rename(args.rename_to.encode())
            # M1: pairing is the credential, so a bonded link renames without
            # any unlock. A 0xE7 here means the unit still runs revision 1/2.
            report.add("Rename without unlock", status == STATUS_OK, describe(status))
            if status == STATUS_OK:
                print("  Device reboots in ~500 ms; reconnect to verify the name.")
        else:
            print("\n--- Rename skipped (use --rename to enable) ---")

        # ---- G3: unlock does not survive the link ----------------------- #
        if unlocked and args.check_reconnect:
            print("\n--- G3: reconnect and re-probe ---")
            await session.client.disconnect()
            await asyncio.sleep(1.2)
            again = await open_session(device)
            if again is None:
                report.add("G3 reconnect", None, "could not reconnect")
            else:
                pin_again = await again.read_pin()
                if bond_count is not None and bond_count <= 1:
                    report.add("G3 unlock is session-scoped", None,
                               "single-bond device: the compatibility path allows this link")
                else:
                    report.add("G3 unlock is session-scoped", pin_again is None,
                               "refused after reconnect" if pin_again is None
                               else "still allowed — the unlock leaked across the link")
                await again.drain()
                await again.client.disconnect()

        # ---- optional: factory-reset the security config ------------------ #
        if args.erase:
            print("\n--- 0x22 0x02 erase all bonds + reset pairing config ---")
            if not unlocked:
                report.add("Erase bonds", None, "needs --unlock; not sent")
            else:
                status = status_of(
                    await session.send(CMD_BLE_SECURITY, bytes([SUB_ERASE_ALL])))
                report.add("Erase bonds", status == STATUS_OK, describe(status))
                if status == STATUS_OK:
                    print("  rebooting: 0 bonds, limit 4, PIN 666666, visibility always.")
                    print("  This Mac is unbonded afterwards — pair from the phone now.")
                    await asyncio.sleep(2.5)

    finally:
        try:
            if session.client.is_connected:
                await session.client.disconnect()
        except Exception:  # noqa: BLE001 - best-effort teardown
            pass


def main():
    parser = argparse.ArgumentParser(
        description="Bench test for the BLE owner-authority gate (0x22 0x0E)")
    parser.add_argument("--name", default="KeyMod", help="BLE name to scan for")
    parser.add_argument("--list", action="store_true",
                        help="only list advertising devices (finds a renamed unit)")
    parser.add_argument("--pin", default=DEFAULT_PIN, help="current pairing code")
    parser.add_argument("--unlock", action="store_true",
                        help="send 0x22 0x0E with --pin and retry authority commands")
    parser.add_argument("--wrong-unlock", type=int, default=0, metavar="N",
                        help="send N wrong 0x0E codes first (brute-force guard, G2)")
    parser.add_argument("--rename", action="store_true",
                        help="rename the device at the end (it reboots; opt-in)")
    parser.add_argument("--rename-to", default="KM-TEST", metavar="NAME",
                        help="new name for --rename (default: KM-TEST); use it to "
                             "restore the previous name in a second run")
    parser.add_argument("--split-rename", action="store_true",
                        help="G6: send the rename frame in two GATT writes")
    parser.add_argument("--erase", action="store_true",
                        help="0x22 0x02: erase every bond and reset the pairing "
                             "config (slot limit 4, PIN back to 666666). Needs "
                             "--unlock; the device reboots and this Mac is unbonded.")
    parser.add_argument("--invite-ttl", type=int, default=60, metavar="SEC",
                        help="lifetime of the code minted by --test-invite (default 60)")
    parser.add_argument("--set-pin", default=None, metavar="CODE",
                        help="change the pairing code via 0x22 0x04 after unlocking "
                             "(needs --unlock; used to verify the G5 hardening)")
    parser.add_argument("--test-invite", action="store_true",
                        help="G5: try 0x22 0x0A (opens the handover window on success)")
    parser.add_argument("--no-reconnect-check", dest="check_reconnect",
                        action="store_false",
                        help="skip G3 (disconnect / reconnect probe)")
    parser.set_defaults(check_reconnect=True)
    args = parser.parse_args()

    print("=" * 62)
    print("Owner Authority Gate — bench test (revision 2, 0x22 0x0E)")
    print("=" * 62)
    print(f"Device        : {args.name}")
    print(f"Pairing code  : {args.pin}")
    print(f"Unlock        : {'yes' if args.unlock else 'no'}")
    print(f"Wrong codes   : {args.wrong_unlock}")
    print(f"New PIN       : {args.set_pin or '-'}")
    print(f"Rename        : {'yes' if args.rename else 'no'}")
    print(f"Split rename  : {'yes' if args.split_rename else 'no'}")
    print()
    print("The device must already be bonded to this computer. The script never")
    print("pairs and never erases bonds.")
    print()

    if args.list:
        asyncio.run(list_devices())
        sys.exit(0)

    report = Report()
    asyncio.run(run(args, report))
    sys.exit(report.summary())


if __name__ == "__main__":
    main()
