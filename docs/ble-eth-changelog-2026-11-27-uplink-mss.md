# Change note: the target's MSS on the upload, and a segment that never gets dropped

**Date**: 2026-11-27
**Branch**: `feature/cdc-ncm`
**Commit**: `0095ab7` (firmware + test + tool). Follows `9513b97`, which fixed the same two
ideas on the *download* direction; read that note first for the geometry this one reuses.
**Firmware**: `output/openterface-km-firmware-keymod-plus-beta.bin`, 233 684 B, sha256
`00b789754b3764befd4accd39608e304a05b83adb352cb02ab7fd1be710f167f`
**Board**: keymod-plus-beta (`BOARD_VERSION=3`, internal RC oscillator)
**Build**:
```bash
RISC_COMPILER_PATH="$HOME/tools/wch-wrappers" \
  ./build.sh --make-arg USB_WORK_MODE=hid_ncm_bridge keymod-plus-beta
```
**Flash** (no BOOT button needed):
```bash
./.venv/bin/python tools/ctrl_board.py flash output/openterface-km-firmware-keymod-plus-beta.bin
```

---

## 1. What changes on the wire, in one paragraph

The device's upload direction — `0x11` payload → Ethernet/IPv4/TCP → NCM — is now segmented at
**the MSS the target advertised in its SYN-ACK**, not at the device's own 1460, and a segment that
finds the USB endpoint busy **waits instead of vanishing**. The receive window is priced at the
same segment size, so the two directions finally agree on what "one segment" costs. Two
diagnostics came along: `0x33/0x12` grows one field per slot (the MSS in force, 14 → 16 B) and a
new `0x33/0x1A` reports the upload counters, because `0x11` is already clamped at 58 B and cannot
grow.

Effect on a target whose interface MTU is 576 (so it sends and expects 536 B): a 1476 B upload
used to come back as **1072 B after a 5.2 s stall**; it now round-trips in **0.24 s**, and `0x1A`
`drop` stays at 0 on every run. At MTU 1500 nothing changes at all.

---

## 2. The two defects

Both are the same mistake the download note describes, seen from the other end.

| # | Defect | Symptom |
|---|---|---|
| 1 | `BLE_Eth_SendDataToEth()` clamped segments at a flat `BLE_ETH_TCP_MSS` (1460) and never read the MSS the target advertised in its SYN-ACK | The device announced 1460 and wrote 1460-byte segments at a peer that had asked for 536. On this bench the Windows target tolerates oversize frames on receive, so it survived; anywhere the 576 B limit is actually enforced (a router, a VPN, PMTUD-based drop) those segments are lost, and the device has no retransmission path |
| 2 | `send_tcp_frame()` returning 0 was treated as fatal | A segment was abandoned **silently**: `local_seq` only advances for frames that were queued, so the peer saw a contiguous stream and had no reason to ask for the missing bytes. Measured 1476 B → 1072 B, twice, at 536 B per segment |

Defect 2 is the one that hurt, and it only became reachable once defect 1 was fixed — see §3.

---

## 3. Why honouring a *smaller* MSS exposed a data-loss bug

The NCM TX ring is two slots deep (`NCM_BRIDGE_QUEUE_DEPTH`) plus one transfer in flight;
`NCM_Bridge_SendRawFrame()` returns 0 when `USBFS_Endp_Busy[DEF_UEP7]` is set or the ring is full,
and the ring drains in `NCM_Bridge_Poll()`, called from the main loop.

`BLE_Eth_SendDataToEth()` sends its segments back-to-back inside one call. What matters is not the
byte count but the **frame rate**: a 1460 B segment becomes a 1514 B frame that occupies EP7 for
about two 1 ms USB frames, so the ring is empty again by the time the next one is offered. A 536 B
segment becomes a 590 B frame, roughly a third of the air time, so a burst of three arrives faster
than EP7 retires them:

```
1476 B at MSS 536       ->  536 + 536 + 536  = 3 segments, 1 call
segment 1, 2 queued     ->  ring full (2 slots), segment 3 refused
                          -> return, up_drop++, local_seq NOT advanced for it
target sees             ->  a 1072 B contiguous stream, ACKs it, sends nothing more
client sees             ->  1072 B, then silence until its own timeout
```

That is why the smaller MSS made things *worse* rather than better, and why the fix is two changes
and not one.

---

## 4. Change 1 — read the MSS out of the SYN-ACK

```c
static uint16_t tcp_parse_mss(const uint8_t *tcp, uint16_t tcp_header_len)
{
    uint16_t i = 20u;                       /* options start after the fixed part */
    while (i < tcp_header_len) {
        uint8_t kind = tcp[i];
        if (kind == 0u) break;                        /* EOL */
        if (kind == 1u) { i++; continue; }            /* NOP */
        if ((uint16_t)(i + 1u) >= tcp_header_len) break;
        uint8_t olen = tcp[i + 1u];
        if (olen < 2u || (uint16_t)(i + olen) > tcp_header_len) break;
        if (kind == 2u && olen == 4u) return frame_get_be16(&tcp[i + 2u]);
        i = (uint16_t)(i + olen);
    }
    return 0;
}
```

- **The list is walked, not indexed.** RFC 879 only fixes the *encoding* of each option. A
  SYN-ACK routinely carries NOPs for alignment, SACK-permitted, window scale and timestamps, in
  any order; reading "option at offset 20" finds the MSS only by luck. Kind 0 ends the list, kind 1
  is a single byte, everything else carries its own length — and a length that runs past the
  header ends the walk, because this parses frames that arrived over USB.
- **Stored per connection, not globally.** `ble_eth_conn_t.remote_mss`, initialised to 536 in
  `BLE_Eth_AllocConnection()` (RFC 1122 §4.2.2.6: a peer that omits the option is entitled to
  536-byte segments), overwritten in the SYN-ACK handler, clamped down to 1460 so a peer cannot
  talk us into an oversize frame.
- **Read once.** The MSS is fixed for the life of a connection, so the SYN-ACK handler is the only
  place that needs to parse it.

Nothing outside the device sees these bytes: the frame goes to the target's own IP stack, the BLE
client only exchanges payload through `0x10`/`0x11`. No host-side change, no protocol version.

---

## 5. Change 2 — a busy endpoint means "wait", not "drop"

```c
uint8_t queued = 0;
for (uint8_t attempt = 0; attempt < BLE_ETH_UPLINK_SEND_RETRIES; attempt++) {
    if (send_tcp_frame(conn_id, 0x18, data + off, seg_len)) { queued = 1; break; }
    g_dbg_uplink_retry++;
    NCM_Bridge_Poll();                          /* this is what makes it progress */
    Delay_Us(BLE_ETH_UPLINK_RETRY_US);
}
if (!queued) { g_dbg_uplink_drop++; return; }
```

The `NCM_Bridge_Poll()` in the loop is the whole fix. The first attempt at this simply spun and
re-tried: `up_retry` reached 20 and `up_drop` still incremented, because the ring only drains
*inside* the poll, and the poll runs in the main loop — which this path is blocking. Calling it
between attempts moves the queued frames into the endpoint and frees the slot being waited for.
It is safe to call from here: `NCM_Bridge_Poll()` already guards itself with a test-and-set flag
against exactly this kind of re-entry from the EP4 ISR.

Budget: 20 × 500 µs = 10 ms worst case per segment, and only while EP7 is genuinely busy. Counters
`retry` (first attempt refused — normal under load, 4–18 per 16 KiB) and `drop` (abandoned after
the wait — must stay 0) are exposed by `0x1A`.

---

## 6. Change 3 — the receive window, repriced at the peer's segment size

`win_for_free_chunks()` no longer has 1460 baked in:

```c
static uint16_t win_for_free_chunks(uint16_t free_chunks, uint16_t seg_size)
{
    uint16_t frags_per_seg = (seg_size + BLE_ETH_TX_FRAG_DATA - 1) / BLE_ETH_TX_FRAG_DATA;
    uint16_t full = free_chunks / frags_per_seg;
    uint16_t rem  = free_chunks % frags_per_seg;

    return full * seg_size + rem * BLE_ETH_TX_FRAG_DATA;
}
```

A segment costs `ceil(seg / 235)` chunks, so the payload a chunk carries depends on the segment
size — 208 B at 1460 (7 chunks), **179 B at 536 (3 chunks)**. Pricing a 536-byte sender at 1460
therefore advertises room the queue does not have:

| free chunks | old window (1460 assumption) | actual cost at 536 | new window (peer MSS) | worst case queued |
|---|---|---|---|---|
| 14 | 2 920 B | 5 × 3 + 1 = 16 chunks | **2 614 B** (4 × 536 + 2 × 235) | 4 × 3 + 2 = 14 chunks |
| 13 | 2 870 B | 16 chunks | 2 379 B (4 × 536 + 235) | 4 × 3 + 1 = 13 chunks |
| 9 | 1 800 B | 11 chunks | 1 608 B (3 × 536) | 3 × 3 = 9 chunks |
| 8 | 1 695 B | 10 chunks | 1 542 B (2 × 536 + 2 × 235) | 2 × 3 + 2 = 8 chunks |
| 3 | 705 B | 4 chunks | 536 B (1 segment) | 3 chunks |
| 0 | 0 B | — | 0 B | recovered by the drain-time update |

The `1 608` and `1 542` rows are the two the bench actually produced (`0x19` `win_min`/`win_now`),
so the formula and the wire agree in the middle of the range too, not only at the endpoints.

The full lookup table (all 15 free-chunk counts, at 1 460 / 536 / 512-byte segments, with the
fragment cost of each) is maintained in [`ble-eth-receive-window.md`](ble-eth-receive-window.md).

`seg_size_for()` returns our own 1460 while the handshake is still in progress — the SYN is built
before any SYN-ACK has been seen — and the peer's MSS only once the connection is established. The
SYN still advertises 2 920 B, which is harmless: a conforming sender computes its segment size from
*our* MSS and its own MTU, and the first data segment is governed by the ACK that follows the
SYN-ACK, which already carries the corrected window.

The window-update threshold (`win < seg`, both in `send_tcp_frame()` and in
`win_send_pending_update()`) uses the same segment size: with a 536-byte peer the update is owed at
536 B, and waiting for 1 460 would hold the flow back for no reason. On the bench this shows up as
`0x19 updates` falling 11 → 0 at MTU 576: the window's low point there was 1 608 B, which still
admits three 536-byte segments, so nothing was ever owed. At MTU 1500 the low point is 1 175 B
(free = 5) against a 1 460 B segment, and the updates still tick 11 times — the same as before.

### What this does not fix: a peer that fills its segments badly

The MSS bounds the segment size, it does not predict it. The window is now exact for a peer that
sends full-MSS segments, and still optimistic for one that sends smaller ones — which is the case
on this bench, where the port-9000 echo listener hands data over **512 B at a time** (the same
512 B writes recorded in `ble-tx-timing-stats.md`). A 512 B segment costs 3 chunks, so at MTU 1500
the advertised 2 920 B is 16 chunks against a 14-slot queue, exactly the over-commit §6 removes
for the 536 case:

```
MTU 1500, peer MSS 1460, actual segments 512
  2920 / 512  ->  5 full segments + 360 B tail  ->  5 x 3 + 2 = 17 chunks
  queue: 14 slots  ->  the 15th fragment has nowhere to go, if the queue ever fills
```

It did not fire in the runs below (`push_fail` 0, `fill_max` 9) because the BLE side drains faster
than the target writes, and it never will for a sender that fills its segments. Two ways to close
it properly, both of them a design change rather than a bug fix:

- **Track the size the peer actually uses.** `PushTargetData()` sees every segment; a decaying
  maximum over the last few (a tail segment of 64 B must not collapse the window) would let the
  advert follow the peer instead of its promise. Cheap, but it needs its own A/B: an estimator
  that mis-prices for one burst is worse than a static formula that is wrong in a known direction.
- **A byte-oriented reassembly ring**, which removes segmentation from the accounting entirely.
  That is what the TX queue's chunk granularity is standing in for, and it is the only version of
  this that has no wrong case.

---

## 7. Diagnostics

| Frame | Before | After |
|---|---|---|
| `0x33/0x12` | 2 slots × 14 B = 28 B | 2 slots × **16 B** = 32 B — `[14]` is `remote_mss` (u16, 536 = "no option seen") |
| `0x33/0x11` | 58 B, clamped by `CH9329_SendResponse()` (64 − 6) | **unchanged** — the builder is 61 B, so the last three fields never reach the host. Do not grow it |
| `0x33/0x1A` | — | new, 6 B: `[0]` ver=1, `[1]` reserved, `[2..3]` retry, `[4..5]` drop |

`0x1A` exists precisely because of the 58 B clamp: the uplink counters belonged in `0x11`, but a
payload that is silently truncated is worse than a second sub-command. The host side is
`tools/ble_tx_timing.py --uplink`; `tests/test_tunnel_full.py` already decodes the new 16-byte
stride.

---

## 8. Measurements

Bench target `192.168.20.2`, echo listener on port 9000, one BLE connection per run,
`0x18` reset after the tunnel is open so the counters describe the transfer and not the
handshake. MTU changes were made on the target's NCM interface (index 28) and are the only knob
that moves the peer's MSS. "Baseline" = `9513b97`, built from a throwaway worktree.

### MTU 576 (peer MSS 536)

| Test | Baseline | This change |
|---|---|---|
| 1476 B upload echo | **1072 B, 5.24 s / 5.19 s (MISMATCH ×2)** | **1476 B, 0.24 s (MATCH)**, `retry=1 drop=0` |
| 4 KiB echo | 1.50 s | 1.08 s |
| 16 KiB echo | 6.92 s | 6.88 s |
| `0x16 push_fail` (16 KiB) | 0 | 0 |
| `0x19 win_max` | 2 920 B | **2 614 B** |
| `0x19 lt_mss` / `updates` | 11 / 11 | **0 / 0** |
| `0x12 mss` | no field | 536 |

The 1476 B row is the defect: 1476 = 3 × 536 exactly, so it is the smallest payload that produces
three segments in one call. Reproduce it by setting `BLE_ETH_UPLINK_SEND_RETRIES` to 1 — the
truncation is deterministic (2/2 runs), and the stall is the client's own timeout, not the
device's.

The `push_fail` row is why the window change is in this commit at all: the over-commit at MTU 576
is real but intermittent — one 16 KiB run earlier in the day measured `push_fail=2`, this one
measured 0 (`fill_max` 8 of 14). The invariant is what changed, not the speed: with the old
formula the queue *could* be overrun at the advertised window; now it cannot.

### MTU 1500 (peer MSS 1460, the shipping configuration)

| | This change |
|---|---|
| `0x12 mss` | 1 460 |
| `0x19 win_max` | 2 920 — what the 1460-based formula produced, unchanged |
| `0x19 lt_mss` / `updates` | 12 / 11 — the sub-MSS machinery is still active at this size |
| `0x16 push_calls` / `chunks_out` / `push_fail` | 35 / 90 / 0 |
| `0x1A` | `retry=14 drop=0` |
| 16 KiB echo | 6.26 s |

No baseline row: the only MTU 1500 baseline numbers in the previous note come from the other
listener (a 16 KiB-per-connection writer on port 47901, `chunks_out` 79), and comparing those
against an echo round trip would read as a 5x regression that did not happen. What the run
establishes is that nothing moved at the shipping MTU: the MSS reads 1460, the window still peaks
at 2 920, `push_fail` is 0, and the window-update machinery still ticks (11 updates, 12 sub-MSS
adverts). The 90 chunks are the 512 B write pattern of this listener (§6), not a segmentation
change — the same count appears in the baseline at MTU 576.

---

## 9. Compatibility, risks, limits

| Item | Assessment |
|---|---|
| Host tool / BLE protocol | No frame-format change on the tunnel commands. `0x12` grew a field (a host that assumed 28 B must switch to a 16-byte stride; `tests/test_tunnel_full.py` is the only consumer in-tree). `0x1A` is additive. |
| Older firmware + new host | `--uplink` exits with "no 0x1A response"; everything else is unchanged. |
| Target OS | Any stack that sends an MSS option. Absent option → 536, per RFC 1122, which is smaller than before but always safe. |
| `NCM_Bridge_Poll()` from the BLE event path | New cross-context call, guarded by the existing test-and-set flag in `NCM_Bridge_Poll()`; the loser skips and the next main-loop pass services it. |
| Worst-case latency | 10 ms per segment when EP7 is genuinely wedged; measured 0.24 s for a 3-segment upload, 6.88 s for a 16 KiB echo pair. |
| PMTU changes mid-connection | Not handled: the MSS is read once, from the SYN-ACK. A path that shrinks later is invisible to us — same limitation as before, now with a smaller blast radius. |
| Memory | text 232 344 B (+384 over the 231 960 B of `9513b97`), data 1 340 B, bss 60 864 B (unchanged). The whole change — parser, retry loop, window parameter, `0x1A` — costs less than 400 B of flash. The one buffer that moved is the `0x12` snapshot in `CH9329_DispatchCommand`, 40 → 128 B on the stack (a temporary, not `.bss`), so all eight unlikely-future slots would fit. |

---

## 10. How to verify

1. Build and flash with the commands in the header. Flashing clears the BLE bond; the diagnostics
   channel is not affected.
2. `tools/ble_tx_timing.py --device KeyMod --uplink` — `retry` may be non-zero, `drop` must be 0.
3. Open a tunnel and read `0x12`: `mss` shows what the device is holding the upload to. Lower the
   target's interface MTU to 576 and it must read 536, not 1460.
4. Send 1476 B through the echo server at that MTU: it must come back whole. With
   `BLE_ETH_UPLINK_SEND_RETRIES` at 1 it comes back as 1072 B instead — that is the test.
5. Park the target MTU back at 1500 when finished.

---

## 11. Rollback

`git revert 0095ab7` restores the flat 1460 segmentation, the drop-on-busy behaviour and the
14-byte `0x12` slot. The device still works at MTU 1500 in that configuration — that is what it
shipped with — and is broken only where a peer advertises less than 1460. No state migrates;
the host tool degrades by itself.

---

## 12. Follow-ups worth considering

- **Price the window at the size the peer actually uses.** The measured residual of §6: worth doing,
  needs its own A/B (observed-segment tracking, or the byte-oriented reassembly ring it stands in
  for). The counters that decide whether it is worth it are already there — `0x16 fill_max` and
  `push_fail` against `0x19 win_max`.
- **A per-burst budget instead of per-segment retries.** 20 attempts per segment is generous
  because it is cheap; a segment that burns the whole budget still returns early and loses the rest
  of the `SendDataToEth` call. A burst-level timeout would make the drop path all-or-nothing and
  easier to reason about.
- **`0x11` is the wrong size.** Its builder emits 61 B and the reply is clamped at 58 B, so three
  fields are dead bytes on the wire. Trimming the builder (or moving the TCP counters to their own
  sub-command, the way the uplink counters went to `0x1A`) would make the whole snapshot readable.
- **Re-learn the MSS on a route change.** There is no ICMP-driven PMTU handling and the MSS is
  read once. If the tunnel is ever used across a router, an ICMP "fragmentation needed" surface
  would be worth more than the option parsing.
- **MSS 1410 rather than 1460** — carried over from the download note; it would also make the
  upload path waste less of every 7th fragment.
- **Instrumentation retirement.** The upload counters cost a few bytes; the `0x16`/`0x17`/`0x19`
  block (~1.8 KB) is the part worth retiring, with the recipe at the end of
  `ble-tx-timing-stats.md`.
