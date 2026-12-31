/********************************** (C) COPYRIGHT *******************************
 * File Name          : midi_bridge.c
 * Description        : Embedded USB-MIDI bridge for mode 2 (HID+UAC+ACM).
 *                      Moves 4-byte USB-MIDI Event Packets verbatim between
 *                      Host-side USBLIB EP6 (0x06/0x86) and Target-side USBFS
 *                      EP7 (0x07/0x87) through two 16-event SPSC mailboxes.
 *******************************************************************************/
#include "midi_bridge.h"

#if USB_WORK_MODE_HOST_UAC_MIDI

#include <string.h>
#include "usb_lib.h"
#include "usb_desc.h"
#include "usb_prop.h"
#include "ch32v20x_usbfs_device.h"

extern uint8_t USBD_Endp6_Busy;   /* defined in APP/USBLIB/CONFIG/usb_endp.c */

typedef struct {
    uint8_t  data[MIDI_MBOX_BYTES];
    uint16_t wr;                  /* bytes pushed so far (mod 65536, step 4) */
    uint16_t rd;                  /* bytes consumed so far (mod 65536, step 4) */
} midi_mbox_t;

static midi_mbox_t s_h2t;         /* Host PC  -> Target PC */
static midi_mbox_t s_t2h;         /* Target PC -> Host PC */
MIDI_BridgeStats_t g_midi_stats;

/* Same PRIMASK save/restore idiom as ecm_bridge.c. */
static inline uint32_t midi_irq_save(void)
{
    uint32_t csr;
    __asm volatile ("csrr %0, 0x800" : "=r"(csr));
    __disable_irq();
    return (csr >> 3) & 0x1u;
}

static inline void midi_irq_restore(uint32_t state)
{
    if (state) {
        __enable_irq();
    }
}

/* Append whole Event Packets; if the mailbox is full the oldest events are
 * dropped so the newest MIDI traffic survives (real-time stream tolerance). */
static uint16_t mbox_push(midi_mbox_t *m, const uint8_t *src, uint16_t len,
                          uint16_t *dropped)
{
    uint16_t want, used, space, drop, i;

    *dropped = 0;
    want = (uint16_t)(len & (uint16_t)~3u);
    if (want == 0) {
        return 0;
    }
    if (want > MIDI_MBOX_BYTES) {
        *dropped = (uint16_t)(want - MIDI_MBOX_BYTES);
        src += *dropped;
        want = MIDI_MBOX_BYTES;
    }
    used = (uint16_t)(m->wr - m->rd);
    space = (uint16_t)(MIDI_MBOX_BYTES - used);
    if (want > space) {
        drop = (uint16_t)(want - space);
        m->rd = (uint16_t)(m->rd + drop);
        *dropped = (uint16_t)(*dropped + drop);
    }
    for (i = 0; i < want; i += 4) {
        uint16_t idx = (uint16_t)((m->wr + i) & (MIDI_MBOX_BYTES - 1u));
        memcpy(&m->data[idx], &src[i], 4);
    }
    m->wr = (uint16_t)(m->wr + want);
    return want;
}

static uint16_t mbox_peek(const midi_mbox_t *m, uint8_t *out, uint16_t max_len)
{
    uint16_t used = (uint16_t)(m->wr - m->rd);
    uint16_t n = (used < max_len) ? used : max_len;
    uint16_t i;

    n = (uint16_t)(n & (uint16_t)~3u);
    for (i = 0; i < n; i += 4) {
        uint16_t idx = (uint16_t)((m->rd + i) & (MIDI_MBOX_BYTES - 1u));
        memcpy(&out[i], &m->data[idx], 4);
    }
    return n;
}

static void mbox_commit(midi_mbox_t *m, uint16_t n)
{
    m->rd = (uint16_t)(m->rd + (n & (uint16_t)~3u));
}

void MIDI_H2T_Push(const uint8_t *data, uint16_t len)
{
    uint32_t irq;
    uint16_t accepted, dropped;

    if (data == 0 || len < 4) {
        return;
    }
    irq = midi_irq_save();
    accepted = mbox_push(&s_h2t, data, len, &dropped);
    g_midi_stats.h2t_pushed  += (uint32_t)(accepted >> 2);
    g_midi_stats.h2t_dropped += (uint32_t)(dropped >> 2);
    g_midi_stats.h2t_pending  = (uint32_t)((uint16_t)(s_h2t.wr - s_h2t.rd) >> 2);
    midi_irq_restore(irq);
}

void MIDI_T2H_Push(const uint8_t *data, uint16_t len)
{
    uint32_t irq;
    uint16_t accepted, dropped;

    if (data == 0 || len < 4) {
        return;
    }
    irq = midi_irq_save();
    accepted = mbox_push(&s_t2h, data, len, &dropped);
    g_midi_stats.t2h_pushed  += (uint32_t)(accepted >> 2);
    g_midi_stats.t2h_dropped += (uint32_t)(dropped >> 2);
    g_midi_stats.t2h_pending  = (uint32_t)((uint16_t)(s_t2h.wr - s_t2h.rd) >> 2);
    midi_irq_restore(irq);
}

void MIDI_Bridge_Init(void)
{
    uint32_t irq = midi_irq_save();
    s_h2t.wr = 0;
    s_h2t.rd = 0;
    s_t2h.wr = 0;
    s_t2h.rd = 0;
    memset(&g_midi_stats, 0, sizeof(g_midi_stats));
    midi_irq_restore(irq);
}

void MIDI_Bridge_Poll(void)
{
    uint8_t pkt[MIDI_TARGET_EP_MPS];
    uint16_t n;
    uint32_t irq;

    /* Target PC -> Host PC: t2h mailbox -> USBLIB EP6 IN (0x86). */
    if (!USBD_Endp6_Busy) {
        irq = midi_irq_save();
        n = mbox_peek(&s_t2h, pkt, MIDI_HOST_EP_MPS);
        midi_irq_restore(irq);
        if (n > 0) {
            if (USBD_ENDPx_DataUp(ENDP6, pkt, n) == USB_SUCCESS) {
                irq = midi_irq_save();
                mbox_commit(&s_t2h, n);
                g_midi_stats.t2h_sent += (uint32_t)(n >> 2);
                g_midi_stats.t2h_pending = (uint32_t)((uint16_t)(s_t2h.wr - s_t2h.rd) >> 2);
                midi_irq_restore(irq);
            }
        }
    }

    /* Host PC -> Target PC: h2t mailbox -> USBFS EP7 IN (0x87). */
    if (!USBFS_Endp_Busy[DEF_UEP7]) {
        irq = midi_irq_save();
        n = mbox_peek(&s_h2t, pkt, MIDI_TARGET_EP_MPS);
        midi_irq_restore(irq);
        if (n > 0) {
            if (USBFS_Endp_DataUp(DEF_UEP7, pkt, n, 0) == READY) {
                irq = midi_irq_save();
                mbox_commit(&s_h2t, n);
                g_midi_stats.h2t_sent += (uint32_t)(n >> 2);
                g_midi_stats.h2t_pending = (uint32_t)((uint16_t)(s_h2t.wr - s_h2t.rd) >> 2);
                midi_irq_restore(irq);
            }
        }
    }
}

#endif /* USB_WORK_MODE_HOST_UAC_MIDI */
