#!/usr/bin/env python3
"""BLE-Eth tunnel diagnostic probe (TUN-1).

Self-contained health check for the BLE-Eth tunnel data path. For each run it:

1. Connects to the device over BLE (GATT 128-bit family, legacy FFF0 fallback).
2. Snapshots the firmware TCP diagnostic counters (`0x33/0x11`) and
   connection-slot table (`0x33/0x12`).
3. Performs N tunnel CONNECT attempts to a TCP endpoint reachable through the
   device's target-side Ethernet link (default: the host's sshd on
   192.168.20.2:22), timing each attempt.
4. On success, optionally waits for the endpoint's first bytes (e.g. the SSH
   banner) to confirm the full data path, not just the handshake.
5. Diffs the counters around each attempt to localise any failure:
      ARP/SYN timeouts      -> no `synack` delta, slot stuck in SYN_SENT (2)
      SYN-ACK not parsed    -> slot leaves SYN_SENT but no ESTABLISHED (3)
      data path broken      -> handshake OK but no banner bytes
6. Appends one JSON line per run to a results file and exits non-zero when any
   attempt fails, so scheduled runners can alert on regressions.

Counter offsets refer to the `0x33/0x11` snapshot layout produced by
BLE_Eth_GetDebugStats in APP/ble_eth_protocol.c (the diag reply builder; note
`0x33/0x10` is a different frame). Slot states map to
ble_eth_tcp_state_t: 0 CLOSED, 1 ARP_PENDING, 2 SYN_SENT, 3 ESTABLISHED.

Usage:
    python tools/ble_diag_probe.py                       # 3 attempts, .2:22
    python tools/ble_diag_probe.py --attempts 5 --jsonl tests/logs/diag.jsonl
"""

from __future__ import annotations

import argparse
import asyncio
import json
import sys
import time
from datetime import datetime
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ble_uuids import WRITE_UUID  # noqa: E402
from tools.ble_eth_tunnel import BleEthClient  # noqa: E402

DEFAULT_ADDR = "1CC44426-51DA-E45A-73C8-2B01006A2D1E"
DEFAULT_HOST = "192.168.20.2"
DEFAULT_PORT = 22
DEFAULT_JSONL = REPO_ROOT / "tests/logs/diag_probe.jsonl"

TX_UUID = WRITE_UUID
SNAP_SLOT = 16

TCP_STATE_NAMES = {0: "CLOSED", 1: "ARP_PENDING", 2: "SYN_SENT", 3: "ESTABLISHED"}

# 0x33/0x11 snapshot: TCP RX-path counters live in the tail (offsets are byte
# positions of u16 LE fields inside the reply payload; layout per
# BLE_Eth_GetDebugStats in APP/ble_eth_protocol.c). NOTE: 0x10 is a different
# frame (ECM/target diagnostics), not the TCP counters.
TCP_FIELDS = [
    ("no_match", 37),
    ("half_local", 39),
    ("half_remote", 41),
    ("seq_mism", 43),
    ("fwd_fail", 45),
    ("fwd_ok", 47),
    ("synack", 49),
    ("synack_dup", 51),
    ("rst_rx", 53),
    ("win_upd", 55),
]


def ch9329(cmd: int, payload: bytes = b"", addr: int = 0) -> bytes:
    frame = bytes([0x57, 0xAB, addr, cmd, len(payload)]) + payload
    return frame + bytes([sum(frame) & 0xFF])


def u16le(payload: bytes, off: int) -> int:
    return payload[off] | (payload[off + 1] << 8)


def parse_tcp_counters(payload: bytes | None) -> dict[str, int]:
    if not payload or len(payload) < 57:
        return {}
    return {name: u16le(payload, off) for name, off in TCP_FIELDS}


def counter_delta(cur: dict[str, int], prev: dict[str, int]) -> dict[str, int]:
    """Signed 16-bit wraparound-aware delta."""
    out = {}
    for k, v in cur.items():
        d = (v - prev.get(k, 0)) & 0xFFFF
        out[k] = d if d < 0x8000 else d - 0x10000
    return {k: v for k, v in out.items() if v}


class Diag:
    """Minimal `0x33/<sub>` reader. hook() MUST run before client.connect()."""

    def __init__(self, client: BleEthClient):
        self.client = client
        self.capture = bytearray()

    def hook(self) -> None:
        original = self.client._notification_handler

        def wrapped(sender, data):
            original(sender, data)
            self.capture.extend(bytes(data))

        self.client._notification_handler = wrapped

    async def sub(self, sub: int, wait: float = 0.9) -> bytes | None:
        self.capture.clear()
        async with self.client._tx_lock:
            await self.client._bleak_client.write_gatt_char(
                TX_UUID, ch9329(0x33, bytes([sub])), response=False
            )
        await asyncio.sleep(wait)
        buf = bytes(self.capture)
        i = 0
        while i + 6 <= len(buf):
            if buf[i] == 0x57 and buf[i + 1] == 0xAB:
                length = buf[i + 4]
                if i + 6 + length > len(buf):
                    return None
                frame = buf[i:i + 6 + length]
                if buf[i + 3] == 0xB3 and (sum(frame[:-1]) & 0xFF) == frame[-1]:
                    return frame[5:5 + length]
            i += 1
        return None

    async def slots(self) -> list[dict]:
        payload = await self.sub(0x12)
        if not payload:
            return []
        out = []
        for s in range(len(payload) // SNAP_SLOT):
            b = payload[s * SNAP_SLOT:(s + 1) * SNAP_SLOT]
            out.append({
                "slot": s,
                "active": bool(b[0]),
                "state": TCP_STATE_NAMES.get(b[1], f"?{b[1]}"),
                "lport": u16le(b, 2),
                "rport": u16le(b, 4),
                "mss": u16le(b, 14),
            })
        return out


async def read_banner(client: BleEthClient, conn_id: int, timeout: float) -> bytes | None:
    queue = client._data_queues.get(conn_id)
    if queue is None:
        return None
    try:
        return await asyncio.wait_for(queue.get(), timeout=timeout)
    except asyncio.TimeoutError:
        return None


async def soft_reset_recover(addr: str) -> bool:
    """Recover a wedged BLE-Eth engine via CMD_SYSTEM_RESET (0x31) over BLE.

    Wedge signature: CONNECT/PING/0x33 all time out while the CH9329
    dispatcher (GET_INFO/0x23) still answers — the TMOS app event loop is
    stalled. A soft reset clears it without touching bond storage.
    """
    try:
        client = BleEthClient(addr)
        diag = Diag(client)
        diag.hook()
        await client.connect()
        await asyncio.sleep(0.3)
        async with client._tx_lock:
            await client._bleak_client.write_gatt_char(
                TX_UUID, ch9329(0x31, bytes([0x01])), response=False)
        await asyncio.sleep(1.0)
        try:
            await client.disconnect()
        except Exception:
            pass
    except Exception as e:
        print(f"soft reset: could not reach device ({type(e).__name__})")
        return False
    print("soft reset sent, waiting for reboot...")
    await asyncio.sleep(15)
    return True


async def run_attempts(client, diag, args, base):
    """One pass of CONNECT attempts. Returns (attempts, failures, base)."""
    attempts = []
    failures = 0

    for n in range(1, args.attempts + 1):
        t0 = time.monotonic()
        rec: dict = {"attempt": n}
        try:
            conn_id = await asyncio.wait_for(
                client.open_tunnel(args.host, args.port, timeout=args.timeout),
                timeout=args.timeout + 5,
            )
            rec["elapsed_s"] = round(time.monotonic() - t0, 2)
            rec["conn_id"] = conn_id
            if args.banner:
                first = await read_banner(client, conn_id, args.banner_timeout)
                rec["banner_bytes"] = len(first) if first else 0
                rec["banner"] = (first or b"")[:48].decode("ascii", "replace")
                if not first:
                    rec["verdict"] = "HANDSHAKE_OK_NO_DATA"
                    failures += 1
                else:
                    rec["verdict"] = "OK"
            else:
                rec["verdict"] = "OK"
            await client.close_tunnel(conn_id, force=True)
        except Exception as e:
            rec["elapsed_s"] = round(time.monotonic() - t0, 2)
            rec["verdict"] = f"FAIL {type(e).__name__}: {str(e)[:80]}"
            failures += 1

        await asyncio.sleep(1.5)
        cur = parse_tcp_counters(await diag.sub(0x11))
        rec["counter_delta"] = counter_delta(cur, base)
        rec["slots"] = [s for s in await diag.slots() if s["active"]]
        base = cur
        attempts.append(rec)
        print(f"#{n}: {rec['verdict']}  ({rec['elapsed_s']}s)"
              f"  delta={rec['counter_delta']}"
              f"  slots={[(s['state'], s['mss']) for s in rec['slots']]}")

    return attempts, failures, base


async def run_probe(args) -> int:
    client = BleEthClient(args.addr)
    diag = Diag(client)
    diag.hook()
    await client.connect()

    base = parse_tcp_counters(await diag.sub(0x11))
    attempts, failures, base = await run_attempts(client, diag, args, base)
    await client.disconnect()

    # Wedge detection: every CONNECT failed AND the diag reader got no 0xB3
    # replies -> the TMOS app event loop is stalled (CH9329 dispatcher still
    # answers GET_INFO/0x23). Recover with CMD_SYSTEM_RESET over BLE and rerun.
    diag_dead = all(not a["counter_delta"] and not a["slots"] for a in attempts)
    recovered = False
    if failures == args.attempts and diag_dead and args.auto_reset:
        print("!! engine wedge detected (CONNECT+0x33 all dead), attempting soft reset")
        if await soft_reset_recover(args.addr):
            client = BleEthClient(args.addr)
            diag = Diag(client)
            diag.hook()
            await client.connect()
            base = parse_tcp_counters(await diag.sub(0x11))
            attempts, failures, base = await run_attempts(client, diag, args, base)
            await client.disconnect()
            recovered = True

    stuck = [s for a in attempts for s in a["slots"]
             if s["state"] in ("ARP_PENDING", "SYN_SENT")]
    summary = {
        "ts": datetime.now().isoformat(timespec="seconds"),
        "label": args.label,
        "addr": args.addr,
        "target": f"{args.host}:{args.port}",
        "attempts": args.attempts,
        "ok": args.attempts - failures,
        "fail": failures,
        "stuck_slots_after": len(stuck),
        "engine_wedge_recovered": recovered,
        "results": attempts,
    }
    verdict = "HEALTHY" if failures == 0 else (
        "DEGRADED" if failures < args.attempts else "BROKEN")
    summary["verdict"] = verdict
    print(f"== {verdict}: {args.attempts - failures}/{args.attempts} attempts OK ==")

    if args.jsonl:
        args.jsonl.parent.mkdir(parents=True, exist_ok=True)
        with args.jsonl.open("a", encoding="utf-8") as f:
            f.write(json.dumps(summary, ensure_ascii=False) + "\n")
        print(f"appended: {args.jsonl}")

    return 0 if failures == 0 else 1


def main() -> int:
    p = argparse.ArgumentParser(description="BLE-Eth tunnel diagnostic probe (TUN-1)")
    p.add_argument("--addr", default=DEFAULT_ADDR, help="BLE address of KeyMod device")
    p.add_argument("--host", default=DEFAULT_HOST, help="TCP target behind the device")
    p.add_argument("--port", type=int, default=DEFAULT_PORT)
    p.add_argument("--attempts", type=int, default=3)
    p.add_argument("--timeout", type=float, default=15.0,
                   help="per-attempt CONNECT budget in seconds")
    p.add_argument("--banner", action="store_true", default=True,
                   help="read first bytes after connect (data-path check)")
    p.add_argument("--no-banner", dest="banner", action="store_false")
    p.add_argument("--banner-timeout", type=float, default=10.0)
    p.add_argument("--label", default="manual", help="tag stored in the JSONL record")
    p.add_argument("--auto-reset", action="store_true", default=False,
                   help="on engine wedge (all CONNECT + diag dead), send "
                        "CMD_SYSTEM_RESET over BLE, reboot and retry once")
    p.add_argument("--jsonl", type=Path, default=DEFAULT_JSONL,
                   help="append JSONL results here (empty string disables)")
    args = p.parse_args()
    if args.jsonl == Path(""):
        args.jsonl = None
    return asyncio.run(run_probe(args))


if __name__ == "__main__":
    sys.exit(main())
