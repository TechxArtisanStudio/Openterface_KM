#include "km_ring.h"
#include "ch32v20x_usbfs_device.h"
#include "usb_lib.h"
#include "usb_desc.h"
#include "usb_prop.h"
#include "usb_mode_config.h"
#include "UART.h"

#include <string.h>
#include <stdarg.h>


/* Global queues */
KB_Queue_t kb_queue;
MS_Rel_Queue_t ms_rel_queue;
MS_Abs_Queue_t ms_abs_queue;
Resp_Queue_t resp_queue;
Media_Queue_t media_queue;

/* Extern variables */
extern uint8_t USBD_Endp3_Busy;

/* Fragmented ACM-IN response sender (EP3 bulk IN).
 * EP3 IN MPS is 16 B in classic Host-ACM modes (DEF_USBD_MAX_PACK_SIZE) and
 * 64 B in ECM bridge modes; CH9329 replies can be up to 64 B. A reply larger
 * than one packet is staged here and handed to EP3 one MPS-sized chunk per
 * completion (USBD_Endp3_Busy, cleared in EP3_IN_Callback). If the reply
 * length is an exact multiple of the MPS, a ZLP terminates the transfer so
 * the host bulk-IN URB completes without waiting for more data. */
static uint8_t resp_tx_buf[64];
static uint8_t resp_tx_len;
static uint8_t resp_tx_off;
static uint8_t resp_tx_zlp;

/* Initialize queues */
void Queue_Init(void) {
    kb_queue.head = kb_queue.tail = 0;
    ms_rel_queue.head = ms_rel_queue.tail = 0;
    ms_abs_queue.head = ms_abs_queue.tail = 0;
    resp_queue.head = resp_queue.tail = 0;
    media_queue.head = media_queue.tail = 0;
    resp_tx_len = resp_tx_off = resp_tx_zlp = 0;
}
bool USB_RespTxBusy(void) {
    return (resp_tx_len != 0) || (resp_tx_zlp != 0);
}

/* Abort an in-flight EP3 IN response transfer.
 *
 * A control request or bus reset that re-initialises EP3 (SET_CONFIGURATION,
 * CDC_SET_LINE_CODING completion, SET_INTERFACE, USBD reset) writes the
 * endpoint status to NAK/DIS. The hardware cancels an armed packet without a
 * completion interrupt, so USBD_Endp3_Busy would stay 1 forever and no
 * further CH9329 response could ever be armed. Re-synchronise the software
 * state; the cancelled (partially sent) response is dropped and the next
 * queued response is sent normally. */
void USB_RespTxAbort(void) {
    USBD_Endp3_Busy = 0;
    resp_tx_len = 0;
    resp_tx_off = 0;
    resp_tx_zlp = 0;
    Uart.USB_Up_IngFlag = 0;
}

//Keyboard message queue
bool Queue_Push_Keyboard(uint8_t *data) {
    static const uint8_t release[8] = {0};
    int next = (kb_queue.tail + 1) % KB_QUEUE_SIZE;
    /* Keep one usable slot for an all-keys-up report; never evict accepted work. */
    if (next == kb_queue.head ||
        ((next + 1) % KB_QUEUE_SIZE == kb_queue.head && memcmp(data, release, sizeof(release)) != 0))
        return false;
    memcpy(kb_queue.buf[kb_queue.tail].data, data, sizeof(kb_queue.buf[kb_queue.tail].data));
    kb_queue.tail = next;
    return true;
}
//MouseRel message queue
void Queue_Push_MouseRel(uint8_t *data) {
    int next = (ms_rel_queue.tail + 1) % MS_REL_QUEUE_SIZE;
    if (next == ms_rel_queue.head) ms_rel_queue.head = (ms_rel_queue.head + 1) % MS_REL_QUEUE_SIZE;
    memcpy(ms_rel_queue.buf[ms_rel_queue.tail].data, data, sizeof(ms_rel_queue.buf[ms_rel_queue.tail].data));
    ms_rel_queue.tail = next;
}
//MouseAbs message queue
void Queue_Push_MouseAbs(uint8_t *data) {
    int next = (ms_abs_queue.tail + 1) % MS_ABS_QUEUE_SIZE;
    if (next == ms_abs_queue.head) ms_abs_queue.head = (ms_abs_queue.head + 1) % MS_ABS_QUEUE_SIZE;
    memcpy(ms_abs_queue.buf[ms_abs_queue.tail].data, data, sizeof(ms_abs_queue.buf[ms_abs_queue.tail].data));
    ms_abs_queue.tail = next;
}
//Response message queue (Message length varies)
void Queue_Push_Response(uint8_t *data, uint8_t len) {
    int next = (resp_queue.tail + 1) % RESP_QUEUE_SIZE;
    if (next == resp_queue.head) resp_queue.head = (resp_queue.head + 1) % RESP_QUEUE_SIZE;
    memcpy(resp_queue.buf[resp_queue.tail].data, data, len);
    resp_queue.buf[resp_queue.tail].len = len;
    resp_queue.tail = next;
}
//Media key message queue
void Queue_Push_Media(uint8_t *data) {
    int next = (media_queue.tail + 1) % MEDIA_QUEUE_SIZE;
    if (next == media_queue.head) media_queue.head = (media_queue.head + 1) % MEDIA_QUEUE_SIZE;
    memcpy(media_queue.buf[media_queue.tail].data, data, sizeof(media_queue.buf[media_queue.tail].data));
    media_queue.tail = next;
}

/* Pop functions */
bool Queue_Pop_Keyboard(KB_Report_t *out) {
    if (kb_queue.head == kb_queue.tail) return false;
    memcpy(out->data, kb_queue.buf[kb_queue.head].data, sizeof(out->data));
    kb_queue.head = (kb_queue.head + 1) % KB_QUEUE_SIZE;
    return true;
}

bool Queue_Pop_MouseRel(MS_Rel_Report_t *out) {
    if (ms_rel_queue.head == ms_rel_queue.tail) return false;
    memcpy(out->data, ms_rel_queue.buf[ms_rel_queue.head].data, sizeof(out->data));
    ms_rel_queue.head = (ms_rel_queue.head + 1) % MS_REL_QUEUE_SIZE;
    return true;
}

bool Queue_Pop_MouseAbs(MS_Abs_Report_t *out) {
    if (ms_abs_queue.head == ms_abs_queue.tail) return false;
    memcpy(out->data, ms_abs_queue.buf[ms_abs_queue.head].data, sizeof(out->data));
    ms_abs_queue.head = (ms_abs_queue.head + 1) % MS_ABS_QUEUE_SIZE;
    return true;
}

bool Queue_Pop_Response(Resp_Report_t *out) {
    if (resp_queue.head == resp_queue.tail) return false;
    memcpy(out->data, resp_queue.buf[resp_queue.head].data, resp_queue.buf[resp_queue.head].len);
    out->len = resp_queue.buf[resp_queue.head].len;
    resp_queue.head = (resp_queue.head + 1) % RESP_QUEUE_SIZE;
    return true;
}

bool Queue_Pop_Media(Media_Report_t *out) {
    if (media_queue.head == media_queue.tail) return false;
    memcpy(out->data, media_queue.buf[media_queue.head].data, sizeof(out->data));
    media_queue.head = (media_queue.head + 1) % MEDIA_QUEUE_SIZE;
    return true;
}

/* Try to send all queued packets until the endpoint is busy or queue is empty */
void USB_SendFromQueues(void) {
    /* The target side exposes four independent HID interfaces, each with its
     * own endpoint and no Report IDs: EP1 keyboard, EP2 relative mouse,
     * EP3 absolute mouse/stylus, EP4 media keys. Reports must be sent to
     * their own endpoint verbatim — prefixing a Report ID breaks the host
     * parser because the descriptors declare none. */

    while (kb_queue.head != kb_queue.tail && USBFS_Endp_Busy[DEF_UEP1] == 0) {
        KB_Report_t *pkt = &kb_queue.buf[kb_queue.head];
        if (USBFS_Endp_DataUp(DEF_UEP1, pkt->data, sizeof(pkt->data), DEF_UEP_CPY_LOAD) == READY)
            kb_queue.head = (kb_queue.head + 1) % KB_QUEUE_SIZE;
        else break;
    }

    while (ms_rel_queue.head != ms_rel_queue.tail && USBFS_Endp_Busy[DEF_UEP2] == 0) {
        MS_Rel_Report_t *pkt = &ms_rel_queue.buf[ms_rel_queue.head];
        if (USBFS_Endp_DataUp(DEF_UEP2, pkt->data, sizeof(pkt->data), DEF_UEP_CPY_LOAD) == READY)
            ms_rel_queue.head = (ms_rel_queue.head + 1) % MS_REL_QUEUE_SIZE;
        else break;
    }

    while (ms_abs_queue.head != ms_abs_queue.tail && USBFS_Endp_Busy[DEF_UEP3] == 0) {
        MS_Abs_Report_t *pkt = &ms_abs_queue.buf[ms_abs_queue.head];
        if (USBFS_Endp_DataUp(DEF_UEP3, pkt->data, sizeof(pkt->data), DEF_UEP_CPY_LOAD) == READY)
            ms_abs_queue.head = (ms_abs_queue.head + 1) % MS_ABS_QUEUE_SIZE;
        else break;
    }

    while (media_queue.head != media_queue.tail && USBFS_Endp_Busy[DEF_UEP4] == 0) {
        Media_Report_t *pkt = &media_queue.buf[media_queue.head];
        /* Report ID 0x01 = ACPI: 2 bytes (ID + 1 data)
         * Report ID 0x02 = Consumer: 4 bytes (ID + 3 data)
         * Report ID 0x03 = Apple function row: 2 bytes (ID + 1 data) */
        uint16_t send_len = (pkt->data[0] == 0x02) ? 4 : 2;
        if (USBFS_Endp_DataUp(DEF_UEP4, pkt->data, send_len, DEF_UEP_CPY_LOAD) == READY)
            media_queue.head = (media_queue.head + 1) % MEDIA_QUEUE_SIZE;
        else break;
    }

    /* Response queue drain — send CH9329 responses via EP3 (ACM bulk IN).
     *
     * In all modes with host CDC ACM (including ACM+ECM combined mode),
     * responses must be sent via EP3. The ECM bridge has its own separate
     * response handling for TCP-based CH9329 commands, but USB serial
     * commands still need this path.
     *
     * IMPORTANT: CH9329 responses go through the USBD library (USB 1.1 FS
     * controller at 0x40005C00), NOT the USBFS library (USB 2.0 OTG at
     * 0x50000000). The USBD library handles CDC ACM, while USBFS handles
     * HID endpoints. Both controllers share the same physical USB port
     * via a multiplexer.
     */
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() ||
        (!USB_ModeConfig_ActiveModeBridgeEcm() && !USB_ModeConfig_ActiveModeHasHostCdcEcm())) {

        /* Check if EP3 IN endpoint is enabled */
        uint16_t ep3_status = _GetEPTxStatus(ENDP3);
        if (ep3_status == EP_TX_DIS) {
            /* EP3 not enabled, try to enable it */
            if (USB_ModeConfig_ActiveModeHasHostCdcAcm()) {
                _ClearDTOG_TX(ENDP3);
                SetEPTxStatus(ENDP3, EP_TX_NAK);
            }
            /* Don't return - continue to process the queue after enabling */
        }

        /* EP3 bulk IN packet size must match the descriptor and the
         * USBD_ENDPx_DataUp(ENDP3) limit: 16 B in classic Host-ACM modes,
         * 64 B whenever an ECM or NCM bridge is compiled in (mode 9's ACM
         * data endpoint advertises 64 B). Using 16 B here fragmented every
         * >16 B CH9329 reply into several short packets (and added a ZLP on
         * exact multiples), so the host saw one reply as multiple reads. */
        const uint16_t mps = (USB_ModeConfig_ActiveModeBridgeEcm() ||
                              USB_ModeConfig_ActiveModeBridgeNcm())
                                 ? 64u : (uint16_t)DEF_USBD_MAX_PACK_SIZE;

        for (;;) {
            if (USBD_Endp3_Busy) {
                break;  /* endpoint busy, retry next pass */
            }

            if (resp_tx_len == 0 && !resp_tx_zlp) {
                if (resp_queue.head == resp_queue.tail) break;
                Resp_Report_t *pkt = &resp_queue.buf[resp_queue.head];
                uint8_t n = pkt->len;
                if (n > sizeof(resp_tx_buf)) n = (uint8_t)sizeof(resp_tx_buf);
                memcpy(resp_tx_buf, pkt->data, n);
                resp_tx_len = n;
                resp_tx_off = 0;
                resp_queue.head = (resp_queue.head + 1) % RESP_QUEUE_SIZE;
                if (n == 0) continue;   /* skip empty reply */
            }

            if (resp_tx_off < resp_tx_len) {
                uint16_t rem = (uint16_t)(resp_tx_len - resp_tx_off);
                uint8_t chunk = (rem > mps) ? (uint8_t)mps : (uint8_t)rem;
                if (USBD_ENDPx_DataUp(ENDP3, &resp_tx_buf[resp_tx_off], chunk) != 0) {
                    break;  /* busy/unavailable, retry next pass */
                }
                resp_tx_off = (uint8_t)(resp_tx_off + chunk);
                if (resp_tx_off >= resp_tx_len) {
                    if ((resp_tx_len % mps) == 0u) {
                        resp_tx_zlp = 1;    /* full final packet: send ZLP */
                    } else {
                        resp_tx_len = 0;
                        resp_tx_off = 0;
                    }
                }
            } else {
                /* ZLP pending after a full-size final packet */
                if (USBD_ENDPx_DataUp(ENDP3, resp_tx_buf, 0) != 0) {
                    break;
                }
                resp_tx_zlp = 0;
                resp_tx_len = 0;
                resp_tx_off = 0;
            }
        }
    }
}

/* ====== Debug ring buffer (disabled — EP2 no longer available for HID) ====== */

/* Debug ring buffer is disabled because EP2 is now used for CDC endpoints.
 * To re-enable debug output, either:
 *   1. Add a vendor-defined Report ID (e.g., 0xFF) to the combined HID report descriptor
 *      and send debug reports via EP1 with that Report ID.
 *   2. Use a separate debug interface/endpoint.
 * For now, USB_DEBUG() and USB_DEBUG_Poll() are no-ops.
 */

static struct {
    char buf[USB_DEBUG_RING_SIZE];
    volatile uint16_t head;
    volatile uint16_t tail;
} g_debug_ring;

/* Marker byte in data[1] distinguishes debug reports from real media keys.
 * Format: {0x02, 0xFE, char, char} — consumer HID report, 2 chars per packet. */
#define USB_DEBUG_MARKER  0xFE

/* Called from USB_DEBUG() — adds string to ring buffer (caller holds lock). */
static void debug_ring_push_str(const char *s) {
    (void)s;  // Unused - debug disabled
}

#define USB_DEBUG_MOUSE_MARKER  0xFF

void USB_DEBUG(const char *fmt, ...) {
    (void)fmt;  // Unused - debug disabled
    // va_list ap; ... original implementation disabled
}

void USB_DEBUG_Poll(void) {
    // Debug output disabled - EP2 no longer available for HID
    // Original implementation sent via EP2 using mouse report format
}
