# BLE TX timing counters (0x33/0x16, 0x33/0x17, 0x33/0x18) and TCP window (0x33/0x19)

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
derived from the same queue and is what actually paces the sender.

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
(`free TX chunks * 200 B`, floored at one chunk = 244 B). That window is the
pacing valve for the download direction: when a burst fills the queue the
window collapses to 244 B and the target may keep only one small segment in
flight until the next ACK refreshes it.

| Off | Size | Field | Meaning |
|---|---|---|---|
| 0 | 1 | version | 1 |
| 1 | 1 | flags | b0 throttled right now (win < MSS), b1 update armed, b2 have_sample |
| 2 | 1 | upd_conn | `g_tcp_win_update_conn`, `0xFF` = none armed |
| 3 | 1 | free_now | free TX chunks at the last advert |
| 4 | 2 | win_now | window on the last segment sent |
| 6 | 2 | win_min | smallest window advertised since reset |
| 8 | 2 | win_max | largest |
| 10 | 2 | adverts | segments sent to the target (each carries a window) |
| 12 | 2 | pure_acks | of those, ACK-only: the window refresh rate the target sees |
| 14 | 2 | lt_mss | adverts below one MSS (1460 B) |
| 16 | 2 | floor_hits | adverts clamped to the 244 B floor (free chunks 0) |
| 18 | 2 | updates | pure-ACK window updates sent by the pump |
| 20 | 2 | thr_max_ms | longest continuous span with win < MSS |
| 22 | 1 | free_min | fewest free chunks seen at an advert |
| 23 | 1 | — | reserved |
| 24 | 4 | thr_sum_ms | total time spent with win < MSS |
| 28 | 4 | win_sum | sum of advertised windows (average = `win_sum / adverts`) |

Timing notes: throttle spans are timed in TMOS ticks and converted to ms only
at the two transitions, so the per-segment hot path costs no 64-bit divide. A
span that is still running is added by the getter, so `thr_sum_ms` is correct
mid-episode.

Reading it:

| Pattern | Reading |
|---|---|
| `lt_mss` high, `thr_sum_ms` ≈ the whole transfer | the window is the limiter for the whole run |
| `floor_hits` > 0 | the queue did fill to the point where the floor applied |
| `updates` ≈ 0 while `lt_mss` > 0 | the flow reopens only through the target's own ACK/RTO cadence, not through the pump |
| `win_max` ≈ 2800 (14 chunks × 200) | the queue is normally empty; only bursts depress the window |
| `adverts` ≫ `pure_acks` | most segments carry data; the window is refreshed by them |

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

```sh
python3 tools/ble_tx_timing.py --device KeyMod --reset --watch
python3 tools/ble_tx_timing.py --device KeyMod --watch --hist
python3 tools/ble_tx_timing.py --device KeyMod --watch --win     # + 0x19 per sample
python3 tools/ble_tx_timing.py --device KeyMod --win             # one window snapshot
python3 tools/ble_tx_timing.py --device KeyMod --watch --json > run.jsonl
```

## Reading the numbers

| Pattern | Reading |
|---|---|
| `push_gap_max` in the seconds, `residence_max` ≈ 0–10 ms, `fill_max` low | the **source** is starved: the NCM path delivers segments in bursts, the pump has nothing to send in between |
| `residence_max` in the seconds, `fill_max` at 14–16, `push_fail` > 0 | the **sink** is the limit: the queue is full, the target is being throttled by the advertised window |
| `push_gap_max` in the seconds, `residence_max` < 200 ms, `fill_max` high but `fill_now` 0 on every sample, `push_fail` 0 | **pacing**, not congestion: the burst fills the queue and drains before the next sample; the device is holding the target back with the TCP window it advertises (`free chunks x 200`, floored at 244 B) |
| `budget_hit` ≈ `pump_calls`, `chunks/pass` ≈ 4 | the pump **budget** (4 chunks per TMOS pass) is pacing the tunnel |
| `pump_empty` ≈ `pump_calls` while `chunks_out` grows | pump passes are cheap no-ops; the work is arriving elsewhere |

`chunks_out / pump_calls` is reported as `chunks/pass` by the tool: 1.0 means
the pump is re-armed after every single chunk (a notification per pass), 4.0
means it is hitting its budget.

Pairs with the existing counters: `0x33/0x11` for the tunnel/TCP state
(`g_dbg_tcp_fwd_ok`, `g_dbg_tcp_fwd_fail`, notify ok/fail) and `0x33/0x13` for
the NCM side (`poll_skipped`, `hq_overflow`, `small_used`).

## Measured on the bench board

`keymod-plus-beta`, image `c5fb6d09…c32d9c`, 16 KiB pulled from the target
(`192.168.20.2:47901`) through the BLE tunnel, sampler sharing the tunnel
connection at 0.5 s. Three runs: **1.03 / 1.05 / 1.00 KiB/s**, all 16 384 B
delivered. The numbers below are one run (`0x16` final + `0x13` before/after).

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

Control experiment: the same 16 KiB pulled straight over NCM (no BLE) takes
**0.040 s (375 KiB/s)** in 1448-B segments, so the target and the NCM path are
fine. Therefore the ~5 s silence is the device *not asking for more*, not the
target refusing to send: the transfer is paced by the TCP window the device
advertises (`free_chunks * 200`, floored at 244 B), which collapses while a
burst occupies the TX queue, and reopens either through the pump's window
update (`g_tcp_win_update_conn`) or when the target's own RTO/persist timer
fires. `0x19` (below) is the frame that measures that valve directly.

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
