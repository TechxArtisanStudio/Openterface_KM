#ifndef MIDI_BRIDGE_H
#define MIDI_BRIDGE_H

#include <stdint.h>
#include "usb_work_mode.h"

#ifdef __cplusplus
extern "C" {
#endif

#if USB_WORK_MODE_HOST_UAC_MIDI

/* Embedded USB-MIDI bridge (mode 2: HID + UAC + ACM).
 *
 *   Host PC   --EP6 OUT (0x06)--> midi_h2t --> EP7 IN  (0x87) --> Target PC
 *   Target PC --EP7 OUT (0x07)--> midi_t2h --> EP6 IN  (0x86) --> Host PC
 *
 * Every USB-MIDI transfer carries an integer number of 4-byte Event
 * Packets, so the firmware moves packets verbatim: no framing, no parsing.
 * Each direction has one 16-event (64-byte) SPSC mailbox; producers run in
 * the endpoint ISRs, consumers in MIDI_Bridge_Poll() in the main loop. */

#define MIDI_MBOX_BYTES        (16u * 4u)   /* 16 Event Packets = 64 B */
#define MIDI_HOST_EP_MPS       32u          /* Host  EP6 bulk wMaxPacketSize */
#define MIDI_TARGET_EP_MPS     64u          /* Target EP7 bulk wMaxPacketSize */

typedef struct {
    volatile uint32_t h2t_pushed;    /* events accepted from Host  (EP6 OUT) */
    volatile uint32_t h2t_dropped;   /* events dropped (mailbox full)       */
    volatile uint32_t h2t_sent;      /* events uploaded to Target  (EP7 IN)  */
    volatile uint32_t t2h_pushed;    /* events accepted from Target (EP7 OUT) */
    volatile uint32_t t2h_dropped;   /* events dropped (mailbox full)       */
    volatile uint32_t t2h_sent;      /* events uploaded to Host    (EP6 IN)  */
    volatile uint32_t h2t_pending;   /* events waiting in h2t mailbox       */
    volatile uint32_t t2h_pending;   /* events waiting in t2h mailbox       */
} MIDI_BridgeStats_t;

extern MIDI_BridgeStats_t g_midi_stats;

void MIDI_Bridge_Init(void);
void MIDI_Bridge_Poll(void);

/* Producer side, called from the endpoint ISRs.  Only whole 4-byte Event
 * Packets are accepted; a trailing partial packet is discarded. */
void MIDI_H2T_Push(const uint8_t *data, uint16_t len);   /* USBLIB EP6 OUT */
void MIDI_T2H_Push(const uint8_t *data, uint16_t len);   /* USBFS  EP7 OUT */

#else /* !USB_WORK_MODE_HOST_UAC_MIDI */

#define MIDI_Bridge_Init()   do { } while (0)
#define MIDI_Bridge_Poll()   do { } while (0)

#endif /* USB_WORK_MODE_HOST_UAC_MIDI */

#ifdef __cplusplus
}
#endif

#endif /* MIDI_BRIDGE_H */
