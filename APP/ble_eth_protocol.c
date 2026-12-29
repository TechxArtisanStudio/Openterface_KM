/********************************** (C) COPYRIGHT *******************************
 * File Name          : ble_eth_protocol.c
 * Author             : Openterface Team
 * Version            : V1.0.0
 * Date               : 2026/05/21
 * Description        : BLE-to-Ethernet tunneling protocol implementation.
 *********************************************************************************
 * Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
 * Attention: This software (modified or not) and binary are used for
 * microcontroller manufactured by Nanjing Qinheng Microelectronics.
 *******************************************************************************/

#include "include/hid_launcher.h"
#include "include/ble_eth_protocol.h"
#include "include/mac_uid.h"
#include "include/default_target_config.h"
#include "include/ecm_ip_config.h"
#include "include/ecm_bridge.h"
#include "include/peripheral.h"
#include "ch32v20x_usbfs_device.h"
#include <string.h>
#include "debug.h"
#include "include/pwm_led.h"
#include "include/km_ring.h"
#include "include/ncm_bridge.h"   /* NCM_Bridge_Poll: upload backpressure (no-op on ECM builds) */

volatile uint32_t g_dbg_min_sp = 0x20010000u;
volatile uint32_t g_dbg_min_sp_usb = 0x20010000u;
#if USB_WORK_MODE_BRIDGE_TUNNEL

/* LED diagnostic patterns for BLE-Eth tunnel debugging */
#define LED_DIAG_CONNECT_RX      90   /* CONNECT received from BLE */
#define LED_DIAG_SYN_SENT        91   /* TCP SYN sent to HOST */
#define LED_DIAG_SYN_ACK_RX      92   /* TCP SYN-ACK received from TARGET */
#define LED_DIAG_TIMEOUT         93   /* CONNECT timeout */

/* ======================== Internal State ================================= */

static ble_eth_parser_t     g_parser;
static ble_eth_conn_t       g_connections[BLE_ETH_MAX_CONNECTIONS];
static ble_eth_event_cb_t   g_event_cb;

/* TX queue: holds pre-built frames ready for BLE notification */
#define BLE_ETH_TX_QUEUE_DEPTH  16U
#define BLE_ETH_TX_CHUNK_SIZE   244U  /* one frame fits one notification (ATT MTU - 3) */
/* Slots the DATA_PUSH path must leave free for control replies (info,
 * disconnect); DATA ACKs have their own queue below. */
#define BLE_ETH_TX_ACK_RESERVE  2U

/* Full TCP segment we will send toward the target (1514 - 14 Eth - 20 IPv4
 * - 20 TCP). Advertised as an RFC 879 MSS option in the SYN: without it the
 * target falls back to the RFC 1122 default of 536 B, whose segments split
 * into 3 fragments of 235/235/66 B -- 179 B of payload per TX chunk instead of
 * the 209 B a 1460 B segment achieves, and a segment count the advertised
 * window cannot predict from its chunk budget. */
#define BLE_ETH_TCP_MSS         1460U

/* Segment size to assume for the *target's* direction before its SYN-ACK has
 * been parsed, and whenever that SYN-ACK carries no MSS option: RFC 1122
 * 4.2.2.6 requires 536 B. This is the upload side of the same bug the MSS
 * option fixed on the download side -- see BLE_Eth_SendDataToEth(). */
#define BLE_ETH_TCP_DEFAULT_MSS 536U

/* Once per segment at most, and only when the NCM endpoint is mid-transfer:
 * a 590 B frame occupies the endpoint for about one 1 ms USB frame, so 20 x
 * 0.5 ms covers any realistic backlog without stalling the BLE stack.
 *
 * On ECM the frame goes to a priority queue drained ahead of bulk traffic;
 * a stalled target endpoint can still leave a 1460 B frame (46 chunks of
 * 32 B) ahead of us, so allow 100 one-chunk polls paced at 100 us (10 ms)
 * instead of a 20-attempt loop that could only ever move 20 chunks. */
#define BLE_ETH_UPLINK_SEND_RETRIES  100U
#define BLE_ETH_UPLINK_RETRY_US      100U

/* TCP payload one fragment can carry: one frame (6 B header + 3 B fragment
 * header + data + 1 B checksum) has to fit a single 244 B notification. */
#define BLE_ETH_TX_FRAG_DATA    (BLE_ETH_TX_CHUNK_SIZE - BLE_ETH_FRAME_MIN_LEN - BLE_ETH_FRAG_HEADER_LEN)
/* Fragments a full MSS segment occupies: ceil(1460 / 235) = 7. */
#define BLE_ETH_TX_FRAGS_PER_MSS ((BLE_ETH_TCP_MSS + BLE_ETH_TX_FRAG_DATA - 1U) / BLE_ETH_TX_FRAG_DATA)

/* ACK queue: DATA ACKs bypass the data ring. Queued behind a DATA_PUSH
 * backlog, ACKs arrive too late and the host's flow window collapses, so the
 * TX pump drains this queue first (only at a frame boundary, so the host's
 * byte-stream parser never sees an ACK spliced into a data frame).
 */
#define BLE_ETH_ACK_FRAME_MAX    16U
#define BLE_ETH_ACK_QUEUE_DEPTH  16U
/* While more fragments of the same message are still expected, a success ACK
 * is held for up to this long so later fragments can merge into it (their
 * expected_seq supersedes it). The controller sends roughly one notification
 * per connection event, so one ACK per message instead of one per fragment
 * frees most of the return path for data. The hold is released immediately
 * when the message completes, and expires after the deadline for hosts that
 * use a window smaller than a whole message. */
#define BLE_ETH_ACK_HOLD_MS      100U
/* Pump polls while no new fragment arrived before a held ACK is released
 * anyway (BLE_ETH_ACK_HOLD_POLL_TICKS in peripheral.c = 10 ms per poll).
 * 4 polls (~40 ms) covers the host's write pacing: BLE write-without-response
 * fragments arrive roughly one per connection event (~15-25 ms apart on
 * macOS), and each release costs the host a full round trip, so the
 * threshold must sit above the pipelined inter-fragment gap. */
#define BLE_ETH_ACK_IDLE_RELEASE_POLLS 4U

#define BLE_ETH_SYN_RETRY_TICKS 10U
#define BLE_ETH_SYN_MAX_RETRIES 5U

/* A ping cannot afford the 50-second ARP/SYN budget the connect path uses, and
 * its 1-second echo cadence doubles as the per-echo reply deadline. */
#define BLE_ETH_ICMP_ARP_RETRY_TICKS 2U
#define BLE_ETH_ICMP_ARP_MAX_RETRIES  4U

typedef struct {
    uint8_t  data[BLE_ETH_TX_CHUNK_SIZE];
    uint16_t len;
    /* Publish flag for the slot-reservation producer (BLE_Eth_PushTargetData):
     * the slot index is reserved and counted under txq_lock, but the frame is
     * built into the slot afterwards with interrupts enabled and only becomes
     * visible to the consumer once data+len are stored. */
    volatile uint8_t ready;
} ble_eth_tx_chunk_t;

typedef struct {
    ble_eth_tx_chunk_t chunks[BLE_ETH_TX_QUEUE_DEPTH];
    volatile uint8_t   rd;
    volatile uint8_t   wr;
    volatile uint8_t   count;
} ble_eth_tx_queue_t;

static ble_eth_tx_queue_t  g_tx_queue;
/* When the head TX chunk has been partially consumed (because the BLE notify
 * length is smaller than a full framed packet), we must not insert new frames
 * ahead of it. Doing so would interleave bytes from different protocol frames
 * and corrupt the stream seen by the host parser.
 */
static bool g_tx_head_partial;

typedef struct {
    uint8_t data[BLE_ETH_ACK_FRAME_MAX];
    uint8_t len;
} ble_eth_ack_chunk_t;

typedef struct {
    ble_eth_ack_chunk_t chunks[BLE_ETH_ACK_QUEUE_DEPTH];
    volatile uint8_t    rd;
    volatile uint8_t    wr;
    volatile uint8_t    count;
} ble_eth_ack_queue_t;

static ble_eth_ack_queue_t g_ack_queue;
/* Set by BLE_Eth_GetNextTxChunk so the matching consume call knows which queue
 * the returned bytes came from. */
static bool g_ack_get_pending;

/* Delayed-ACK state: see BLE_ETH_ACK_HOLD_MS. deadline_ms == 0 means armed but
 * not yet started; BLE_Eth_PumpTick() starts the clock on its first poll.
 *
 * Idle release: a held ACK must not wait the full hold when the host cannot
 * send more fragments. A stop-and-wait (or window-2) host withholds the next
 * fragment until it sees the ACK, so "reassembly still in progress" never
 * becomes false on its own and a plain 100 ms hold would add the full hold
 * time to EVERY fragment (~5x latency on a 7-fragment message). PumpTick
 * therefore releases the hold once no new fragment has arrived for
 * BLE_ETH_ACK_IDLE_RELEASE_POLLS polls. Pipelined hosts keep fragments
 * arriving roughly once per connection event (~15 ms), below the idle
 * threshold, so their merging still works. */
static bool     g_ack_hold_active;
static uint32_t g_ack_hold_deadline_ms;
static uint8_t  g_ack_idle_polls;
/* Monotonic count of ACK pushes (merges included: a collapse overwrites the
 * queued tail without growing g_ack_queue.count, so the queue length cannot
 * signal "a new fragment just arrived" -- only this counter can). */
static uint16_t g_ack_push_total;
static uint16_t g_ack_push_snapshot;

/* WCH __disable_irq()/__enable_irq() act on CSR 0x800 bit 3 (MIE), not on
 * mstatus. Return the previous MIE so a critical section entered from an ISR
 * does not re-enable interrupts on exit. */
static inline uint32_t txq_lock(void)
{
    uint32_t csr;
    __asm volatile ("csrr %0, 0x800" : "=r"(csr));
    __disable_irq();
    return (csr >> 3) & 0x1u;
}

static inline void txq_unlock(uint32_t state)
{
    if (state) {
        __enable_irq();
    }
}

/* Reassembly buffer (one at a time, since BLE is single-connection) */
static ble_eth_reassembly_t g_reassembly;
static ble_eth_reliability_stats_t g_reliability_stats;

/* Debug counters exposed via the 0x33/0x10 diagnostics frame. */
volatile uint16_t g_dbg_tx_push_ok;
volatile uint16_t g_dbg_tx_push_drop;
volatile uint16_t g_dbg_push_front_fallback;
volatile uint16_t g_dbg_frames_parsed;
volatile uint16_t g_dbg_cmd_ping;
volatile uint16_t g_dbg_pong_queued;
/* RX-side debug: write-callback invocations and bytes into BLE_Eth_Parse. */
volatile uint16_t g_dbg_rx_evt_count;
volatile uint16_t g_dbg_rx_bytes;

/* TCP RX-path counters (0x33/0x11 tail): localize TUN-1-style stalls.
 * no_match     - target TCP frame whose 4-tuple matched no active connection
 * half_local   - no_match, but dst_port equals some active local_port
 * half_remote  - no_match, but remote_ip+remote_port match an active conn
 * seq_mism     - matched conn but remote_seq != local_ack (dup-ACK path)
 * fwd_fail     - matched, in-sequence, but PushTargetData() failed
 * fwd_ok       - payload actually queued toward BLE
 * synack(_dup) - SYN+ACK handshake completions (dup = on an ESTABLISHED conn)
 * rst_rx       - RST frames from the target
 */
volatile uint16_t g_dbg_tcp_no_match;
volatile uint16_t g_dbg_tcp_half_local;
volatile uint16_t g_dbg_tcp_half_remote;
volatile uint16_t g_dbg_tcp_seq_mism;
volatile uint16_t g_dbg_tcp_fwd_fail;
volatile uint16_t g_dbg_tcp_fwd_ok;
volatile uint16_t g_dbg_tcp_synack;
volatile uint16_t g_dbg_tcp_synack_dup;
volatile uint16_t g_dbg_tcp_rst_rx;

/* Upload direction (host -> target). The NCM bridge refuses a frame while the
 * previous EP7 transfer is still in flight; treating that as fatal drops the
 * segment without advancing local_seq, so the peer never sees a gap and cannot
 * ask for it. These count how often that window was waited out, and how often
 * the wait ran out anyway. */
volatile uint16_t g_dbg_uplink_retry;
volatile uint16_t g_dbg_uplink_drop;

/* Download flow control: the target may only have as many bytes in flight
 * as the BLE TX queue can absorb, otherwise PushTargetData() fails, the
 * target sees a dup-ACK, and the lost segment is retransmitted only after
 * the RTO (300 ms+ on Windows). We advertise a receive window that tracks
 * the free TX queue space instead of a fixed 0xFFFF, and queue a pure
 * window-update ACK here when a throttle happened, so a target that has
 * gone quiet learns about the drained queue from PumpTick instead of its
 * own RTO timer. -1 = no update pending. */
volatile int8_t g_tcp_win_update_conn = -1;
volatile uint16_t g_dbg_tcp_win_update;

/* Notify pump counters, defined in peripheral.c */
extern volatile uint16_t g_ble_notify_ok_cum;
extern volatile uint16_t g_ble_notify_fail_cum;
/* Passes that stopped at BLE_ETH_TX_CHUNKS_PER_PASS with work left. A high
 * count means the sink is capped by the pump budget rather than by the link. */
extern volatile uint16_t g_ble_tx_budget_hit;

/* ---------------- BLE TX timing instrumentation (0x33/0x16, 0x33/0x17) ----
 *
 * The download direction (target -> device -> BLE notification) has two
 * candidate bottlenecks that look identical from the host:
 *
 *   source: the NCM path hands us a TCP segment only when the target's
 *           window allows it, so data may arrive in bursts.
 *   sink:   the notify pump is capped at BLE_ETH_TX_CHUNKS_PER_PASS chunks
 *           per TMOS pass and can be refused by the BLE TX pool.
 *
 * These counters separate them. Everything is stored as a *difference*
 * between two events, so no timestamp is ever printed or serialised:
 *
 *   push_gap   - ms between two consecutive PushTargetData() calls. A
 *                tail-heavy histogram with a multi-second max means the
 *                source is starved (data arrives in bursts).
 *   residence  - ms from enqueue to the chunk being fully notified. Stays
 *                small under source starvation, grows when the sink is the
 *                limit.
 *   ship_gap   - ms between two successful notifications, i.e. exactly what
 *                the host sees between packets.
 *
 * The scalars are exact modulo 32-bit wrap; the histograms are 12 saturating
 * u8 buckets, sized for a short sample (tens of KiB), not for an 8 MiB run.
 * Read them with 0x33/0x16 (scalars) and 0x33/0x17 (histograms); 0x33/0x18
 * zeroes them. All three travel over the existing CH9329 dispatcher, so they
 * work over USB and over the BLE control channel without a UART. */

#define BLE_ETH_TXSTAT_BUCKETS   12U
#define BLE_ETH_TXSTAT_CONTROL   0xFFFFFFFFu  /* slot holds a control frame */

static const uint16_t k_txstat_edges[BLE_ETH_TXSTAT_BUCKETS - 1U] = {
    1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024
};

typedef struct {
    volatile uint16_t pump_calls;
    volatile uint16_t pump_empty;
    volatile uint16_t push_calls;
    volatile uint16_t push_fail;
    volatile uint16_t chunks_out;
    volatile uint16_t push_gap_max_ms;
    volatile uint16_t residence_max_ms;
    volatile uint16_t ship_gap_max_ms;
    volatile uint32_t residence_sum_ms;
    volatile uint32_t last_push_ms;
    volatile uint32_t last_ship_ms;
    volatile uint8_t  fill_max;
    volatile uint8_t  have_push;
    volatile uint8_t  have_ship;
    uint8_t hist_push[BLE_ETH_TXSTAT_BUCKETS];
    uint8_t hist_res[BLE_ETH_TXSTAT_BUCKETS];
    uint8_t hist_ship[BLE_ETH_TXSTAT_BUCKETS];
} ble_eth_txstats_t;

static ble_eth_txstats_t g_txstats;
/* Enqueue timestamp per TX queue slot, indexed like g_tx_queue.chunks[].
 * BLE_ETH_TXSTAT_CONTROL marks a slot filled with a control frame, which is
 * excluded from the data-path statistics. */
static uint32_t g_tx_enq_ms[BLE_ETH_TX_QUEUE_DEPTH];

#ifdef ENABLE_BLE
/* Same symbol peripheral.c calls; TMOS ticks are 625 us, so ms = ticks*5/8.
 * The 64-bit intermediate keeps a 32-bit ticks*5 (wrap every ~6.4 days) from
 * producing one bogus multi-day gap. */
extern uint32_t TMOS_GetSystemClock(void);
static inline uint32_t txstat_now_ms(void)
{
    return (uint32_t)((uint64_t)TMOS_GetSystemClock() * 625U / 1000U);
}
#else
static inline uint32_t txstat_now_ms(void)
{
    return 0;
}
#endif

static inline uint8_t txstat_bucket(uint32_t ms)
{
    for (uint8_t i = 0; i < (uint8_t)(BLE_ETH_TXSTAT_BUCKETS - 1U); i++) {
        if (ms < k_txstat_edges[i]) return i;
    }
    return (uint8_t)(BLE_ETH_TXSTAT_BUCKETS - 1U);
}

static inline void txstat_hist_inc(uint8_t *hist, uint32_t ms)
{
    uint8_t b = txstat_bucket(ms);
    if (hist[b] < 255U) hist[b]++;   /* saturate: u8 is a shape, not a total */
}

static void txstat_note_push(uint32_t now)
{
    if (g_txstats.have_push) {
        uint32_t gap = now - g_txstats.last_push_ms;
        uint16_t gap16 = (gap > 0xFFFFu) ? 0xFFFFu : (uint16_t)gap;
        txstat_hist_inc(g_txstats.hist_push, gap);
        if (gap16 > g_txstats.push_gap_max_ms) g_txstats.push_gap_max_ms = gap16;
    }
    g_txstats.have_push = 1U;
    g_txstats.last_push_ms = now;
    g_txstats.push_calls++;
}

/* Called once per fully transmitted data chunk with its enqueue timestamp. */
static void txstat_note_ship(uint32_t enq_ms)
{
    if (enq_ms == BLE_ETH_TXSTAT_CONTROL) return;  /* control frame, not data */

    uint32_t now = txstat_now_ms();
    uint32_t res = now - enq_ms;
    uint16_t res16 = (res > 0xFFFFu) ? 0xFFFFu : (uint16_t)res;

    txstat_hist_inc(g_txstats.hist_res, res);
    if (res16 > g_txstats.residence_max_ms) g_txstats.residence_max_ms = res16;
    g_txstats.residence_sum_ms += res;
    g_txstats.chunks_out++;

    if (g_txstats.have_ship) {
        uint32_t gap = now - g_txstats.last_ship_ms;
        uint16_t gap16 = (gap > 0xFFFFu) ? 0xFFFFu : (uint16_t)gap;
        txstat_hist_inc(g_txstats.hist_ship, gap);
        if (gap16 > g_txstats.ship_gap_max_ms) g_txstats.ship_gap_max_ms = gap16;
    }
    g_txstats.have_ship = 1U;
    g_txstats.last_ship_ms = now;
}

/* Occupancy snapshot at the top of every pump pass. */
static void txstat_note_pump(void)
{
    uint8_t q = g_tx_queue.count;

    g_txstats.pump_calls++;
    if (q > g_txstats.fill_max) g_txstats.fill_max = q;
    if (q == 0 && g_ack_queue.count == 0) g_txstats.pump_empty++;
}

/* ---------------- TCP window instrumentation (0x33/0x19) ------------------
 *
 * The TX counters say whether the queue is backed up; they cannot say why the
 * target is slow to hand over the next segment. The answer is the receive
 * window the device advertises on every segment it sends: it is derived from
 * the *instantaneous* free TX chunks (win_for_free_chunks(): one segment's
 * worth of chunks per segment, 235 B per leftover chunk, where "one segment"
 * is the MSS the target advertised), so a burst that fills the queue collapses
 * the window and the target may then only keep one small segment in flight.
 * Nothing is lost and no push fails -- the transfer is paced.
 *
 * win_*       - last / min / max advertised window, and the sum for an average
 * adverts     - segments sent to the target (each one carries a window)
 * pure_acks   - of those, ACK-only segments: the window refresh rate the
 *               target actually sees
 * lt_mss      - adverts advertising less than one full segment (the peer's
 *               MSS, not our 1460): from that moment the target cannot send a
 *               full segment
 * floor_hits  - adverts left with no free chunk at all (zero window)
 * throttled   - time spent with win < MSS, total and longest span
 * free_*      - free chunks at the last advert / minimum seen
 *
 * The throttle spans need a clock; they are timed in TMOS ticks (1600 Hz) and
 * converted to ms only at the two transitions, so the hot path (every segment
 * sent to the target) costs no 64-bit divide. */

typedef struct {
    volatile uint16_t adverts;
    volatile uint16_t pure_acks;
    volatile uint16_t lt_mss;
    volatile uint16_t floor_hits;
    volatile uint16_t win_now;
    volatile uint16_t win_min;
    volatile uint16_t win_max;
    volatile uint16_t thr_max_ms;
    volatile uint32_t thr_sum_ms;
    volatile uint32_t win_sum;
    volatile uint32_t thr_start_tick;
    volatile uint8_t  free_now;
    volatile uint8_t  free_min;
    volatile uint8_t  throttled;
    volatile uint8_t  have_sample;
} ble_eth_winstats_t;

static ble_eth_winstats_t g_winstats;

#ifdef ENABLE_BLE
static inline uint32_t wins_now_tick(void)
{
    return TMOS_GetSystemClock();
}
#else
static inline uint32_t wins_now_tick(void)
{
    return 0;
}
#endif

static inline uint32_t wins_ticks_to_ms(uint32_t ticks)
{
    return (uint32_t)((uint64_t)ticks * 625U / 1000U);
}

/* One advertised window. Runs inside send_tcp_frame's txq_lock section, so it
 * must not take the lock again and must stay cheap. `seg` is the segment size
 * the window was priced at, i.e. what "less than one full segment" means for
 * these counters. */
static void wins_note_advert(uint16_t win, uint16_t free_chunks,
                             uint8_t tcp_flags, uint16_t payload_len,
                             uint16_t seg)
{
    g_winstats.adverts++;
    if (payload_len == 0 && (tcp_flags & 0x10u)) g_winstats.pure_acks++;
    if (!g_winstats.have_sample) {
        g_winstats.win_min = win;
        g_winstats.free_min = (uint8_t)free_chunks;
        g_winstats.have_sample = 1U;
    }
    g_winstats.win_now = win;
    if (win < g_winstats.win_min) g_winstats.win_min = win;
    if (win > g_winstats.win_max) g_winstats.win_max = win;
    g_winstats.win_sum += win;
    if (free_chunks < g_winstats.free_min) g_winstats.free_min = (uint8_t)free_chunks;
    g_winstats.free_now = (uint8_t)free_chunks;
    if (win < seg) g_winstats.lt_mss++;
    if (free_chunks == 0) g_winstats.floor_hits++;

    if (win < seg) {
        if (!g_winstats.throttled) {
            g_winstats.throttled = 1U;
            g_winstats.thr_start_tick = wins_now_tick();
        }
    } else if (g_winstats.throttled) {
        uint32_t span = wins_ticks_to_ms(wins_now_tick() - g_winstats.thr_start_tick);
        uint16_t span16 = (span > 0xFFFFu) ? 0xFFFFu : (uint16_t)span;
        g_winstats.throttled = 0U;
        g_winstats.thr_sum_ms += span;
        if (span16 > g_winstats.thr_max_ms) g_winstats.thr_max_ms = span16;
    }
}

typedef struct {
    bool    valid;
    uint8_t conn_id;
    uint8_t seq;
    uint8_t expected_seq;
} ble_eth_last_data_ack_t;

static ble_eth_last_data_ack_t g_last_data_ack;

static uint8_t compute_rx_window(void)
{
    /* Advertise a conservative in-flight fragment window based on:
     *  - reassembly buffer remaining (receiver-side storage)
     *  - TX queue headroom (so ACK frames themselves don't overflow the notify queue)
     *
     * Notes:
     *  - Protocol defines rx_window as 1..15.
     *  - Capacity is computed from the fragment size the host is actually
     *    sending (observed per message); worst case 246 B of data, 6 fit in
     *    the 1664 B reassembly buffer, the 180 B host chunks fit 9. The
     *    7 x 235 sizing mentioned elsewhere refers to the device->host
     *    direction, where PushTargetData fragments at 235 B.
     */
    /* Fragment size actually observed for the current message (data bytes
     * per landed fragment); before the first fragment lands assume the
     * worst case (max-size fragments). */
    uint16_t frag_sz = BLE_ETH_MAX_PAYLOAD_LEN - BLE_ETH_FRAG_HEADER_LEN;
    if (g_reassembly.in_progress && g_reassembly.next_seq > 0) {
        frag_sz = (uint16_t)(g_reassembly.received_len / g_reassembly.next_seq);
        if (frag_sz < 1U) frag_sz = 1U;
    }

    uint8_t window_by_buf = (uint8_t)(sizeof(g_reassembly.data) / frag_sz);
    if (window_by_buf < 1U) window_by_buf = 1U;

    if (g_reassembly.in_progress && g_reassembly.total_frags > g_reassembly.next_seq) {
        /* While fragments of the current message are outstanding, the
         * remaining buffer space is the capacity. This is deliberately NOT
         * clamped to the remaining fragment count of the current message:
         * that number means nothing between messages and windowed hosts
         * store the reported window as their in-flight cap, so tail ACKs
         * reporting "1 more fragment fits" pinned them back to
         * stop-and-wait. When the final fragment lands the buffer is
         * released at dispatch and the full window returns automatically. */
        uint16_t remaining_bytes = (uint16_t)(sizeof(g_reassembly.data) - g_reassembly.received_len);
        uint8_t remaining_by_buf = (uint8_t)(remaining_bytes / frag_sz);
        if (remaining_by_buf < 1U) remaining_by_buf = 1U;

        window_by_buf = remaining_by_buf;
    }

    /* Ensure ACK frames have room in their own queue; that queue is drained
     * ahead of DATA_PUSH traffic, so its occupancy (not the data backlog)
     * decides whether an acknowledgement can still be generated.
     */
    uint8_t headroom = BLE_ETH_ACK_QUEUE_DEPTH;
    if (g_ack_queue.count < BLE_ETH_ACK_QUEUE_DEPTH) {
        headroom = (uint8_t)(BLE_ETH_ACK_QUEUE_DEPTH - g_ack_queue.count);
    } else {
        headroom = 1U;
    }

    uint8_t window = window_by_buf;
    if (headroom < window) window = headroom;
    if (window < 1U) window = 1U;
    if (window > 15U) window = 15U;
    return window;
}

/* Callback for sending complete Ethernet frames to ECM bridge.
   Set by peripheral.c via BLE_Eth_SetEcmtxCb(). */
static ble_eth_ecm_tx_cb_t g_ecm_tx_cb;

/* Firmware-side peer identity on the target CDC ECM link. Same role as
 * ECM_TARGET_DEV_MAC in ecm_bridge.c (both are MAC_TARGET_PEER) and different
 * from the target descriptor MAC that the Target OS adopts as its own
 * interface MAC — otherwise the OS drops our ARP/TCP frames as self-MAC and
 * the tunnel never resolves.  Both addresses are UID-derived (mac_uid.h). */
#define g_dev_mac   MAC_TARGET_PEER
#define g_host_mac  MAC_HOST_NIC

/* Source IP used for tunneled TCP frames and ARP requests. Must match the
 * bridge's target-side IP, otherwise the target PC drops the packets. */
static uint8_t g_dev_ip[4] = { 192, 168, 20, 5 };

/* Learned host MAC from incoming frames (overrides hardcoded g_host_mac) */
static uint8_t g_host_mac_learned[6];
static bool g_host_mac_valid = false;
static uint16_t g_next_local_port = 50000U;
static uint32_t g_next_initial_seq = 0x12345678U;
static bool g_tcp_alloc_seeded = false;
/* Distinguishes concurrent ping requests so a late echo reply from an earlier
 * one cannot be credited to the next request. */
static uint16_t g_next_icmp_ident = 1U;
extern volatile uint32_t systick_ms;

/* Scratch buffers for building one TCP segment. send_tcp_frame() runs in the
 * TMOS/BLE task (SYN/DATA) and also from the USBFS ISR (ACK/RST on target
 * data). Each context owns its buffer so the frame can be built and its
 * checksums computed with interrupts enabled: a 1514-byte segment used to
 * take ~300 us inside txq_lock(), and those interrupt-blackout windows could
 * swallow a BLE connection-event anchor (LL Instant Passed / MIC failure).
 * The ISR context only ever emits header-only control frames (<= 58 bytes). */
static uint8_t g_tcp_tx_frame[1514];      /* TMOS task / main loop */
static uint8_t g_tcp_tx_frame_isr[128];   /* USBFS ISR target-frame path */
/* Frames dropped because the ECM bridge queue rejected them. */
static uint32_t g_eth_tx_fail;

void BLE_Eth_SetEcmtxCb(ble_eth_ecm_tx_cb_t cb)
{
    g_ecm_tx_cb = cb;
}

void BLE_Eth_LearnHostMac(const uint8_t *mac)
{
    if (mac && !g_host_mac_valid) {
        memcpy(g_host_mac_learned, mac, 6);
        g_host_mac_valid = true;
    }
}

/* ======================== Helpers ======================================== */

static uint8_t calc_checksum(const uint8_t *data, uint16_t len)
{
    uint8_t sum = 0;
    for (uint16_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return sum;
}

static uint16_t alloc_local_port(void)
{
    if (!g_tcp_alloc_seeded) {
        uint16_t offset = (uint16_t)(systick_ms % 9000U);
        g_next_local_port = (uint16_t)(50000U + offset);
        g_next_initial_seq ^= ((uint32_t)systick_ms << 8);
        g_tcp_alloc_seeded = true;
    }

    uint16_t port = g_next_local_port;
    g_next_local_port = (uint16_t)(g_next_local_port + 17U);
    if (g_next_local_port > 60999U) {
        g_next_local_port = 50000U;
    }
    return port;
}

static uint32_t alloc_initial_seq(void)
{
    uint32_t seq = g_next_initial_seq;
    g_next_initial_seq += 0x01010101U;
    return seq;
}

static uint16_t build_frame(uint8_t *buf, uint8_t addr, uint8_t cmd,
                            const uint8_t *payload, uint16_t plen)
{
    uint16_t off = 0;

    buf[off++] = BLE_ETH_FRAME_HEAD1;
    buf[off++] = BLE_ETH_FRAME_HEAD2;
    buf[off++] = addr;
    buf[off++] = cmd;
    buf[off++] = (uint8_t)plen;

    if (payload && plen > 0) {
        memcpy(&buf[off], payload, plen);
        off += plen;
    }

    /* Compute over the bytes written so far before advancing off. Writing
     * buf[off++] = calc_checksum(buf, off) leaves the increment and the read of
     * off unsequenced (undefined behaviour); the compiler could sum off+1 bytes
     * and bake an uninitialized byte into the checksum. That was masked while
     * every queued frame also ran normalize_frame_checksum, but the DATA ACK
     * path queues straight from this buffer, so it must be correct here. */
    {
        uint8_t checksum = calc_checksum(buf, off);
        buf[off++] = checksum;
    }
    return off;
}

static void normalize_frame_checksum(uint8_t *data, uint16_t len)
{
    if (!data || len < BLE_ETH_FRAME_MIN_LEN) return;
    if (data[0] != BLE_ETH_FRAME_HEAD1 || data[1] != BLE_ETH_FRAME_HEAD2) return;

    uint16_t expected_len = (uint16_t)data[4] + BLE_ETH_FRAME_MIN_LEN;
    if (expected_len != len) return;

    data[len - 1] = calc_checksum(data, (uint16_t)(len - 1));
}

static void tx_queue_clear(void)
{
    uint32_t irq = txq_lock();
    g_tx_queue.rd = 0;
    g_tx_queue.wr = 0;
    g_tx_queue.count = 0;
    for (uint8_t s = 0; s < BLE_ETH_TX_QUEUE_DEPTH; s++) {
        g_tx_queue.chunks[s].ready = 0;
    }
    g_tx_head_partial = false;
    g_ack_queue.rd = 0;
    g_ack_queue.wr = 0;
    g_ack_queue.count = 0;
    g_ack_get_pending = false;
    /* A hold left armed with an empty ACK queue cannot deadlock (AckHeld()
     * requires count > 0 and PumpTick releases when reassembly is idle), but
     * clearing it here keeps the reset paths and the 0x11 diagnostics honest. */
    g_ack_hold_active = false;
    g_ack_hold_deadline_ms = 0;
    g_ack_idle_polls = 0;
    g_ack_push_snapshot = g_ack_push_total;
    g_tcp_win_update_conn = -1;
    txq_unlock(irq);
}

static bool ack_queue_push(const uint8_t *data, uint8_t len)
{
    if (len == 0 || len > BLE_ETH_ACK_FRAME_MAX) return false;

    uint32_t irq = txq_lock();

    if (g_ack_queue.count >= BLE_ETH_ACK_QUEUE_DEPTH) {
        /* Safe to drop: ACKs are cumulative, so the next one re-reports all
         * progress. The queue only overflows if the pump is not running. */
        g_reliability_stats.tx_ack_queue_drop++;
        txq_unlock(irq);
        return false;
    }

    /* A newer success ACK supersedes an older success ACK for the same
     * connection that is still waiting for the pump. The metadata is
     * cumulative (expected_seq advances), so collapsing a burst of
     * per-fragment ACKs into one notification loses no information and
     * avoids paying a notify round trip per fragment, which dominates the
     * send time of a pipelined message. Error ACKs are left queued: their
     * expected_seq marks the fragment the host has to retransmit.
     * expected_seq restarts per message, so require it not to go backwards;
     * a frame from a restarted message must not overwrite the final ACK of
     * the aborted one. */
    if (g_ack_queue.count > 0 && len >= 9) {
        uint8_t tail = (g_ack_queue.wr == 0) ? (uint8_t)(BLE_ETH_ACK_QUEUE_DEPTH - 1U)
                                             : (uint8_t)(g_ack_queue.wr - 1U);
        ble_eth_ack_chunk_t *prev = &g_ack_queue.chunks[tail];

        if (len == prev->len &&
            data[2] == prev->data[2] &&                    /* addr */
            data[3] == BLE_ETH_CMD_DATA_RESP &&
            data[5] == BLE_ETH_STATUS_SUCCESS &&
            prev->data[3] == BLE_ETH_CMD_DATA_RESP &&
            prev->data[5] == BLE_ETH_STATUS_SUCCESS &&
            data[6] == prev->data[6] &&                    /* conn_id */
            data[8] >= prev->data[8] &&                    /* expected_seq */
            !(g_ack_get_pending && g_ack_queue.rd == tail)) {
            memcpy(prev->data, data, len);
            txq_unlock(irq);
            return true;
        }
    }

    memcpy(g_ack_queue.chunks[g_ack_queue.wr].data, data, len);
    g_ack_queue.chunks[g_ack_queue.wr].len = len;
    g_ack_queue.wr++;
    if (g_ack_queue.wr >= BLE_ETH_ACK_QUEUE_DEPTH) g_ack_queue.wr = 0;
    g_ack_queue.count++;

    txq_unlock(irq);
    return true;
}

static bool tx_queue_push(const uint8_t *data, uint16_t len)
{
    if (len == 0) return true;

    uint32_t irq = txq_lock();

    /* Enqueue must be all-or-nothing to avoid truncating framed payloads. */
    uint16_t needed_chunks = (uint16_t)((len + BLE_ETH_TX_CHUNK_SIZE - 1U) / BLE_ETH_TX_CHUNK_SIZE);
    if ((uint16_t)(g_tx_queue.count + needed_chunks) > BLE_ETH_TX_QUEUE_DEPTH) {
        g_reliability_stats.tx_queue_full_drop++;
        g_dbg_tx_push_drop++;
        txq_unlock(irq);
        return false;
    }

    uint16_t offset = 0;
    while (offset < len) {
        uint16_t copy_len = (uint16_t)(len - offset);
        if (copy_len > BLE_ETH_TX_CHUNK_SIZE) copy_len = BLE_ETH_TX_CHUNK_SIZE;

        memcpy(g_tx_queue.chunks[g_tx_queue.wr].data, data + offset, copy_len);
        normalize_frame_checksum(g_tx_queue.chunks[g_tx_queue.wr].data, copy_len);
        g_tx_queue.chunks[g_tx_queue.wr].len = copy_len;
        g_tx_enq_ms[g_tx_queue.wr] = BLE_ETH_TXSTAT_CONTROL;
        g_tx_queue.chunks[g_tx_queue.wr].ready = 1;

        g_tx_queue.wr++;
        if (g_tx_queue.wr >= BLE_ETH_TX_QUEUE_DEPTH) g_tx_queue.wr = 0;
        g_tx_queue.count++;

        offset = (uint16_t)(offset + copy_len);
    }

    g_dbg_tx_push_ok++;
    txq_unlock(irq);

    return true;
}

static bool tx_queue_push_front(const uint8_t *data, uint16_t len)
{
    if (len == 0) return true;
    if (len > BLE_ETH_TX_CHUNK_SIZE) {
        /* Should not happen under protocol limits; fall back to normal push. */
        g_dbg_push_front_fallback++;
        return tx_queue_push(data, len);
    }

    uint32_t irq = txq_lock();

    if (g_tx_queue.count >= BLE_ETH_TX_QUEUE_DEPTH) {
        g_reliability_stats.tx_queue_full_drop++;
        txq_unlock(irq);
        return false;
    }

    if (g_tx_head_partial) {
        /* We are mid-frame: do not preempt, enqueue at tail instead.
         * This preserves frame byte ordering (no interleaving).
         */
        memcpy(g_tx_queue.chunks[g_tx_queue.wr].data, data, len);
        normalize_frame_checksum(g_tx_queue.chunks[g_tx_queue.wr].data, len);
        g_tx_queue.chunks[g_tx_queue.wr].len = len;
        g_tx_enq_ms[g_tx_queue.wr] = BLE_ETH_TXSTAT_CONTROL;
        g_tx_queue.chunks[g_tx_queue.wr].ready = 1;
        g_tx_queue.wr++;
        if (g_tx_queue.wr >= BLE_ETH_TX_QUEUE_DEPTH) g_tx_queue.wr = 0;
        g_tx_queue.count++;
    } else {
        /* Insert one chunk before current rd (priority). */
        if (g_tx_queue.rd == 0) {
            g_tx_queue.rd = (uint8_t)(BLE_ETH_TX_QUEUE_DEPTH - 1U);
        } else {
            g_tx_queue.rd--;
        }

        memcpy(g_tx_queue.chunks[g_tx_queue.rd].data, data, len);
        normalize_frame_checksum(g_tx_queue.chunks[g_tx_queue.rd].data, len);
        g_tx_queue.chunks[g_tx_queue.rd].len = len;
        g_tx_enq_ms[g_tx_queue.rd] = BLE_ETH_TXSTAT_CONTROL;
        g_tx_queue.chunks[g_tx_queue.rd].ready = 1;
        g_tx_queue.count++;
    }

    txq_unlock(irq);
    return true;
}

static void reassembly_clear(void)
{
    g_reassembly.total_len = 0;
    g_reassembly.received_len = 0;
    g_reassembly.conn_id = BLE_ETH_INVALID_CONN_ID;
    g_reassembly.total_frags = 0;
    g_reassembly.next_seq = 0;
    g_reassembly.in_progress = false;
}

static void evt_frame_rx(const ble_eth_frame_t *frame)
{
    if (g_event_cb) {
        ble_eth_evt_t evt;
        evt.type = BLE_ETH_EVT_FRAME_RX;
        memcpy(&evt.info.frame, frame, sizeof(ble_eth_frame_t));
        g_event_cb(&evt);
    }
}

static void evt_data_ready(uint8_t conn_id, const uint8_t *data, uint16_t len)
{
    if (g_event_cb) {
        ble_eth_evt_t evt;
        evt.type = BLE_ETH_EVT_DATA_READY;
        evt.info.data.conn_id = conn_id;
        evt.info.data.data = (uint8_t *)data;
        evt.info.data.len = len;
        g_event_cb(&evt);
    }
}

static void evt_conn_opened(uint8_t conn_id, uint8_t status)
{
    if (g_event_cb) {
        ble_eth_evt_t evt;
        evt.type = BLE_ETH_EVT_CONN_OPENED;
        evt.info.conn.conn_id = conn_id;
        evt.info.conn.status = status;
        g_event_cb(&evt);
    }
}

static void evt_conn_closed(uint8_t conn_id, uint8_t status)
{
    if (g_event_cb) {
        ble_eth_evt_t evt;
        evt.type = BLE_ETH_EVT_CONN_CLOSED;
        evt.info.conn.conn_id = conn_id;
        evt.info.conn.status = status;
        g_event_cb(&evt);
    }
}

/* ======================== Frame Dispatch ================================ */

static uint8_t send_tcp_frame(uint8_t conn_id, uint16_t tcp_flags,
                              const uint8_t *payload, uint16_t payload_len);
static uint8_t send_tcp_syn(uint8_t conn_id);
static void send_arp_request(uint8_t conn_id);
static void queue_connect_response(uint8_t addr, uint8_t conn_id, uint8_t status);
static uint8_t send_icmp_echo(uint8_t conn_id);
static void finish_icmp_conn(uint8_t conn_id, uint8_t status);
static void queue_net_ping_response(uint8_t addr, uint8_t status, uint8_t sent,
                                    uint8_t recv, uint16_t avg_ms);
static bool handle_icmp_target_frame(const uint8_t *ip, const uint8_t *icmp,
                                     uint16_t icmp_len);
static uint16_t frame_get_be16(const uint8_t *p);

static void queue_data_ack(uint8_t addr, uint8_t status, uint8_t conn_id, uint8_t seq, uint8_t expected_seq)
{
    uint8_t rsp[BLE_ETH_DATA_ACK_WINDOW_PAYLOAD_LEN] = {
        status,
        conn_id,
        seq,
        expected_seq,
        compute_rx_window(),
    };
    uint8_t buf[16];
    uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_DATA_RESP, rsp, BLE_ETH_DATA_ACK_WINDOW_PAYLOAD_LEN);
    if (ack_queue_push(buf, (uint8_t)len)) {
        g_reliability_stats.tx_ack_sent++;
        g_ack_push_total++;

        if (status == BLE_ETH_STATUS_SUCCESS) {
            if (!g_ack_hold_active) {
                g_ack_hold_active = true;
                g_ack_hold_deadline_ms = 0;
            }
            g_ack_idle_polls = 0;
            g_ack_push_snapshot = g_ack_push_total;
        } else {
            /* An error ACK carries the fragment the host has to retransmit;
             * holding it would stall recovery for up to the full hold time. */
            g_ack_hold_active = false;
        }
    }
}

static void dispatch_frame(const ble_eth_frame_t *frame)
{
    uint8_t addr = frame->addr;
    uint8_t cmd = frame->cmd;

    g_dbg_frames_parsed++;

    /* Check if this is a response from device (cmd >= 0x80) -
     * these are normally handled by the host side, but on device
     * we may receive them for loopback testing. For now, handle
     * only host->device commands. */

    switch (cmd) {
    case BLE_ETH_CMD_CONNECT: {
        /* Parse connect payload */
        if (frame->payload_len < BLE_ETH_CONNECT_PAYLOAD_LEN) {
            uint8_t status = BLE_ETH_STATUS_PARAM_ERR;
            queue_connect_response(addr, BLE_ETH_INVALID_CONN_ID, status);
            evt_conn_opened(BLE_ETH_INVALID_CONN_ID, status);
            return;
        }

        const uint8_t *ip = frame->payload;
        uint16_t port = ((uint16_t)frame->payload[4] << 8) | frame->payload[5];

        uint8_t conn_id = BLE_Eth_AllocConnection(ip, port);
        uint8_t status = (conn_id != BLE_ETH_INVALID_CONN_ID)
                         ? BLE_ETH_STATUS_SUCCESS
                         : BLE_ETH_STATUS_CONN_FULL;

        if (status != BLE_ETH_STATUS_SUCCESS) {
            queue_connect_response(addr, BLE_ETH_INVALID_CONN_ID, status);
            evt_conn_opened(BLE_ETH_INVALID_CONN_ID, status);
            return;
        }

        /* Send TCP SYN immediately, but only report CONNECT success after
         * the target answers SYN+ACK. This keeps the local proxy from sending
         * SSH bytes before the firmware TCP state is established. */
        if (!g_host_mac_valid) {
            memcpy(g_host_mac_learned, g_host_mac, 6);
            g_host_mac_valid = true;
        }
        ble_eth_conn_t *c = &g_connections[conn_id];
        c->peer_addr = addr;
        c->syn_retries_left = BLE_ETH_SYN_MAX_RETRIES;
        /* Start in ARP_PENDING so we discover the target PC's actual MAC
         * before sending the SYN. The SYN will be sent after the ARP reply
         * arrives (in BLE_Eth_HandleArpReply) or via SYN retry timer. */
        c->tcp_state = BLE_ETH_TCP_ARP_PENDING;
        c->arp_timeout_ticks = BLE_ETH_SYN_RETRY_TICKS;

        PWM_LED_SetBrightness(LED_DIAG_SYN_SENT);  // LED pattern 91: ARP request sent
        send_arp_request(conn_id);
        break;
    }

    case BLE_ETH_CMD_DISCONNECT: {
        if (frame->payload_len < BLE_ETH_DISCONNECT_PAYLOAD_LEN) {
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_DISCONN_RESP,
                                       NULL, 0);
            tx_queue_push_front(buf, len);
            return;
        }

        uint8_t conn_id = frame->payload[0];
        if (conn_id < BLE_ETH_MAX_CONNECTIONS && g_connections[conn_id].active) {
            ble_eth_conn_t *c = &g_connections[conn_id];
            if (!c->is_icmp &&
                (c->tcp_state == BLE_ETH_TCP_ESTABLISHED || c->tcp_state == BLE_ETH_TCP_SYN_SENT)) {
                send_tcp_frame(conn_id, 0x14, NULL, 0);  /* RST+ACK */
            }
        }
        BLE_Eth_FreeConnection(conn_id);

        uint8_t rsp[2] = { conn_id, BLE_ETH_STATUS_SUCCESS };
        uint8_t buf[16];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_DISCONN_RESP, rsp, 2);
        tx_queue_push_front(buf, len);
        evt_conn_closed(conn_id, BLE_ETH_STATUS_SUCCESS);
        break;
    }

    case BLE_ETH_CMD_DATA: {
        /* Parse fragment header */
        if (frame->payload_len < BLE_ETH_FRAG_HEADER_LEN) {
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_ERROR, NULL, 0);
            tx_queue_push_front(buf, len);
            return;
        }

        uint8_t frag_flags = frame->payload[0];
        uint8_t seq        = frame->payload[1];
        uint8_t conn_id    = frame->payload[2];
        const uint8_t *frag_data = &frame->payload[3];
        uint16_t frag_data_len = frame->payload_len - BLE_ETH_FRAG_HEADER_LEN;
        uint8_t total_frags = frag_flags & BLE_ETH_FRAG_COUNT_MASK;
        g_reliability_stats.frag_rx_total++;

        if (total_frags == 0) total_frags = 1;

        /* Start new reassembly on first fragment. A retransmission marker
         * (host restarts a message whose ACK never arrived) must NOT go
         * through the normal start path: depending on what happened, the
         * message is either still being reassembled, already completed and
         * forwarded (a restart here would forward the payload twice), or
         * aborted mid-way (fresh start is then the only recovery). */
        if (frag_flags & BLE_ETH_FRAG_FIRST) {
            if (frag_flags & BLE_ETH_FRAG_RETRANS) {
                if (g_reassembly.in_progress) {
                    /* Same message still being reassembled; just report
                     * progress so the host's cumulative ACK handling can
                     * resolve its waiters. */
                    g_reliability_stats.frag_rx_duplicate++;
                    queue_data_ack(addr, BLE_ETH_STATUS_SUCCESS, conn_id, seq,
                                   g_reassembly.next_seq);
                    break;
                }
                if (g_last_data_ack.valid && g_last_data_ack.conn_id == conn_id &&
                    g_last_data_ack.expected_seq == total_frags) {
                    /* The previous message completed and was forwarded, and
                     * its fragment count matches this retransmission: this is
                     * a full duplicate. Replay the final ACK. (A count
                     * mismatch means this is some other message - treat it
                     * as a fresh start below rather than risking a replay
                     * that would swallow real data.) */
                    g_reliability_stats.frag_rx_duplicate++;
                    queue_data_ack(addr, BLE_ETH_STATUS_SUCCESS, conn_id,
                                   g_last_data_ack.seq, g_last_data_ack.expected_seq);
                    break;
                }
                /* Previous attempt aborted mid-message (out-of-order drop):
                 * the only recovery is a fresh start. */
                reassembly_clear();
                g_reassembly.conn_id = conn_id;
                g_reassembly.total_frags = total_frags;
                g_reassembly.next_seq = 0;
                g_reassembly.in_progress = true;
                g_reliability_stats.frag_reassembly_start++;
                g_last_data_ack.valid = false;
                g_reassembly.total_len = 0;
            } else {
                reassembly_clear();
                g_reassembly.conn_id = conn_id;
                g_reassembly.total_frags = total_frags;
                g_reassembly.next_seq = 0;
                g_reassembly.in_progress = true;
                g_reliability_stats.frag_reassembly_start++;
                g_last_data_ack.valid = false;

                /* Pre-allocate buffer size estimate */
                g_reassembly.total_len = 0; /* will be set as we go */
            }
        }

        if (!g_reassembly.in_progress) {
            if (g_last_data_ack.valid
                && g_last_data_ack.conn_id == conn_id
                && g_last_data_ack.seq == seq) {
                /* Replay ACK for lost-ACK retransmission of final fragment. */
                g_reliability_stats.frag_rx_duplicate++;
                queue_data_ack(addr, BLE_ETH_STATUS_SUCCESS, conn_id, seq, g_last_data_ack.expected_seq);
                return;
            }
            queue_data_ack(addr, BLE_ETH_STATUS_FRAME_ERR, conn_id, seq, g_reassembly.next_seq);
            return; /* no reassembly in progress, drop */
        }

        if (seq != g_reassembly.next_seq) {
            if (seq < g_reassembly.next_seq) {
                /* Duplicate retransmission (ACK likely lost): ACK current progress. */
                g_reliability_stats.frag_rx_duplicate++;
                queue_data_ack(addr, BLE_ETH_STATUS_SUCCESS, conn_id, seq, g_reassembly.next_seq);
                return;
            }

            /* Future out-of-order fragment, abort reassembly. */
            g_reliability_stats.frag_rx_out_of_order++;
            g_reliability_stats.frag_reassembly_abort++;
            queue_data_ack(addr, BLE_ETH_STATUS_FRAME_ERR, conn_id, seq, g_reassembly.next_seq);
            g_last_data_ack.valid = false;
            reassembly_clear();
            return;
        }

        /* Copy fragment data */
        if (g_reassembly.received_len + frag_data_len <= sizeof(g_reassembly.data)) {
            memcpy(&g_reassembly.data[g_reassembly.received_len],
                   frag_data, frag_data_len);
            g_reassembly.received_len += frag_data_len;
            g_reassembly.next_seq++;
            g_reliability_stats.frag_reassembly_bytes += frag_data_len;
            queue_data_ack(addr, BLE_ETH_STATUS_SUCCESS, conn_id, seq, g_reassembly.next_seq);
            g_last_data_ack.valid = true;
            g_last_data_ack.conn_id = conn_id;
            g_last_data_ack.seq = seq;
            g_last_data_ack.expected_seq = g_reassembly.next_seq;
        } else {
            g_reliability_stats.frag_reassembly_abort++;
            queue_data_ack(addr, BLE_ETH_STATUS_PARAM_ERR, conn_id, seq, g_reassembly.next_seq);
            g_last_data_ack.valid = false;
            reassembly_clear();
            return;
        }

        /* Check if this is the last fragment */
        if (!(frag_flags & BLE_ETH_FRAG_MORE)) {
            /* Reassembly complete */
            g_reassembly.in_progress = false;
            g_reliability_stats.frag_reassembly_complete++;
            evt_data_ready(conn_id, g_reassembly.data, g_reassembly.received_len);
            reassembly_clear();
        }
        break;
    }

    case BLE_ETH_CMD_INFO: {
        uint8_t rsp[BLE_ETH_INFO_PAYLOAD_LEN];
        memset(rsp, 0, sizeof(rsp));
        rsp[0] = BLE_ETH_PROTO_VERSION;
        rsp[1] = BLE_ETH_MAX_CONNECTIONS;
        rsp[2] = 0x00;  /* high byte of max single-frag payload */
        rsp[3] = BLE_ETH_MAX_PAYLOAD_LEN - BLE_ETH_FRAG_HEADER_LEN;  /* low byte */
        rsp[4] = BLE_ETH_FEAT_TCP_TUNNEL | BLE_ETH_FEAT_SSH_OPT | BLE_ETH_FEAT_DATA_ACK_META | BLE_ETH_FEAT_DATA_ACK_WINDOW | BLE_ETH_FEAT_ICMP_PING;

        uint8_t buf[24];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_INFO_RESP, rsp, BLE_ETH_INFO_PAYLOAD_LEN);
        tx_queue_push_front(buf, len);
        break;
    }

    case BLE_ETH_CMD_PING: {
        /* Echo payload back as PONG — tests BLE data path without network */
        uint8_t buf[8 + BLE_ETH_MAX_PAYLOAD_LEN];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_PONG,
                                   frame->payload, frame->payload_len);
        g_dbg_cmd_ping++;
        if (tx_queue_push_front(buf, len)) {
            g_dbg_pong_queued++;
        }
        break;
    }

    case BLE_ETH_CMD_NET_PING: {
        /* ICMP echo through the target ECM link — unlike CMD_PING this really
         * reaches the target PC, so it is the only way to answer "can the phone
         * ping the machine behind the cable". */
        if (frame->payload_len < BLE_ETH_NET_PING_PAYLOAD_LEN) {
            queue_net_ping_response(addr, BLE_ETH_STATUS_PARAM_ERR, 0, 0, 0);
            break;
        }

        uint8_t count = frame->payload[4];
        if (count == 0u) count = BLE_ETH_NET_PING_DEFAULT_COUNT;
        if (count > BLE_ETH_NET_PING_MAX_COUNT) count = BLE_ETH_NET_PING_MAX_COUNT;

        uint8_t conn_id = BLE_Eth_AllocConnection(frame->payload, 0u);
        if (conn_id == BLE_ETH_INVALID_CONN_ID) {
            queue_net_ping_response(addr, BLE_ETH_STATUS_CONN_FULL, 0, 0, 0);
            break;
        }

        ble_eth_conn_t *c = &g_connections[conn_id];
        c->peer_addr = addr;
        c->is_icmp = 1u;
        if (++g_next_icmp_ident == 0u) g_next_icmp_ident = 1u;
        c->icmp_ident = g_next_icmp_ident;
        c->icmp_remaining = count;
        c->tcp_state = BLE_ETH_TCP_ARP_PENDING;
        c->syn_retries_left = BLE_ETH_ICMP_ARP_MAX_RETRIES;
        c->arp_timeout_ticks = BLE_ETH_ICMP_ARP_RETRY_TICKS;

        PWM_LED_SetBrightness(LED_DIAG_SYN_SENT);  /* ARP request sent */
        send_arp_request(conn_id);
        break;
    }

    case BLE_ETH_CMD_PORTAL: {
        /* HID portal launcher control.
         * subcmd 1: set URL        [1][len][url bytes...]
         * subcmd 2: launch         [2][0|1]
         * subcmd 3: query status   [3]  -> [status][enabled][url_len][state][trig]
         *
         * The response is 1 status byte plus the 4 status bytes that
         * HIDLauncher_GetStatus() writes, so the buffer must be 5 bytes: with a
         * 4-byte buffer the write at &rsp[1] ran one byte past the array, and
         * the trigger count never reached the host.
         */
        uint8_t rsp[5] = { BLE_ETH_STATUS_SUCCESS, 0, 0, 0, 0 };
        if (frame->payload_len < 1u) {
            rsp[0] = BLE_ETH_STATUS_PARAM_ERR;
        } else {
            uint8_t sub = frame->payload[0];
            if (sub == 1u && frame->payload_len >= 2u) {
                uint8_t n = frame->payload[1];
                if (n > HID_URL_MAX || (uint16_t)(n + 2u) > frame->payload_len) {
                    rsp[0] = BLE_ETH_STATUS_PARAM_ERR;
                } else {
                    rsp[0] = HIDLauncher_SetUrl(frame->payload + 2, n);
                }
            } else if (sub == 2u && frame->payload_len >= 2u) {
                rsp[0] = HIDLauncher_SetEnabled(frame->payload[1]);
            } else if (sub == 3u) {
                HIDLauncher_GetStatus(&rsp[1]);
            } else {
                rsp[0] = BLE_ETH_STATUS_PARAM_ERR;
            }
        }
        uint8_t buf[16];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_PORTAL_RESP, rsp,
                                   (uint8_t)(frame->payload_len >= 1u && frame->payload[0] == 3u ? 5u : 1u));
        tx_queue_push_front(buf, len);
        break;
    }

    case BLE_ETH_CMD_SET_DEFAULT: {
        /* Set default target IP/port
         * Payload: [IP 4 bytes][Port 2 bytes] = 6 bytes
         */
        if (frame->payload_len < BLE_ETH_CONNECT_PAYLOAD_LEN) {
            uint8_t rsp[1] = { BLE_ETH_STATUS_PARAM_ERR };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_DEFAULT_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
            break;
        }

#ifdef ENABLE_BLE
        if (!Peripheral_AuthorityAllowed()) {
            uint8_t rsp[1] = { BLE_ETH_STATUS_DENIED };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_DEFAULT_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
            break;
        }
#endif

        const uint8_t *ip = frame->payload;
        uint16_t port = ((uint16_t)frame->payload[4] << 8) | frame->payload[5];

        if (DefaultTargetConfig_Set(ip, port)) {
            uint8_t rsp[1] = { BLE_ETH_STATUS_SUCCESS };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_DEFAULT_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
        } else {
            uint8_t rsp[1] = { BLE_ETH_STATUS_CONN_FULL };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_DEFAULT_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
        }
        break;
    }

    case BLE_ETH_CMD_GET_DEFAULT: {
        /* Get default target IP/port
         * Response: [IP 4 bytes][Port 2 bytes][Enabled 1 byte] = 7 bytes
         */
        uint8_t rsp[7];
        DefaultTargetConfig_GetIP(rsp);
        uint16_t port = DefaultTargetConfig_GetPort();
        rsp[4] = (port >> 8) & 0xFF;
        rsp[5] = port & 0xFF;
        rsp[6] = DefaultTargetConfig_IsEnabled() ? 1 : 0;

        uint8_t buf[16];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_GET_DEFAULT_RESP, rsp, 7);
        tx_queue_push_front(buf, len);
        break;
    }

    case BLE_ETH_CMD_SET_ECM_IP: {
        /* Set ECM IP configuration
         * Payload: [sub_cmd 1][IP data...]
         *   sub_cmd 0x00: Set All - [host_ip 4][dev_ip 4][subnet 4][target_host 4][target_dev 4] = 21 bytes
         *   sub_cmd 0x01: Set Host Side - [host_ip 4][dev_ip 4][subnet 4] = 13 bytes
         *   sub_cmd 0x02: Set Target Side - [target_host 4][target_dev 4] = 9 bytes
         *   sub_cmd 0x04: Reset to Default - 1 byte
         *   (0x03 is not used here: it belongs to CH9329 bond-count on the same
         *    command byte, see Peripheral_IsBleEthEcmIpFrame.)
         * Response: [status 1 byte]
         */
        if (frame->payload_len < 1) {
            uint8_t rsp[1] = { BLE_ETH_STATUS_PARAM_ERR };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_ECM_IP_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
            break;
        }

#ifdef ENABLE_BLE
        if (!Peripheral_AuthorityAllowed()) {
            uint8_t rsp[1] = { BLE_ETH_STATUS_DENIED };
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_ECM_IP_RESP, rsp, 1);
            tx_queue_push_front(buf, len);
            break;
        }
#endif

        uint8_t sub_cmd = frame->payload[0];
        uint8_t status = BLE_ETH_STATUS_SUCCESS;

        switch (sub_cmd) {
        case 0x00: /* Set All */
            if (frame->payload_len != 21) {
                status = BLE_ETH_STATUS_PARAM_ERR;
            } else {
                ECM_IPConfig_t config = {
                    .record_version = ECM_IP_CONFIG_VERSION,
                    .host_ip = { frame->payload[1], frame->payload[2], frame->payload[3], frame->payload[4] },
                    .dev_ip = { frame->payload[5], frame->payload[6], frame->payload[7], frame->payload[8] },
                    .subnet_mask = { frame->payload[9], frame->payload[10], frame->payload[11], frame->payload[12] },
                    .target_host_ip = { frame->payload[13], frame->payload[14], frame->payload[15], frame->payload[16] },
                    .target_dev_ip = { frame->payload[17], frame->payload[18], frame->payload[19], frame->payload[20] },
                    .portal_enabled = 0,
                    .portal_mode = 0,
                    .portal_ip = { 0, 0, 0, 0 }
                };

                // Preserve the portal config across IP updates.
                {
                    ECM_IPConfig_t cur;
                    ECM_IPConfig_GetCurrent(&cur);
                    config.portal_enabled = cur.portal_enabled;
                    config.portal_mode = cur.portal_mode;
                    memcpy(config.portal_ip, cur.portal_ip, 4);
                }

                if (!ECM_IPConfig_Validate(&config)) {
                    status = BLE_ETH_STATUS_PARAM_ERR;
                } else {
                    uint8_t result = ECM_IPConfig_Set(&config);
                    status = (result == ECM_IP_CONFIG_OK) ? BLE_ETH_STATUS_SUCCESS : BLE_ETH_STATUS_INTERNAL_ERR;
                }
            }
            break;

        case 0x01: /* Set Host Side */
            if (frame->payload_len != 13) {
                status = BLE_ETH_STATUS_PARAM_ERR;
            } else {
                ECM_IPConfig_t temp_config;
                ECM_IPConfig_GetCurrent(&temp_config);
                memcpy(temp_config.host_ip, &frame->payload[1], 4);
                memcpy(temp_config.dev_ip, &frame->payload[5], 4);
                memcpy(temp_config.subnet_mask, &frame->payload[9], 4);

                if (!ECM_IPConfig_Validate(&temp_config)) {
                    status = BLE_ETH_STATUS_PARAM_ERR;
                } else {
                    uint8_t result = ECM_IPConfig_Set(&temp_config);
                    status = (result == ECM_IP_CONFIG_OK) ? BLE_ETH_STATUS_SUCCESS : BLE_ETH_STATUS_INTERNAL_ERR;
                }
            }
            break;

        case 0x02: /* Set Target Side */
            if (frame->payload_len != 9) {
                status = BLE_ETH_STATUS_PARAM_ERR;
            } else {
                ECM_IPConfig_t temp_config;
                ECM_IPConfig_GetCurrent(&temp_config);
                memcpy(temp_config.target_host_ip, &frame->payload[1], 4);
                memcpy(temp_config.target_dev_ip, &frame->payload[5], 4);

                if (!ECM_IPConfig_Validate(&temp_config)) {
                    status = BLE_ETH_STATUS_PARAM_ERR;
                } else {
                    uint8_t result = ECM_IPConfig_Set(&temp_config);
                    status = (result == ECM_IP_CONFIG_OK) ? BLE_ETH_STATUS_SUCCESS : BLE_ETH_STATUS_INTERNAL_ERR;
                }
            }
            break;

        case 0x04: /* Reset to Default */
            {
                uint8_t result = ECM_IPConfig_Reset();
                status = (result == ECM_IP_CONFIG_OK) ? BLE_ETH_STATUS_SUCCESS : BLE_ETH_STATUS_INTERNAL_ERR;
            }
            break;

        default:
            status = BLE_ETH_STATUS_PARAM_ERR;
            break;
        }

        uint8_t rsp[1] = { status };
        uint8_t buf[16];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_SET_ECM_IP_RESP, rsp, 1);
        tx_queue_push_front(buf, len);
        break;
    }

    case BLE_ETH_CMD_GET_ECM_IP: {
        /* Get ECM IP configuration
         * Payload: [sub_cmd 1]
         *   0x00 all      -> [host 4][dev 4][mask 4][target_host 4][target_dev 4]
         *   0x01 host     -> [host 4][dev 4][mask 4]
         *   0x02 target   -> [target_host 4][target_dev 4]
         *   0x03 status   -> [host_ecm_active 1][target_ecm_active 1]
         *   0x05 diag     -> [detach_dp 1][reenum 2][bus_reset 2][dhcp 2][nak 2]
         *                    [target_active 1][host_active 1]   (all LE)
         */
        uint8_t sub_cmd = (frame->payload_len >= 1) ? frame->payload[0] : 0xFF;
        uint8_t rsp[21];
        uint16_t rsp_len;
        ECM_IPConfig_t config;

        ECM_IPConfig_Get(&config);
        rsp[0] = BLE_ETH_STATUS_SUCCESS;

        switch (sub_cmd) {
        case 0x00:
            memcpy(&rsp[1], config.host_ip, 4);
            memcpy(&rsp[5], config.dev_ip, 4);
            memcpy(&rsp[9], config.subnet_mask, 4);
            memcpy(&rsp[13], config.target_host_ip, 4);
            memcpy(&rsp[17], config.target_dev_ip, 4);
            rsp_len = 21;
            break;

        case 0x01:
            memcpy(&rsp[1], config.host_ip, 4);
            memcpy(&rsp[5], config.dev_ip, 4);
            memcpy(&rsp[9], config.subnet_mask, 4);
            rsp_len = 13;
            break;

        case 0x02:
            memcpy(&rsp[1], config.target_host_ip, 4);
            memcpy(&rsp[5], config.target_dev_ip, 4);
            rsp_len = 9;
            break;

        case 0x03:
            rsp[0] = BLE_ETH_STATUS_SUCCESS;
            rsp[1] = g_host_ecm_data_if_active ? 1u : 0u;
            rsp[2] = g_target_ecm_data_if_active ? 1u : 0u;
            rsp_len = 3;
            break;

        case 0x05:  /* target re-enumeration / DHCP diagnostics */
            rsp[0] = BLE_ETH_STATUS_SUCCESS;
            rsp[1] = g_target_detach_dp_level;
            rsp[2] = (uint8_t)(g_target_reenum_count & 0xFF);
            rsp[3] = (uint8_t)(g_target_reenum_count >> 8);
            rsp[4] = (uint8_t)(g_target_bus_reset_count & 0xFF);
            rsp[5] = (uint8_t)(g_target_bus_reset_count >> 8);
            rsp[6] = (uint8_t)(g_target_dhcp_count & 0xFF);
            rsp[7] = (uint8_t)(g_target_dhcp_count >> 8);
            rsp[8] = (uint8_t)(g_target_dhcp_nak_count & 0xFF);
            rsp[9] = (uint8_t)(g_target_dhcp_nak_count >> 8);
            rsp[10] = g_target_ecm_data_if_active ? 1u : 0u;
            rsp[11] = g_host_ecm_data_if_active ? 1u : 0u;
            rsp_len = 12;
            break;

        case 0x06:  /* target ECM link-notification diagnostics */
            rsp[0] = BLE_ETH_STATUS_SUCCESS;
            rsp[1] = g_target_notify_state;
            rsp[2] = USBFS_Endp_Busy[DEF_UEP5] ? 1u : 0u;
            rsp[3] = (uint8_t)(g_target_notify_tx_count & 0xFF);
            rsp[4] = (uint8_t)(g_target_notify_tx_count >> 8);
            rsp[5] = (uint8_t)(g_usbfs_ep5_in_count & 0xFF);
            rsp[6] = (uint8_t)(g_usbfs_ep5_in_count >> 8);
            rsp[7] = (uint8_t)(g_ecm_tx_count & 0xFF);
            rsp[8] = (uint8_t)(g_ecm_tx_count >> 8);
            rsp_len = 9;
            break;

        default:
            rsp[0] = BLE_ETH_STATUS_PARAM_ERR;
            rsp_len = 1;
            break;
        }

        uint8_t buf[32];
        uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_GET_ECM_IP_RESP, rsp, rsp_len);
        tx_queue_push_front(buf, len);
        break;
    }

    default:
        /* Unknown command - send error */
        {
            g_reliability_stats.frame_rx_cmd_unknown++;
            uint8_t buf[16];
            uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_ERROR, NULL, 0);
            tx_queue_push_front(buf, len);
        }
        break;
    }
}

/* ======================== Parser ========================================= */

void BLE_Eth_Parse(const uint8_t *data, uint16_t len)
{
    g_dbg_rx_evt_count++;
    g_dbg_rx_bytes = (uint16_t)(g_dbg_rx_bytes + len);

    for (uint16_t i = 0; i < len; i++) {
        uint8_t byte = data[i];

        switch (g_parser.state) {
        case BLE_ETH_PARSER_WAIT_HEAD1:
            if (byte == BLE_ETH_FRAME_HEAD1) {
                g_parser.frame.payload_len = 0;
                g_parser.checksum = byte;
                g_parser.rx_index = 1;
                g_parser.state = BLE_ETH_PARSER_WAIT_HEAD2;
            }
            break;

        case BLE_ETH_PARSER_WAIT_HEAD2:
            if (byte == BLE_ETH_FRAME_HEAD2) {
                g_parser.checksum += byte;
                g_parser.rx_index++;
                g_parser.state = BLE_ETH_PARSER_WAIT_ADDR;
            } else {
                /* Not head2, restart search */
                g_parser.state = BLE_ETH_PARSER_WAIT_HEAD1;
                if (byte == BLE_ETH_FRAME_HEAD1) {
                    g_parser.checksum = byte;
                    g_parser.rx_index = 1;
                    g_parser.state = BLE_ETH_PARSER_WAIT_HEAD2;
                }
            }
            break;

        case BLE_ETH_PARSER_WAIT_ADDR:
            g_parser.frame.addr = byte;
            g_parser.checksum += byte;
            g_parser.rx_index++;
            g_parser.state = BLE_ETH_PARSER_WAIT_CMD;
            break;

        case BLE_ETH_PARSER_WAIT_CMD:
            g_parser.frame.cmd = byte;
            g_parser.checksum += byte;
            g_parser.rx_index++;
            g_parser.state = BLE_ETH_PARSER_WAIT_LEN;
            break;

        case BLE_ETH_PARSER_WAIT_LEN:
            g_parser.frame.payload_len = byte;
            g_parser.checksum += byte;
            g_parser.rx_index++;
            if (byte == 0) {
                /* No payload, go straight to checksum */
                g_parser.state = BLE_ETH_PARSER_WAIT_CSUM;
            } else if (byte > BLE_ETH_MAX_PAYLOAD_LEN) {
                /* Payload too long, skip this frame */
                g_reliability_stats.frame_rx_len_err++;
                g_parser.state = BLE_ETH_PARSER_WAIT_HEAD1;
            } else {
                g_parser.rx_index = 0;
                g_parser.state = BLE_ETH_PARSER_WAIT_PAYLOAD;
            }
            break;

        case BLE_ETH_PARSER_WAIT_PAYLOAD:
            g_parser.frame.payload[g_parser.rx_index] = byte;
            g_parser.checksum += byte;
            g_parser.rx_index++;
            if (g_parser.rx_index >= g_parser.frame.payload_len) {
                g_parser.state = BLE_ETH_PARSER_WAIT_CSUM;
            }
            break;

        case BLE_ETH_PARSER_WAIT_CSUM:
            if (byte == g_parser.checksum) {
                /* Valid frame, dispatch */
                g_reliability_stats.frame_rx_total++;
                dispatch_frame(&g_parser.frame);
            } else {
                g_reliability_stats.frame_rx_checksum_err++;
            }
            /* Either way, restart */
            g_parser.state = BLE_ETH_PARSER_WAIT_HEAD1;
            break;
        }
    }
}

/* ======================== Public API ===================================== */

static void queue_connect_response(uint8_t addr, uint8_t conn_id, uint8_t status)
{
    uint8_t rsp[2] = { conn_id, status };
    uint8_t buf[16];
    uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_CONNECT_RESP, rsp, 2);
    tx_queue_push_front(buf, len);
}

void BLE_Eth_UpdateIPConfig(void)
{
    ECM_IPConfig_GetTargetDevIP(g_dev_ip);
}

void BLE_Eth_Init(ble_eth_event_cb_t event_cb)
{
    g_event_cb = event_cb;
    BLE_Eth_UpdateIPConfig();
    memset(&g_parser, 0, sizeof(g_parser));
    g_parser.state = BLE_ETH_PARSER_WAIT_HEAD1;
    memset(g_connections, 0, sizeof(g_connections));
    g_tcp_alloc_seeded = false;
    tx_queue_clear();
    memset(&g_reliability_stats, 0, sizeof(g_reliability_stats));
    memset(&g_last_data_ack, 0, sizeof(g_last_data_ack));
    reassembly_clear();
}

void BLE_Eth_GetReliabilityStats(ble_eth_reliability_stats_t *out_stats)
{
    if (!out_stats) return;
    *out_stats = g_reliability_stats;
}

void BLE_Eth_ResetReliabilityStats(void)
{
    memset(&g_reliability_stats, 0, sizeof(g_reliability_stats));
}

/* Debug snapshot for the 0x33/0x10 diagnostics frame: TX queue state,
 * push/pump counters, notify success/failure counts. */
void BLE_Eth_GetDebugStats(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
#define DPUT8(v)  do { if (i < max_len) out[i] = (uint8_t)(v); i++; } while (0)
#define DPUT16(v) do { if ((i + 1) < max_len) { out[i] = (uint8_t)(v); \
                          out[i + 1] = (uint8_t)((v) >> 8); } i += 2; } while (0)

    DPUT16(g_dbg_tx_push_ok);
    DPUT16(g_dbg_tx_push_drop);
    DPUT16(g_dbg_push_front_fallback);
    DPUT16(g_dbg_frames_parsed);
    DPUT16(g_dbg_cmd_ping);
    DPUT16(g_dbg_pong_queued);
    DPUT16(g_dbg_rx_evt_count);
    DPUT16(g_dbg_rx_bytes);
    DPUT16(g_ble_notify_ok_cum);
    DPUT16(g_ble_notify_fail_cum);
    DPUT8(g_parser.state);
    DPUT8(g_parser.rx_index & 0xFF);
    DPUT8((g_parser.rx_index >> 8) & 0xFF);
    DPUT8(g_parser.frame.payload_len);
    DPUT8(g_parser.checksum);
    DPUT8(g_tx_queue.count);
    DPUT8(g_tx_queue.rd);
    DPUT8(g_tx_queue.wr);
    DPUT8(g_tx_head_partial ? 1u : 0u);
    DPUT8(g_ack_queue.count);
    DPUT8(g_ack_hold_active ? 1u : 0u);
    DPUT16(g_reliability_stats.tx_queue_full_drop);
    DPUT16(g_reliability_stats.tx_ack_sent);
    DPUT16(g_reliability_stats.tx_ack_queue_drop);

    /* TCP RX-path counters (see block comment at the definitions). */
    DPUT16(g_dbg_tcp_no_match);
    DPUT16(g_dbg_tcp_half_local);
    DPUT16(g_dbg_tcp_half_remote);
    DPUT16(g_dbg_tcp_seq_mism);
    DPUT16(g_dbg_tcp_fwd_fail);
    DPUT16(g_dbg_tcp_fwd_ok);
    DPUT16(g_dbg_tcp_synack);
    DPUT16(g_dbg_tcp_synack_dup);
    DPUT16(g_dbg_tcp_rst_rx);
    DPUT16(g_dbg_tcp_win_update);

    if (i > max_len) i = max_len;
    *out_len = i;
#undef DPUT8
#undef DPUT16
}

/* Upload-direction counters for the 0x33/0x1A frame (6 bytes):
 *   [0] version (1)                 [1] reserved
 *   [2] retry  - segments whose first send hit a busy NCM endpoint (u16)
 *   [4] drop   - segments abandoned after the wait expired (u16)
 *
 * A drop is the one number that should stay at zero: the peer cannot detect
 * it, because local_seq only advances for segments that were queued. */
void BLE_Eth_GetUplinkStats(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
#define UPUT8(v)  do { if (i < max_len) out[i] = (uint8_t)(v); i++; } while (0)
#define UPUT16(v) do { if ((i + 1) < max_len) { out[i] = (uint8_t)(v); \
                          out[i + 1] = (uint8_t)((uint16_t)(v) >> 8); } i += 2; } while (0)

    UPUT8(1u);
    UPUT8(0u);
    UPUT16(g_dbg_uplink_retry);
    UPUT16(g_dbg_uplink_drop);

    if (i > max_len) i = max_len;
    *out_len = i;
#undef UPUT8
#undef UPUT16
}

/* Per-connection snapshot for the 0x33/0x12 diagnostics frame: two slots x
 * 16 bytes = 32 bytes. 32-bit sequence/ack numbers are truncated to their low
 * 16 bits -- a persistent mismatch survives in the low bits, which is all the
 * stall diagnosis needs. The trailing mss field is the MSS the target
 * advertised in its SYN-ACK, i.e. the segment size the upload direction is
 * being held to; 536 means "no option seen". */
void BLE_Eth_GetConnSnapshot(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
#define P8(v)   do { if (i < max_len) out[i] = (uint8_t)(v); i++; } while (0)
#define P16(v)  do { if ((i + 1) < max_len) { out[i] = (uint8_t)(v); \
                      out[i + 1] = (uint8_t)((v) >> 8); } i += 2; } while (0)

    for (uint8_t s = 0; s < BLE_ETH_MAX_CONNECTIONS; s++) {
        const ble_eth_conn_t *c = &g_connections[s];
        P8(c->active ? 1u : 0u);
        P8(c->tcp_state);
        P16(c->local_port);
        P16(c->remote_port);
        P16((uint16_t)c->local_seq);
        P16((uint16_t)c->local_ack);
        P16((uint16_t)c->remote_seq);
        P16((uint16_t)c->remote_ack);
        P16(c->remote_mss);
    }

    if (i > max_len) i = max_len;
    *out_len = i;
#undef P8
#undef P16
}

/* Timing snapshot for the 0x33/0x16 diagnostics frame (32 bytes). Every
 * value is a difference between two events measured on the device; nothing
 * here is a raw timestamp, and nothing is printed. Read it twice and
 * subtract to get a window; 0x33/0x18 zeroes the counters.
 *
 *   [0]  version (1)          [1]  queue depth
 *   [2]  fill_now             [3]  fill_max
 *   [4]  pump_calls           [6]  pump_empty
 *   [8]  push_calls           [10] push_fail
 *   [12] chunks_out           [14] push_gap_max_ms
 *   [16] residence_max_ms     [18] ship_gap_max_ms
 *   [20] residence_sum_ms (u32, wraps)
 *   [24] age of last push (ms, 0xFFFF = no push yet)
 *   [26] pump passes that hit the per-pass chunk budget
 *   [28] device time now (ms, low 16)
 *   [30] flags: b0 ack_hold, b1 head_partial, b2 have_push, b3 have_ship
 *   [31] ack_queue.count
 */
void BLE_Eth_GetTxTimingStats(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
#define TPUT8(v)  do { if (i < max_len) out[i] = (uint8_t)(v); i++; } while (0)
#define TPUT16(v) do { if ((i + 1) < max_len) { out[i] = (uint8_t)(v); \
                          out[i + 1] = (uint8_t)((uint16_t)(v) >> 8); } i += 2; } while (0)
#define TPUT32(v) do { TPUT16((uint16_t)((v) & 0xFFFFu)); \
                       TPUT16((uint16_t)((uint32_t)(v) >> 16)); } while (0)

    uint32_t now = txstat_now_ms();
    uint32_t age = g_txstats.have_push ? (now - g_txstats.last_push_ms) : 0xFFFFFFFFu;
    uint32_t res_sum = g_txstats.residence_sum_ms;  /* single read: volatile */
    uint8_t flags = (uint8_t)((g_ack_hold_active ? 0x01u : 0u) |
                              (g_tx_head_partial ? 0x02u : 0u) |
                              (g_txstats.have_push ? 0x04u : 0u) |
                              (g_txstats.have_ship ? 0x08u : 0u));

    TPUT8(1u);
    TPUT8(BLE_ETH_TX_QUEUE_DEPTH);
    TPUT8(g_tx_queue.count);
    TPUT8(g_txstats.fill_max);
    TPUT16(g_txstats.pump_calls);
    TPUT16(g_txstats.pump_empty);
    TPUT16(g_txstats.push_calls);
    TPUT16(g_txstats.push_fail);
    TPUT16(g_txstats.chunks_out);
    TPUT16(g_txstats.push_gap_max_ms);
    TPUT16(g_txstats.residence_max_ms);
    TPUT16(g_txstats.ship_gap_max_ms);
    TPUT32(res_sum);
    TPUT16((age > 0xFFFFu) ? 0xFFFFu : (uint16_t)age);
    TPUT16(g_ble_tx_budget_hit);
    TPUT16(now & 0xFFFFu);
    TPUT8(flags);
    TPUT8(g_ack_queue.count);

    if (i > max_len) i = max_len;
    *out_len = i;
#undef TPUT8
#undef TPUT16
#undef TPUT32
}

/* Histograms for the 0x33/0x17 frame (38 bytes). Twelve saturating u8
 * buckets per series, edges 1,2,4,8,16,32,64,128,256,512,1024 ms:
 * bucket k counts samples with ms < edge[k], the last bucket is ms >= 1024.
 *   [0] version (1)   [1] bucket count (12)
 *   [2..13]  push_gap    [14..25] residence    [26..37] ship_gap  */
void BLE_Eth_GetTxTimingHist(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
    if (max_len < 2u + 3u * BLE_ETH_TXSTAT_BUCKETS) {
        *out_len = 0;
        return;
    }

    out[i++] = 1u;
    out[i++] = (uint8_t)BLE_ETH_TXSTAT_BUCKETS;
    memcpy(&out[i], g_txstats.hist_push, BLE_ETH_TXSTAT_BUCKETS); i += BLE_ETH_TXSTAT_BUCKETS;
    memcpy(&out[i], g_txstats.hist_res, BLE_ETH_TXSTAT_BUCKETS);  i += BLE_ETH_TXSTAT_BUCKETS;
    memcpy(&out[i], g_txstats.hist_ship, BLE_ETH_TXSTAT_BUCKETS); i += BLE_ETH_TXSTAT_BUCKETS;

    *out_len = i;
}

/* TCP window snapshots for the 0x33/0x19 frame (32 bytes):
 *   [0] version (1)          [1] flags: b0 throttled now, b1 update armed,
 *                                   b2 have_sample
 *   [2] g_tcp_win_update_conn (0xFF = none)   [3] free chunks at last advert
 *   [4] win_now      [6] win_min      [8] win_max          (u16)
 *   [10] adverts     [12] pure_acks   [14] lt_mss
 *   [16] floor_hits  [18] updates     [20] thr_max_ms      (u16)
 *   [22] free_min (u8)                [23] reserved
 *   [24] thr_sum_ms (u32)   [28] win_sum (u32; average = win_sum / adverts)
 */
void BLE_Eth_GetTcpWindowStats(uint8_t *out, uint16_t max_len, uint16_t *out_len)
{
    uint16_t i = 0;
#define WPUT8(v)  do { if (i < max_len) out[i] = (uint8_t)(v); i++; } while (0)
#define WPUT16(v) do { if ((i + 1) < max_len) { out[i] = (uint8_t)(v); \
                          out[i + 1] = (uint8_t)((uint16_t)(v) >> 8); } i += 2; } while (0)
#define WPUT32(v) do { WPUT16((uint16_t)((v) & 0xFFFFu)); \
                       WPUT16((uint16_t)((uint32_t)(v) >> 16)); } while (0)

    /* An episode that is still running has not been added to the totals yet. */
    uint32_t thr_sum = g_winstats.thr_sum_ms;
    uint16_t thr_max = g_winstats.thr_max_ms;
    if (g_winstats.throttled) {
        uint32_t span = wins_ticks_to_ms(wins_now_tick() - g_winstats.thr_start_tick);
        uint16_t span16 = (span > 0xFFFFu) ? 0xFFFFu : (uint16_t)span;
        thr_sum += span;
        if (span16 > thr_max) thr_max = span16;
    }

    WPUT8(1u);
    WPUT8((uint8_t)((g_winstats.throttled ? 0x01u : 0u) |
                    (g_tcp_win_update_conn >= 0 ? 0x02u : 0u) |
                    (g_winstats.have_sample ? 0x04u : 0u)));
    WPUT8((g_tcp_win_update_conn < 0) ? 0xFFu : (uint8_t)g_tcp_win_update_conn);
    WPUT8(g_winstats.free_now);
    WPUT16(g_winstats.win_now);
    WPUT16(g_winstats.win_min);
    WPUT16(g_winstats.win_max);
    WPUT16(g_winstats.adverts);
    WPUT16(g_winstats.pure_acks);
    WPUT16(g_winstats.lt_mss);
    WPUT16(g_winstats.floor_hits);
    WPUT16(g_dbg_tcp_win_update);
    WPUT16(thr_max);
    WPUT8(g_winstats.free_min);
    WPUT8(0u);
    WPUT32(thr_sum);
    WPUT32(g_winstats.win_sum);

    if (i > max_len) i = max_len;
    *out_len = i;
#undef WPUT8
#undef WPUT16
#undef WPUT32
}

void BLE_Eth_ResetTxTimingStats(void)
{
    uint32_t irq = txq_lock();

    memset(&g_txstats, 0, sizeof(g_txstats));
    /* Not 0: a slot that is still queued must not report a residence of
     * "now - 0". CONTROL is the "not a data chunk" marker. */
    for (uint8_t s = 0; s < BLE_ETH_TX_QUEUE_DEPTH; s++) {
        g_tx_enq_ms[s] = BLE_ETH_TXSTAT_CONTROL;
    }
    memset(&g_winstats, 0, sizeof(g_winstats));

    txq_unlock(irq);
}

uint16_t BLE_Eth_BuildConnect(uint8_t *buf, const uint8_t remote_ip[4], uint16_t remote_port)
{
    uint8_t payload[BLE_ETH_CONNECT_PAYLOAD_LEN];
    memcpy(payload, remote_ip, 4);
    payload[4] = (remote_port >> 8) & 0xFF;
    payload[5] = remote_port & 0xFF;
    return build_frame(buf, 0x00, BLE_ETH_CMD_CONNECT, payload, BLE_ETH_CONNECT_PAYLOAD_LEN);
}

uint16_t BLE_Eth_BuildDisconnect(uint8_t *buf, uint8_t conn_id)
{
    return build_frame(buf, 0x00, BLE_ETH_CMD_DISCONNECT, &conn_id, BLE_ETH_DISCONNECT_PAYLOAD_LEN);
}

uint16_t BLE_Eth_BuildData(uint8_t *buf, uint8_t conn_id, const uint8_t *data, uint16_t len)
{
    if (len > BLE_ETH_MAX_PAYLOAD_LEN - BLE_ETH_FRAG_HEADER_LEN) {
        return 0; /* Needs fragmentation, use PushTargetData instead */
    }

    uint8_t payload[BLE_ETH_MAX_PAYLOAD_LEN];
    payload[0] = BLE_ETH_FRAG_FIRST;  /* FIRST, no MORE, count=1 */
    payload[1] = 0x00;                 /* seq 0 */
    payload[2] = conn_id;

    if (data && len > 0) {
        memcpy(&payload[3], data, len);
    }

    return build_frame(buf, 0x00, BLE_ETH_CMD_DATA, payload,
                       BLE_ETH_FRAG_HEADER_LEN + len);
}

uint16_t BLE_Eth_BuildInfoRequest(uint8_t *buf)
{
    return build_frame(buf, 0x00, BLE_ETH_CMD_INFO, NULL, 0);
}

uint16_t BLE_Eth_BuildResponse(uint8_t *buf, uint8_t cmd, uint8_t addr,
                               uint8_t status, const uint8_t *payload, uint8_t plen)
{
    uint8_t rsp[1 + 252];
    rsp[0] = status;
    if (payload && plen > 0) {
        memcpy(&rsp[1], payload, plen);
    }
    return build_frame(buf, addr, cmd, rsp, plen + 1);
}

const ble_eth_conn_t *BLE_Eth_GetConnection(uint8_t conn_id)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return NULL;
    if (!g_connections[conn_id].active) return NULL;
    return &g_connections[conn_id];
}

uint8_t BLE_Eth_AllocConnection(const uint8_t remote_ip[4], uint16_t remote_port)
{
    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        if (!g_connections[i].active) {
            /* Clear the whole slot: a reused entry must not inherit the ICMP
             * fields of the previous occupant. */
            memset(&g_connections[i], 0, sizeof(ble_eth_conn_t));
            g_connections[i].active = true;
            g_connections[i].conn_id = i;
            memcpy(g_connections[i].remote_ip, remote_ip, 4);
            g_connections[i].remote_port = remote_port;
            g_connections[i].tcp_state = BLE_ETH_TCP_CLOSED;
            g_connections[i].local_seq = alloc_initial_seq();
            g_connections[i].local_ack = 0;
            g_connections[i].remote_seq = 0;
            g_connections[i].remote_ack = 0;
            g_connections[i].local_port = alloc_local_port();
            /* Until the SYN-ACK says otherwise, assume the RFC 1122 default
             * rather than our own 1460: a peer that omits the option is
             * entitled to 536-byte segments. */
            g_connections[i].remote_mss = BLE_ETH_TCP_DEFAULT_MSS;
            g_connections[i].arp_timeout_ticks = 10;  /* 10 second timeout */
            return i;
        }
    }
    return BLE_ETH_INVALID_CONN_ID;
}

void BLE_Eth_FreeConnection(uint8_t conn_id)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return;
    memset(&g_connections[conn_id], 0, sizeof(ble_eth_conn_t));
}

/* Handle an incoming ARP reply and resolve pending connections. */
bool BLE_Eth_HandleArpReply(const uint8_t sender_ip[4], const uint8_t sender_mac[6])
{
    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        ble_eth_conn_t *c = &g_connections[i];
        if (c->active && c->tcp_state == BLE_ETH_TCP_ARP_PENDING &&
            memcmp(c->remote_ip, sender_ip, 4) == 0) {
            memcpy(c->target_mac, sender_mac, 6);
            c->tcp_state = BLE_ETH_TCP_SYN_SENT;
            if (c->is_icmp) {
                /* SYN_SENT is reused as "an echo is in flight" for pings. */
                if (!send_icmp_echo(i)) {
                    finish_icmp_conn(i, BLE_ETH_STATUS_NO_ROUTE);
                }
                return true;
            }
            c->syn_seq = c->local_seq;
            c->syn_retries_left = BLE_ETH_SYN_MAX_RETRIES;
            c->arp_timeout_ticks = BLE_ETH_SYN_RETRY_TICKS;
            if (!send_tcp_syn(i)) {
                c->tcp_state = BLE_ETH_TCP_CLOSED;
                c->active = false;
                queue_connect_response(c->peer_addr, BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_NO_ROUTE);
            }
            return true;
        }
    }
    return false;
}

/* Check if any BLE-Eth connections exist (active or ARP-pending). */
bool BLE_Eth_HasActiveOrPendingConnection(void)
{
    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        if (g_connections[i].active) return true;
    }
    return false;
}

/* Periodic tick handler for ARP/SYN timeout and ping cadence processing.
 * The BLE task fires this once per second, which is exactly the interval a
 * ping should use, so the tick doubles as the per-echo reply deadline. */
bool BLE_Eth_PeriodicTick(void)
{
    bool tx_queued = false;

    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        ble_eth_conn_t *c = &g_connections[i];
        if (c->active && c->tcp_state == BLE_ETH_TCP_ARP_PENDING) {
            if (c->arp_timeout_ticks > 0) {
                c->arp_timeout_ticks--;
                if (c->arp_timeout_ticks == 0) {
                    if (c->syn_retries_left > 0) {
                        c->syn_retries_left--;
                        c->arp_timeout_ticks = c->is_icmp ? BLE_ETH_ICMP_ARP_RETRY_TICKS
                                                          : BLE_ETH_SYN_RETRY_TICKS;
                        send_arp_request(i);
                    } else if (c->is_icmp) {
                        finish_icmp_conn(i, BLE_ETH_STATUS_TIMEOUT);
                        tx_queued = true;
                    } else {
                        c->tcp_state = BLE_ETH_TCP_CLOSED;
                        c->active = false;
                        queue_connect_response(c->peer_addr, BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_TIMEOUT);
                        tx_queued = true;
                        evt_conn_opened(BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_TIMEOUT);
                    }
                }
            }
        }
        else if (c->active && c->tcp_state == BLE_ETH_TCP_SYN_SENT && c->is_icmp) {
            if (c->icmp_awaiting) {
                c->icmp_awaiting = 0;  /* echo unanswered for a full second */
            }
            if (c->icmp_remaining > 0u) {
                if (!send_icmp_echo(i)) {
                    finish_icmp_conn(i, c->icmp_recv ? BLE_ETH_STATUS_SUCCESS
                                                     : BLE_ETH_STATUS_NO_ROUTE);
                    tx_queued = true;
                }
            } else {
                finish_icmp_conn(i, c->icmp_recv ? BLE_ETH_STATUS_SUCCESS
                                                 : BLE_ETH_STATUS_TIMEOUT);
                tx_queued = true;
            }
        }
        else if (c->active && c->tcp_state == BLE_ETH_TCP_SYN_SENT) {
            if (c->arp_timeout_ticks > 0) {
                c->arp_timeout_ticks--;
                if (c->arp_timeout_ticks == 0) {
                    if (c->syn_retries_left > 0) {
                        c->syn_retries_left--;
                        c->arp_timeout_ticks = BLE_ETH_SYN_RETRY_TICKS;
                        if (!send_tcp_syn(i)) {
                            c->tcp_state = BLE_ETH_TCP_CLOSED;
                            c->active = false;
                            queue_connect_response(c->peer_addr, BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_NO_ROUTE);
                            tx_queued = true;
                            evt_conn_opened(BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_NO_ROUTE);
                        }
                    } else {
                        c->tcp_state = BLE_ETH_TCP_CLOSED;
                        c->active = false;
                        queue_connect_response(c->peer_addr, BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_TIMEOUT);
                        tx_queued = true;
                        evt_conn_opened(BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_TIMEOUT);
                    }
                }
            }
        }
    }

    return tx_queued;
}

bool BLE_Eth_PushTargetData(uint8_t conn_id, const uint8_t *data, uint16_t len)
{
    if (!data || len == 0) return false;

    /* One timestamp per call: it is both the arrival gap sample and the
     * enqueue time of every fragment built below. */
    uint32_t now = txstat_now_ms();
    txstat_note_push(now);

    /* Calculate fragmentation.  Keep every DATA_PUSH frame within one TX
     * chunk (244 B): 6 frame bytes + 3 fragment header + data, so one frame
     * == one notification and the host's 244 B reassembly line buffer never
     * overflows. 235 B x 7 fragments covers a full MSS 1460 segment. */
    uint16_t max_frag_data = BLE_ETH_TX_FRAG_DATA;
    if (max_frag_data > BLE_ETH_MAX_PAYLOAD_LEN - BLE_ETH_FRAG_HEADER_LEN) {
        max_frag_data = BLE_ETH_MAX_PAYLOAD_LEN - BLE_ETH_FRAG_HEADER_LEN;
    }
    uint8_t total_frags = (uint8_t)((len + max_frag_data - 1U) / max_frag_data);
    if (total_frags == 0) total_frags = 1;
    /* A full TCP segment (MSS 1460) needs 7 fragments of 235 bytes now that a
     * frame has to fit one BLE notification. This only bounds what the target
     * side may hand us for transmission; the receive path is bounded by its
     * reassembly buffer instead. */
    if (total_frags > BLE_ETH_TX_FRAGS_PER_MSS) {
        g_txstats.push_fail++;
        return false;
    }

    /* Reserve all fragments atomically: a TCP segment must never be enqueued
     * only partially, otherwise the byte stream is corrupted while its ACK
     * still advances. Only the slot reservation and the queue counters are
     * touched under txq_lock; building the frames and checksums (7 x 244 B for
     * a full MSS, ~300 us) happens afterwards with interrupts enabled and
     * writes straight into the reserved slots. This path runs from the USBFS
     * ISR, so the old locked build blacked out the BLE controller for the
     * whole segment. */
    uint32_t irq = txq_lock();
    uint8_t depth_for_data = BLE_ETH_TX_QUEUE_DEPTH;
    if (depth_for_data > BLE_ETH_TX_ACK_RESERVE) {
        depth_for_data = (uint8_t)(depth_for_data - BLE_ETH_TX_ACK_RESERVE);
    }
    if ((uint16_t)(g_tx_queue.count + total_frags) > depth_for_data) {
        g_reliability_stats.tx_queue_full_drop++;
        g_txstats.push_fail++;
        txq_unlock(irq);
        return false;
    }

    uint8_t base = g_tx_queue.wr;
    for (uint8_t s = 0; s < total_frags; s++) {
        uint8_t idx = (uint8_t)(base + s);
        if (idx >= BLE_ETH_TX_QUEUE_DEPTH) idx = (uint8_t)(idx - BLE_ETH_TX_QUEUE_DEPTH);
        g_tx_queue.chunks[idx].ready = 0;
    }
    uint8_t new_wr = (uint8_t)(base + total_frags);
    if (new_wr >= BLE_ETH_TX_QUEUE_DEPTH) new_wr = (uint8_t)(new_wr - BLE_ETH_TX_QUEUE_DEPTH);
    g_tx_queue.wr = new_wr;
    g_tx_queue.count = (uint8_t)(g_tx_queue.count + total_frags);
    txq_unlock(irq);

    /* Build each fragment directly in its reserved slot, IRQs on. */
    uint16_t offset = 0;
    for (uint8_t seq = 0; seq < total_frags; seq++) {
        uint16_t chunk_len = (uint16_t)(len - offset);
        if (chunk_len > max_frag_data) chunk_len = max_frag_data;

        uint8_t frag_header[3];
        frag_header[0] = (uint8_t)(BLE_ETH_FRAG_COUNT_MASK & total_frags);  /* count */
        if (seq == 0) frag_header[0] |= BLE_ETH_FRAG_FIRST;
        if (seq < (uint8_t)(total_frags - 1U)) frag_header[0] |= BLE_ETH_FRAG_MORE;
        frag_header[1] = seq;
        frag_header[2] = conn_id;

        uint8_t idx = (uint8_t)(base + seq);
        if (idx >= BLE_ETH_TX_QUEUE_DEPTH) idx = (uint8_t)(idx - BLE_ETH_TX_QUEUE_DEPTH);
        uint8_t *full_buf = g_tx_queue.chunks[idx].data;

        /* Build complete frame: header + frag_header + data + checksum */
        uint16_t total_payload = (uint16_t)(BLE_ETH_FRAG_HEADER_LEN + chunk_len);
        uint16_t off = 0;

        full_buf[off++] = BLE_ETH_FRAME_HEAD1;
        full_buf[off++] = BLE_ETH_FRAME_HEAD2;
        full_buf[off++] = 0x00;  /* addr */
        full_buf[off++] = BLE_ETH_CMD_DATA_PUSH;
        full_buf[off++] = (uint8_t)total_payload;
        memcpy(&full_buf[off], frag_header, 3);
        off += 3;
        memcpy(&full_buf[off], &data[offset], chunk_len);
        off += chunk_len;
        {
            uint8_t checksum = calc_checksum(full_buf, off);
            full_buf[off++] = checksum;
        }

        g_tx_queue.chunks[idx].len = off;
        g_tx_enq_ms[idx] = now;
        /* Publish: data, len and timestamp must be stored before ready=1. */
        __asm volatile ("" ::: "memory");
        g_tx_queue.chunks[idx].ready = 1;

        offset = (uint16_t)(offset + chunk_len);
    }

    return true;
}

/* Segment size the target is expected to send with, i.e. the MSS it advertised
 * in its SYN-ACK, clamped to what we can accept (BLE_ETH_TCP_MSS). Before the
 * handshake completes nothing has been advertised, so the caller keeps our own
 * 1460 instead of the 536 default -- see seg_size_for() below.
 *
 * Why the peer's MSS and not ours: the two are independent. We advertise 1460
 * in our SYN, but a target whose interface MTU is 576 still sends 536-byte
 * segments (measured 2026-11-27 with the bench target's NCM MTU lowered). */
static uint16_t conn_seg_size(const ble_eth_conn_t *c)
{
    uint16_t seg = c->remote_mss;
    if (seg == 0u) seg = BLE_ETH_TCP_DEFAULT_MSS;
    if (seg > BLE_ETH_TCP_MSS) seg = BLE_ETH_TCP_MSS;
    return seg;
}

/* Segment size to price the receive window at: the peer's MSS once the
 * connection is up, our own 1460 while the handshake is still in progress
 * (SYN, SYN-ACK) because the option has not been read yet. */
static uint16_t seg_size_for(const ble_eth_conn_t *c)
{
    if (c->tcp_state != BLE_ETH_TCP_ESTABLISHED) return BLE_ETH_TCP_MSS;
    return conn_seg_size(c);
}

/* Receive window that `free_chunks` TX slots can actually hold, given that the
 * target sends segments of at most `seg_size` bytes.
 *
 * The window is a promise: whatever the target sends inside it must fit the
 * TX queue, or PushTargetData refuses a fragment and the segment has to be
 * retransmitted. Bytes are therefore converted at the fragment granularity,
 * not at a flat per-chunk rate, because the last fragment of a segment is
 * partial -- a segment costs ceil(seg / 235) chunks, and the waste in the last
 * fragment is what makes the cost per byte depend on the segment size.
 *
 * seg_size has to be a parameter for that reason. At 1460 a segment costs 7
 * chunks for 1460 B (208 B/chunk); at 536 it costs 3 chunks for 536 B
 * (179 B/chunk). Pricing a 536-byte sender at 1460 therefore advertises room
 * the queue does not have: 14 free chunks advertised 2920 B, the target sent
 * 536+536+536+536+536+240 -- 16 chunks -- and the sixth fragment was refused
 * (push_fail, measured 2026-11-27 at MTU 576). With the peer's MSS the same
 * 14 chunks advertise 4 x 536 + 2 x 235 = 2614 B, which is exactly 14 chunks
 * under the worst-case segmentation.
 *
 * What remains after whole segments is charged 235 B (one fragment) per chunk,
 * so the sum is exactly the largest byte count whose worst-case segmentation
 * fits: n full segments plus a tail of fewer than one segment's worth of
 * fragments. Rounding down to whole segments instead would waste up to 6
 * chunks (43 % of the queue) on every advert.
 *
 * free = 0 advertises a zero window, which is honest and recoverable: the
 * drain hook sends the owed update as soon as a segment fits again. The old
 * 244 B floor could not be honoured with no free chunk at all.
 */
static uint16_t win_for_free_chunks(uint16_t free_chunks, uint16_t seg_size)
{
    if (seg_size == 0u) seg_size = BLE_ETH_TCP_DEFAULT_MSS;
    if (seg_size > BLE_ETH_TCP_MSS) seg_size = BLE_ETH_TCP_MSS;

    uint16_t frags_per_seg = (uint16_t)((seg_size + BLE_ETH_TX_FRAG_DATA - 1U)
                                        / BLE_ETH_TX_FRAG_DATA);
    uint16_t full = (uint16_t)(free_chunks / frags_per_seg);
    uint16_t rem  = (uint16_t)(free_chunks % frags_per_seg);
    uint32_t win  = (uint32_t)full * seg_size
                    + (uint32_t)rem * BLE_ETH_TX_FRAG_DATA;

    if (win > 0xFFFFU) win = 0xFFFFU;   /* never reached with a 16-slot queue */
    return (uint16_t)win;
}

/* Send the deferred window update, if one is owed and a full MSS now fits.
 *
 * RFC 1122 4.2.3.3: having advertised a window below one MSS, the receiver
 * owes the sender an update once the window grows by a full MSS again. This
 * device violated that and the cost was ~5 s per 4 KiB: the sender applied
 * its own small-window avoidance and waited for a timer instead of sending.
 *
 * Two things had to change for this to work, and the second is the one that
 * matters. Arming used to happen only on a failed PushTargetData, which the
 * old window formula made impossible by design. And even when armed, the
 * update was only attempted from BLE_Eth_PumpTick, which
 * runs from the TX event -- an event that is only scheduled while there are
 * chunks to send. At the moment the queue drains there is nothing left to
 * send, so the pass that drains it is also the last pass: the deferred update
 * would wait for a pump tick that never comes. Hence the call from
 * BLE_Eth_ConsumeTxChunk below, where the room actually appears.
 *
 * Never called from inside txq_lock (send_tcp_frame takes it itself).
 * Returns nothing: if the TX path is momentarily busy the flag stays armed.
 */
static void win_send_pending_update(void)
{
    if (g_tcp_win_update_conn < 0 || g_tcp_win_update_conn >= BLE_ETH_MAX_CONNECTIONS) {
        return;
    }

    uint8_t conn = (uint8_t)g_tcp_win_update_conn;
    ble_eth_conn_t *c = &g_connections[conn];

    if (!c->active || c->tcp_state != BLE_ETH_TCP_ESTABLISHED) return;

    uint32_t irq = txq_lock();
    uint16_t free_chunks = (uint16_t)((BLE_ETH_TX_QUEUE_DEPTH - BLE_ETH_TX_ACK_RESERVE)
                                      - g_tx_queue.count);
    txq_unlock(irq);

    /* Ask the same function the advert uses, not a second estimate: the point
     * of the update is that the *advertised* window reaches one segment again.
     * Both the window and the threshold use the peer's segment size, so the
     * condition means "the update we are about to send actually unblocks the
     * sender". A window still below one segment would be ignored by the
     * sender, the flag would stay cleared and the flow would sit until its
     * persist timer. */
    uint16_t seg = seg_size_for(c);
    if (win_for_free_chunks(free_chunks, seg) < seg) return;

    g_tcp_win_update_conn = -1;
    if (send_tcp_frame(conn, 0x10, NULL, 0)) {
        g_dbg_tcp_win_update++;
    } else {
        g_tcp_win_update_conn = (int8_t)conn;   /* not queued: retry next time */
    }
}

void BLE_Eth_PumpTick(uint32_t now_ms)
{
    /* Occupancy sample at the top of the pass: how much was waiting when the
     * pump got to run. Taken before the ACK-hold logic so it reflects the
     * state the pump actually found. */
    txstat_note_pump();

    /* Window update for a throttled download: once a full MSS segment fits
     * the TX queue again, tell the target with a pure ACK. Without this the
     * target stays silent until its own RTO/persist timer fires, pacing the
     * download direction at retransmission speed. */
    win_send_pending_update();

    if (!g_ack_hold_active) return;

    if (!g_reassembly.in_progress || g_ack_queue.count == 0) {
        /* Message finished (or nothing left to deliver): send now. */
        g_ack_hold_active = false;
        return;
    }

    /* Idle release: no new fragment arrived since the previous poll, so the
     * host is waiting for this ACK before it can send more. Sending now
     * costs one notification but unblocks the host immediately. */
    if (g_ack_push_total == g_ack_push_snapshot) {
        if (++g_ack_idle_polls >= BLE_ETH_ACK_IDLE_RELEASE_POLLS) {
            g_ack_hold_active = false;
            return;
        }
    } else {
        g_ack_idle_polls = 0;
        g_ack_push_snapshot = g_ack_push_total;
    }

    if (g_ack_hold_deadline_ms == 0) {
        g_ack_hold_deadline_ms = now_ms + BLE_ETH_ACK_HOLD_MS;
    } else if ((int32_t)(now_ms - g_ack_hold_deadline_ms) >= 0) {
        g_ack_hold_active = false;
    }
}

bool BLE_Eth_AckHeld(void)
{
    return g_ack_hold_active && g_ack_queue.count > 0;
}

uint16_t BLE_Eth_GetNextTxChunk(uint8_t *buf, uint16_t max_len)
{
    if (max_len == 0) return 0;

    /* The head slot may be reserved but not yet built (producer is an ISR that
     * preempted us; it publishes with ready=1). Spin briefly with interrupts
     * enabled for it to finish instead of taking the lock and missing it. */
    for (uint16_t spin = 0; spin < 4000u; spin++) {
        uint8_t rd = g_tx_queue.rd;
        if (g_tx_queue.count == 0u || g_tx_queue.chunks[rd].ready) break;
        __asm volatile ("nop");
    }

    uint32_t irq = txq_lock();

    /* ACK frames may only jump ahead of data at a frame boundary. While the
     * data head is partially transmitted, splicing an ACK in would land inside
     * another frame and desynchronise the host's byte-stream parser.
     */
    if (g_ack_queue.count > 0 && !g_ack_hold_active &&
        (!g_tx_head_partial || g_tx_queue.count == 0)) {
        ble_eth_ack_chunk_t *ack = &g_ack_queue.chunks[g_ack_queue.rd];
        uint16_t len = ack->len;
        if (len > max_len) len = max_len;
        memcpy(buf, ack->data, len);
        g_ack_get_pending = true;
        txq_unlock(irq);
        return len;
    }

    g_ack_get_pending = false;

    if (g_tx_queue.count == 0) {
        txq_unlock(irq);
        return 0;
    }

    ble_eth_tx_chunk_t *chunk = &g_tx_queue.chunks[g_tx_queue.rd];
    if (!chunk->ready) {
        /* Still reserved and being built; report nothing this pass. */
        txq_unlock(irq);
        return 0;
    }
    uint16_t len = chunk->len;
    if (len > max_len) len = max_len;
    memcpy(buf, chunk->data, len);

    txq_unlock(irq);

    return len;
}

void BLE_Eth_ConsumeTxChunk(uint16_t len)
{
    uint32_t irq = txq_lock();

    if (g_ack_get_pending) {
        g_ack_get_pending = false;
        while (len > 0 && g_ack_queue.count > 0) {
            ble_eth_ack_chunk_t *ack = &g_ack_queue.chunks[g_ack_queue.rd];

            if (len < ack->len) {
                memmove(ack->data, ack->data + len, (size_t)(ack->len - len));
                ack->len = (uint8_t)(ack->len - len);
                txq_unlock(irq);
                return;
            }

            len = (uint16_t)(len - ack->len);

            g_ack_queue.rd++;
            if (g_ack_queue.rd >= BLE_ETH_ACK_QUEUE_DEPTH) g_ack_queue.rd = 0;
            g_ack_queue.count--;
        }

        txq_unlock(irq);
        return;
    }

    while (len > 0 && g_tx_queue.count > 0) {
        ble_eth_tx_chunk_t *chunk = &g_tx_queue.chunks[g_tx_queue.rd];

        if (len < chunk->len) {
            memmove(chunk->data, chunk->data + len, chunk->len - len);
            chunk->len = (uint16_t)(chunk->len - len);
            g_tx_head_partial = true;
            txq_unlock(irq);
            return;
        }

        len = (uint16_t)(len - chunk->len);

        /* The chunk is fully out: timestamp the completion before the slot is
         * recycled, so residence covers enqueue -> last notified byte. */
        txstat_note_ship(g_tx_enq_ms[g_tx_queue.rd]);

        chunk->ready = 0;
        g_tx_queue.rd++;
        if (g_tx_queue.rd >= BLE_ETH_TX_QUEUE_DEPTH) g_tx_queue.rd = 0;
        g_tx_queue.count--;
        g_tx_head_partial = false;
    }

    bool drained = (g_tx_queue.count == 0);
    txq_unlock(irq);

    /* The pass that empties the queue is also the last pass that will run
     * until something new is queued (the TX event is only scheduled while
     * chunks are pending), so an owed window update has to leave now -- a
     * later pump tick is not guaranteed to happen. If more chunks are still
     * queued the pump will get its chance; no need to look here. */
    if (drained) win_send_pending_update();
}

/* ======================== ECM TCP frame generation ======================= */

static uint16_t ecm_get_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t ecm_get_be32(const uint8_t *p)
{
    return (uint32_t)(p[0]) << 24 | (uint32_t)(p[1]) << 16 |
           (uint32_t)(p[2]) << 8  | (uint32_t)(p[3]);
}

static void ecm_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (v >> 8) & 0xFF;
    p[1] = v & 0xFF;
}

static void ecm_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

static uint16_t ip_checksum(const uint8_t *hdr, uint16_t len)
{
    uint32_t sum = 0;
    for (uint16_t i = 0; i < len; i += 2) {
        sum += (uint16_t)(hdr[i] << 8) | hdr[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (~sum) & 0xFFFF;
}

/* TCP checksum: covers pseudo-header + TCP header + payload */
static uint16_t tcp_checksum(const uint8_t *tcp_hdr, uint16_t tcp_len,
                             const uint8_t *src_ip, const uint8_t *dst_ip)
{
    uint32_t sum = 0;

    /* Pseudo-header: src IP + dst IP + zero + protocol + TCP length */
    sum += (uint16_t)(src_ip[0] << 8) | src_ip[1];
    sum += (uint16_t)(src_ip[2] << 8) | src_ip[3];
    sum += (uint16_t)(dst_ip[0] << 8) | dst_ip[1];
    sum += (uint16_t)(dst_ip[2] << 8) | dst_ip[3];
    sum += 0x0006;  /* zero + protocol (TCP=6) */
    sum += tcp_len;  /* TCP length in network byte order */

    /* TCP header + payload */
    for (uint16_t i = 0; i < tcp_len; i += 2) {
        uint16_t word;
        if (i + 1 < tcp_len) {
            word = (uint16_t)(tcp_hdr[i] << 8) | tcp_hdr[i + 1];
        } else {
            word = (uint16_t)(tcp_hdr[i] << 8);  /* pad last odd byte */
        }
        sum += word;
    }

    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (~sum) & 0xFFFF;
}

/* Build Ethernet + IPv4 + TCP frame and send via ECM callback.
   Returns 1 on success, 0 if no callback registered.
   buf is context-private scratch (main-loop or ISR buffer); the ECM queue
   push is serialized by queue_push() itself, so no interrupt lock is needed
   around the build. */
static uint8_t send_tcp_frame_buf(uint8_t conn_id, uint16_t tcp_flags,
                                  const uint8_t *payload, uint16_t payload_len,
                                  uint8_t *buf, uint16_t buf_cap)
{
    if (!g_ecm_tx_cb) return 0;

    ble_eth_conn_t *c = &g_connections[conn_id];
    if (!c->active) return 0;

    /* The SYN carries the MSS option (RFC 879) and it must be on the SYN only:
     * the value is fixed for the connection, so repeating it later is at best
     * ignored. 1460 is what the Ethernet path allows (1514 - 14 Eth - 20 IPv4
     * - 20 TCP). Without the option the target assumes the RFC 1122 default of
     * 536 B, whose 3-fragment segments waste 24 % of every chunk and make the
     * segment count impossible to predict from the chunk budget. */
    uint16_t tcp_hdr_len = 20;
    if (tcp_flags & 0x02) tcp_hdr_len = 24;

    /* Build frame: 14 Eth + 20 IPv4 + 20/24 TCP + payload */
    uint16_t total = 14 + 20 + tcp_hdr_len + payload_len;
    if (total > 1514) return 0;
    if (total > buf_cap) return 0;

    uint16_t off = 0;

    /* Ethernet header */
    memcpy(&buf[off], c->target_mac, 6); off += 6;  /* dst = resolved target MAC */
    memcpy(&buf[off], g_dev_mac, 6);     off += 6;  /* src = device */
    ecm_put_be16(&buf[off], 0x0800); off += 2;   /* EtherType = IPv4 */

    /* IPv4 header */
    uint16_t ip_total = 20 + tcp_hdr_len + payload_len;
    buf[off + 0] = 0x45;              /* v4, IHL=5 */
    buf[off + 1] = 0x00;              /* DSCP */
    ecm_put_be16(&buf[off + 2], ip_total);
    ecm_put_be16(&buf[off + 4], 0x0001); /* identification */
    ecm_put_be16(&buf[off + 6], 0x4000); /* DF */
    buf[off + 8] = 64;                /* TTL */
    buf[off + 9] = 6;                 /* protocol = TCP */
    buf[off + 10] = 0; buf[off + 11] = 0; /* checksum placeholder */
    memcpy(&buf[off + 12], g_dev_ip, 4);    /* src IP */
    memcpy(&buf[off + 16], c->remote_ip, 4); /* dst IP */
    uint16_t ip_chk = ip_checksum(&buf[off], 20);
    ecm_put_be16(&buf[off + 10], ip_chk);
    off += 20;

    /* TCP header */
    ecm_put_be16(&buf[off + 0], c->local_port);   /* src port */
    ecm_put_be16(&buf[off + 2], c->remote_port);  /* dst port */
    ecm_put_be32(&buf[off + 4], c->local_seq);    /* seq */
    ecm_put_be32(&buf[off + 8], c->local_ack);    /* ack */
    buf[off + 12] = (uint8_t)((tcp_hdr_len / 4U) << 4);  /* data offset, 32-bit words */
    buf[off + 13] = tcp_flags;        /* flags */
    /* Advertised receive window = byte count the free TX slots can absorb (this
     * function runs inside the txq_lock critical section, so read the count
     * directly). win_for_free_chunks() does the segment-aware conversion: the
     * window must never promise more than the queue can hold, because a
     * refused fragment prices the whole segment at one retransmission. The
     * segment size is the peer's MSS, not ours -- a 536-byte sender spends
     * 3 chunks per 536 B, so pricing it at 1460 over-commits the queue. */
    {
        uint16_t free_chunks = (uint16_t)(BLE_ETH_TX_QUEUE_DEPTH - BLE_ETH_TX_ACK_RESERVE)
                               - g_tx_queue.count;
        uint16_t seg = seg_size_for(c);
        uint16_t win = win_for_free_chunks(free_chunks, seg);
        ecm_put_be16(&buf[off + 14], win); /* window */

        /* Owe the sender an update: we are about to leave a sub-segment window
         * on the wire, and RFC 1122 4.2.3.3 says a receiver must send a new one
         * once a full MSS fits again. "Full MSS" is the sender's segment size:
         * with a 536-byte peer the update is owed at 536 B, and waiting for
         * 1460 would hold the flow back for no reason. Arming here rather than
         * only on a failed push is essential -- the window is sized so a push
         * never fails, so the failure path alone never arms anything (updates
         * stayed at 0 for every transfer measured). win_send_pending_update()
         * clears the flag and sends. */
        if (win < seg && c->tcp_state == BLE_ETH_TCP_ESTABLISHED) {
            g_tcp_win_update_conn = (int8_t)conn_id;
        }

        wins_note_advert(win, free_chunks, (uint8_t)tcp_flags, payload_len, seg);
    }
    ecm_put_be16(&buf[off + 16], 0);      /* checksum placeholder */
    buf[off + 18] = 0; buf[off + 19] = 0; /* urgent pointer */

    /* Options (SYN only): kind 2, length 4, value 1460 -- MSS 02 04 05 B4. */
    if (tcp_hdr_len > 20U) {
        buf[off + 20] = 0x02;
        buf[off + 21] = 0x04;
        ecm_put_be16(&buf[off + 22], BLE_ETH_TCP_MSS);
    }

    if (payload && payload_len > 0) {
        memcpy(&buf[off + tcp_hdr_len], payload, payload_len);
    }

    /* TCP checksum: pseudo-header + TCP header (with options) + payload */
    uint16_t tcp_len = (uint16_t)(tcp_hdr_len + payload_len);
    uint16_t tcp_chk = tcp_checksum(&buf[off], tcp_len, g_dev_ip, c->remote_ip);
    ecm_put_be16(&buf[off + 16], tcp_chk);
    off += tcp_hdr_len;

    /* Payload */
    if (payload && payload_len > 0) {
        off += payload_len;
    }

    uint8_t queued = g_ecm_tx_cb(buf, total);

    if (!queued) {
        g_eth_tx_fail++;
        USB_DEBUG("BLE-Eth TX drop: len=%d fails=%lu\r\n", total, g_eth_tx_fail);
        return 0;
    }

    /* Advance sequence numbers only after the frame actually left the device;
     * otherwise the host waits forever for data that was never transmitted. */
    if (tcp_flags & 0x02) c->local_seq++;  /* SYN increments seq */
    if (tcp_flags & 0x01) c->local_seq++;  /* FIN increments seq */
    if (payload_len > 0) c->local_seq += payload_len;
    return 1;
}

static uint8_t send_tcp_frame(uint8_t conn_id, uint16_t tcp_flags,
                              const uint8_t *payload, uint16_t payload_len)
{
    return send_tcp_frame_buf(conn_id, tcp_flags, payload, payload_len,
                              g_tcp_tx_frame, (uint16_t)sizeof(g_tcp_tx_frame));
}

static uint8_t send_tcp_frame_isr(uint8_t conn_id, uint16_t tcp_flags,
                                  const uint8_t *payload, uint16_t payload_len)
{
    return send_tcp_frame_buf(conn_id, tcp_flags, payload, payload_len,
                              g_tcp_tx_frame_isr, (uint16_t)sizeof(g_tcp_tx_frame_isr));
}

static uint8_t send_tcp_syn(uint8_t conn_id)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return 0;

    ble_eth_conn_t *c = &g_connections[conn_id];
    uint32_t saved_next_seq = c->local_seq;

    c->local_seq = c->syn_seq;
    uint8_t ok = send_tcp_frame(conn_id, 0x02, NULL, 0);  /* SYN */
    c->local_seq = ok ? (c->syn_seq + 1U) : saved_next_seq;
    return ok;
}

/* Build and send an ARP request for a connection's target IP.
   Sent via ECM bridge so the Mac can forward it to the physical network. */
static void send_arp_request(uint8_t conn_id)
{
    if (!g_ecm_tx_cb) return;

    ble_eth_conn_t *c = &g_connections[conn_id];
    if (!c->active) return;

    uint8_t buf[42];

    /* Ethernet header: always broadcast for ARP requests so the target PC
     * actually receives the frame (its NIC would drop unicast to Mac's MAC). */
    memset(&buf[0], 0xFF, 6);                      /* dst = broadcast */
    memcpy(&buf[6], g_dev_mac, 6);      /* src MAC = device (target-side) */
    buf[12] = 0x08; buf[13] = 0x06;     /* EtherType = ARP */

    /* ARP request */
    buf[14 + 0] = 0x00; buf[14 + 1] = 0x01;  /* hardware type = Ethernet */
    buf[14 + 2] = 0x08; buf[14 + 3] = 0x00;  /* protocol type = IPv4 */
    buf[14 + 4] = 6;  buf[14 + 5] = 4;       /* hlen=6, plen=4 */
    buf[14 + 6] = 0x00; buf[14 + 7] = 0x01;  /* op = ARP request */
    memcpy(&buf[14 + 8], g_dev_mac, 6);       /* sender MAC */
    memcpy(&buf[14 + 14], g_dev_ip, 4);       /* sender IP = firmware target-side */
    memset(&buf[14 + 18], 0x00, 6);           /* target MAC = unknown (zeros) */
    memcpy(&buf[14 + 24], c->remote_ip, 4);   /* target IP = connection target */

    g_ecm_tx_cb(buf, 42);
}

/* ======================== ICMP Echo ====================================== */

static void queue_net_ping_response(uint8_t addr, uint8_t status, uint8_t sent,
                                    uint8_t recv, uint16_t avg_ms)
{
    uint8_t rsp[BLE_ETH_NET_PING_RESP_LEN];
    rsp[0] = status;
    rsp[1] = sent;
    rsp[2] = recv;
    rsp[3] = (uint8_t)(avg_ms >> 8);
    rsp[4] = (uint8_t)(avg_ms & 0xFF);

    uint8_t buf[16];
    uint16_t len = build_frame(buf, addr, BLE_ETH_CMD_NET_PING_RESP,
                               rsp, BLE_ETH_NET_PING_RESP_LEN);
    tx_queue_push_front(buf, len);
}

/* Report the ping outcome and release the slot. Status SUCCESS means at least
 * one echo was answered; the host decides how to present partial loss. */
static void finish_icmp_conn(uint8_t conn_id, uint8_t status)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return;

    ble_eth_conn_t *c = &g_connections[conn_id];
    if (!c->active) return;

    uint8_t addr = c->peer_addr;
    uint8_t sent = c->icmp_sent;
    uint8_t recv = c->icmp_recv;
    uint16_t avg = recv ? (uint16_t)(c->icmp_rtt_sum_ms / recv) : 0u;

    BLE_Eth_FreeConnection(conn_id);
    queue_net_ping_response(addr, status, sent, recv, avg);
}

/* Build Ethernet + IPv4 + ICMP echo request and hand it to the ECM bridge.
 * Mirrors send_tcp_frame(); returns 1 when the bridge accepted the frame. */
static uint8_t send_icmp_echo(uint8_t conn_id)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return 0;
    if (!g_ecm_tx_cb) return 0;

    ble_eth_conn_t *c = &g_connections[conn_id];
    if (!c->active) return 0;

    const uint16_t icmp_len = 8u + 8u;  /* header + transmit timestamp */
    const uint16_t total = 14u + 20u + icmp_len;

    /* Main-loop only (ARP reply / periodic tick); the ISR path has its own
     * buffer, so no interrupt lock is needed around the build. */
    uint8_t *buf = g_tcp_tx_frame;
    uint16_t off = 0;

    c->icmp_tx_tick_ms = systick_ms;
    c->icmp_seq = c->icmp_sent;

    /* Ethernet header */
    memcpy(&buf[off], c->target_mac, 6); off += 6;
    memcpy(&buf[off], g_dev_mac, 6);     off += 6;
    ecm_put_be16(&buf[off], 0x0800); off += 2;

    /* IPv4 header */
    uint16_t ip_total = 20u + icmp_len;
    buf[off + 0] = 0x45;
    buf[off + 1] = 0x00;
    ecm_put_be16(&buf[off + 2], ip_total);
    ecm_put_be16(&buf[off + 4], 0x0001);
    ecm_put_be16(&buf[off + 6], 0x4000);
    buf[off + 8] = 64;
    buf[off + 9] = 1;                 /* protocol = ICMP */
    buf[off + 10] = 0; buf[off + 11] = 0;
    memcpy(&buf[off + 12], g_dev_ip, 4);
    memcpy(&buf[off + 16], c->remote_ip, 4);
    ecm_put_be16(&buf[off + 10], ip_checksum(&buf[off], 20));
    off += 20;

    /* ICMP echo request */
    buf[off + 0] = 8;                 /* type = echo request */
    buf[off + 1] = 0;                 /* code */
    buf[off + 2] = 0; buf[off + 3] = 0;
    ecm_put_be16(&buf[off + 4], c->icmp_ident);
    ecm_put_be16(&buf[off + 6], c->icmp_seq);
    ecm_put_be32(&buf[off + 8], c->icmp_tx_tick_ms);
    ecm_put_be32(&buf[off + 12], 0u);
    /* ICMP checksum covers the message only, with no pseudo-header. */
    ecm_put_be16(&buf[off + 2], ip_checksum(&buf[off], icmp_len));
    off += icmp_len;

    uint8_t queued = g_ecm_tx_cb(buf, total);

    if (!queued) {
        g_eth_tx_fail++;
        USB_DEBUG("BLE-Eth ICMP drop: fails=%lu\r\n", g_eth_tx_fail);
        return 0;
    }

    if (c->icmp_sent < 255u) c->icmp_sent++;
    if (c->icmp_remaining > 0u) c->icmp_remaining--;
    c->icmp_awaiting = 1u;
    return 1;
}

/* Match an inbound ICMP echo reply to a pending ping and fold it into the
 * running totals. Runs from the USBFS ISR, so it only touches conn fields. */
static bool handle_icmp_target_frame(const uint8_t *ip, const uint8_t *icmp,
                                     uint16_t icmp_len)
{
    if (icmp_len < 8u) return false;
    if (icmp[0] != 0u) return false;  /* only echo replies interest us */

    uint8_t src_ip[4];
    memcpy(src_ip, &ip[12], 4);
    uint16_t ident = frame_get_be16(&icmp[4]);
    uint16_t seq = frame_get_be16(&icmp[6]);

    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        ble_eth_conn_t *c = &g_connections[i];
        if (!c->active || !c->is_icmp || !c->icmp_awaiting) continue;
        if (memcmp(c->remote_ip, src_ip, 4) != 0) continue;
        if (ident != c->icmp_ident || seq != c->icmp_seq) continue;

        c->icmp_awaiting = 0u;
        if (c->icmp_recv < 255u) c->icmp_recv++;
        c->icmp_rtt_sum_ms += (uint32_t)(systick_ms - c->icmp_tx_tick_ms);
        PWM_LED_SetBrightness(LED_DIAG_SYN_ACK_RX);
        return true;
    }
    return false;
}

/* Send TCP data through tunnel. Wraps in Ethernet/IPv4/TCP.
 * Payloads larger than the peer's MSS are split into multiple segments:
 * a single oversized frame would exceed the 1514-byte Ethernet MTU and
 * be dropped silently by send_tcp_frame(), stalling the tunnel.
 *
 * The limit is the MSS the *target* advertised in its SYN-ACK, not our own
 * 1460: they are two independent limits, and honouring only ours means
 * overrunning a peer that asked for less (a 576 B interface, a VPN, a mobile
 * link). Remote MSS is set in the SYN-ACK handler and defaults to 536.
 * (BLE_ETH_TCP_MSS / BLE_ETH_TCP_DEFAULT_MSS are defined with the TX queue
 * constants above.) */

void BLE_Eth_SendDataToEth(uint8_t conn_id, const uint8_t *data, uint16_t len)
{
    if (conn_id >= BLE_ETH_MAX_CONNECTIONS) return;
    ble_eth_conn_t *c = &g_connections[conn_id];
    if (!c->active || c->tcp_state != BLE_ETH_TCP_ESTABLISHED) return;

    uint16_t mss = c->remote_mss;
    if (mss == 0u) mss = BLE_ETH_TCP_DEFAULT_MSS;   /* defensive: never 0 */
    if (mss > BLE_ETH_TCP_MSS) mss = BLE_ETH_TCP_MSS;

    uint16_t off = 0U;
    while (off < len) {
        uint16_t seg_len = (uint16_t)(len - off);
        if (seg_len > mss) seg_len = mss;

        /* NCM_Bridge_SendRawFrame() refuses a frame while EP7 is busy or the
         * two-slot ring is full, which happens by design once a burst has
         * more than two segments queued. Dropping here is not a recoverable
         * loss: seq is only advanced for frames that were queued, so the peer
         * receives a contiguous stream and has no reason to ask for the
         * missing bytes.
         *
         * The drain normally happens in the main loop, which is exactly what
         * this path blocks, so a plain spin never makes progress (measured:
         * 20 attempts, still busy). Run the bridge's own TX poll between
         * attempts: it moves queued frames into the endpoint and frees the
         * slot we are waiting for. On ECM the tunnel frames live in their
         * own priority queue (see ECM_Bridge_SendRawFrame), so only a busy
         * target endpoint -- never bulk ECM traffic -- can hold them back. */
        uint8_t queued = 0;
        for (uint8_t attempt = 0; attempt < BLE_ETH_UPLINK_SEND_RETRIES; attempt++) {
            if (send_tcp_frame(conn_id, 0x18, data + off, seg_len)) {  /* PSH+ACK */
                queued = 1;
                break;
            }
            g_dbg_uplink_retry++;
            /* One poll per wait: ECM EP7 stays busy until the target host has
             * taken the IN packet, so extra back-to-back polls only spin. */
#if USB_WORK_MODE_BRIDGE_ECM
            ECM_Bridge_Poll();
#else
            NCM_Bridge_Poll();
#endif
            Delay_Us(BLE_ETH_UPLINK_RETRY_US);
        }
        if (!queued) {
            /* Endpoint wedged or the target link is gone. Stop and keep
             * local_seq consistent with what was actually delivered. */
            g_dbg_uplink_drop++;
            return;
        }
        off = (uint16_t)(off + seg_len);
    }
}

/* ======================== Target frame handler =========================== */

static uint16_t frame_get_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

/* Read the MSS option (RFC 879: kind 2, length 4) out of a segment's options.
 *
 * Walks the option list instead of assuming the MSS is the first one: a peer
 * may prepend NOPs (very common -- it is how stacks align a following option),
 * send SACK-permitted, window scale or timestamps first, or pad. Kind 0 ends
 * the list, kind 1 is a single byte, everything else carries its own length.
 * A truncated or self-contradictory length ends the walk rather than reading
 * past the header: this runs on frames that arrived over a USB link.
 *
 * Returns 0 when the option is absent or malformed; the caller then keeps the
 * RFC 1122 default.
 */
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
        if (kind == 2u && olen == 4u) {
            return frame_get_be16(&tcp[i + 2u]);
        }
        i = (uint16_t)(i + olen);
    }
    return 0;
}

bool BLE_Eth_HandleTargetFrame(const uint8_t *frame, uint16_t len)
{
    if (!frame || len < 14u) return false;

    uint16_t off = 0;

    /* Parse Ethernet header (handle VLAN tags) */
    uint16_t eth_type = frame_get_be16(&frame[12]);
    off = 14u;
    while ((eth_type == 0x8100u || eth_type == 0x88A8u) && off + 4u <= len) {
        eth_type = frame_get_be16(&frame[off + 2]);
        off += 4;
    }

    if (eth_type != 0x0800u || off + 20u > len) return false;  /* not IPv4 */

    const uint8_t *ip = &frame[off];
    if ((ip[0] >> 4) != 4u) return false;

    uint16_t ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < 20u) return false;

    /* The IPv4 total length bounds the L4 message; without this check a
     * truncated frame yields an underflowed length and the payload pointer
     * runs past the received buffer. */
    uint16_t ip_total = frame_get_be16(&ip[2]);
    if (ip_total < ip_header_len) return false;
    if ((uint32_t)off + ip_total > (uint32_t)len) return false;

    if (ip[9] == 1u) {
        return handle_icmp_target_frame(ip, &frame[off + ip_header_len],
                                        (uint16_t)(ip_total - ip_header_len));
    }

    if (ip[9] != 6u) return false;  /* not TCP */
    if (off + ip_header_len + 20u > len) return false;

    const uint8_t *tcp = &frame[off + ip_header_len];
    uint16_t tcp_segment_len = (uint16_t)(ip_total - ip_header_len);
    uint16_t tcp_header_len = (uint16_t)((tcp[12] >> 4) * 4u);
    if (tcp_header_len < 20u || tcp_header_len > tcp_segment_len) return false;

    uint8_t tcp_flags = tcp[13];
    uint32_t remote_seq = ecm_get_be32(&tcp[4]);
    uint32_t remote_ack = ecm_get_be32(&tcp[8]);
    uint16_t tcp_payload_len = tcp_segment_len - tcp_header_len;

    /* Extract source/dest IP and ports from the frame */
    uint8_t src_ip[4];
    memcpy(src_ip, &ip[12], 4);
    uint8_t dst_ip[4];
    memcpy(dst_ip, &ip[16], 4);
    uint16_t src_port = frame_get_be16(&tcp[0]);
    uint16_t dst_port = frame_get_be16(&tcp[2]);

    /* Match against active connections using full 4-tuple:
     * remote_ip:remote_port == src_ip:src_port  AND
     * local_port == dst_port */
    int8_t conn_id = -1;
    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        if (g_connections[i].active &&
            memcmp(g_connections[i].remote_ip, src_ip, 4) == 0 &&
            g_connections[i].remote_port == src_port &&
            g_connections[i].local_port == dst_port) {
            conn_id = (int8_t)i;
            break;
        }
    }

    if (conn_id < 0) {
        /* TUN-1 diagnostics: characterize WHY no active connection matched.
         * half_local  - dst_port equals some active local_port (the target
         *               answered on a port we no longer use / never used)
         * half_remote - remote_ip+remote_port match an active conn (only the
         *               local_port side of the tuple is off) */
        g_dbg_tcp_no_match++;
        for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
            if (g_connections[i].active &&
                g_connections[i].local_port == dst_port) {
                g_dbg_tcp_half_local++;
                break;
            }
        }
        for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
            if (g_connections[i].active &&
                memcmp(g_connections[i].remote_ip, src_ip, 4) == 0 &&
                g_connections[i].remote_port == src_port) {
                g_dbg_tcp_half_remote++;
                break;
            }
        }
        return false;
    }

    ble_eth_conn_t *c = &g_connections[(uint8_t)conn_id];

    /* Handle SYN-ACK: complete TCP handshake */
    if ((tcp_flags & 0x12) == 0x12) {  /* SYN+ACK */
        PWM_LED_SetBrightness(LED_DIAG_SYN_ACK_RX);  // LED pattern 92: SYN-ACK received
        if (c->tcp_state == BLE_ETH_TCP_ESTABLISHED) {
            g_dbg_tcp_synack_dup++;  /* late/dup SYN-ACK on a live conn */
        }
        g_dbg_tcp_synack++;
        c->tcp_state = BLE_ETH_TCP_ESTABLISHED;
        c->arp_timeout_ticks = 0;
        c->syn_retries_left = 0;
        c->remote_seq = remote_seq;
        c->remote_ack = remote_ack;
        c->local_ack = remote_seq + 1;  /* ACK the SYN */

        /* The target's MSS decides how we segment the upload direction. It is
         * fixed for the connection, so read it once, here. 0 means "no option"
         * (or one we could not parse) -- stay on the RFC 1122 default rather
         * than on our own 1460, which would violate the peer's limit. */
        {
            uint16_t mss = tcp_parse_mss(tcp, tcp_header_len);
            if (mss > BLE_ETH_TCP_MSS) mss = BLE_ETH_TCP_MSS;
            c->remote_mss = (mss != 0u) ? mss : BLE_ETH_TCP_DEFAULT_MSS;
        }

        send_tcp_frame_isr((uint8_t)conn_id, 0x10, NULL, 0);  /* ACK */
        queue_connect_response(c->peer_addr, (uint8_t)conn_id, BLE_ETH_STATUS_SUCCESS);
        evt_conn_opened((uint8_t)conn_id, BLE_ETH_STATUS_SUCCESS);
        return true;
    }

    /* Handle RST: connection refused */
    if (tcp_flags & 0x04) {
        g_dbg_tcp_rst_rx++;
        uint8_t was_connecting = (c->tcp_state == BLE_ETH_TCP_SYN_SENT) ? 1u : 0u;
        c->tcp_state = BLE_ETH_TCP_CLOSED;
        c->active = false;
        if (was_connecting) {
            queue_connect_response(c->peer_addr, BLE_ETH_INVALID_CONN_ID, BLE_ETH_STATUS_NO_ROUTE);
            return true;
        }
        return false;
    }

    /* Update ack number from target's response */
    if (remote_ack > c->remote_ack) {
        c->remote_ack = remote_ack;
    }

    /* Handle pure ACKs from target */
    if (tcp_payload_len == 0) return false;



    /* Only forward in-order TCP payload. Any silent drop while advancing ACK
     * will corrupt the byte stream (e.g. SSH MAC errors). Apply backpressure by
     * withholding ACK advancement when the BLE TX queue is full.
     */
    uint32_t expected_seq = c->local_ack;
    if (remote_seq != expected_seq) {
        /* Duplicate or out-of-order segment: don't forward; just ACK what we've
         * already accepted.
         */
        g_dbg_tcp_seq_mism++;
        send_tcp_frame_isr((uint8_t)conn_id, 0x10, NULL, 0);
        return true;
    }

    /* Push TCP payload back to BLE host */
    const uint8_t *tcp_payload = &tcp[tcp_header_len];
    bool pushed = BLE_Eth_PushTargetData((uint8_t)conn_id, tcp_payload, tcp_payload_len);
    if (pushed) {
        c->local_ack = remote_seq + tcp_payload_len;
        g_dbg_tcp_fwd_ok++;
        g_tcp_win_update_conn = -1;  /* this ACK already carries a fresh window */
    } else {
        g_dbg_tcp_fwd_fail++;
        /* Throttled: the dup-ACK below advertises the tight window. Ask
         * PumpTick to send a pure window-update ACK once the queue has
         * drained, so the target is not paced by its own RTO timer. */
        g_tcp_win_update_conn = (int8_t)conn_id;
    }
    send_tcp_frame_isr((uint8_t)conn_id, 0x10, NULL, 0);  /* ACK received data (or dup-ACK for backpressure) */
    return pushed;
}

/* ======================== Public API ===================================== */

void BLE_Eth_ResetParser(void)
{
    g_parser.state = BLE_ETH_PARSER_WAIT_HEAD1;
    g_parser.rx_index = 0;
    g_parser.checksum = 0;
    reassembly_clear();
}

/* Drop all tunnel state. When notify_host is set, queue a CONN_CLOSED frame
 * per connection so the host-side proxy knows to reconnect; the TX queue is
 * cleared first so stale DATA_PUSH chunks cannot precede the close frame. */
static void reset_all_tunnels(uint8_t notify_host, uint8_t status)
{
    uint8_t buf[16];

    tx_queue_clear();
    reassembly_clear();
    g_last_data_ack.valid = false;

    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        ble_eth_conn_t *c = &g_connections[i];
        if (!c->active) continue;

        if (!c->is_icmp &&
            (c->tcp_state == BLE_ETH_TCP_ESTABLISHED ||
             c->tcp_state == BLE_ETH_TCP_SYN_SENT)) {
            send_tcp_frame(i, 0x14, NULL, 0);  /* RST+ACK to target */
        }

        if (notify_host) {
            uint8_t rsp[2] = { i, status };
            uint16_t len = build_frame(buf, c->peer_addr,
                                       BLE_ETH_CMD_CONN_CLOSED,
                                       rsp, sizeof(rsp));
            tx_queue_push_front(buf, len);
        }

        BLE_Eth_FreeConnection(i);
        evt_conn_closed(i, status);
    }
}

void BLE_Eth_OnLinkLost(void)
{
    reset_all_tunnels(0, BLE_ETH_STATUS_SUCCESS);
    BLE_Eth_ResetParser();
}

void BLE_Eth_ResetAllTunnels(uint8_t status)
{
    reset_all_tunnels(1, status);
}

bool BLE_Eth_HasActiveTunnel(void)
{
    for (uint8_t i = 0; i < BLE_ETH_MAX_CONNECTIONS; i++) {
        if (g_connections[i].active &&
            g_connections[i].tcp_state == BLE_ETH_TCP_ESTABLISHED) {
            return true;
        }
    }
    return false;
}

bool BLE_Eth_AutoConnect(void)
{
    if (!DefaultTargetConfig_IsEnabled()) {
        return false;
    }

    uint8_t ip[4];
    DefaultTargetConfig_GetIP(ip);
    uint16_t port = DefaultTargetConfig_GetPort();


    uint8_t conn_id = BLE_Eth_AllocConnection(ip, port);
    if (conn_id == BLE_ETH_INVALID_CONN_ID) {
        return false;
    }

    if (!g_host_mac_valid) {
        memcpy(g_host_mac_learned, g_host_mac, 6);
        g_host_mac_valid = true;
    }

    ble_eth_conn_t *c = &g_connections[conn_id];
    c->peer_addr = 0;
    c->syn_retries_left = BLE_ETH_SYN_MAX_RETRIES;
    /* Start in ARP_PENDING so we discover the target PC's actual MAC
     * before sending the SYN. The SYN will be sent after the ARP reply
     * arrives (in BLE_Eth_HandleArpReply) or via SYN retry timer. */
    c->tcp_state = BLE_ETH_TCP_ARP_PENDING;
    c->arp_timeout_ticks = BLE_ETH_SYN_RETRY_TICKS;

    send_arp_request(conn_id);

    return true;
}

#endif /* USB_WORK_MODE_BRIDGE_TUNNEL */

#ifdef ENABLE_BLE
/* ======================== WCH LL duplicate-RX workaround ==================
 *
 * libwchble.a runs ble_ll_chkcrc() -- the AES-CCM/MIC validation of the
 * received PDU -- before LL_ConnectFlowcontrolRx() checks whether the PDU is
 * a retransmission (same SN as the packet already accepted).  A slave whose
 * empty-PDU ACK was missed by the central therefore receives the same
 * encrypted PDU again; the AES engine decrypts it with the already advanced
 * RX counter, flags a MIC failure (chkcrc returns 0x0e) and ll_slave_process
 * counts it in the consecutive-MIC-failure counter at conn+25.  Sixteen
 * consecutive retransmissions make the slave terminate the link with 0x3d
 * (MIC Failure).
 *
 * Hook 1 (tools/patch_ll_dupmic.py): if chkcrc returned 0x0e but the header
 * SN differs from LL_ConnectFlowcontrolRx's expected SN (bit2 of conn+12),
 * the PDU is a retransmission of the last accepted packet; report success so
 * the library takes its own duplicate path -- discard, re-ACK, no RX-counter
 * bump, no MIC-failure count.
 *
 * Hook 2 (counter resync): a genuine MIC failure on a *new* SN packet means
 * the peer encrypted it with a different packetCounter than our RX counter
 * (conn+236).  With the RTL8761B host controller this happens sporadically
 * while the host USB bus is loaded: the controller's TX packetCounter slips
 * ahead of the peer.  The library would retry the same PDU until 16
 * consecutive MIC failures and kill the link.  Instead, on each genuine
 * failure we park conn+236 at a nearby candidate (orig+1, orig-1, orig+2,
 * orig-2, ...); the host retransmits the same PDU after every failed ACK, so
 * a matching candidate validates the MIC on the retransmission, the library
 * accepts the packet and realigns -- no link drop, no data loss.  If no
 * candidate matches, the counter is restored and the normal 0x3d
 * termination runs its course.
 */
volatile uint16_t g_dbg_mic_calls = 0;
volatile uint16_t g_dbg_mic_map = 0;
volatile uint16_t g_dbg_mic_unmap = 0;
volatile uint16_t g_dbg_mic_other = 0;
volatile uint16_t g_dbg_mic_rs_try = 0;
volatile uint16_t g_dbg_mic_rs_ok = 0;
volatile int8_t   g_dbg_mic_rs_k = 0;
volatile uint8_t  g_dbg_mic_rs_state = 0;
volatile uint32_t g_dbg_mic_rs_orig = 0;
volatile uint16_t g_dbg_mic_drop = 0;
/* Last-hook-call snapshot of link state (updated on every call). */
volatile uint8_t  g_dbg_st_c1 = 0, g_dbg_st_c12 = 0, g_dbg_st_c13 = 0, g_dbg_st_c15 = 0;
volatile uint8_t  g_dbg_st_c17 = 0, g_dbg_st_c22 = 0, g_dbg_st_c25 = 0, g_dbg_st_c26 = 0;
volatile uint16_t g_dbg_st_c66 = 0;
volatile uint32_t g_dbg_st_c288 = 0;
/* TX-side observation (direction B: host RX counter vs device TX counter). */
volatile uint16_t g_dbg_tx_cnt = 0;      /* conn+228 low 16 at hook */
volatile uint8_t  g_dbg_tx_c232 = 0;
volatile uint8_t  g_dbg_tx_sn = 0;       /* conn+12 bit3 at hook */
volatile uint8_t  g_dbg_tx_hdr = 0;      /* received PDU header byte at hook */
volatile uint8_t  g_dbg_tx_pend = 0;     /* conn+21 pending TX length at hook */
volatile uint8_t  g_dbg_tx_c15 = 0;      /* conn+15 at hook */
volatile uint16_t g_dbg_tx_step = 0;     /* new PDU loaded: cnt+1 and SN toggled */
volatile uint16_t g_dbg_tx_same = 0;     /* no TX counter/SN change between hooks */
volatile uint16_t g_dbg_tx_anom = 0;     /* cnt/SN changed inconsistently */
volatile uint8_t  g_dbg_tx_anom_d = 0;
volatile uint8_t  g_dbg_tx_anom_sn = 0;
volatile uint8_t  g_dbg_tx_anom_nesn = 0;
volatile uint8_t  g_dbg_tx_anom_c12 = 0;
volatile uint16_t g_dbg_tx_prev = 0;
volatile uint8_t  g_dbg_tx_prev_sn = 0;
volatile uint8_t  g_dbg_tx_seen = 0;
/* Per-hook-call event ring (last 16 ll_slave_process RX checks). */
#define DBG_RING_N 16
volatile uint32_t g_dbg_ring[DBG_RING_N][4];
volatile uint8_t  g_dbg_ring_idx = 0;

/* TX encryption event ring: one entry per AES_DevPktEnc call in
 * ll_slave_process (i.e. every encrypted PDU actually handed to the radio,
 * including re-encryptions of retransmissions). */
#define DBG_ENC_N 16
volatile uint32_t g_dbg_enc[DBG_ENC_N][2];
volatile uint8_t  g_dbg_enc_idx = 0;

__attribute__((used)) void ble_ll_tx_enc_record(uint32_t conn)
{
    uint8_t i = (uint8_t)(g_dbg_enc_idx & (DBG_ENC_N - 1u));
    uint32_t cnt = *(volatile uint16_t *)(conn + 228u);
    uint32_t len = *(volatile uint8_t *)(conn + 21u);
    uint32_t c12 = *(volatile uint8_t *)(conn + 12u);
    uint32_t c19 = *(volatile uint8_t *)(conn + 19u);
    uint32_t c27 = *(volatile uint8_t *)(conn + 27u);
    uint32_t c15 = *(volatile uint8_t *)(conn + 15u);
    uint32_t buf0 = 0;
    uint32_t txb = *(volatile uint32_t *)(conn + 272u);
    if (txb >= 0x20000000u && txb < 0x20010000u) buf0 = *(volatile uint8_t *)txb;
    g_dbg_enc[i][0] = cnt | (len << 16) | (c12 << 24);
    g_dbg_enc[i][1] = c19 | (c27 << 8) | (c15 << 16) | (buf0 << 24);
    g_dbg_enc_idx++;
}

extern volatile uint32_t systick_ms;

#define MIC_RS_TRIES 8

__attribute__((used)) uint32_t ble_ll_rx_dupmic_fixup(uint32_t conn, uint32_t res)
{
    uint32_t r = res & 0xFFu;
    { uint32_t sp_; __asm volatile ("mv %0, sp" : "=r"(sp_)); if (sp_ < g_dbg_min_sp) g_dbg_min_sp = sp_; }
    uint32_t pdu = *(volatile uint32_t *)(conn + 276u);
    uint32_t hdr = 0, expected_sn = (*(volatile uint8_t *)(conn + 12u) >> 2) & 1u;
    uint32_t rxcnt = *(volatile uint32_t *)(conn + 236u);

    if (pdu >= 0x20000000u && pdu < 0x20010000u) hdr = *(volatile uint8_t *)pdu;

    g_dbg_mic_calls++;
    g_dbg_st_c1 = *(volatile uint8_t *)(conn + 1u);
    g_dbg_st_c12 = *(volatile uint8_t *)(conn + 12u);
    g_dbg_st_c13 = *(volatile uint8_t *)(conn + 13u);
    g_dbg_st_c15 = *(volatile uint8_t *)(conn + 15u);
    g_dbg_st_c17 = *(volatile uint8_t *)(conn + 17u);
    g_dbg_st_c22 = *(volatile uint8_t *)(conn + 22u);
    g_dbg_st_c25 = *(volatile uint8_t *)(conn + 25u);
    g_dbg_st_c26 = *(volatile uint8_t *)(conn + 26u);
    g_dbg_st_c66 = *(volatile uint16_t *)(conn + 66u);
    g_dbg_st_c288 = *(volatile uint32_t *)(conn + 288u);

    {
        uint8_t ri = (uint8_t)(g_dbg_ring_idx & (DBG_RING_N - 1u));
        g_dbg_ring[ri][0] = (hdr & 0xFFu) | ((r & 0xFFu) << 8) |
                            ((uint32_t)g_dbg_st_c12 << 16) | ((uint32_t)g_dbg_st_c17 << 24);
        g_dbg_ring[ri][1] = (uint32_t)g_dbg_st_c13 | ((uint32_t)g_dbg_st_c22 << 8) |
                            ((uint32_t)(*(volatile uint8_t *)(conn + 23u)) << 16) |
                            ((uint32_t)(*(volatile uint8_t *)(conn + 16u)) << 24);
        g_dbg_ring[ri][2] = (uint32_t)(*(volatile uint8_t *)(conn + 21u)) |
                            ((uint32_t)(*(volatile uint8_t *)(conn + 27u)) << 8) |
                            ((uint32_t)(*(volatile uint8_t *)(conn + 76u)) << 16) |
                            ((uint32_t)g_dbg_st_c15 << 24);
        g_dbg_ring[ri][3] = (uint32_t)(*(volatile uint16_t *)(conn + 228u)) |
                            ((uint32_t)(*(volatile uint16_t *)(conn + 236u)) << 16);
        g_dbg_ring_idx++;
    }

    {
        uint16_t cnt = *(volatile uint16_t *)(conn + 228u);
        uint8_t c12 = *(volatile uint8_t *)(conn + 12u);
        uint8_t sn = (uint8_t)((c12 >> 3) & 1u);
        uint8_t nesn = (uint8_t)((hdr >> 2) & 1u);
        g_dbg_tx_cnt = cnt;
        g_dbg_tx_c232 = *(volatile uint8_t *)(conn + 232u);
        g_dbg_tx_sn = sn;
        g_dbg_tx_hdr = (uint8_t)hdr;
        g_dbg_tx_pend = *(volatile uint8_t *)(conn + 21u);
        g_dbg_tx_c15 = *(volatile uint8_t *)(conn + 15u);
        if (g_dbg_tx_seen) {
            uint16_t d = (uint16_t)(cnt - g_dbg_tx_prev);
            uint8_t snc = (uint8_t)(sn != g_dbg_tx_prev_sn);
            if (d == 0u && snc == 0u) {
                g_dbg_tx_same++;
            } else if (d == 1u && snc != 0u) {
                g_dbg_tx_step++;
            } else {
                g_dbg_tx_anom++;
                g_dbg_tx_anom_d = (uint8_t)d;
                g_dbg_tx_anom_sn = snc;
                g_dbg_tx_anom_nesn = nesn;
                g_dbg_tx_anom_c12 = c12;
            }
        }
        g_dbg_tx_seen = 1;
        g_dbg_tx_prev = cnt;
        g_dbg_tx_prev_sn = sn;
    }

    if (r == 0u) {
        if (g_dbg_mic_rs_state != 0 && pdu >= 0x20000000u && pdu < 0x20010000u &&
            *(volatile uint8_t *)(pdu + 1u) != 0u) {
            g_dbg_mic_rs_ok++;
            g_dbg_mic_rs_k = (int8_t)(rxcnt - g_dbg_mic_rs_orig);
            g_dbg_mic_rs_state = 0;
            /* Resynced PDU validated on the candidate counter.  If it is a
             * continuation fragment (LLID=1) accepted out of sequence (its
             * start fragment was lost when the tx counter slipped), the host
             * stack's HOST_RecvDataPackets() rejects it forever and the whole
             * LL data report path stalls.  Strip LLID to 0 so SN/RX counter
             * still advance (peer gets its ACK) but the payload is dropped;
             * the upper layer tunnel protocol retransmits the lost frame. */
            if ((hdr & 3u) == 1u) {
                *(volatile uint8_t *)pdu = (uint8_t)(hdr & 0xFCu);
                g_dbg_mic_drop++;
            }
        }
        return res;
    }
    if (r == 0x0Eu) {
        if (pdu >= 0x20000000u && pdu < 0x20010000u) {
            if (((hdr >> 3) & 1u) != expected_sn) {
                g_dbg_mic_map++;
                return 0u;   /* retransmission of last accepted PDU */
            }
            g_dbg_mic_unmap++;
            if (g_dbg_mic_rs_state == 0) {
                g_dbg_mic_rs_orig = rxcnt;
            }
            if (g_dbg_mic_rs_state < MIC_RS_TRIES) {
                int32_t k = (g_dbg_mic_rs_state & 1) ? -(int32_t)((g_dbg_mic_rs_state + 1) >> 1)
                                                     :  (int32_t)((g_dbg_mic_rs_state >> 1) + 1);
                g_dbg_mic_rs_state++;
                *(volatile uint32_t *)(conn + 236u) = (uint32_t)(g_dbg_mic_rs_orig + k);
                g_dbg_mic_rs_try++;
                g_dbg_mic_rs_k = (int8_t)k;
            } else if (g_dbg_mic_rs_state == MIC_RS_TRIES) {
                *(volatile uint32_t *)(conn + 236u) = g_dbg_mic_rs_orig;
                g_dbg_mic_rs_state++;
                g_dbg_mic_rs_k = 0;
            }
            return res;
        }
        g_dbg_mic_unmap++;
        return res;
    }
    g_dbg_mic_other++;
    return res;
}

__asm__(
    ".section .text.ble_ll_fixup, \"ax\"\n"
    ".option push\n"
    ".option norvc\n"
    ".align 2\n"
    ".global ble_ll_rx_dupmic_hook\n"
    "ble_ll_rx_dupmic_hook:\n"
    "  addi sp, sp, -32\n"
    "  sw ra, 28(sp)\n"
    /* Run the original validation first: a0..a3 are still the exact
     * arguments (PDU pointer, encryption flag, two status out-pointers)
     * that the call site had put in place.  chkcrc returns its status in
     * a0 (0x00 ok, 0x06 status mismatch, 0x0e MIC failure). */
    "  call ble_ll_chkcrc\n"
    "  mv a1, a0\n"          /* res = chkcrc result */
    "  mv a0, s0\n"          /* conn (ll_slave_process keeps it in s0) */
    "  call ble_ll_rx_dupmic_fixup\n"
    "  lw ra, 28(sp)\n"
    "  addi sp, sp, 32\n"
    "  lla a5, gBleIPPara\n"
    "  sb a0, 6(a5)\n"       /* instruction replaced by the patch */
    "  lla t6, ble_ll_rx_dupmic_resume\n"
    "  lw t6, 0(t6)\n"
    "  jr t6\n"
    ".align 2\n"
    ".global ble_ll_rx_dupmic_resume\n"
    "ble_ll_rx_dupmic_resume:\n"
    "  .word 0\n"
    ".align 2\n"
    ".global ble_ll_tx_enc_hook\n"
    "ble_ll_tx_enc_hook:\n"
    "  addi sp, sp, -12\n"
    "  sw a0, 8(sp)\n"
    "  sw a1, 4(sp)\n"
    "  mv a0, a1\n"
    "  call ble_ll_tx_enc_record\n"
    "  lw a1, 4(sp)\n"
    "  lw a0, 8(sp)\n"
    "  lla t6, ble_ll_tx_enc_resume\n"
    "  lw ra, 0(t6)\n"
    "  addi sp, sp, 12\n"
    "  j AES_DevPktEnc\n"
    "  .align 2\n"
    ".global ble_ll_tx_enc_resume\n"
    "ble_ll_tx_enc_resume:\n"
    "  .word 0\n"
    ".option pop\n"
);
#endif /* ENABLE_BLE */
