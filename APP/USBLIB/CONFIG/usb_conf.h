/********************************** (C) COPYRIGHT *******************************
 * File Name          : usb_conf.h
 * Author             : WCH
 * Version            : V1.0.0
 * Date               : 2021/08/08
 * Description        : This file contains all the functions prototypes for the  
 *                      USB configration firmware library.
*********************************************************************************
* Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
* Attention: This software (modified or not) and binary are used for 
* microcontroller manufactured by Nanjing Qinheng Microelectronics.
*******************************************************************************/ 
#ifndef __USB_CONF_H
#define __USB_CONF_H

#include "../../include/usb_work_mode.h"
#include "../../include/usb_mode_config.h"


#define EP_NUM                          (15)

/* Buffer Description Table */
/* buffer table base address */
/* buffer table base address */
#define BTABLE_ADDRESS      (0x00)

/* USBD PMA is 1 KB (byte offsets 0x000..0x3FF).  On CH32V208 USBD every
 * 16-bit PMA word occupies a 32-bit slot (see usb_mem.c: pdwVal++ skips
 * 2 bytes per 16-bit word), so a 64-byte packet consumes 128 bytes (0x80)
 * of PMA and its BTABLE address (byte offset / 2) advances by 0x40.
 * BTABLE entries are 16 bytes per endpoint (EP0..EP6 -> 0x000..0x06F).
 *
 * UAC modes (HID_UAC_ACM / HID_UAC_ECM) need four 64-byte ISO buffers
 * (EP4 TX0/TX1, EP2 RX0/RX1) plus EP0 (2 x 64 B) and the 16-byte
 * CDC-ACM endpoints; they are packed so the whole map ends at 0x3D0:
 *   BTABLE:   0x000~0x06F
 *   EP0 RX:   addr 0x38  -> byte 0x070~0x0EF (64B)
 *   EP0 TX:   addr 0x78  -> byte 0x0F0~0x16F (64B)
 *   EP1 TX:   addr 0xB8  -> byte 0x170~0x18F (16B) CDC int IN
 *   EP5 RX:   addr 0xC8  -> byte 0x190~0x1AF (16B) CDC ACM bulk OUT
 *   EP3 TX:   addr 0xD8  -> byte 0x1B0~0x1CF (16B) CDC ACM bulk IN
 *   EP4 TX0:  addr 0xE8  -> byte 0x1D0~0x24F (64B) UAC ISO IN  buf 0
 *   EP4 TX1:  addr 0x128 -> byte 0x250~0x2CF (64B) UAC ISO IN  buf 1
 *   EP2 RX0:  addr 0x168 -> byte 0x2D0~0x34F (64B) UAC ISO OUT buf 0
 *   EP2 RX1:  addr 0x1A8 -> byte 0x350~0x3CF (64B) UAC ISO OUT buf 1
 * The previous map put EP2 RX0/RX1 at byte 0x3A0/0x420; 0x400+ wrapped onto
 * the BTABLE and overwrote EP0's buffer addresses with audio data, which
 * made the next SET_CUR(EP2) time out (second playback failed).
 */
#if USB_WORK_MODE_HAS_HOST_UAC

#if USB_WORK_MODE_HOST_UAC_MIDI
/* Static mode 2 with embedded USB-MIDI on EP6 (plan A).
 * EP0 MPS shrinks to 32 B (USBD_HOST_UEP0_SIZE); the two 32-unit holes this
 * leaves hold the 32-byte EP6 MIDI buffers, so every ACM/ISO address below
 * stays unchanged.  PMA = 1 KB = 512 address units (see comment above):
 *   BTABLE:     0x000~0x06F
 *   EP0 RX:     addr 0x38  -> byte 0x070~0x0AF (32B)
 *   EP6 RX:     addr 0x58  -> byte 0x0B0~0x0EF (32B) EP6 OUT 0x06 MIDI OUT
 *   EP0 TX:     addr 0x78  -> byte 0x0F0~0x12F (32B)
 *   EP6 TX:     addr 0x98  -> byte 0x130~0x16F (32B) EP6 IN  0x86 MIDI IN
 *   EP1 TX:     addr 0xB8  -> byte 0x170~0x18F (16B)
 *   EP5 RX:     addr 0xC8  -> byte 0x190~0x1AF (16B)
 *   EP3 TX:     addr 0xD8  -> byte 0x1B0~0x1CF (16B)
 *   EP4 TX0/1:  addr 0xE8/0x128 -> byte 0x1D0~0x2CF (64B x2)
 *   EP2 RX0/1:  addr 0x168/0x1A8 -> byte 0x2D0~0x3CF (64B x2)
 *   total 0x3D0 = 976 B, 48 B free.
 */
#define ENDP0_RXADDR        (0x38)                          /* 32B, byte 0x070 */
#define ENDP6_MIDI_RXADDR   (0x58)                          /* 32B, byte 0x0B0 EP6 OUT MIDI */
#define ENDP0_TXADDR        (0x78)                          /* 32B, byte 0x0F0 */
#define ENDP6_MIDI_TXADDR   (0x98)                          /* 32B, byte 0x130 EP6 IN  MIDI */
#define ENDP1_TXADDR        (0xB8)                          /* 16B, CDC int   */
#define ENDP5_BULK_RXADDR   (0xC8)                          /* 16B, CDC ACM bulk OUT */
#define ENDP3_TXADDR        (0xD8)                          /* 16B, CDC ACM bulk IN  */
#define ENDP4_ISO_TXADDR    (0xE8)                          /* 64B, UAC ISO IN buffer 0 */
#define ENDP4_ISO_TXADDR1   (0x128)                         /* 64B, UAC ISO IN buffer 1 */
#define ENDP2_ISO_RXADDR    (0x168)                         /* 64B, UAC ISO OUT buffer 0 */
#define ENDP2_ISO_RXADDR1   (0x1A8)                         /* 64B, UAC ISO OUT buffer 1 */
#else /* !USB_WORK_MODE_HOST_UAC_MIDI */
#define ENDP0_RXADDR        (0x38)                          /* 64B, byte 0x070 */
#define ENDP0_TXADDR        (0x78)                          /* 64B, byte 0x0F0 */
#define ENDP1_TXADDR        (0xB8)                          /* 16B, CDC int   */
#define ENDP5_BULK_RXADDR   (0xC8)                          /* 16B, CDC ACM bulk OUT */
#define ENDP3_TXADDR        (0xD8)                          /* 16B, CDC ACM bulk IN  */
#define ENDP4_ISO_TXADDR    (0xE8)                          /* 64B, UAC ISO IN buffer 0 */
#define ENDP4_ISO_TXADDR1   (0x128)                         /* 64B, UAC ISO IN buffer 1 */
#define ENDP2_ISO_RXADDR    (0x168)                         /* 64B, UAC ISO OUT buffer 0 */
#define ENDP2_ISO_RXADDR1   (0x1A8)                         /* 64B, UAC ISO OUT buffer 1 */

#endif /* USB_WORK_MODE_HOST_UAC_MIDI */
#else /* !USB_WORK_MODE_HAS_HOST_UAC */

/* Non-UAC modes (CDC-ACM / ECM / NCM): no ISO double buffers, so the
 * original map fits in the 1 KB PMA:
 *   BTABLE:  0x000~0x06F
 *   EP0 RX:  addr 0x40  -> byte 0x080~0x0FF (64B)
 *   EP0 TX:  addr 0x80  -> byte 0x100~0x17F (64B)
 *   EP1 TX:  addr 0xC0  -> byte 0x180~0x19F (16B)
 *   EP5 RX:  addr 0xD0  -> byte 0x1A0~0x21F (64B)
 *   EP3 TX:  addr 0x110 -> byte 0x220~0x29F (64B)
 *   EP4 TX0: addr 0x150 -> byte 0x2A0~0x31F (64B)
 *   EP4 TX1: addr 0x190 -> byte 0x320~0x39F (64B)
 */
#define ENDP0_RXADDR        (0x40)
#define ENDP0_TXADDR        (0x80)
#define ENDP1_TXADDR        (0xC0)                          /* 16B, CDC int   */
#define ENDP5_BULK_RXADDR   (0xD0)                          /* 64B, CDC ACM bulk OUT */
#define ENDP3_TXADDR        (0x110)                         /* 64B, CDC ACM bulk IN  */
#define ENDP4_ISO_TXADDR    (0x150)                         /* 64B, UAC ISO IN buffer 0 */
#define ENDP4_ISO_TXADDR1   (0x190)                         /* 64B, UAC ISO IN buffer 1 */
#define ENDP2_ISO_RXADDR    (0x1D0)                         /* 64B, UAC ISO OUT buffer 0 */
#define ENDP2_ISO_RXADDR1   (0x210)                         /* 64B, UAC ISO OUT buffer 1 */

#endif /* USB_WORK_MODE_HAS_HOST_UAC */

/* Combined ACM+ECM mode: additional endpoints for ECM (no UAC).
 * These reuse the PMA space normally occupied by UAC endpoints. */
#define ENDP2_TX_ECM_ADDR       (0x150)                     /* 16B, ECM INT IN */
#define ENDP6_RX_ECM_ADDR       (0x180)                     /* 32B, ECM bulk OUT */
#define ENDP6_TX_ECM_ADDR       (0x1A0)                     /* 32B, ECM bulk IN (same EP, other direction) */

/* Mode 8 (NCM bridge) USBLIB-side PMA buffers.  They reuse PMA regions
 * whose owners are unused in this mode (no CDC-ACM serial, no UAC, no HID
 * on the USBLIB controller):
 *   EP5 IN  notification INT 16B  -> EP1 TX slot
 *   EP3 OUT bulk RX 64B           -> EP3 TX slot (EP3 is OUT-only in mode 8)
 *   EP4 IN  bulk TX 64B           -> UAC ISO IN slot
 * NTBs are streamed in 64-byte packets; PMA cannot hold a whole NTB. */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* Mode 9 (ACM + NCM bridge): same endpoint numbers as mode 7 (ACM + ECM).
 * NCM notification on EP2 IN, NCM data on EP6 OUT/IN (64B slots).  Address
 * units are 16-bit PMA words (each occupies a 32-bit slot, see top comment):
 *   EP2 TX: 0x150..0x15F (16B), EP6 RX: 0x160..0x19F (64B),
 *   EP6 TX: 0x1A0..0x1DF (64B) -> ends at 0x1E0, inside the 0x200 map. */
#define ENDP2_NCM_TXADDR    (0x150)                         /* 16B, NCM notification IN */
#define ENDP6_NCM_RXADDR    (0x160)                         /* 64B, NCM bulk OUT */
#define ENDP6_NCM_TXADDR    (0x1A0)                         /* 64B, NCM bulk IN */
typedef char USB_CONF_Mode9PmaEnd_SizeCheck[
    ((ENDP6_NCM_TXADDR + 64) <= 0x200) ? 1 : -1
];
#else
#define ENDP5_NCM_TXADDR    (0xC0)                          /* 16B, NCM notification IN */
#define ENDP3_NCM_RXADDR    (0x110)                         /* 64B, NCM bulk OUT */
#define ENDP4_NCM_TXADDR    (0x150)                         /* 64B, NCM bulk IN */
#endif
#endif

#if USB_WORK_MODE_RUNTIME_PROFILES || (USB_WORK_MODE_HAS_HOST_UAC && USB_WORK_MODE_HAS_HOST_CDC_ECM)
/* Runtime-profile images can run UAC modes (double-buffered ISO: mode 2
 * HID_UAC_ACM and mode 5 HID_UAC_ECM) as well as non-UAC modes.  Static
 * mode 5 (host ECM + UAC) uses the same compact host-UAC map below: its
 * ECM data endpoints (EP5 OUT / EP3 IN) carry 64-byte bulk packets, and the
 * old 16-byte slots (copied from the static mode-2 ACM map) made every
 * 64-byte RX packet overlap EP3 TX + EP4 TX0 and every 64-byte TX corrupt
 * the following ISO buffers.  Pick the map from the active mode at runtime
 * when several modes share the image; every PMA address below is only used
 * inside functions, so it may depend on the active mode.
 *
 * UAC map (mode 2 / mode 5) - EP0 MPS is 32 in these builds
 * (USBD_HOST_UEP0_SIZE), which is what makes 64-byte ECM endpoints fit:
 *
 *   BTABLE  : 0x000~0x05F  (EP0..EP5 entries; EP6 entry slot 0x060~0x06F
 *                           is NOT used in host-UAC modes because EP6 is
 *                           never programmed there - see usb_prop.c: the
 *                           SetEPxxAddr(ENDP6) calls only run in the
 *                           combined ACM+ECM branch / static MIDI build.
 *                           It is reused as the start of the EP0 RX buffer.)
 *   EP0 RX  : addr 0x30  -> byte 0x060~0x09F (32 B, span 0x40)
 *   EP0 TX  : addr 0x50  -> byte 0x0A0~0x0DF (32 B)
 *   EP1 TX  : addr 0x70  -> byte 0x0E0~0x0FF (16 B, span 0x20) ECM notify
 *   EP5 RX  : addr 0x80  -> byte 0x100~0x17F (64 B, span 0x80) ECM bulk OUT
 *                           (mode 2 uses only the first 16 B of the slot)
 *   EP3 TX  : addr 0xC0  -> byte 0x180~0x1FF (64 B, span 0x80) ECM bulk IN
 *   EP4 TX0 : addr 0x100 -> byte 0x200~0x27F (64 B) UAC ISO IN buf 0
 *   EP4 TX1 : addr 0x140 -> byte 0x280~0x2FF (64 B) UAC ISO IN buf 1
 *   EP2 RX0 : addr 0x180 -> byte 0x300~0x37F (64 B) UAC ISO OUT buf 0
 *   EP2 RX1 : addr 0x1C0 -> byte 0x380~0x3FF (64 B) UAC ISO OUT buf 1
 *   total ends at 0x400 = exactly the 1 KB PMA (each 16-bit PMA word
 *   occupies a 32-bit slot, so a 64-byte packet spans 0x80 bytes).
 *
 * The previous runtime map gave EP5 RX / EP3 TX only 16-byte slots (0xC8 /
 * 0xD8, copied from the static mode-2 layout).  Mode 5 advertises both as
 * 64-byte ECM data endpoints (SetEPRxCount(ENDP5, 64)), so each 64-byte RX
 * packet spanned 0x190~0x20F and overlapped EP3 TX words 0..23 + EP4 TX0
 * (RX bytes 16..63): frames arrived with header bytes 16..21 and payload
 * chunks overwritten by EC(M) transmit data / audio buffer contents. */
#define USBD_PMA_HOST_UAC() (USB_ModeConfig_ActiveModeHasHostUac() != 0)
#undef  ENDP0_RXADDR
#undef  ENDP0_TXADDR
#undef  ENDP1_TXADDR
#undef  ENDP5_BULK_RXADDR
#undef  ENDP3_TXADDR
#undef  ENDP4_ISO_TXADDR
#undef  ENDP4_ISO_TXADDR1
#undef  ENDP2_ISO_RXADDR
#undef  ENDP2_ISO_RXADDR1
#define ENDP0_RXADDR        (USBD_PMA_HOST_UAC() ? 0x30 : 0x40)
#define ENDP0_TXADDR        (USBD_PMA_HOST_UAC() ? 0x50 : 0x80)
#define ENDP1_TXADDR        (USBD_PMA_HOST_UAC() ? 0x70 : 0xC0)
#define ENDP5_BULK_RXADDR   (USBD_PMA_HOST_UAC() ? 0x80 : 0xD0)
#define ENDP3_TXADDR        (USBD_PMA_HOST_UAC() ? 0xC0 : 0x110)
#define ENDP4_ISO_TXADDR    (USBD_PMA_HOST_UAC() ? 0x100 : 0x150)
#define ENDP4_ISO_TXADDR1   (USBD_PMA_HOST_UAC() ? 0x140 : 0x190)
#define ENDP2_ISO_RXADDR    (USBD_PMA_HOST_UAC() ? 0x180 : 0x1D0)
#define ENDP2_ISO_RXADDR1   (USBD_PMA_HOST_UAC() ? 0x1C0 : 0x210)
#endif

/* Serial data endpoint for CDC-ACM. */
#define USBD_SERIAL_ENDP       ENDP3
#define USBD_SERIAL_BUSY       USBD_Endp3_Busy


/* Combined ACM+ECM mode endpoint configuration (USBLIB stack):
 *   ACM: EP1 INT, EP5 BULK OUT, EP3 BULK IN
 *   ECM: EP2 INT, EP6 BULK IN + BULK OUT (one bidirectional endpoint)
 * The HID and target-ECM interfaces live on the USBFS controller. */
#if USB_WORK_MODE_HAS_HOST_ACM_AND_ECM
#define ECM_USBD_INT_ENDP        ENDP2
#define ECM_USBD_BULK_IN_ENDP    ENDP6
#define ECM_USBD_BULK_OUT_ENDP   ENDP6
#define ECM_USBD_INT_BUSY        USBD_Endp2_Busy
#define ECM_USBD_BULK_IN_BUSY    USBD_Endp6_Busy
#define ECM_USBD_EP_INT_IN       EP2_IN
#define ECM_USBD_EP_BULK_IN      EP6_IN
#else
#define ECM_USBD_INT_ENDP        ENDP1
#define ECM_USBD_BULK_IN_ENDP    ENDP3
#define ECM_USBD_BULK_OUT_ENDP   ENDP5
#define ECM_USBD_INT_BUSY        USBD_Endp1_Busy
#define ECM_USBD_BULK_IN_BUSY    USBD_Endp3_Busy
#define ECM_USBD_EP_INT_IN       EP1_IN
#define ECM_USBD_EP_BULK_IN      EP3_IN
#endif

/* CDC NCM bridge endpoint configuration:
 *   Notification: EP5 IN (interrupt)
 *   Data: EP3 OUT (host->device), EP4 IN (device->host) */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* Mode 9: Notification EP2 IN, Data EP6 OUT + EP6 IN. */
#define NCM_USBD_INT_ENDP        ENDP2
#define NCM_USBD_BULK_OUT_ENDP   ENDP6
#define NCM_USBD_BULK_IN_ENDP    ENDP6
#define NCM_USBD_INT_BUSY        USBD_Endp2_Busy
#define NCM_USBD_BULK_IN_BUSY    USBD_Endp6_Busy
#define NCM_USBD_EP_INT_IN       EP2_IN
#define NCM_USBD_EP_BULK_OUT     EP6_OUT
#define NCM_USBD_EP_BULK_IN      EP6_IN
#else
#define NCM_USBD_INT_ENDP        ENDP5
#define NCM_USBD_BULK_OUT_ENDP   ENDP3
#define NCM_USBD_BULK_IN_ENDP    ENDP4
#define NCM_USBD_INT_BUSY        USBD_Endp5_Busy
#define NCM_USBD_BULK_IN_BUSY    USBD_Endp4_Busy
#define NCM_USBD_EP_INT_IN       EP5_IN
#define NCM_USBD_EP_BULK_OUT     EP3_OUT
#define NCM_USBD_EP_BULK_IN      EP4_IN
#endif
#endif


/* ISTR events */
/* IMR_MSK */
/* mask defining which events has to be handled */
/* by the device application software */
#define IMR_MSK (CNTR_CTRM  | CNTR_WKUPM | CNTR_SUSPM | CNTR_ERRM  | CNTR_SOFM \
                 | CNTR_ESOFM | CNTR_RESETM )

/* #define CTR_CALLBACK */
/* #define DOVR_CALLBACK */
/* #define ERR_CALLBACK */
/* #define WKUP_CALLBACK */
/* #define SUSP_CALLBACK */
/* #define RESET_CALLBAC K*/
/* #define SOF_CALLBACK */
/* #define ESOF_CALLBACK */


/* CTR service routines */
/* associated to defined endpoints */
// #define  EP1_IN_Callback   NOP_Process
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* EP2 IN, EP6 IN and EP6 OUT handled in usb_endp.c for combined ACM+ECM
 * (mode 6/7), ACM+NCM (mode 9) and runtime-profile builds */
#else
#define  EP2_IN_Callback   NOP_Process
#if USB_WORK_MODE_HOST_UAC_MIDI
/* EP6 IN/OUT handled in usb_endp.c for Host MIDI-Streaming (mode 2) */
#else
#define  EP6_IN_Callback   NOP_Process
#endif
#endif
// #define  EP3_IN_Callback   NOP_Process
// #define  EP4_IN_Callback   NOP_Process  /* UAC ISO IN handled in uac_handler */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
/* EP5 IN handled in usb_endp.c for mode 8 NCM notification (also in runtime images) */
#else
#define  EP5_IN_Callback   NOP_Process
#endif
#define  EP7_IN_Callback   NOP_Process

#define  EP1_OUT_Callback   NOP_Process
// #define  EP2_OUT_Callback   NOP_Process
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
/* EP3 OUT handled in usb_endp.c for mode 8 NCM data (also in runtime images) */
#else
#define  EP3_OUT_Callback   NOP_Process
#endif
// #define  EP4_OUT_Callback   NOP_Process  /* EP4 ISO OUT handled in usb_endp.c */
// #define  EP5_OUT_Callback   NOP_Process  /* CDC bulk OUT relocated to EP5 */
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HOST_UAC_MIDI || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* EP6 OUT handled in usb_endp.c for combined ACM+ECM (mode 6/7), mode 9 and Host MIDI (mode 2) */
#else
#define  EP6_OUT_Callback   NOP_Process
#endif
#define  EP7_OUT_Callback   NOP_Process

#endif /* __USB_CONF_H */






