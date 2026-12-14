# BLE TX timing (0x33/0x16, 0x33/0x17, 0x33/0x18), TCP window (0x33/0x19) and upload (0x33/0x1A)

Status: diagnostic instrumentation, bench builds
Applies to: `APP/ble_eth_protocol.c`, `APP/peripheral.c`, `APP/usbd_compostie_km.c`
Verified: builds clean on 2026-11-27 (GCC 15.2, `keymod-plus-beta` mode 8)

The BLE download direction (target → device → notification) measured ~1 KiB/s
while the upload direction measured ~6.9 KiB/s. From the host side both a
starved source and a blocked sink look the same: a long gap between
notifications. This instrumentation separates them **without a UART** — the
device stores differences between timestamps, never timestamps themselves, and
exposes the result through the existing CH9329 diagnostics dispatcher.

`0x16`/`0x17` cover the tunnel's own queue. `0x19` covers the other half of the
story: the TCP receive window the device advertises to the target, which is
derived from the same queue and is what actually paces the sender. `0x1A` covers
the opposite direction, where a segment that finds the USB endpoint busy used to
be dropped without the peer ever noticing.

Answer, as of the 2026-11-27 measurement: **the window**. Neither the queue
(`push_fail` 0, `residence` max 412 ms) nor the pump (4 KiB runs at 6.84 KiB/s)
nor NCM (0 overflow) is the limit. The advertised window never exceeds
14 chunks × 200 B = **2 800 B = 1.9 MSS**, sits below one MSS 57 % of the time,
and is **never actively refreshed** (`updates` = 0) because the update path is
only armed when a push fails, which the window formula guarantees cannot
happen. A
4 KiB transfer never reaches the deadlock and runs at 6.84 KiB/s; each further
4 KiB costs one ~5 s stall.

## What is measured

Three events, one clock (the TMOS tick, 625 µs → ms is `ticks * 5 / 8`):

| Point | When | What is computed |
|---|---|---|
| `PushTargetData()` | a TCP segment from the target is handed to the tunnel | gap since the previous push |
| `ConsumeTxChunk()` | a chunk has been fully notified | residence = now − enqueue time of that chunk |
| `PumpTick()` | once per notify pump pass | queue occupancy found, and whether it was empty |

Two consequences worth stating up front:

- **Nothing is stored per byte.** Per queue slot there is one `uint32_t`
  enqueue time (`g_tx_enq_ms[16]`, 64 B); everything else is a counter.
- **Residence is measured at chunk granularity**, from the enqueue of a 244 B
  framed chunk to its last byte leaving through a notification. A partially
  notified chunk keeps its original timestamp, so the value covers the whole
  crossing.

## Frames

### `0x33/0x16` — scalar snapshot, 32 bytes, every field little-endian

| Off | Size | Field | Meaning |
|---|---|---|---|
| 0 | 1 | version | 1 |
| 1 | 1 | depth | TX queue depth (16) |
| 2 | 1 | fill_now | chunks queued right now |
| 3 | 1 | fill_max | high-water mark since reset |
| 4 | 2 | pump_calls | pump passes run |
| 6 | 2 | pump_empty | passes that found data + ACK queues empty |
| 8 | 2 | push_calls | `PushTargetData()` calls |
| 10 | 2 | push_fail | of those, rejected (queue full or >7 fragments) |
| 12 | 2 | chunks_out | data chunks fully notified |
| 14 | 2 | push_gap_max_ms | longest gap between two pushes |
| 16 | 2 | residence_max_ms | longest enqueue → notified time |
| 18 | 2 | ship_gap_max_ms | longest gap between two notifications |
| 20 | 4 | residence_sum_ms | sum of residences (wraps at 2^32 ms) |
| 24 | 2 | last_push_age_ms | now − last push, `0xFFFF` = none yet |
| 26 | 2 | budget_hit | passes that stopped at the 4-chunk-per-pass budget |
| 28 | 2 | dev_ms | device time now, low 16 bits |
| 30 | 1 | flags | b0 ACK held, b1 head partial, b2 have_push, b3 have_ship |
| 31 | 1 | ack_q | chunks in the ACK queue |

Counter semantics: 16-bit wrapping. Take two samples and subtract
(`(b - a) & 0xFFFF`), which is also how `tools/ble_tx_timing.py` reports a
window.

### `0x33/0x17` — histograms, 38 bytes

```
[0] version    [1] bucket count (12)
[2..13]   push_gap     gaps between pushes
[14..25]  residence    enqueue -> notified
[26..37]  ship_gap     gaps between notifications
```

Twelve **saturating `u8`** buckets per series, edges
`1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024` ms: bucket *k* counts samples
with `ms < edge[k]`, bucket 11 is `>= 1024`. Saturating at 255 is deliberate —
these are for shape, not totals; use a ≤64 KiB sample or diff two reads. The
scalars in `0x16` stay exact.

### `0x33/0x18` — reset

Zeroes the counters and the per-slot enqueue times. Chunks already queued at
the moment of the reset are excluded from residence (their slot is marked
"control"), so call it before a run, not in the middle of one. It clears the
`0x19` window counters in the same critical section.

### `0x33/0x19` — TCP window, 32 bytes, every field little-endian

Every segment the device sends to the target carries a receive window
(`win_for_free_chunks()`: one segment's worth of chunks per segment, 235 B per
leftover chunk, where "one segment" is the MSS the target advertised in its
SYN-ACK — 2 920 B from 14 free chunks for a 1460-byte peer, 2 614 B for a
536-byte one — the full mapping is in [`ble-eth-receive-window.md`](ble-eth-receive-window.md)).
That window is the pacing valve for the download direction: when
a burst fills the queue the window collapses and the target may keep only one
small segment in flight until the next ACK or window update refreshes it.

| Off | Size | Field | Meaning |
|---|---|---|---|
| 0 | 1 | version | 1 |
| 1 | 1 | flags | b0 throttled right now (win < one segment), b1 update armed, b2 have_sample |
| 2 | 1 | upd_conn | `g_tcp_win_update_conn`, `0xFF` = none armed |
| 3 | 1 | free_now | free TX chunks at the last advert |
| 4 | 2 | win_now | window on the last segment sent |
| 6 | 2 | win_min | smallest window advertised since reset |
| 8 | 2 | win_max | largest |
| 10 | 2 | adverts | segments sent to the target (each carries a window) |
| 12 | 2 | pure_acks | of those, ACK-only: the window refresh rate the target sees |
| 14 | 2 | lt_mss | adverts below one segment (the peer's MSS, not the device's 1460) |
| 16 | 2 | floor_hits | adverts left with no free chunk at all, i.e. a zero window |
| 18 | 2 | updates | pure-ACK window updates sent by the pump |
| 20 | 2 | thr_max_ms | longest continuous span with win < one segment |
| 22 | 1 | free_min | fewest free chunks seen at an advert |
| 23 | 1 | — | reserved |
| 24 | 4 | thr_sum_ms | total time spent with win < one segment |
| 28 | 4 | win_sum | sum of advertised windows (average = `win_sum / adverts`) |

Timing notes: throttle spans are timed in TMOS ticks and converted to ms only
at the two transitions, so the per-segment hot path costs no 64-bit divide. A
span that is still running is added by the getter, so `thr_sum_ms` is correct
mid-episode.

Reading it:

| Pattern | Reading |
|---|---|
| `lt_mss` high, `thr_sum_ms` ≈ the whole transfer | the window is the limiter for the whole run |
| `floor_hits` > 0 | the queue filled to zero free chunks (a zero window was advertised) |
| `updates` ≈ 0 while `lt_mss` > 0 | the flow reopens only through the target's own ACK/RTO cadence, not through the pump |
| `win_max` ≈ 2 920 (2 × MSS at 1460) | the queue is normally empty; only bursts depress the window |
| `win_max` ≈ 2 614 at a 536-byte peer | the same, priced at the peer's MSS — not a regression |
| `adverts` ≫ `pure_acks` | most segments carry data; the window is refreshed by them |

### `0x33/0x1A` — upload direction, 6 bytes, every field little-endian

The mirror image: `0x11` payload → Ethernet/IPv4/TCP → NCM is segmented at the
peer's MSS, and each segment has to be handed to an endpoint that is often still
busy with the previous one.

| Off | Size | Field | Meaning |
|---|---|---|---|
| 0 | 1 | version | 1 |
| 1 | 1 | — | reserved |
| 2 | 2 | retry | segments whose first hand-off was refused because EP7 was busy |
| 4 | 2 | drop | segments abandoned after the retries ran out (**must be 0**) |

`retry` is normal: 4–18 per 16 KiB round trip on the bench, because a burst
outruns the two-slot NCM ring by design. `drop` is the one to watch — a dropped
segment advances no sequence number, so the peer sees a contiguous stream of
the bytes that did make it and never asks for the rest. That failure mode is
silent at the TCP layer and shows up only as a truncated transfer, which is why
the counter exists.

Why a separate sub-command: `0x11` builds 61 B and `CH9329_SendResponse()`
clamps a reply at 58 B (64 − 6 header/checksum), so appending these fields there
would have made them unreadable rather than merely crowded.

`0x33/0x12` also grew: two slots × **16 B** (was 14 × 2 = 28 B), with the MSS in
force for that connection at `[14]` as a `u16` — 536 means "no MSS option seen,
RFC 1122 default", 1460 the shipping case. `tests/test_tunnel_full.py` decodes
the new stride.

## Reading it

Over BLE, the same channel that answered `0x13` before: write
`57 AB 00 33 01 16`, read the `57 AB 00 B3 20 ...` notification. The response
command byte is `cmd | 0x80` on success (`0xB3` here) and `cmd | 0xC0` on
failure (`0xF3` plus one status byte). Over the CDC-ACM control port the
dispatcher rejects `0x33` with `57 AB 00 F3 01 E3` (`0xE3` =
`STATUS_ERR_CMD`) -- that port is a different, reduced command surface, so
**BLE is the way in**.

Every `0x33` sub-command answers under the same `0xB3`, and `0x16` and `0x19`
are both 32 B, so neither the command byte nor the length identifies the reply
on its own. Readers must also check a content discriminator: `0x16` carries
the queue depth (16) at `[1]`, while `[1]` in `0x19` is a 3-bit flag mask.
`tools/ble_tx_timing.py` enforces exactly that (`decode_stats` wants
`[1] >= 8`, `decode_win` wants `[1] & 0xF8 == 0`) plus exact lengths, because
a `0x13` reply (39 B) decoded as `0x16` yields plausible-looking nonsense
(`depth=1`, `fill_now=101`).

Each sample costs one 7-byte write and one 32–38 byte notification. At 1 Hz
that is ~32 B/s against a link carrying ~1 KiB/s, i.e. about 3 % — noticeable
but not the dominant effect. A `0x16` sample does not touch the tunnel queue
(`CH9329_SendResponse` notifies directly).

Sampling mid-transfer does not desynchronise the tunnel: both protocols use
`57 AB` as their magic and carry an explicit length, so the host parser reads
the whole `57 AB 00 B3 20 ...` frame and drops it as an unknown command
(`0xB3`) without losing byte alignment. The one thing to avoid is a *partial*
read — do not interrupt a request halfway.

One hard constraint: **the device stops advertising while a central is
connected**, so a second BLE connection cannot be opened alongside a running
transfer. `--watch` therefore only sees an idle link. To sample *during* a
transfer, reuse the tunnel connection: wrap the client's notification handler
so every frame reaches both the tunnel parser and a diagnostics buffer, then
write the request while holding the client's TX lock. That is how the numbers
below were taken.

```sh
python3 tools/ble_tx_timing.py --device KeyMod --reset --watch
python3 tools/ble_tx_timing.py --device KeyMod --watch --hist
python3 tools/ble_tx_timing.py --device KeyMod --watch --win     # + 0x19 per sample
python3 tools/ble_tx_timing.py --device KeyMod --win             # one window snapshot
python3 tools/ble_tx_timing.py --device KeyMod --uplink          # one 0x1A sample
python3 tools/ble_tx_timing.py --device KeyMod --watch --uplink  # + 0x1A deltas
python3 tools/ble_tx_timing.py --device KeyMod --watch --json > run.jsonl
```

## Reading the numbers

| Pattern | Reading |
|---|---|
| `push_gap_max` in the seconds, `residence_max` ≈ 0–10 ms, `fill_max` low | the **source** is starved: the NCM path delivers segments in bursts, the pump has nothing to send in between |
| `residence_max` in the seconds, `fill_max` at 14–16, `push_fail` > 0 | the **sink** is the limit: the queue is full, the target is being throttled by the advertised window |
| `push_gap_max` in the seconds, `residence_max` < 200 ms, `fill_max` high but `fill_now` 0 on every sample, `push_fail` 0 | **pacing**, not congestion: the burst fills the queue and drains before the next sample; the device is holding the target back with the TCP window it advertises (`win_for_free_chunks()`) |
| `budget_hit` ≈ `pump_calls`, `chunks/pass` ≈ 4 | the pump **budget** (4 chunks per TMOS pass) is pacing the tunnel |
| `pump_empty` ≈ `pump_calls` while `chunks_out` grows | pump passes are cheap no-ops; the work is arriving elsewhere |

`chunks_out / pump_calls` is reported as `chunks/pass` by the tool: 1.0 means
the pump is re-armed after every single chunk (a notification per pass), 4.0
means it is hitting its budget.

Pairs with the existing counters: `0x33/0x11` for the tunnel/TCP state
(`g_dbg_tcp_fwd_ok`, `g_dbg_tcp_fwd_fail`, notify ok/fail) and `0x33/0x13` for
the NCM side (`poll_skipped`, `hq_overflow`, `small_used`).

## Measured on the bench board

`keymod-plus-beta`, 16 KiB pulled from the target (`192.168.20.2:47901`) through
the BLE tunnel, sampler sharing the tunnel connection at 0.5 s. Two images were
measured: `c5fb6d09…c32d9c` (0x16/0x17 only) and `e1f21a51…b8496b` (adds 0x19).
The `0x16` numbers below are from the first, the window numbers from the second.

| Quantity | Value | Reads as |
|---|---|---|
| `push_calls` | 32 (exactly 512 B each) | the target hands over 512 B at a time |
| `push_gap` histogram | 27 of 31 gaps < 8 ms, **3 gaps ≥ 1 s** (max 5 013 ms) | three bursts, ~5 s of silence between them |
| `residence` (enqueue → notified) | max 144 ms, 2 703 ms sum over 92 chunks (29 ms avg) | the TX queue never holds a chunk for long |
| `fill_now` / `fill_max` | 0 on every sample / 14 of 16 | the burst fills the queue and drains between samples |
| `push_fail` | 0 | nothing was ever rejected |
| `pump_calls` / `chunks_out` | 81 / 92 in 15.5 s (1.14 chunks per pass) | the pump runs ~5x/s and finds ~1 chunk each time |
| `budget_hit` | 39 of 81 passes | the 4-chunk budget is not what stops it |
| `0x13` `tq_overflow` / `tq_cnt` | 0 / always 0 | NCM queue to the target never backs up |
| `0x13` `poll_skipped` | +28 in 15.5 s | polling is not being starved |
| `0x13` target small-slot | +0 | no small frames needed rescuing |

### The window is the limiter, and it is never refreshed

Same 16 KiB, 0x19 final, two runs (identical to 1 %):

| Quantity | Value | Reads as |
|---|---|---|
| `win_max` | 2 800 B | the ceiling is 14 chunks × 200 B = **1.9 MSS**, for the whole transfer |
| `win_min` | 244 B | the floor was reached at least once (`floor_hits` 1) |
| average window | 1 498 B (`win_sum / adverts`) | barely one full segment in flight |
| `adverts` / `pure_acks` | 35 / 34 | one segment per received segment, nothing else |
| `lt_mss` | 20 of 35 (**57 %**) | more than half of all adverts could not carry one full MSS |
| `thr_sum_ms` | 15.3 s of a 15.32 s transfer | the connection is "below one MSS" essentially 100 % of the time |
| `updates` | **0** | the pump never sent a window update |

`updates = 0` is the defect, and it is structural rather than accidental: the
pump only arms a window update when `BLE_Eth_PushTargetData` *fails*
(`g_tcp_win_update_conn = conn_id` at `ble_eth_protocol.c:2828`), but the window
is computed (`free_chunks * 200`, floored at 244) precisely so that a push
never fails — and indeed `push_fail = 0` in every run. The two safeguards
cancel each other: the valve closes by design and the thing that would reopen
it is dead code. The only remaining refresh path is a segment *arriving* from
the target, whose ACK carries a fresh window — so when the target stops
sending, nothing reopens the window until the target's own timer fires.

RFC 1122 §4.2.3.3 requires the opposite: once a receiver has advertised a
window below one MSS it must send an update when the window grows by at least
one MSS. Windows' sender does the matching SWS avoidance — with a sub-MSS
window and more data queued, it waits instead of sending a tiny segment — which
is exactly the ~5 s deadlock measured here (Windows' persist/RTO backoff).

The size series makes the threshold explicit. Each burst is exactly 4 096 B,
then a 5 s stall:

| Requested | Delivered | Time | Rate | `push_calls` | `push_gap_max` |
|---|---|---|---|---|---|
| 4 KiB | 4 288 B | 0.61 s | **6.84 KiB/s** | 8 | 3 ms |
| 8 KiB | 8 284 B | 5.35 s | 1.51 KiB/s | 16 | 5 016 ms |
| 16 KiB | 16 384 B | 15.32 s | 1.04 KiB/s | 32 | 5 014 ms |

4 KiB never reaches the stall and runs at 6.84 KiB/s — identical to the upload
direction (6.85 KiB/s), so the BLE link, the pump and the chunking are all
capable of that rate. Every additional 4 KiB costs one 5 s deadlock. That also
explains the earlier puzzle of "3 gaps in a 16 KiB transfer": 16 KiB / 4 KiB =
4 bursts, 3 boundaries.

Control experiment: the same 16 KiB pulled straight over NCM (no BLE) takes
**0.040 s (375 KiB/s)** in 1448-B segments, so the target and the NCM path are
fine.

### After the fix: the same 16 KiB in about a second

Image `ecf62363…daed43e` (commit `0375000`) arms the update whenever an advert
leaves a sub-MSS window on the wire and sends it from
`BLE_Eth_ConsumeTxChunk` at the moment the queue actually drains, because the
pump only runs while chunks are still pending. Same source, same sampler:

| Run | Time | Rate | `updates` (delta) | `push_gap_max` |
|---|---|---|---|---|
| 1 | 1.05 s | 15.20 KiB/s | 9 (9) | 313 ms |
| 2 | 1.22 s | 13.13 KiB/s | 28 (9) | — |
| 3 | 1.45 s | 11.01 KiB/s | 39 (11) | — |
| 4 | 1.33 s | 12.05 KiB/s | 49 (10) | — |
| 5 | 1.14 s | 14.01 KiB/s | 58 (9) | — |
| re-flash | 0.84 s | 19.11 KiB/s | 10 (10) | — |

`updates` is cumulative from boot (nothing resets it between transfers), so the
delta column is what one 16 KiB transfer costs: **4–11 updates**, against 0
before. Time spent below one MSS falls from 15.3 s per transfer to **0.6 s**
(longest single span 0.1 s, was 5.0 s), and the size series flattens out:

| Requested | Before | After |
|---|---|---|
| 4 KiB | 0.61 s / 6.84 KiB/s | 0.40 s / 10.54 KiB/s |
| 8 KiB | 5.35 s / 1.51 KiB/s | 0.58 s / 14.47 KiB/s |
| 16 KiB | 15.32 s / 1.04 KiB/s | 0.84–1.45 s / 11.0–19.1 KiB/s |

The download direction is now faster than the upload direction (6.85 KiB/s),
which is expected: notifications can be batched per connection event, while
uploads pay one write per chunk.

One side effect to expect: `push_fail` is no longer pinned at 0 (1 in 32 pushes
on the first run). That is the same queue seen from the other side — the window
is no longer the brake, so a burst can momentarily fill all 16 slots. Nothing
is lost (`16384/16384` delivered, `residence_max` 218 ms) because the target
retransmits the segment whose chunk was refused.

### The push failure was a units mismatch, and the MSS option removed it

That single `push_fail` was not noise. The device's SYN carried no MSS option,
so the target used the RFC 1122 default of 536 B; a 536 B segment splits into
fragments of 235 + 235 + 66, i.e. **179 B of payload per TX chunk** instead of
the 235 the window formula assumed. `free * 200 B` then over-promised: 14 free
chunks advertised 2 800 B, the target sent 5 full segments plus a 120 B tail
(16 fragments) and the 16th had no slot.

Two changes, both in `send_tcp_frame()`:

- The SYN now carries `02 04 05 B4` (MSS 1460), so the target segments at the
  size the fragmentation maths is built on: 1460 B = exactly **7 chunks** of
  235 B. Only the SYN carries it, as RFC 879 requires, and the TCP header grows
  to 24 B (data offset 0x60, `ip_total` 44) for that one frame.
- The window is no longer a flat rate. `win_for_free_chunks()` charges 1460 B
  per 7 chunks and 235 B per leftover chunk, which is exactly the largest byte
  count whose worst-case segmentation fits the queue — segment boundaries
  included, which a flat bytes-per-chunk rate cannot express.

`16384 B` now costs 12 pushes and 79 chunks (`11 × 7 + 2`), against 31 pushes
and 92 chunks before, and `push_fail` is back to 0 on every run:

| Run | Time | Rate | `push_calls` | `chunks_out` | `push_fail` | `win_max` | `updates` |
|---|---|---|---|---|---|---|---|
| 1 | 1.09 s | 14.64 KiB/s | 12 | 79 | 0 | 2 920 | 9 |
| 2 | 0.93 s | 17.11 KiB/s | 12 | 79 | 0 | 2 920 | 19 |
| 3 | 1.27 s | 12.58 KiB/s | 12 | 79 | 0 | 2 920 | 28 |
| 4 | 1.25 s | 12.76 KiB/s | 12 | 79 | 0 | 2 920 | 38 |

`updates` is still cumulative; the deltas are 9–10 per transfer, one window
update per segment, because a 14-slot queue holds exactly two 7-chunk segments
and the window collapses to 0 as soon as both are in flight. `win_max` is now
2 × 1460 = 2 920 B. The gain is in notification count, not peak speed:
**207 B per notification against 179** for the same wall-clock range
(0.93–1.27 s, was 0.84–1.45 s), so the link spends 14 % less airtime on the
same payload.

The full change record — wire format, window mapping, risks and rollback — is
in [ble-eth-changelog-2026-11-27-mss-window.md](ble-eth-changelog-2026-11-27-mss-window.md).

## Cost

| | |
|---|---|
| flash | +1 784 B (231 324 → 233 108 B): +1 028 for `0x16`/`0x17`, +756 for `0x19` |
| `.bss` | +168 B: `g_txstats` 68, `g_tx_enq_ms` 64, `g_ble_tx_budget_hit` 2, `g_winstats` 32, alignment |
| malloc arena | 3 496 → 3 328 B (`.bss` end `0x2000EA58` → `0x2000EB00`) |
| RAM | 62 204 / 65 536 B = 94.9 % (1 340 `.data` + 58 816 `.bss` + 2 048 stack) |
| hot path | `0x16`: one `uint32_t` store per enqueued chunk, one 64-bit multiply/divide per push and per shipped chunk. `0x19`: one add/compare per segment sent to the target; the clock is read only when the throttle state flips |

To remove it: delete the blocks marked *BLE TX timing instrumentation* and
*TCP window instrumentation* in `APP/ble_eth_protocol.c` (plus
`g_tx_enq_ms[...] =` assignments in the three enqueue paths,
`txstat_note_ship(...)` in `ConsumeTxChunk`, `txstat_note_pump()` in
`PumpTick`, `wins_note_advert(...)` in `send_tcp_frame`), the four
declarations in the header, and cases `0x16`–`0x19` in
`CH9329_DispatchCommand`.

The image that carries the MSS option and the segment-aware window
(`02 04 05 B4` in the SYN) links at 231 960 B of text and 60 864 B of
`.data + .bss` with the instrumentation still in, i.e. the same order as the
figures above.

`0x1A` is not part of that recipe: it costs two `uint16_t` in `.bss` and six
bytes of builder, and `drop` is the only counter that reports actual data loss,
so it is worth keeping even after the timing instrumentation is retired.
