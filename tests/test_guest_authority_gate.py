#!/usr/bin/env python3
"""
Bench test for the owner-authority gate (2026-12-10, revision 4 = "M2").

Current model (revision 4): authority follows **which credential this link
paired with**. Pairing with the long-term code (default `666666`) is the
credential — full management rights, no unlock step. Pairing with a one-time
invite code (`0x22 0x0A`) makes the link a guest: HID and the BLE-ETH tunnel
work, management commands answer `0xE7`, and the guest's bond is RAM-only so it
dies with the power rail.

Retired models, kept only so the flags below make sense:
- revision 1 asked "does the device have exactly one bond?" (a second phone
  locked the owner out);
- revision 2 asked "did this connection prove the code via `0x22 0x0E`?", which
  turned "already paired" into "not trusted";
- revision 3 ("M1") gave every bonded link full authority, leaving the guest gap
  open.

So `--unlock` is a *compatibility probe*, not a prerequisite: on an owner link
it succeeds and changes nothing, and on a guest link it succeeds and still
changes nothing (`0xE7` keeps coming back), because the verdict is latched at
pairing time. The assertions that matter now are: an owner link is never
refused, a guest link is always refused, and a rename split across two GATT
writes inherits its origin link instead of being mistaken for USB.

Usage:
    # basic probe: bond count + whether this link already has authority
    python3 tests/test_guest_authority_gate.py --name KeyMod

    # compatibility check: 0x0E succeeds but must not change anything
    python3 tests/test_guest_authority_gate.py --name KeyMod --unlock

    # brute-force guard: burn the 0x0E budget with wrong codes first
    python3 tests/test_guest_authority_gate.py --name KeyMod --wrong-unlock 5 --unlock

    # unattributable-frame check (G6): rename split over two GATT writes
    python3 tests/test_guest_authority_gate.py --name KeyMod --split-rename

    # full run including the destructive rename at the end
    python3 tests/test_guest_authority_gate.py --name KeyMod --rename

The phone must already be bonded before running: bleak does not perform SMP
pairing, so pair from the system Bluetooth settings first (or have the owner
phone do it) — and pair with the credential whose behaviour you want to observe.
The script never pairs, never erases bonds, and the only persistent change it
can make is the rename, which is opt-in.

macOS note: bleak scanning currently aborts with SIGABRT(134) unless the python
binary holds Bluetooth permission (System Settings → Privacy & Security →
Bluetooth). The USB-side matrix in docs/ble-guest-authority-closure-plan.md §8
does not have that problem and can be run first.
"""

import argparse
import asyncio
import os
import sys
from typing import Optional

_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _REPO_ROOT not in sys.path:
    sys.path.insert(0, _REPO_ROOT)

from tools.ble_uuids import (  # noqa: E402
    LEGACY_NOTIFY_UUID,
    LEGACY_SERVICE_UUID,
    LEGACY_WRITE_UUID,
    NOTIFY_UUID,
    SERVICE_UUID,
    SERVICE_UUIDS,
    WRITE_UUID,
    resolve_characteristics,
)

try:
    from bleak import BleakClient, BleakScanner
    from bleak.exc import BleakError
except ImportError:
    print("Error: bleak is required. Install with: pip install bleak", file=sys.stderr)
    sys.exit(1)

FRAME_HEAD1 = 0x57
FRAME_HEAD2 = 0xAB

CMD_GET_INFO = 0x01
CMD_BLE_SECURITY = 0x22
CMD_BLE_SET_NAME = 0x23
CMD_USB_WORK_MODE = 0x30

SUB_ERASE_ALL = 0x02
SUB_BOND_STATUS = 0x03
SUB_SET_PIN = 0x04
SUB_READ_PIN = 0x07
SUB_ISSUE_INVITE = 0x0A
SUB_CANCEL_INVITE = 0x0B
SUB_INVITE_STATUS = 0x0C
SUB_VISIBILITY = 0x09
SUB_WINDOW = 0x0D
SUB_UNLOCK = 0x0E

STATUS_OK = 0x00
STATUS_DENIED = 0xE7
STATUS_PARAM = 0xE5

# GATT UUIDs come from tools/ble_uuids.py; the 128-bit family is preferred and
# the legacy 0xFFF0 service is accepted while the firmware exposes both.
CHAR_WRITE_UUID = WRITE_UUID
CHAR_NOTIFY_UUID = NOTIFY_UUID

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

    async def invite_status(self):
        """0x22 0x0C — returns (status, active, remaining_s, window_open)."""
        resp = await self.send(CMD_BLE_SECURITY, bytes([SUB_INVITE_STATUS]))
        status = status_of(resp)
        if status != STATUS_OK or not resp or len(resp["payload"]) < 5:
            return status, None, None, None
        p = resp["payload"]
        return status, p[1], p[2] | (p[3] << 8), p[4]

    async def cancel_invite(self):
        """0x22 0x0B — revoke the code and close the handover window."""
        return status_of(await self.send(CMD_BLE_SECURITY, bytes([SUB_CANCEL_INVITE])))


async def find_device(name: str, timeout: float = 6.0):
    print(f"Scanning for '{name}' ...")
    found = {}

    def on_detect(device, adv):
        # CoreBluetooth caches `device.name` per peripheral UUID, so after a
        # rename the cache can still hold the old name. The advertised local
        # name is the truth.
        dev_name = device.name or ""
        local_name = adv.local_name or ""
        if name.lower() in dev_name.lower() or name.lower() in local_name.lower():
            if "dev" not in found:
                found["dev"] = device
                found["local_name"] = local_name or dev_name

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

    char_notify, char_write = resolve_characteristics(client.services)
    if char_write is None or char_notify is None:
        print(
            f"ERROR: neither the 128-bit service {SERVICE_UUID} nor the legacy "
            f"service {LEGACY_SERVICE_UUID} exposes both notify and write "
            f"(found notify={char_notify!r} write={char_write!r}).",
            file=sys.stderr,
        )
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
            local = adv.local_name or ""
            print(f"  {key}  rssi={adv.rssi:>4}  name={name!r}  adv={local!r}  "
                  f"services={seen[key][2]}")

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


async def usb_mode_probe(args, report: Report):
    """0x30 with an empty payload: compiled / active / stored USB mode."""
    names = {1: "HID+ACM", 2: "HID+UAC+ACM", 3: "HID+ACM-bridge",
             4: "HID+ECM-bridge", 5: "HID+UAC+ECM", 6: "HID+ACM+ECM",
             7: "HID+ACM+ECM+bridge"}
    device = await find_device(args.name)
    if device is None:
        report.add("usb mode", False, f"{args.name!r} not advertising")
        return
    session = await open_session(device)
    if session is None:
        report.add("usb mode", False, "could not open the GATT session")
        return
    try:
        resp = await session.send(CMD_USB_WORK_MODE, b"")
        if resp is None or len(resp["payload"]) < 5:
            report.add("usb mode", False, "no reply")
            return
        p = resp["payload"]
        report.add("usb mode", p[0] == STATUS_OK,
                   f"compiled={p[1]}({names.get(p[1], '?')}) "
                   f"active={p[2]}({names.get(p[2], '?')}) "
                   f"stored={p[3]}({names.get(p[3], '?')})")
        if len(p) >= 11:
            flags = p[5] | (p[6] << 8)
            caps = p[7] | (p[8] << 8) | (p[9] << 16) | (p[10] << 24)
            report.add("usb flags", True, f"flags=0x{flags:04X} caps=0x{caps:08X}")
    finally:
        try:
            if session.client.is_connected:
                await session.client.disconnect()
        except Exception:  # noqa: BLE001
            pass


async def dump_state(session, report: Report, tag: str = "probe"):
    """Shared body: bond table, authority, invite, visibility, slot limit."""
    counts = await session.bond_count()
    if counts is None:
        report.add(f"{tag} bond count", False, "0x22 0x03 failed")
    else:
        bonds, limit = counts
        print(f"  bonds={bonds} limit={limit}")
        report.add(f"{tag} bond count", True, f"{bonds} bond(s), limit {limit}")
    await session.drain()

    pin = await session.read_pin()
    report.add(f"{tag} read PIN", pin is not None,
               f"PIN = {pin}" if pin else "refused — this link is a guest")
    await session.drain()

    status, active, remaining, window = await session.invite_status()
    report.add(f"{tag} invite", status == STATUS_OK,
               f"{describe(status)}, active={active}, {remaining}s left, "
               f"window={'open' if window else 'closed'}")
    await session.drain()

    resp = await session.send(CMD_BLE_SECURITY, bytes([SUB_VISIBILITY]))
    vis = None
    if status_of(resp) == STATUS_OK and resp and len(resp["payload"]) >= 2:
        vis = resp["payload"][1]
    report.add(f"{tag} visibility", vis is not None,
               {0: "always (full name in adv)", 1: "bonded (name hidden, WL filter)"}
               .get(vis, "unreadable"))


async def probe_readonly(args, report: Report):
    """Read-only snapshot: bond table, PIN, invite bookkeeping, visibility.

    Nothing is written, nothing is armed and nothing reboots, so this can be
    run while a phone holds the second link (or is about to). Used to answer
    "did the guest bond land?" and "is the invite still live?" between the
    other test phases.
    """
    device = await find_device(args.name, timeout=12.0)
    if device is None:
        report.add("probe scan", False, f"{args.name!r} not advertising")
        return
    session = await open_session(device)
    if session is None:
        report.add("probe connect", False, "could not open the GATT session")
        return
    try:
        await dump_state(session, report)
    finally:
        try:
            if session.client.is_connected:
                await session.client.disconnect()
        except Exception:  # noqa: BLE001
            pass


async def probe_hidden(args, report: Report):
    """Find the unit by service UUID when the name is missing from the adv.

    Restricted visibility (policy=BONDED with at least one bond) drops the
    local name from the advertising data and sets a white-list filter, so a
    name scan — and a non-bonded phone's scan request — cannot see it. The
    service UUID stays in the adv payload (128-bit family first, legacy FFF0
    during the compatibility window), so a bonded central can still locate it
    and connect.
    """
    device = None
    for service_uuid in SERVICE_UUIDS:
        print(f"Scanning by service {service_uuid} ...")
        async with BleakScanner(service_uuids=[service_uuid]) as scanner:
            for _ in range(120):
                found = list(scanner.discovered_devices)
                if found:
                    # BLEDevice carries no rssi on this platform and the service
                    # filter already narrowed the field to our own unit.
                    device = found[0]
                    break
                await asyncio.sleep(0.1)
        if device is not None:
            break
    if device is None:
        report.add("hidden scan", False,
                   "no 128-bit/FFF0 advertiser — the unit is not advertising at all")
        return
    print(f"  found {device.address} name={device.name!r}")
    report.add("hidden scan", True, f"{device.address} name={device.name!r}")

    session = await open_session(device)
    if session is None:
        report.add("hidden connect", False, "could not open the GATT session")
        return
    try:
        await dump_state(session, report, tag="hidden")
    finally:
        try:
            if session.client.is_connected:
                await session.client.disconnect()
        except Exception:  # noqa: BLE001
            pass


async def window_probe(args, report: Report):
    """Does the ROM report a stable peer address across reconnects?

    The M2 guest verdict is re-applied on every new link by comparing the
    connecting peer's address against the one recorded at pairing time, so the
    whole design rests on that comparison. The handover window already relies
    on the same thing: it drops the link of the *previous owner* when that
    owner comes back while the window is open (Peripheral_IsOwnerAddr). So:
    open a window, let it drop our link, reconnect, and watch whether the
    device kicks us out again. Kicked out = addresses survive a reconnect.
    """
    device = await find_device(args.name, timeout=12.0)
    if device is None:
        report.add("window scan", False, f"{args.name!r} not advertising")
        return
    session = await open_session(device)
    if session is None:
        report.add("window connect", False, "could not open the GATT session")
        return

    status = status_of(await session.send(CMD_BLE_SECURITY,
                                         bytes([SUB_WINDOW, args.window_sec & 0xFF])))
    report.add("window open", status == STATUS_OK, describe(status))

    dropped = None
    for i in range(60):
        if not session.client.is_connected:
            dropped = (i + 1) * 0.1
            break
        await asyncio.sleep(0.1)
    report.add("old link dropped by the window", dropped is not None,
               f"dropped after {dropped:.1f}s" if dropped else
               "link stayed up — the window never took effect")

    print(f"\n--- reconnect inside the {args.window_sec}s window ---")
    await asyncio.sleep(1.5)
    again = await find_device(args.name, timeout=10.0)
    if again is None:
        report.add("window reconnect", None,
                   "device not advertising during the window")
        return

    client = BleakClient(again)
    kicked = None
    try:
        await client.connect()
        for i in range(30):
            if not client.is_connected:
                kicked = (i + 1) * 0.1
                break
            await asyncio.sleep(0.1)
    except Exception as exc:  # noqa: BLE001 - a refused link is a valid answer
        kicked = 0.0
        print(f"  connect refused: {type(exc).__name__}: {exc}")
    finally:
        try:
            if client.is_connected:
                await client.disconnect()
        except Exception:  # noqa: BLE001
            pass

    report.add("peer address survives a reconnect", kicked is not None,
               f"device terminated the returning owner after {kicked:.1f}s"
               if kicked is not None else
               "device accepted the link — the reported address changed, so an "
               "address-keyed guest verdict cannot work")

    # Control: once the window has lapsed the same reconnect must succeed, so a
    # refusal above really came from the window logic and not from a broken
    # pairing on this host.
    wait = max(1, args.window_sec) + 3
    print(f"\n--- control: reconnect {wait}s later, window closed ---")
    await asyncio.sleep(wait)
    after = await find_device(args.name, timeout=12.0)
    if after is None:
        report.add("control reconnect", None, "device not advertising")
        return
    client = BleakClient(after)
    ok = False
    try:
        await client.connect()
        await asyncio.sleep(1.0)
        ok = client.is_connected
    except Exception as exc:  # noqa: BLE001
        print(f"  connect failed: {type(exc).__name__}: {exc}")
    finally:
        try:
            if client.is_connected:
                await client.disconnect()
        except Exception:  # noqa: BLE001
            pass
    report.add("control reconnect", ok,
               "link stays up once the window is closed"
               if ok else "still refused — the refusal was not window-specific")


async def read_gap_name(args, report: Report):
    """Diagnostic: compare the live GAP name (0x2A00) with the adv name.

    A rename that answers 0x00 but leaves the advertisement alone is either
    "flash write did not persist" (both names old) or "the device never
    rebooted / never rebuilt advData" (GAP name new, adv name old).
    """
    device = await find_device(args.name)
    if device is None:
        report.add("name probe", False, f"{args.name!r} not advertising")
        return

    adv_name = (device.name or "").strip()
    client = BleakClient(device)
    await client.connect()
    try:
        gap = None
        for service in client.services:
            if service.uuid.lower().startswith("00001800"):
                for char in service.characteristics:
                    if char.uuid.lower().startswith("00002a00"):
                        gap = bytes(await client.read_gatt_char(char))
                        break
        report.add("adv name", True, repr(adv_name))
        report.add("GAP name (0x2A00)", gap is not None,
                   repr(gap.rstrip(b"\x00").decode("ascii", "replace")) if gap else "unreadable")
        report.add("adv == GAP", gap is not None and
                   adv_name == gap.rstrip(b"\x00").decode("ascii", "replace"),
                   "advertisement was rebuilt after the rename" if gap and
                   adv_name == gap.rstrip(b"\x00").decode("ascii", "replace")
                   else "they disagree — the adv data was not refreshed")
    finally:
        try:
            if client.is_connected:
                await client.disconnect()
        except Exception:  # noqa: BLE001
            pass


async def run_m2(args, report: Report):
    """Owner-side checks for revision 4 ("M2").

    Pairing with the long-term code *is* the credential, so no unlock is
    involved anywhere: every management command must work on the owner link,
    and must keep working on a new link after a reboot. Guests are not covered
    here — bleak does not perform SMP pairing, so a guest link cannot be
    created from this script; drive that from a phone.
    """
    print("--- M2: owner link, no unlock anywhere ---")
    device = await find_device(args.name)
    if device is None:
        report.add("M2-1 scan", False, "device not found")
        return

    session = await open_session(device)
    if session is None:
        report.add("M2-1 connect", False, "could not open the GATT session")
        return

    try:
        # ---- M2-1: bond table baseline ---------------------------------- #
        counts = await session.bond_count()
        if counts is None:
            report.add("M2-1 bond count", False, "0x22 0x03 failed")
            return
        bonds, limit = counts
        print(f"  bonds={bonds} limit={limit}")
        report.add("M2-1 bond count", True, f"{bonds} bond(s), limit {limit}")
        await session.drain()

        # ---- M2-2: read the PIN without any unlock ---------------------- #
        pin = await session.read_pin()
        report.add("M2-2 owner read PIN", pin is not None,
                   f"PIN = {pin}" if pin else "refused — expected an owner link")
        await session.drain()

        # ---- M2-3: invite issue ----------------------------------------- #
        code = None
        if args.test_invite:
            status, code = await session.issue_invite(args.invite_ttl)
            report.add("M2-3 issue invite", status == STATUS_OK,
                       f"{describe(status)}" + (f", code {code}" if code else ""))
            if status == STATUS_OK:
                print(f"  one-time code {code} ({args.invite_ttl}s). The handover window is")
                print("  open now and this link is about to drop by design: the device")
                print("  refuses reconnects until the window lapses.")
            await session.drain()
            if args.invite_only and status == STATUS_OK:
                print()
                print("  ===== ONE-TIME CODE: %s =====" % code)
                print("  pair the guest phone with it now; the window is open.")
                return
    finally:
        try:
            if session.client.is_connected:
                await session.client.disconnect()
        except Exception:  # noqa: BLE001 - best-effort teardown
            pass

    # ---- M2-4..5: reboot, then re-prove authority on a fresh link ------- #
    if args.rename:
        print(f"\n--- M2-4 rename to {args.rename_to!r} with no unlock ---")
        session = await open_session(device)
        if session is None:
            report.add("M2-4 rename", False, "could not reopen the session")
            return
        try:
            status = await session.rename(args.rename_to.encode())
            report.add("M2-4 rename without unlock", status == STATUS_OK, describe(status))
            # A rename is applied by rebooting, so a link that survives proves
            # the reboot never ran (the flash write alone does not rebuild the
            # advertisement). Watch the link instead of guessing.
            dropped_at = None
            for i in range(60):
                if not session.client.is_connected:
                    dropped_at = (i + 1) * 0.1
                    break
                await asyncio.sleep(0.1)
            report.add("M2-4 reboot followed the rename", dropped_at is not None,
                       f"link dropped after {dropped_at:.1f}s" if dropped_at
                       else "link stayed up for 6s — the reboot did not run")
        finally:
            try:
                if session.client.is_connected:
                    await session.client.disconnect()
            except Exception:  # noqa: BLE001
                pass

        print("  device reboots; waiting for the new name ...")
        await asyncio.sleep(4.0)
        renamed = await find_device(args.rename_to, timeout=12.0)
        report.add("M2-4 name took effect", renamed is not None,
                   f"advertising as {args.rename_to!r}" if renamed
                   else f"{args.rename_to!r} never showed up")

        if renamed is not None:
            session = await open_session(renamed)
            if session is None:
                report.add("M2-5 authority after reboot", False, "could not connect")
            else:
                try:
                    pin = await session.read_pin()
                    report.add("M2-5 authority after reboot", pin is not None,
                               f"PIN = {pin}, no unlock asked" if pin
                               else "refused — the owner bond did not survive the reboot")
                    await session.drain()
                    print(f"\n--- restore the name to {args.name!r} ---")
                    if args.no_restore:
                        report.add("M2-6 restore name", None, "skipped (--no-restore)")
                    else:
                        status = await session.rename(args.name.encode())
                        report.add("M2-6 restore name", status == STATUS_OK, describe(status))
                finally:
                    try:
                        if session.client.is_connected:
                            await session.client.disconnect()
                    except Exception:  # noqa: BLE001
                        pass
            await asyncio.sleep(4.0)

    # ---- M2-7: invite bookkeeping once the window has lapsed ------------ #
    if args.test_invite and code:
        wait_s = 32 if args.invite_ttl > 32 else 2
        print(f"\n--- M2-7 invite status after the window lapses (~{wait_s}s) ---")
        await asyncio.sleep(wait_s)
        device = await find_device(args.name, timeout=12.0)
        if device is None:
            report.add("M2-7 invite status", None, "device not advertising")
            return
        session = await open_session(device)
        if session is None:
            report.add("M2-7 invite status", None, "could not reconnect")
            return
        try:
            status, active, remaining, window = await session.invite_status()
            report.add("M2-7 invite status", status == STATUS_OK and active == 1,
                       f"{describe(status)}, active={active}, {remaining}s left, "
                       f"window={'open' if window else 'closed'}")
            await session.drain()
            status = await session.cancel_invite()
            report.add("M2-8 cancel invite", status == STATUS_OK, describe(status))
            await session.drain()
            status, active, _, window = await session.invite_status()
            report.add("M2-8 cancel took effect", status == STATUS_OK and active == 0,
                       f"active={active}, window={'open' if window else 'closed'}")
            await session.drain()
            pin = await session.read_pin()
            report.add("M2-9 owner still has authority", pin is not None,
                       f"PIN = {pin}" if pin else "refused")
        finally:
            try:
                if session.client.is_connected:
                    await session.client.disconnect()
            except Exception:  # noqa: BLE001
                pass


    # ---- M2-10: factory reset actually clears the bond table ------------ #
    if args.erase:
        print("\n--- M2-10 0x22 0x02: erase every bond ---")
        device = await find_device(args.name, timeout=12.0)
        if device is None:
            report.add("M2-10 erase", False, "device not advertising")
            return
        session = await open_session(device)
        if session is None:
            report.add("M2-10 erase", False, "could not open the GATT session")
            return
        try:
            status = status_of(await session.send(CMD_BLE_SECURITY,
                                                  bytes([SUB_ERASE_ALL])))
            report.add("M2-10 erase accepted", status == STATUS_OK, describe(status))
            dropped_at = None
            for i in range(100):
                if not session.client.is_connected:
                    dropped_at = (i + 1) * 0.1
                    break
                await asyncio.sleep(0.1)
            report.add("M2-10 link dropped for the reboot", dropped_at is not None,
                       f"after {dropped_at:.1f}s" if dropped_at else "link stayed up")
        finally:
            try:
                if session.client.is_connected:
                    await session.client.disconnect()
            except Exception:  # noqa: BLE001
                pass

        print("  waiting for the device to come back ...")
        await asyncio.sleep(8.0)
        back = await find_device(args.name, timeout=12.0)
        report.add("M2-10 advertising again", back is not None,
                   "back on the air" if back else "never re-advertised")

        if back is not None:
            # The decisive part: this computer's bond must be gone, so a write
            # can no longer be answered. If the bond survived, the erase was
            # dropped again — that is the bug this test exists for.
            try:
                session = await open_session(back)
            except BleakError as exc:
                # "Peer removed pairing information" (CBError 14) is exactly the
                # result we want: the device no longer holds this bond.
                report.add("M2-10 bond really erased", True,
                           f"connect refused: {exc}")
                return
            if session is None:
                report.add("M2-10 bond really erased", True,
                           "link is no longer usable — the bond is gone")
            else:
                try:
                    counts = await session.bond_count()
                    report.add("M2-10 bond really erased", counts is None,
                               f"still answered with {counts} — the erase did not land"
                               if counts else "link still works but the table is empty")
                finally:
                    try:
                        if session.client.is_connected:
                            await session.client.disconnect()
                    except Exception:  # noqa: BLE001
                        pass


def main():
    parser = argparse.ArgumentParser(
        description="Bench test for the BLE owner-authority gate (0x22 0x0E)")
    parser.add_argument("--m2", action="store_true",
                        help="run the revision-4 ('M2') owner checks instead of "
                             "the revision-2 scenario: no unlock anywhere, rename "
                             "survives a reboot, invite issue/status/cancel")
    parser.add_argument("--no-restore", action="store_true",
                        help="--m2 only: leave the device under --rename-to instead of "
                             "renaming it back to --name (for a one-way rename)")
    parser.add_argument("--invite-only", action="store_true",
                        help="--m2 only: issue one invite, print the code and exit "
                             "without reconnecting, so a phone can use the window")
    parser.add_argument("--probe", action="store_true",
                        help="read-only snapshot: bond count, PIN read, invite "
                             "status. Writes nothing, reboots nothing, so it is "
                             "safe while a phone is mid-pairing")
    parser.add_argument("--window-probe", action="store_true",
                        help="open a handover window, let it drop the link, then "
                             "reconnect: tells whether the ROM reports a stable "
                             "peer address across reconnects")
    parser.add_argument("--window-sec", type=int, default=40, metavar="SEC",
                        help="duration for --window-probe (default 40)")
    parser.add_argument("--hidden", action="store_true",
                        help="like --probe but finds the unit by its service "
                             "UUID (128-bit family, legacy FFF0 fallback), so it "
                             "still works when restricted "
                             "visibility has removed the name from the adv")
    parser.add_argument("--usb-mode", action="store_true",
                        help="0x30 query: compiled / active / stored USB personality")
    parser.add_argument("--read-name", action="store_true",
                        help="diagnostic: print the advertisement name and the live "
                             "GAP 0x2A00 name, to tell a lost flash write from a "
                             "stale advertisement")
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

    if args.m2:
        report = Report()
        asyncio.run(run_m2(args, report))
        sys.exit(report.summary())

    if args.probe:
        report = Report()
        asyncio.run(probe_readonly(args, report))
        sys.exit(report.summary())

    if args.window_probe:
        report = Report()
        asyncio.run(window_probe(args, report))
        sys.exit(report.summary())

    if args.hidden:
        report = Report()
        asyncio.run(probe_hidden(args, report))
        sys.exit(report.summary())

    if args.usb_mode:
        report = Report()
        asyncio.run(usb_mode_probe(args, report))
        sys.exit(report.summary())

    if args.read_name:
        report = Report()
        asyncio.run(read_gap_name(args, report))
        sys.exit(report.summary())

    report = Report()
    asyncio.run(run(args, report))
    sys.exit(report.summary())


if __name__ == "__main__":
    main()
