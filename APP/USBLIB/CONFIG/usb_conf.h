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


#define EP_NUM                          (15)

/* Buffer Description Table */
/* buffer table base address */
/* buffer table base address */
#define BTABLE_ADDRESS      (0x00)

/* EP0  */
/* rx/tx buffer base address */
#define ENDP0_RXADDR        (0x40)
#define ENDP0_TXADDR        (0x80)

/* USBD PMA layout — supports ECM-only, UAC+ECM and ACM+NCM modes.
 * The USBD controller exposes 512 B of PMA (not 1 KB):
 *   BTABLE:  0x000~0x03F  (64B)
 *   EP0 RX:  0x040~0x07F  (64B)
 *   EP0 TX:  0x080~0x0BF  (64B)
 *   EP1 TX:  0x0C0~0x0CF  (16B)  CDC interrupt IN
 *   EP5 RX:  0x0D0~0x10F  (64B)  CDC ACM bulk OUT
 *   EP3 TX:  0x110~0x14F  (64B)  CDC ACM bulk IN
 *   EP4 TX0: 0x150~0x18F  (64B)  UAC ISO IN buffer 0 (MCU→Host, mic path)
 *   EP4 TX1: 0x190~0x1CF  (64B)  UAC ISO IN buffer 1
 *   EP2 RX0: 0x1D0~0x20F  (64B)  UAC ISO OUT (Host→MCU, spk path)
 *   EP2 RX1: 0x210~0x24F  (64B)  UAC ISO OUT double-buffer
 *   The UAC layout above exceeds 512 B and is a legacy arithmetic note; the
 *   shipping boards do not build UAC with the combined modes.
 *
 * Combined ACM+ECM mode (USB_WORK_MODE_HID_ACM_ECM) PMA layout:
 *   EP1 TX:  0x0C0~0x0CF  (16B)  ACM INT IN
 *   EP5 RX:  0x0D0~0x10F  (64B)  ACM bulk OUT
 *   EP3 TX:  0x110~0x14F  (64B)  ACM bulk IN
 *   EP2 TX:  0x150~0x15F  (16B)  ECM INT IN (reuses UAC space)
 *   EP6 RX:  0x180~0x19F  (32B)  ECM bulk OUT
 *   EP6 TX:  0x1A0~0x1BF  (32B)  ECM bulk IN
 *   Total:   0x1C0 = 448B
 *
 * Mode 9 (ACM + NCM bridge) mirrors mode 7's endpoint numbers and only
 * widens the NCM EP6 slots to 64 B:
 *   EP1 TX:  0x0C0~0x0CF  (16B)  ACM INT IN
 *   EP5 RX:  0x0D0~0x10F  (64B slot, 16B packets) ACM bulk OUT
 *   EP3 TX:  0x110~0x14F  (64B)  ACM bulk IN
 *   EP2 TX:  0x150~0x15F  (16B)  NCM INT IN
 *   EP6 RX:  0x160~0x19F  (64B)  NCM bulk OUT
 *   EP6 TX:  0x1A0~0x1DF  (64B)  NCM bulk IN
 *   Total:   0x1E0 = 480B (512B PMA, 32B left; EP4/EP7 idle)
 *
 * Host ECM/NCM uses a single bidirectional endpoint (EP6), matching the
 * target side ECM which is EP7 bidirectional on the USBFS controller.
 * EP4 TX (0x150) is unused in this mode.
 *
 * Mode 7 (ACM + Host ECM + Target ECM) uses the same USBD layout: the
 * target ECM lives on the USBFS controller, not here.
 */
#define ENDP1_TXADDR        (0xC0)                          /* 16B, CDC int   */
#define ENDP5_BULK_RXADDR   (0xD0)                          /* 64B, CDC ACM bulk OUT */
#define ENDP3_TXADDR        (0x110)                         /* 64B, CDC ACM bulk IN  */
#define ENDP4_ISO_TXADDR    (0x150)                         /* 64B, UAC ISO IN buffer 0 */
#define ENDP4_ISO_TXADDR1   (0x190)                         /* 64B, UAC ISO IN buffer 1 */
#define ENDP2_ISO_RXADDR    (0x1D0)                         /* 64B, UAC ISO OUT buffer 0 */
#define ENDP2_ISO_RXADDR1   (0x210)                         /* 64B, UAC ISO OUT buffer 1 */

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
 * NTBs are streamed in 64-byte packets; PMA cannot hold a whole NTB.
 * Mode 9 keeps the ACM buffers in place and puts NCM on EP2/EP6 instead. */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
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
 *   Mode 8: Notification EP5 IN, Data EP3 OUT + EP4 IN.
 *   Mode 9: Notification EP2 IN, Data EP6 OUT + EP6 IN (same numbers as
 *           mode 7's ECM function, 64-byte PMA slots). */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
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
#if USB_WORK_MODE_HAS_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* EP2 IN, EP6 IN and EP6 OUT handled in usb_endp.c for combined ACM+ECM
 * (mode 6/7) and ACM+NCM (mode 9) modes */
#else
#define  EP2_IN_Callback   NOP_Process
#define  EP6_IN_Callback   NOP_Process
#endif
// #define  EP3_IN_Callback   NOP_Process
// #define  EP4_IN_Callback   NOP_Process  /* UAC ISO IN handled in uac_handler */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM && USB_WORK_MODE_NCM_ONLY
/* EP5 IN handled in usb_endp.c for mode 8 (NCM notification on EP5) */
#else
#define  EP5_IN_Callback   NOP_Process
#endif
#define  EP7_IN_Callback   NOP_Process

#define  EP1_OUT_Callback   NOP_Process
// #define  EP2_OUT_Callback   NOP_Process
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM && USB_WORK_MODE_NCM_ONLY
/* EP3 OUT handled in usb_endp.c for mode 8 (NCM data on EP3) */
#else
#define  EP3_OUT_Callback   NOP_Process
#endif
// #define  EP4_OUT_Callback   NOP_Process  /* EP4 ISO OUT handled in usb_endp.c */
// #define  EP5_OUT_Callback   NOP_Process  /* CDC bulk OUT relocated to EP5 */
#if USB_WORK_MODE_HAS_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
/* EP6 OUT handled in usb_endp.c for combined ACM+ECM and ACM+NCM modes */
#else
#define  EP6_OUT_Callback   NOP_Process
#endif
#define  EP7_OUT_Callback   NOP_Process

#endif /* __USB_CONF_H */






