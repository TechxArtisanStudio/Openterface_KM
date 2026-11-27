# BLE-ETH receive window: the pricing tables

*Reference* · last reviewed 2026-11-27 · applies to `APP/ble_eth_protocol.c`
(`win_for_free_chunks()`, `seg_size_for()`, `win_send_pending_update()`) and to
`0x33/0x19`, the counter that reports what went on the wire.

The device advertises a TCP receive window on every segment it sends to the
target. That window is a **promise**: whatever the target sends inside it has to
fit the TX fragment queue, or `PushTargetData()` refuses a fragment and the whole
segment has to be retransmitted. This document is the lookup table for that
promise — the mapping from free chunks to advertised bytes, at every segment
size the bench has produced, plus the two formulas it replaced.

Read this when you are changing the queue depth, the fragment payload, the MSS
handling, or when `0x19` shows a number you did not expect. The two dated change
notes stay as history and are not maintained:
[`ble-eth-changelog-2026-11-27-mss-window.md`](ble-eth-changelog-2026-11-27-mss-window.md)
and
[`ble-eth-changelog-2026-11-27-uplink-mss.md`](ble-eth-changelog-2026-11-27-uplink-mss.md).

---

## 1. The queue the window describes

| Quantity | Value | Where |
|---|---|---|
| TX queue slots | 16 | `BLE_ETH_TX_QUEUE_DEPTH` |
| slots held back for control replies | 2 | `BLE_ETH_TX_ACK_RESERVE` |
| **slots the data path may promise** | **14** | 16 − 2 |
| one notification | 244 B | `BLE_ETH_TX_CHUNK_SIZE` (ATT MTU − 3) |
| frame header + fragment header + checksum | 10 B | 6 + 3 + 1 |
| **payload per fragment** | **235 B** | `BLE_ETH_TX_FRAG_DATA` |
| fragments for a full 1 460 B segment | 7 | `BLE_ETH_TX_FRAGS_PER_MSS` |

A segment costing `n` fragments carries at most `n × 235` B, and the last
fragment of a segment is partial — a 1 460 B segment is `235 × 6 + 50`, a
536 B segment is `235 + 235 + 66`. That partial tail is the entire reason the
window has to be computed per segment instead of per byte.

```
frags_per_seg = ceil(seg_size / 235)          /* 1460 -> 7, 536 -> 3, 512 -> 3 */
window        = free/frags_per_seg × seg_size + free%frags_per_seg × 235
```

The second term is what keeps a 13-chunk queue usable as 2 870 B: rounding down
to whole segments would advertise 1 460 B and waste 6 of 13 chunks (46 %).

---

## 2. The formula, and the two it replaced

The same 14 free chunks, three eras:

| Commit | Formula | 14 free | 0 free | Failure mode it leaves |
|---|---|---|---|---|
| `0375000` | `max(free × 200, 244)` | 2 800 B | 244 B | a flat 200 B/chunk assumes an average payload that only exists for some segment sizes; at the boundary it over-promises, and the 244 B floor cannot be honoured with no chunk at all |
| `eaf6516` | `free/7 × 1460 + free%7 × 235` | 2 920 B | 0 B | correct for a 1 460 B peer, wrong for any other — 14 chunks were priced as two 1 460 B segments whatever the target actually sends |
| `0095ab7` | same, with `seg_size` from the peer's SYN-ACK MSS | 2 920 B at 1 460<br>2 614 B at 536 | 0 B | still assumes the peer fills its segments to MSS (§7 shows what a smaller one costs) |

`0095ab7` is today's code:

```c
static uint16_t win_for_free_chunks(uint16_t free_chunks, uint16_t seg_size)
{
    if (seg_size == 0u) seg_size = BLE_ETH_TCP_DEFAULT_MSS;   /* 536 */
    if (seg_size > BLE_ETH_TCP_MSS) seg_size = BLE_ETH_TCP_MSS;

    uint16_t frags_per_seg = (seg_size + 235u - 1u) / 235u;
    uint16_t full = free_chunks / frags_per_seg;
    uint16_t rem  = free_chunks % frags_per_seg;

    return (uint16_t)(full * seg_size + rem * 235u);
}
```

For a 1 460 B peer the output is **bit-identical** to `eaf6516`. That is the
compatibility claim: the shipping configuration did not change, only the peers
that advertise less than 1 460.

---

## 3. Table A — peer MSS 1 460 (shipping)

`frags_per_seg` 7. The `worst case` column is the most fragments that window can
put in the queue, if the peer sends full-MSS segments.

| free chunks | window | worst case queued | B per chunk |
|---|---|---|---|
| 14 | 2 920 | 2 × 7 = 14 | 208.6 |
| 13 | 2 870 | 7 + 6 = 13 | 220.8 |
| 12 | 2 635 | 7 + 5 = 12 | 219.6 |
| 11 | 2 400 | 7 + 4 = 11 | 218.2 |
| 10 | 2 165 | 7 + 3 = 10 | 216.5 |
| 9 | 1 930 | 7 + 2 = 9 | 214.4 |
| 8 | 1 695 | 7 + 1 = 8 | 211.9 |
| 7 | 1 460 | 7 | 208.6 |
| 6 | 1 410 | 6 | 235.0 |
| 5 | 1 175 | 5 | 235.0 |
| 4 | 940 | 4 | 235.0 |
| 3 | 705 | 3 | 235.0 |
| 2 | 470 | 2 | 235.0 |
| 1 | 235 | 1 | 235.0 |
| 0 | 0 | 0 | — |

`win_max` is 2 × MSS = 2 920 B, which is what `0x19` shows on a quiet link. A
sub-MSS window is only possible below 7 free chunks, i.e. mid-burst.

---

## 4. Table B — peer MSS 536 (target interface MTU 576)

`frags_per_seg` 3. The same 14 chunks buy 10 % less window than Table A, because
a 536 B segment spends 3 fragments on 536 B (24 % of their 705 B capacity unused)
where 1 460 B spends 7 (11 % of 1 645 B unused). The payload a chunk carries is
the number that moves: 208.6 B → 178.7 B inside a full segment.

| free chunks | window | worst case queued | B per chunk |
|---|---|---|---|
| 14 | 2 614 | 4 × 3 + 2 = 14 | 186.7 |
| 13 | 2 379 | 4 × 3 + 1 = 13 | 183.0 |
| 12 | 2 144 | 4 × 3 = 12 | 178.7 |
| 11 | 2 078 | 3 × 3 + 2 = 11 | 188.9 |
| 10 | 1 843 | 3 × 3 + 1 = 10 | 184.3 |
| 9 | 1 608 | 3 × 3 = 9 | 178.7 |
| 8 | 1 542 | 2 × 3 + 2 = 8 | 192.8 |
| 7 | 1 307 | 2 × 3 + 1 = 7 | 186.7 |
| 6 | 1 072 | 2 × 3 = 6 | 178.7 |
| 5 | 1 006 | 1 × 3 + 2 = 5 | 201.2 |
| 4 | 771 | 1 × 3 + 1 = 4 | 192.8 |
| 3 | 536 | 1 × 3 = 3 | 178.7 |
| 2 | 470 | 2 | 235.0 |
| 1 | 235 | 1 | 235.0 |
| 0 | 0 | 0 | — |

Rows 9 (1 608 B) and 8 (1 542 B) are the two the bench actually produced as
`0x19 win_min` / `win_now` at MTU 576, so the formula and the wire agree in the
middle of the range, not only at the 2 614 B endpoint.

Why the old formula was dangerous here: 2 920 B advertised at a 536 B peer costs
`5 × 3 + 2 = 17` fragments (§7), i.e. it promised 3 slots the queue does not
have. That is the intermittent `0x16 push_fail = 2` recorded on 2026-11-27
before this change.

---

## 5. Table C — segments of 512 B (what this bench's listener really sends)

`frags_per_seg` 3 — the same cost as 536, because both land in the third
fragment. The firmware cannot see this: it only knows the MSS, and this listener
(`192.168.20.2:9000`) writes 512 B per `send()`. The table is here because it is
what the traffic on the wire actually is, and because a 512 B segment is the
cheapest way for a peer to over-commit the queue on a 1 460-priced window.

| free chunks | window | worst case queued | B per chunk |
|---|---|---|---|
| 14 | 2 518 | 4 × 3 + 2 = 14 | 179.9 |
| 13 | 2 283 | 4 × 3 + 1 = 13 | 175.6 |
| 12 | 2 048 | 4 × 3 = 12 | 170.7 |
| 11 | 2 006 | 3 × 3 + 2 = 11 | 182.4 |
| 10 | 1 771 | 3 × 3 + 1 = 10 | 177.1 |
| 9 | 1 536 | 3 × 3 = 9 | 170.7 |
| 8 | 1 494 | 2 × 3 + 2 = 8 | 186.8 |
| 7 | 1 259 | 2 × 3 + 1 = 7 | 179.9 |
| 6 | 1 024 | 2 × 3 = 6 | 170.7 |
| 5 | 982 | 1 × 3 + 2 = 5 | 196.4 |
| 4 | 747 | 1 × 3 + 1 = 4 | 186.8 |
| 3 | 512 | 1 × 3 = 3 | 170.7 |
| 2 | 470 | 2 | 235.0 |
| 1 | 235 | 1 | 235.0 |
| 0 | 0 | 0 | — |

No firmware change produces this table — `seg_size_for()` passes 1 460 here. The
row that matters is the top one: at MTU 1500 the device advertises **2 920 B**,
and 2 920 B of 512 B segments is `5 × 3 + 2 = 17` fragments against 14 slots.
It has not fired (`push_fail` 0, `fill_max` 9 of 14) because the BLE side drains
faster than the target writes. See §8.

---

## 6. Why a flat bytes-per-chunk rate cannot work

One fragment carries 235 B of payload; how much *segment* that fragment belongs
to depends on where the segment boundary falls:

```
1 460 B segment = 235×6 + 50   ->  1 460 / 7  = 208.6 B of segment per chunk
  536 B segment = 235×2 + 66   ->    536 / 3  = 178.7 B of segment per chunk
  512 B segment = 235×2 + 42   ->    512 / 3  = 170.7 B of segment per chunk
```

A flat rate has to pick one of those numbers, and whichever it picks it is wrong
at the boundary. At 200 B/chunk, 14 chunks advertised 2 800 B; a 536 B sender
spends that as `5 × 3 + 1 = 16` fragments — two more than exist. Charging
per whole segment only (`free/7 × 1460`) under-promises instead: 13 chunks
would buy 1 460 B and strand 6 chunks.

Converting at segment granularity and then charging 235 B per leftover chunk is
the only shape that is exact: `full` segments plus a tail of at most
`frags_per_seg − 1` fragments, which by construction costs exactly `free_chunks`.

---

## 7. What a promised window costs at a different segment size

This is the sensitivity table: a window is priced for *one* segment size. If the
peer sends a different one, the cost moves. Chunks consumed by a fixed window:

| actual segment size | chunks/segment | 2 920 B (1 460-priced) | 2 614 B (536-priced) |
|---|---|---|---|
| 1460 | 7 | 14 ✓ | 12 ✓ |
| 1300 | 6 | 14 ✓ | 13 ✓ |
| 1200 | 6 | **15 ✗** | 13 ✓ |
| 1100 | 5 | 14 ✓ | 12 ✓ |
| 1024 | 5 | 14 ✓ | 13 ✓ |
| 900 | 4 | 13 ✓ | 12 ✓ |
| 800 | 4 | **15 ✗** | 13 ✓ |
| 700 | 3 | 13 ✓ | 12 ✓ |
| 640 | 3 | 14 ✓ | 13 ✓ |
| 536 | 3 | **17 ✗** | 14 ✓ |
| 512 | 3 | **17 ✗** | **16 ✗** |
| 470 | 2 | 13 ✓ | 12 ✓ |
| 400 | 2 | **15 ✗** | 13 ✓ |

`✓` = fits the 14 data slots, `✗` = over-commits (the 15th fragment is refused
and the segment is retransmitted).

Worst case over the realistic range, for a peer that sends at least 536 B per
segment: a 2 920 B window costs up to **17** fragments (at 729 B segments), a
2 614 B window up to **15** (at 714 B). The pricing is exact only when the peer's
actual segment size *is* the MSS it advertised.

---

## 8. The residual limit: MSS is a ceiling, not a prediction

The device knows one number about the peer's segmentation — the MSS from its
SYN-ACK — and the MSS is an upper bound. A sender is free to write 512 B at a
time and the stack will send 512 B segments; nothing in the header says so.

That leaves the download direction optimistic for any peer that fills its
segments badly, and it is measurable on this bench: the port-9000 echo listener
hands data over in 512 B writes, so at MTU 1500 the 2 920 B window is a
17-fragment promise (§5). It has not failed because the queue never fills
(`fill_max` 9 of 14) — the BLE side drains faster than this target writes. A
peer that fills its segments to MSS is unaffected: there the pricing is exact.

Two ways to close it, both a design change rather than a bug fix:

| Approach | Trade-off |
|---|---|
| Price the window from the **observed** segment size (last few segments, max as a floor) | Exact for the real traffic; needs a per-connection history and reacts one segment late |
| Replace the 16-slot array with a **byte ring buffer** and advertise from free bytes | The window becomes independent of segmentation entirely; touches the whole TX path and the notification sizing |

Until one of them lands, treat §3/§4 as exact and §5/§7 as the error budget.

---

## 9. Which segment size the code passes, and when

```c
static uint16_t seg_size_for(const ble_eth_conn_t *c)
{
    if (c->tcp_state != BLE_ETH_TCP_ESTABLISHED) return BLE_ETH_TCP_MSS;
    return conn_seg_size(c);      /* remote_mss, 0 -> 536, capped at 1460 */
}
```

* The **SYN** is built before any SYN-ACK exists, so it advertises 2 920 B. That
  is harmless: a conforming sender derives its segment size from *our* MSS and
  its own MTU, and the first data segment is governed by the ACK after the
  SYN-ACK, which already carries the corrected window.
* `remote_mss` lives in `ble_eth_conn_t` at offset 14 of each `0x12` snapshot
  slot (2 slots × 16 B). `0` means "no MSS option seen", i.e. 536.
* `BLE_ETH_TCP_DEFAULT_MSS` is 536 because that is what RFC 1122 §4.2.2.6
  requires when a SYN-ACK carries no MSS.

---

## 10. The window-update trigger

Two sites, one predicate — `win_for_free_chunks(free, seg) < seg`:

| Site | When | Why it must use the same number |
|---|---|---|
| `send_tcp_frame()` | every segment; arms `g_tcp_win_update_conn` if the window it is about to send is sub-MSS | the sender ignores an update below one MSS, so arming on a sub-MSS advert is the only way the flow reopens without waiting for the persist timer |
| `win_send_pending_update()` | TX drain, when something is armed | asks the same helper instead of a second estimate; a helper and an advert that disagree leaves the flag armed forever |

The threshold moves with the segment size: with a 536 B peer the update is owed
at 536 B, not 1 460. On the bench that shows up as `0x19 updates` falling
11 → 0 at MTU 576 — the window's low point there is 1 608 B, which still admits
three full segments, so nothing was ever owed. At MTU 1500 the low point is
1 175 B (5 free) against a 1 460 B segment and the updates still tick 11 times.

---

## 11. Measured effect

All three tables are the same bench (`192.168.20.2`, one BLE connection per run,
`0x18` reset after the tunnel opens). "Baseline" builds came from a throwaway
worktree, so nothing in the working tree was touched.

### Download, 16 KiB, MTU 1500 — `0375000` vs `eaf6516`

| | Baseline | `eaf6516` |
|---|---|---|
| wall clock | 15.28–15.48 s | **0.93–1.27 s** |
| rate | 1.03–1.05 KiB/s | **12.58–17.11 KiB/s** |
| `push_calls` | — | **12** (31 in the runs immediately before) |
| `chunks_out` | — | **79** = 11 × 7 + 2 |
| payload per notification | 179 B | **207 B** |
| `win_max` | 2 800 B | **2 920 B** |
| time below one MSS | 15.3 s (longest 5.0 s) | 0.6–0.9 s (longest 0.1–0.2 s) |

`chunks_out = 79` is the proof the MSS option took effect without a capture:
16 384 B = 11 × 1 460 + 324, and 324 B is 2 fragments, so `11 × 7 + 2`. A 536 B
peer cannot produce that shape — its count is a multiple of 3 plus a 1–3
fragment tail, and the measured number was 92 = 30 × 3 + 2.

### Both directions, MTU 576 (peer MSS 536) — `9513b97` vs `0095ab7`

| Test | Baseline | `0095ab7` |
|---|---|---|
| 1 476 B upload echo | **1 072 B, 5.24 s / 5.19 s (MISMATCH ×2)** | **1 476 B, 0.24 s** |
| 4 KiB echo | 1.50 s | 1.08 s |
| 16 KiB echo | 6.92 s | 6.88 s |
| `0x19 win_max` | 2 920 B | **2 614 B** |
| `0x19 lt_mss` / `updates` | 11 / 11 | **0 / 0** |
| `0x16 push_fail` | 0 (2 earlier the same day) | 0 |
| `0x12 mss` | no field | 536 |

### MTU 1500, `0095ab7` (the shipping configuration)

| | Value |
|---|---|
| `0x12 mss` | 1 460 |
| `0x19 win_max` | 2 920 |
| `0x19 lt_mss` / `updates` | 12 / 11 |
| `0x16 push_calls` / `chunks_out` / `push_fail` | 35 / 90 / 0 |
| `0x1A` | `retry=14 drop=0` |
| 16 KiB echo | 6.26 s |

The 90 chunks are the 512 B write pattern of the port-9000 listener (§5), not a
segmentation change: the same count appears in the baseline at MTU 576.

---

## 12. Reading `0x19` while testing

`python3 tools/ble_tx_timing.py --device <addr> --win` decodes it; the field
table is in [`ble-tx-timing-stats.md`](ble-tx-timing-stats.md).

| Observation | Reading |
|---|---|
| `win_max` = 2 × MSS of the peer | the formula is using the right segment size |
| `win_max` = 2 920 while the peer sends 536 | `remote_mss` is 0 or the SYN-ACK parser missed the option |
| `win_min` < `win_now` | the queue was deeper earlier in the run |
| `lt_mss` > 0 with `updates` = 0 | something is armed but the drain hook is not firing — check `upd_conn` |
| `thr_sum_ms` ≈ the whole transfer | the window, not the radio, was the limiter |
| `floor_hits` > 0 | the queue reached zero free chunks, i.e. a zero window was advertised |

Two rules that keep these numbers meaningful: reset with `0x18` after the
tunnel is open (otherwise the handshake's adverts are included), and read `0x12`
in the same run — a window of 2 614 with no `mss` field is a stale firmware.

The three tables above and the formula behind them are enforced by
`tests/regression/test_window_tables.py` (hardware-free, runs in CI), and the
`0x19` readings are checked against the wire by
`tests/regression/test_bleeth_mss_window.py`. Edit a number here and the first
one fails; edit the formula and both do. See
[`../tests/regression/README.md`](../tests/regression/README.md).

---

## 13. Change history

| Commit | Date | Change to this model |
|---|---|---|
| `0375000` | 2026-11-27 | window update at TX drain; window = `max(free × 200, 244)` |
| `eaf6516` | 2026-11-27 | MSS 1 460 in the SYN; pricing per segment (`1460` per 7 chunks, `235` per leftover); 244 B floor removed; the update asks the same helper |
| `0095ab7` | 2026-11-27 | `seg_size` from the peer's SYN-ACK; `remote_mss` in `ble_eth_conn_t`; threshold follows the segment size |

At 14 free chunks that reads: 2 800 → 2 920 → 2 920 / 2 614 depending on the
peer. At 0 free: 244 → 0 (a zero window, recoverable through the drain hook).

`git show eaf6516 -- APP/ble_eth_protocol.c` and
`git show 0095ab7 -- APP/ble_eth_protocol.c` show each step in isolation; both
commits keep the function self-contained precisely so the diff is readable.

---

## 14. Limits of this document

* The tables assume `BLE_ETH_TX_FRAG_DATA` = 235 and 14 data slots. Change
  either constant and every number here changes — recompute, do not interpolate.
* `seg_size` is clamped to 1 460. A peer that advertises more (jumbo frames) is
  priced as 1 460, which is correct: what it may send is bounded by *our* MSS,
  not by the one it advertised.
* Nothing here is a throughput model. The window is one of three pacing terms;
  the others are the 244 B notification size and the BLE connection interval.
