# Change note: MSS 1460 in the SYN, and a segment-aware receive window

**Date**: 2026-11-27
**Branch**: `feature/cdc-ncm`
**Commit**: `eaf6516` (firmware + tool + docs). Prerequisite: `0375000` (window update on drain), `946ecab` (`0x19` counters), `cc41a98` (control-board flashing).
**Firmware**: `output/openterface-km-firmware-keymod-plus-beta.bin`, 233 300 B, sha256 `9122a1179037dddd5b32e29cb157da545d482def9c0fced2a0f862077bea7623`
**Board**: keymod-plus-beta (`BOARD_VERSION=3`, internal RC oscillator)
**Build**:
```bash
PATH="$HOME/tools/wch-wrappers:$PATH" \
  ./build.sh --make-arg USB_WORK_MODE=hid_ncm_bridge keymod-plus-beta
```
**Flash** (no BOOT button needed):
```bash
python3 tools/ctrl_board.py flash output/openterface-km-firmware-keymod-plus-beta.bin
```

---

## 1. What changes on the wire, in one paragraph

The device's SYN now advertises **MSS 1460** (`02 04 05 B4`, RFC 879), so the
target segments at the size the fragmentation maths was built on instead of the
RFC 1122 default of 536 B. The advertised receive window is no longer a flat
200 B per free TX chunk: `win_for_free_chunks()` charges **1460 B per 7 chunks
and 235 B per leftover chunk**, which is exactly the largest byte count whose
worst-case segmentation fits the queue. The 244 B floor is gone — a zero window
is now advertised honestly, because the drain hook (`0375000`) sends the owed
update as soon as a full segment fits again.

Effect on a 16 KiB download: **15.3 s → 0.93–1.27 s**, `push_fail` 0 on every
run, 79 notifications instead of 92 for the same payload. Nothing changes in
the BLE protocol itself: no new command, no frame-format change, no host-side
update. The change lives entirely in the Ethernet frames the device relays to
the target.

---

## 2. Background: what this builds on

The download direction had two independent defects. The first was fixed the
same day; this note is the second.

| # | Defect | Fix | Symptom before |
|---|---|---|---|
| 1 | `g_tcp_win_update_conn` was armed only on a failed `PushTargetData`, and the update was only attempted from `BLE_Eth_PumpTick`, which runs only while chunks are pending — dead code by construction. RFC 1122 §4.2.3.3 never honoured. | `0375000`: arm on any sub-MSS advert, send the update from the drain path in `BLE_Eth_ConsumeTxChunk` | 1.04 KiB/s; every 4 KiB burst followed by a ~5 s stall (target's persist/RTO timer) |
| 2 | SYN carried no MSS option → 536 B segments → 179 B of payload per TX chunk → `free * 200 B` over-promised the queue; one `push_fail` (1 in 32 pushes) | **this change** | One retransmitted segment per 16 KiB, and a window formula that promised ~290 B more than the queue could hold |

Fixing #1 alone already took 16 KiB from 15.3 s to 0.84–1.45 s. But it left the
window formula mispriced, and that mispricing is what #2 removes.

---

## 3. Root cause of the push failure: a units mismatch

The window was computed in **chunks** but promised in **bytes**, using one rate
for all segment sizes. That holds only while a segment happens to divide evenly
into chunks.

```
SYN without MSS option        -> target uses RFC 1122 default 536 B
536 B segment                 -> 235 + 235 + 66  = 3 fragments
payload per TX chunk          -> 536 / 3 = 179 B   (not 235)
14 usable chunks x 200 B      -> window 2 800 B
2 800 / 536                   -> 5 full segments + 120 B tail = 16 fragments
queue has 14 slots            -> fragment 16 has nowhere to go -> push_fail
```

`PushTargetData` then refuses the 16th fragment, the segment is dup-ACKed, and
the target retransmits it — 300 ms of RTO for a segment it had already sent.
Nothing is lost, but the failure is structural, not noise: any burst that fills
the queue at the advertised window can trip it.

The 200 B/chunk rate had been picked against the *intended* geometry — 1460 B
split over 7 chunks is 208 B per chunk — with a 4 % margin. Against the 536 B
segments that were actually on the wire (179 B per chunk) the same rate was
**12 % too generous**, so 14 free chunks promised 2 800 B where only 2 506 B
fits: roughly one and a half fragments of over-commitment, enough to fail at the
boundary and rare enough that most runs got away with it.

---

## 4. Change 1 — MSS option on the SYN

`send_tcp_frame()` now emits one TCP option, and only on the SYN:

| Field | Before | After (SYN only) |
|---|---|---|
| TCP header length | 20 B | 24 B |
| data offset byte | `0x50` | `(tcp_hdr_len / 4) << 4` = `0x60` |
| `ip_total` | `40 + payload` | `20 + tcp_hdr_len + payload` (44 for a bare SYN) |
| options | none | `02 04 05 B4` — kind 2, length 4, MSS 1460 |
| checksum | over `20 + payload` | over `tcp_hdr_len + payload` — the option is covered automatically |

Notes on the implementation:

- 1460 = 1514 − 14 (Ethernet) − 20 (IPv4) − 20 (TCP). It is fixed: the tunnel is
  a point-to-point link, there is no path MTU to discover, and the target's own
  MSS is irrelevant to what *we* receive.
- The option is emitted from `tcp_flags & 0x02`, so a SYN+ACK would carry it too
  — harmless, and never produced today (the device only opens connections).
- Repeating MSS on a non-SYN is at best ignored, so the length is deliberately
  derived from the flags rather than from a global.
- **Nothing outside the device parses these bytes.** The frame goes out over the
  NCM link to the target's own IP stack; the BLE client only exchanges payload
  through `0x10`/`0x11` and never sees the Ethernet or TCP headers. So there is
  no peer to update — and the one parser that does see it, Windows on the bench
  target, handled the 24-byte header on the first attempt after flashing.

---

## 5. Change 2 — the window is charged per segment

> The tables in this section are kept as the record of why the shape changed. The maintained
> lookup tables — every free-chunk count, at 1 460 / 536 / 512-byte segments, plus the
> sensitivity of a promised window to the peer's real segment size — live in
> [`ble-eth-receive-window.md`](ble-eth-receive-window.md).

```c
static uint16_t win_for_free_chunks(uint16_t free_chunks)
{
    uint16_t full = free_chunks / BLE_ETH_TX_FRAGS_PER_MSS;   /* 7 chunks */
    uint16_t rem  = free_chunks % BLE_ETH_TX_FRAGS_PER_MSS;

    return full * BLE_ETH_TCP_MSS + rem * BLE_ETH_TX_FRAG_DATA; /* 1460 + 235 */
}
```

Why this is the right shape: the target may send at most one MSS per segment,
and the last fragment of a segment is partial. Converting at segment
granularity and then charging 235 B per leftover chunk yields **exactly the
largest byte count whose worst-case segmentation fits the queue** — the segment
boundary included, which a flat bytes-per-chunk rate cannot express.

> `0095ab7` (same day) turned the hard-coded 1460 in this function into a
> `seg_size` parameter, fed from the MSS the target advertised in its SYN-ACK.
> The table below is what it produces for a 1460-byte peer, i.e. still the
> shipping case; for a 536-byte peer it advertises 2 614 B from the same 14
> chunks. See [`ble-eth-changelog-2026-11-27-uplink-mss.md`](ble-eth-changelog-2026-11-27-uplink-mss.md).

| free chunks | advertised window | worst case queued |
|---|---|---|
| 14 | 2 920 B (2 × MSS) | 7 + 7 = 14 chunks |
| 13 | 2 870 B (MSS + 1 410) | 7 + 6 = 13 chunks |
| 8 | 1 695 B (MSS + 235) | 7 + 1 = 8 chunks |
| 7 | 1 460 B (1 MSS) | 7 chunks |
| 6 | 1 410 B | 6 chunks (sub-MSS: target sends a small segment) |
| 1 | 235 B | 1 chunk |
| 0 | 0 B | nothing — recovered by the drain-time window update |

Rounding *down* to whole segments instead would have wasted up to 6 chunks
(43 % of the queue) on every advert; the leftover-chunk term is what keeps a
13-chunk queue usable as 2 870 B rather than 1 460 B.

Two smaller changes fall out of this:

- **The 244 B floor is removed.** It could not be honoured with zero free chunks
  and it contradicted the segment arithmetic. With `0375000` in place, a zero
  window is recoverable: the drain hook sends the update once
  `win_for_free_chunks(free) >= MSS`.
- **`win_send_pending_update()` asks the same function** instead of repeating a
  second estimate (`free * 200`). A helper and an advert that disagree is how
  the flow ends up armed forever: an update that leaves the window below MSS is
  ignored by the sender, the flag stays cleared, and the transfer waits for a
  persist timer.
- The fragment geometry is now named once: `BLE_ETH_TX_FRAG_DATA` (235 B) and
  `BLE_ETH_TX_FRAGS_PER_MSS` (7) are shared by `PushTargetData`'s fragment limit
  and by the window, so the two cannot drift apart again.

---

## 6. Measurements

Same board, same target (`192.168.20.2`, a 16 KiB-per-connection listener on
port 47901), same BLE connection. `0x19` counters sampled through
`tools/ble_tx_timing.py --win` after each run.

### 16 KiB download

| | Original (no window update) | + window update (`0375000`) | + MSS & segment-aware window (this change) |
|---|---|---|---|
| wall clock | 15.28–15.48 s | 0.84–1.45 s | **0.93–1.27 s** |
| rate | 1.03–1.05 KiB/s | 11.0–19.1 KiB/s | **12.58–17.11 KiB/s** |
| `push_calls` | — | 31 | **12** |
| `chunks_out` | — | 92 | **79** (`11 × 7 + 2`) |
| payload per notification | — | 179 B | **207 B** |
| `push_fail` | — | 0 (once 1) | **0** (four runs) |
| `win_max` | 2 800 B | 2 800 B | **2 920 B** (2 MSS) |
| time below one MSS | 15.3 s (longest 5.0 s) | 0.6 s (longest 0.1 s) | 0.6–0.9 s (longest 0.1–0.2 s) |

Per-run detail of this change:

| Run | Time | Rate | `push_calls` | `chunks_out` | `push_fail` | `win_max` | adverts (pure ACK) |
|---|---|---|---|---|---|---|---|
| 1 | 1.09 s | 14.64 KiB/s | 12 | 79 | 0 | 2 920 | 24 (23) |
| 2 | 0.93 s | 17.11 KiB/s | 12 | 79 | 0 | 2 920 | 25 (24) |
| 3 | 1.27 s | 12.58 KiB/s | 12 | 79 | 0 | 2 920 | 24 (23) |
| 4 | 1.25 s | 12.76 KiB/s | 12 | 79 | 0 | 2 920 | 25 (24) |

**The hard evidence that the MSS option took effect is `chunks_out = 79`.**
1460 B = 7 × 235, and 16 384 B = 11 full segments + a 324 B tail (2 chunks) →
11 × 7 + 2 = 79. With 536 B segments the count is necessarily a multiple of 3
plus a 2-chunk tail (92 = 30 × 3 + 2), so the two are distinguishable from the
counter alone, without a packet capture.

The win is in **notifications, not peak speed**: 207 B per notification against
179 for the same wall-clock range, i.e. 14 % less airtime for the same payload.

### 4 KiB and 8 KiB

| Payload | Time | Rate |
|---|---|---|
| 4 KiB | 0.31 s | 13.72 KiB/s |
| 8 KiB | 0.67 s | 12.80 KiB/s |

Their counters (`chunks_out` 42 for 4 380 B read, 63 for 8 760 B) are **not**
comparable with the 16 KiB rows: the listener writes its full 16 KiB regardless
of how much the client reads, so the queue keeps draining after the client
closes and the counters cover the aborted remainder. Use these two rows as
latency only.

### Cost side

With MSS 1460 and a 14-slot data queue, only two segments are in flight at once,
so the window hits 0 as soon as both are queued and one window update per
segment is owed: `0x19` `updates` advances 9–10 per 16 KiB transfer. That is the
expected price of larger segments against an unchanged queue depth, and it is
still cheaper than the 13 extra data notifications it replaced.

---

## 7. Compatibility, risks, limits

| Item | Assessment |
|---|---|
| Host tool / BLE protocol | Unchanged. No new sub-command, no frame-format change; `0x16`/`0x19` field offsets are untouched (`floor_hits` now counts zero-window adverts, the field name is the only stale part). |
| Older firmware + this host | Fine — the host never reads the window value. |
| Target OS | Any stack that honours an MSS option; Windows, Linux and macOS all do. Only the SYN carries it, as RFC 879 requires. |
| Fragmentation limit | A 1460 B segment is 7 fragments; `PushTargetData` already bounded at 7, now expressed as `BLE_ETH_TX_FRAGS_PER_MSS`. No change in the ceiling. |
| Zero window | Now reachable. Recovery depends on the drain hook; if that regresses, a transfer stalls until the target's persist timer instead of failing loudly. `0x19` `updates` and `thr_max_ms` are the counters to watch. |
| MSS in both directions | This commit made the device *advertise* 1460; the upload direction (which segments `0x11` payload into `0x18` frames) was still flat 1460 here. **Fixed the same day** in [`ble-eth-changelog-2026-11-27-uplink-mss.md`](ble-eth-changelog-2026-11-27-uplink-mss.md): the SYN-ACK's MSS is parsed into `ble_eth_conn_t.remote_mss` and both the upload segmentation and this window formula use it. |
| Memory | text 231 960 B, data 1 340 B, bss 60 864 B. The instrumentation is still linked (~1.8 KB of flash); the removal recipe is at the end of `ble-tx-timing-stats.md`. |

---

## 8. How to verify

1. Build and flash with the commands in the header. Flashing clears the BLE
   bond, so the host must re-pair; the diagnostics channel (`0x33`) is not
   affected.
2. `tools/ble_tx_timing.py --device KeyMod --win` — expect `win_max` 2 920 and
   the `updates` counter advancing on every run.
3. Run a 16 KiB download and read the `0x16` snapshot. Pass criteria:
   `chunks_out` 79, `push_calls` 12, `push_fail` 0, transfer under ~1.5 s.
   `chunks_out` anywhere near a multiple of 3 means the MSS option did not
   reach the target.

---

## 9. Rollback

`git revert eaf6516` restores the flat 200 B/chunk rate, the 244 B floor and a
SYN without options. The device still works in that configuration — it measured
0.84–1.45 s per 16 KiB — it just pays one extra retransmission occasionally and
14 % more airtime. No state migrates either way; no host change is involved.

---

## 10. Follow-ups worth considering

- **MSS 1410 instead of 1460.** 1460 = 6 × 235 + 50, so the 7th fragment of
  every full segment carries 50 B and wastes its frame header. 1410 = 6 × 235
  exactly: every chunk is full, roughly 12 % more payload per notification, at
  the cost of more (smaller) segments. Worth one measured A/B before adopting.
- **Queue depth against segment size.** 16 slots hold exactly two 1460 B
  segments, which is what drives the ~1 update per segment. A deeper data queue
  (or 8-chunk segments) would trade RAM for fewer control frames.
- **Fix the upload direction the same way.** `0x11` payload was segmented at a flat 1460
  (`ble_eth_protocol.c`, the `seg_len > BLE_ETH_TCP_MSS` clamp) without reading the MSS the target
  advertised in its SYN-ACK — the mirror image of this bug. **Done in `0095ab7`**, which also found
  that honouring the smaller MSS exposed a silent segment drop on the NCM ring; see
  [`ble-eth-changelog-2026-11-27-uplink-mss.md`](ble-eth-changelog-2026-11-27-uplink-mss.md).
- **Instrumentation retirement.** `0x16`/`0x17`/`0x19` cost +1 784 B flash; the
  removal recipe is at the end of `ble-tx-timing-stats.md` once the download
  path has been stable for a while.
