#!/usr/bin/env python3
"""Read the BLE-Eth TX timing counters from a KeyMod / KVM-GO unit.

The firmware measures the download path (target -> device -> BLE notify) as a
set of *differences* between two events; no timestamp ever leaves the device
and no UART is involved. Two CH9329 sub-commands expose them:

    0x33/0x16   32-byte scalar snapshot
    0x33/0x17   38-byte histograms (12 buckets x 3 series)
    0x33/0x18   zero the counters
    0x33/0x19   32-byte TCP window snapshot (what we advertise to the target,
                how often it fell below one MSS, and for how long)
    0x33/0x1A   6-byte upload-direction counters (segments that had to wait
                for the NCM endpoint, and segments dropped after the wait)

All of them travel over the normal CH9329 dispatcher, so the BLE control channel
(RX write / TX notify characteristics) is enough. One sample costs one 7-byte write and
one 32-byte notification, which is small enough to leave running during a
transfer.

Usage:
    python3 tools/ble_tx_timing.py --device KeyMod            # one sample
    python3 tools/ble_tx_timing.py --device KeyMod --watch    # 1 Hz deltas
    python3 tools/ble_tx_timing.py --device KeyMod --reset    # zero, then exit
    python3 tools/ble_tx_timing.py --device KeyMod --hist     # histograms
    python3 tools/ble_tx_timing.py --device KeyMod --uplink   # upload stalls
    python3 tools/ble_tx_timing.py --device KeyMod --watch --json > run.jsonl

Reading both counters before and after a run gives the window statistics; the
residency/ship-gap maxima are since the last reset, so reset first when the
previous run pollutes the picture.

Interpreting the result:
    push_gap max in the seconds + residence near 0   -> the source is starved
        (the NCM side hands us data in bursts).
    residence growing, fill_max at the queue depth   -> the notify path is
        the limit (BLE pool/listener backpressure).
    budget_hit high, fill_max at the depth           -> the 4-chunks-per-pass
        pump budget is pacing the tunnel.
"""

import argparse
import asyncio
import json
import sys
import time

try:
    from bleak import BleakClient, BleakScanner
except ImportError:  # pragma: no cover
    sys.exit("bleak is required: pip install bleak")

try:
    from tools.ble_uuids import NOTIFY_UUID, SERVICE_UUID, WRITE_UUID
except ModuleNotFoundError:  # executed directly as tools/<script>.py
    from ble_uuids import NOTIFY_UUID, SERVICE_UUID, WRITE_UUID

CMD_ISP_DEBUG = 0x33
SUB_TXSTAT = 0x16
SUB_TXSTAT_HIST = 0x17
SUB_TXSTAT_RESET = 0x18
SUB_WINSTAT = 0x19
SUB_UPLINK_STAT = 0x1A

BUCKET_EDGES = [1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024]
FLAG_BITS = [
    (0x01, "ack_hold"),
    (0x02, "head_partial"),
    (0x04, "have_push"),
    (0x08, "have_ship"),
]


def build_frame(cmd, payload=b""):
    body = bytes([0x57, 0xAB, 0x00, cmd, len(payload)]) + payload
    return body + bytes([sum(body) & 0xFF])


def diag_frame(sub):
    return build_frame(CMD_ISP_DEBUG, bytes([sub]))


def parse_response(buf):
    """Return the payload of the first 0x33 reply in buf, or None.

    Replies carry ``cmd | 0x80`` (0xB3 for 0x33); failures carry ``| 0xC0``
    (0xF3). Every 0x33 sub-command shares 0xB3, so a reply to another
    sub-command looks perfectly valid here -- callers must validate the
    payload length (see decode_stats/decode_hist).
    """
    i = 0
    while i + 6 <= len(buf):
        if buf[i] == 0x57 and buf[i + 1] == 0xAB and buf[i + 2] == 0x00:
            ln = buf[i + 4]
            if i + 5 + ln + 1 > len(buf):
                return None
            frame = buf[i:i + 6 + ln]
            if sum(frame[:-1]) & 0xFF != frame[-1]:
                i += 1
                continue
            if buf[i + 3] == (CMD_ISP_DEBUG | 0xC0):
                sys.exit("device rejected the request: status 0x%02X"
                         % (frame[5] if ln else 0xFF))
            if buf[i + 3] != (CMD_ISP_DEBUG | 0x80):
                i += 1
                continue
            return frame[5:5 + ln]
        i += 1
    return None


def u16(b, o):
    return b[o] | (b[o + 1] << 8)


def u32(b, o):
    return u16(b, o) | (u16(b, o + 2) << 16)


def decode_stats(p):
    # Exact length plus a content check: 0x16 and 0x19 are both 32 B and both
    # answer under 0xB3, so a stale reply can be confused for the other one.
    # [1] is the queue depth here (16) and a 3-bit flag mask in 0x19.
    if p is None or len(p) != 32 or p[0] != 1 or p[1] < 8:
        return None
    return {
        "ver": p[0],
        "depth": p[1],
        "fill_now": p[2],
        "fill_max": p[3],
        "pump_calls": u16(p, 4),
        "pump_empty": u16(p, 6),
        "push_calls": u16(p, 8),
        "push_fail": u16(p, 10),
        "chunks_out": u16(p, 12),
        "push_gap_max_ms": u16(p, 14),
        "residence_max_ms": u16(p, 16),
        "ship_gap_max_ms": u16(p, 18),
        "residence_sum_ms": u32(p, 20),
        "last_push_age_ms": u16(p, 24),
        "budget_hit": u16(p, 26),
        "dev_ms": u16(p, 28),
        "flags": p[30],
        "ack_q": p[31],
    }


def decode_hist(p):
    if p is None or len(p) != 38 or p[0] != 1:
        return None
    n = p[1]
    if n != 12 or len(p) != 2 + 3 * n:
        return None
    return {
        "buckets": n,
        "push_gap": list(p[2:2 + n]),
        "residence": list(p[2 + n:2 + 2 * n]),
        "ship_gap": list(p[2 + 2 * n:2 + 3 * n]),
    }


def decode_win(p):
    """0x33/0x19: the TCP window this device advertises to the target."""
    if p is None or len(p) != 32 or p[0] != 1 or (p[1] & 0xF8):
        return None
    upd_conn = p[2]
    return {
        "flags": p[1],
        "throttled_now": bool(p[1] & 0x01),
        "update_armed": bool(p[1] & 0x02),
        "have_sample": bool(p[1] & 0x04),
        "upd_conn": None if upd_conn == 0xFF else upd_conn,
        "free_now": p[3],
        "win_now": u16(p, 4),
        "win_min": u16(p, 6),
        "win_max": u16(p, 8),
        "adverts": u16(p, 10),
        "pure_acks": u16(p, 12),
        "lt_mss": u16(p, 14),
        # offset 16: adverts with no free chunk at all, i.e. a zero window. It
        # used to count the 244 B floor clamp; the field and its offset are
        # unchanged, only the floor is gone (see win_for_free_chunks()).
        "floor_hits": u16(p, 16),
        "updates": u16(p, 18),
        "thr_max_ms": u16(p, 20),
        "free_min": p[22],
        "thr_sum_ms": u32(p, 24),
        "win_sum": u32(p, 28),
    }


def print_win(w):
    adverts = w["adverts"] or 1
    avg = w["win_sum"] / adverts
    print(
        "  window: now=%d min=%d max=%d avg=%.0f B  adverts=%d (pure ACK %d)  "
        "free chunks=%d (min %d)"
        % (w["win_now"], w["win_min"], w["win_max"], avg, w["adverts"],
           w["pure_acks"], w["free_now"], w["free_min"]))
    print(
        "  throttle: %d of %d adverts below one MSS (%d%%), %d advertising a zero window"
        % (w["lt_mss"], w["adverts"], 100 * w["lt_mss"] / adverts, w["floor_hits"]))
    print(
        "  throttled: %.1f s total, longest %.1f s%s  |  window updates=%d%s"
        % (w["thr_sum_ms"] / 1000.0, w["thr_max_ms"] / 1000.0,
           "  (STILL THROTTLED)" if w["throttled_now"] else "",
           w["updates"], "  (update armed)" if w["update_armed"] else ""))


def decode_uplink(p):
    """0x33/0x1A: the upload path (host -> device -> target).

    ``retry`` counts segments whose first hand-off to the NCM endpoint was
    refused because the previous transfer was still in flight -- normal under
    load. ``drop`` counts segments abandoned after the retries ran out: the
    peer cannot detect those, because the sequence number only advances for
    frames that were queued, so it sees a contiguous stream and never asks for
    the missing bytes. ``drop`` must stay at zero.
    """
    if p is None or len(p) != 6 or p[0] != 1:
        return None
    return {"ver": p[0], "retry": u16(p, 2), "drop": u16(p, 4)}


def print_uplink(u):
    print("  uplink: retry=%d  drop=%d%s"
          % (u["retry"], u["drop"],
             "  (SEGMENTS LOST SILENTLY)" if u["drop"] else ""))


def bucket_label(i, n):
    """Bucket i counts samples with ms < edges[i]; ranges are half-open."""
    if i >= n - 1:
        return ">= %d ms" % BUCKET_EDGES[-1]
    return "[%d,%d) ms" % (0 if i == 0 else BUCKET_EDGES[i - 1], BUCKET_EDGES[i])


def flag_text(v):
    on = [name for bit, name in FLAG_BITS if v & bit]
    return ",".join(on) if on else "-"


def delta(prev, cur, key):
    """16-bit wrapping delta."""
    if prev is None:
        return 0
    return (cur[key] - prev[key]) & 0xFFFF


def delta32(prev, cur, key):
    if prev is None:
        return 0
    return (cur[key] - prev[key]) & 0xFFFFFFFF


def print_win_delta(prev, cur):
    """One line per window sample: what changed in this window."""
    adverts = delta(prev, cur, "adverts")
    lt = delta(prev, cur, "lt_mss")
    zero = delta(prev, cur, "floor_hits")
    print(
        "  win since reset %d..%d (now %d)  advert+%d lt_mss+%d zero+%d  "
        "free %d  thr+%.1fs%s"
        % (cur["win_min"], cur["win_max"], cur["win_now"], adverts, lt, zero,
           cur["free_now"], delta32(prev, cur, "thr_sum_ms") / 1000.0,
           " [throttled]" if cur["throttled_now"] else ""))


def print_sample(st, prev, elapsed):
    d_pump = delta(prev, st, "pump_calls")
    d_push = delta(prev, st, "push_calls")
    d_chunks = delta(prev, st, "chunks_out")
    d_budget = delta(prev, st, "budget_hit")
    d_res = (st["residence_sum_ms"] - prev["residence_sum_ms"]) & 0xFFFFFFFF if prev else 0
    avg_res = (d_res / d_chunks) if d_chunks else 0.0
    per_pass = (d_chunks / d_pump) if d_pump else 0.0

    print(
        "  window %.1fs  chunks=%d (%.1f/s)  pushes=%d (%.1f/s)  "
        "avg_res=%.1fms  chunks/pass=%.2f  budget_hit=%d"
        % (elapsed, d_chunks, d_chunks / elapsed if elapsed else 0,
           d_push, d_push / elapsed if elapsed else 0,
           avg_res, per_pass, d_budget)
    )
    print(
        "  now: fill=%d/%d (max %d)  ack_q=%d  flags=%s  "
        "empty_passes=%d/%d"
        % (st["fill_now"], st["depth"], st["fill_max"], st["ack_q"],
           flag_text(st["flags"]),
           delta(prev, st, "pump_empty"), d_pump)
    )
    print(
        "  extremes since reset: push_gap=%dms  residence=%dms  ship_gap=%dms  "
        "push_fail=%d  last_push_age=%dms"
        % (st["push_gap_max_ms"], st["residence_max_ms"], st["ship_gap_max_ms"],
           st["push_fail"], st["last_push_age_ms"])
    )


def print_hist(hist):
    n = hist["buckets"]
    series = [("push_gap", hist["push_gap"]), ("residence", hist["residence"]),
              ("ship_gap", hist["ship_gap"])]
    print("  %-12s %s" % ("bucket", "  ".join("%-8s" % name for name, _ in series)))
    for i in range(n):
        print("  %-12s %s" % (bucket_label(i, n),
                              "  ".join("%-8d" % s[i] for _, s in series)))
    print("  (u8 saturating at 255: use a <=64 KiB sample, or read twice and subtract)")


class Session:
    def __init__(self, client):
        self.client = client
        self.buf = bytearray()
        self.event = asyncio.Event()

    def _on_notify(self, _char, data):
        self.buf.extend(data)
        self.event.set()

    async def start(self):
        await self.client.start_notify(NOTIFY_UUID, self._on_notify)

    async def request(self, sub, timeout=2.0):
        self.buf.clear()
        self.event.clear()
        await self.client.write_gatt_char(WRITE_UUID, diag_frame(sub), response=False)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = deadline - time.monotonic()
            try:
                await asyncio.wait_for(self.event.wait(), timeout=max(0.01, remaining))
            except asyncio.TimeoutError:
                break
            self.event.clear()
            payload = parse_response(self.buf)
            if payload is not None:
                return payload
        return None


async def find(name):
    devices = await BleakScanner.discover(timeout=5.0)
    for d in devices:
        if d.address.lower() == name.lower():
            return d
        if d.name and name.lower() in d.name.lower():
            return d
    return None


async def run(args):
    target = await find(args.device)
    if target is None:
        sys.exit("device '%s' not found" % args.device)
    print("target: %s (%s)" % (target.name, target.address))

    async with BleakClient(target, timeout=15.0) as client:
        session = Session(client)
        await session.start()

        if args.reset:
            payload = await session.request(SUB_TXSTAT_RESET)
            if payload is None:
                sys.exit("no reset acknowledgement (0x33/0x18)")
            print("counters reset")
            if not args.watch and not args.hist:
                return

        if args.hist:
            payload = await session.request(SUB_TXSTAT_HIST)
            hist = decode_hist(payload) if payload else None
            if not hist:
                sys.exit("no histogram response")
            print_hist(hist)
            if not args.watch:
                return

        if args.win:
            payload = await session.request(SUB_WINSTAT)
            win = decode_win(payload) if payload else None
            if not win:
                sys.exit("no 0x19 response (firmware without TCP window counters?)")
            print_win(win)
            if not args.watch:
                return

        if args.uplink:
            payload = await session.request(SUB_UPLINK_STAT)
            up = decode_uplink(payload) if payload else None
            if not up:
                sys.exit("no 0x1A response (firmware without upload counters?)")
            print_uplink(up)
            if not args.watch:
                return

        prev = None
        prev_win = None
        prev_up = None
        last = time.monotonic()
        samples = 0
        while True:
            payload = await session.request(SUB_TXSTAT)
            st = decode_stats(payload) if payload else None
            if st is None:
                print("no 0x16 response (firmware without TX timing counters?)")
                return
            now = time.monotonic()
            elapsed = max(1e-3, now - last)
            last = now

            if args.json:
                print(json.dumps(st))
            else:
                print_sample(st, prev, elapsed)

            if args.win:
                p = await session.request(SUB_WINSTAT)
                w = decode_win(p) if p else None
                if w:
                    print_win_delta(prev_win, w)
                    prev_win = w

            if args.uplink:
                p = await session.request(SUB_UPLINK_STAT)
                u = decode_uplink(p) if p else None
                if u:
                    if prev_up is None:
                        print_uplink(u)
                    else:
                        print("  uplink since reset: retry+%d drop+%d"
                              % (delta(prev_up, u, "retry"),
                                 delta(prev_up, u, "drop")))
                    prev_up = u

            prev = st
            samples += 1
            if not args.watch or (args.count and samples >= args.count):
                return
            await asyncio.sleep(max(0.0, args.interval - (time.monotonic() - now)))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--device", default="KeyMod", help="BLE name or address")
    ap.add_argument("--watch", action="store_true", help="sample until Ctrl-C")
    ap.add_argument("--interval", type=float, default=1.0, help="seconds between samples")
    ap.add_argument("--count", type=int, default=0, help="stop after N samples (0 = forever)")
    ap.add_argument("--reset", action="store_true", help="zero the counters first (0x18)")
    ap.add_argument("--hist", action="store_true", help="also print 0x17 histograms")
    ap.add_argument("--win", action="store_true",
                    help="also read 0x19 (TCP window advertised to the target)")
    ap.add_argument("--uplink", action="store_true",
                    help="also read 0x1A (upload segments that stalled or were dropped)")
    ap.add_argument("--json", action="store_true", help="one JSON object per sample")
    args = ap.parse_args()
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
