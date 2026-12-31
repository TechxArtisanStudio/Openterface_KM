/********************************** (C) COPYRIGHT *******************************
 * File Name          : ch32v20x_usbfs_device.c
 * Author             : WCH
 * Version            : V1.0.0
 * Date               : 2022/08/18
 * Description        : ch32v20x series usb interrupt processing.
*********************************************************************************
* Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
* Attention: This software (modified or not) and binary are used for 
* microcontroller manufactured by Nanjing Qinheng Microelectronics.
*******************************************************************************/


/*******************************************************************************/
/* Header File */
#include "wch_irq.h"
#include "include/ch32v20x_usbfs_device.h"
#include "usbd_composite_km.h"
#include "include/midi_bridge.h"
#include "peripheral.h"
#include "RingMem.h"
#include "include/keyboard_handler.h"
#include "include/usbd_desc.h"
#include "include/uac_desc.h"
#include "include/uac_handler.h"
#include "include/acm_bridge.h"
#include "include/ecm_bridge.h"
#include "include/ncm_bridge.h"
#include "include/ble_eth_protocol.h"
#include "include/usb_mode_config.h"
#include "include/mac_uid.h"
#include "include/km_ring.h"  /* For Queue_Push_Response */
/*******************************************************************************/
/* Variable Definition */

/* Global */
const    uint8_t  *pUSBFS_Descr;
#define pMySetupReqPakHD    ((PUSB_SETUP_REQ)EP0_DatabufHD)
#define RepDescSize         62
/* Setup Request */
volatile uint8_t  USBFS_SetupReqCode;
volatile uint8_t  USBFS_SetupReqType;
volatile uint16_t USBFS_SetupReqValue;
volatile uint16_t USBFS_SetupReqIndex;
volatile uint16_t USBFS_SetupReqLen;

/* USB Device Status */
volatile uint8_t  USBFS_DevConfig;
volatile uint8_t  USBFS_DevAddr;
volatile uint8_t  USBFS_DevSleepStatus;
volatile uint8_t  USBFS_DevEnumStatus;
volatile uint8_t  USBFS_Connect;
volatile uint32_t USBFS_LastActivityTime;

/* Legacy transfer-activity heuristic: disabled by default (see
 * USBFS_TARGET_SOF_LIVENESS in ch32v20x_usbfs_device.h). Presence itself is
 * computed by USBFS_TargetIsOnline() from enumeration plus bus state. */
#if USBFS_TARGET_SOF_LIVENESS
#define USB_CONNECT_TIMEOUT_MS 2000
#endif

/* Target presence = enumerated AND bus alive. A bus that stays suspended is
 * treated as the target being gone (unplugged, powered off or asleep). 300 ms
 * filters the short suspend window during a handover while still feeling
 * immediate on a real unplug. */
#define USB_TARGET_SUSPEND_OFFLINE_MS 300u
static volatile uint8_t  USB_TargetSuspendSeen;
static volatile uint32_t USB_TargetSuspendSince;
static uint8_t USB_TargetOnline;   /* last reported (debounced) state */
/* HID Class Command */
volatile uint8_t  USBFS_HidIdle[ 4 ];
volatile uint8_t  USBFS_HidProtocol[ 4 ];

#define USBFS_MODE_HID_IF              0x03u
#define USBFS_MODE_HID_REPORT_ID       0x30u
#define USBFS_MODE_HID_DEBUG_REPORT_ID 0x31u
#define USBFS_HID_REPORT_TYPE_FEATURE  0x03u
#define USBFS_MODE_HID_REPORT_LEN      DEF_USBD_UEP0_SIZE
static uint8_t USBFS_ModeHidLastStatus = STATUS_SUCCESS;
static uint8_t USBFS_ModeHidDebugBuf[64];
static volatile uint8_t USBFS_ModeHidDebugReady = 0;

#define USBFS_MODE_HID_DIAG_VERSION_OFFSET          33u
#define USBFS_MODE_HID_DIAG_FLAGS_OFFSET            34u
#define USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET    35u

static void USBFS_ModeHid_WriteU32LE(uint8_t *buf, uint16_t off, uint32_t v)
{
    if (!buf || (uint16_t)(off + 4u) > USBFS_MODE_HID_REPORT_LEN) return;
    buf[off + 0u] = (uint8_t)(v);
    buf[off + 1u] = (uint8_t)(v >> 8);
    buf[off + 2u] = (uint8_t)(v >> 16);
    buf[off + 3u] = (uint8_t)(v >> 24);
}

static void USBFS_ModeHid_FillReport(uint8_t *report)
{
    uint16_t flags = USB_ModeConfig_GetFlags();
    uint32_t capability_mask = USB_ModeConfig_GetCapabilityMask();

    memset(report, 0, USBFS_MODE_HID_REPORT_LEN);
    report[0] = USBFS_MODE_HID_REPORT_ID;
    report[1] = USBFS_ModeHidLastStatus;
    report[2] = USB_ModeConfig_GetCompiledMode();
    report[3] = USB_ModeConfig_GetActiveMode();
    report[4] = USB_ModeConfig_GetStoredMode();
    report[5] = USB_ModeConfig_GetStatus();
    report[6] = (uint8_t)flags;
    report[7] = (uint8_t)(flags >> 8);
    report[8] = (uint8_t)capability_mask;
    report[9] = (uint8_t)(capability_mask >> 8);
    report[10] = (uint8_t)(capability_mask >> 16);
    report[11] = (uint8_t)(capability_mask >> 24);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
    report[12] = g_host_ecm_data_if_active;
    report[13] = g_host_garp_sent;
    report[14] = g_target_ecm_data_if_active;
    report[15] = g_target_garp_sent;
    report[14] = g_ecm_tx_state;
    report[15] = g_ecm_led_override;
    report[16] = (uint8_t)g_ecm_tx_count;
    report[17] = (uint8_t)(g_ecm_tx_count >> 8);
    report[18] = (uint8_t)g_usbfs_ep6_rx_count;
    report[19] = (uint8_t)(g_usbfs_ep6_rx_count >> 8);
    report[20] = (uint8_t)(g_usbfs_ep6_rx_count >> 16);
    report[21] = (uint8_t)(g_usbfs_ep6_rx_count >> 24);
    report[22] = g_usbfs_ep6_tog_ok;
    report[23] = (uint8_t)g_usbfs_ep6_rx_len;
    report[24] = (uint8_t)(g_usbfs_ep6_rx_len >> 8);
    report[25] = USBFS_Endp_Busy[DEF_UEP7];
    report[26] = USBFSD->UEP7_TX_CTRL;
    report[27] = (uint8_t)USBFSD->UEP7_TX_LEN;
    report[28] = (uint8_t)(USBFSD->UEP7_TX_LEN >> 8);
    report[29] = USBFSD->UEP6_RX_CTRL;
    report[30] = USBFSD->UEP5_TX_CTRL;
    report[31] = (uint8_t)g_usbfs_ep7_in_count;
    report[32] = (uint8_t)(g_usbfs_ep7_in_count >> 8);
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    report[33] = (uint8_t)g_target_ncm_notify_tx_count;
    report[34] = (uint8_t)(g_target_ncm_notify_tx_count >> 8);
    report[35] = g_target_ncm_notify_state;
    report[36] = USBFS_Endp_Busy[DEF_UEP6];
    report[37] = USBFSD->UEP6_TX_CTRL;
#endif
#endif

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM && USB_WORK_MODE_COMPILES_BRIDGE_ECM
    /* Host USBLIB EP6 diagnostics (combined ACM+ECM builds only). */
    USBFS_ModeHid_WriteU32LE(report, 38, g_host_ep6_out_irq_count);
    USBFS_ModeHid_WriteU32LE(report, 42, g_host_ep6_rx_rearm_count);
    USBFS_ModeHid_WriteU32LE(report, 46, g_host_ep6_tx_recover_count);
    {
        uint16_t ep6r = ECM_Bridge_HostEp6RegSnapshot();
        report[50] = (uint8_t)ep6r;
        report[51] = (uint8_t)(ep6r >> 8);
    }
#endif

    /* Append-only diagnostics (do not change existing offsets above). */
    report[USBFS_MODE_HID_DIAG_VERSION_OFFSET] = 0x01u;
#if USB_WORK_MODE_BRIDGE_TUNNEL
    report[USBFS_MODE_HID_DIAG_FLAGS_OFFSET] = 0x01u; /* bit0: BLE-Eth stats present */

    ble_eth_reliability_stats_t st;
    BLE_Eth_GetReliabilityStats(&st);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 0u,  st.frag_rx_total);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 4u,  st.frag_rx_duplicate);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 8u,  st.frag_rx_out_of_order);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 12u, st.frag_reassembly_abort);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 16u, st.tx_queue_full_drop);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 20u, st.frame_rx_len_err);
    USBFS_ModeHid_WriteU32LE(report, USBFS_MODE_HID_DIAG_BLE_ETH_STATS_OFFSET + 24u, st.frame_rx_checksum_err);
#else
    report[USBFS_MODE_HID_DIAG_FLAGS_OFFSET] = 0x00u; /* bit0: no BLE-Eth stats */
#endif
}

static void USBFS_ModeHid_HandleSetReport(uint8_t *report, uint16_t report_len)
{
    uint16_t requested_flags = 0;

    USBFS_ModeHidLastStatus = STATUS_SUCCESS;
    if (report_len < 2 || report[0] != USBFS_MODE_HID_REPORT_ID) {
        USBFS_ModeHidLastStatus = STATUS_ERR_PARAM;
        return;
    }

    switch (report[1]) {
        case 0x00:
            break;
        case 0x01:
            if (report_len < 3) {
                USBFS_ModeHidLastStatus = STATUS_ERR_PARAM;
            }
            else {
                if (report_len >= 5) {
                    requested_flags = (uint16_t)report[3] | ((uint16_t)report[4] << 8);
                }
                if (!USB_ModeConfig_Write(report[2], requested_flags)) {
                    USBFS_ModeHidLastStatus = STATUS_ERR_PARAM;
                }
            }
            break;
        case 0x02:
            if (!USB_ModeConfig_Clear()) {
                USBFS_ModeHidLastStatus = STATUS_ERR_FRAME;
            }
            break;
        case 0x03:
            USB_ModeConfig_RequestReboot();
            break;
        case 0x10:  /* DEBUG_MEM_READ: Set address and read memory */
            /* report[2..5] = address (32-bit, little-endian) */
            /* report[6] = length (max 48 bytes to fit in report) */
            if (report_len >= 7) {
                uint32_t addr = (uint32_t)report[2] | ((uint32_t)report[3] << 8) |
                                ((uint32_t)report[4] << 16) | ((uint32_t)report[5] << 24);
                uint8_t read_len = report[6];
                if (read_len > 48) read_len = 48;
                /* Store debug data in buffer for GET_REPORT to return */
                memset(USBFS_ModeHidDebugBuf, 0, sizeof(USBFS_ModeHidDebugBuf));
                USBFS_ModeHidDebugBuf[0] = USBFS_MODE_HID_DEBUG_REPORT_ID;
                USBFS_ModeHidDebugBuf[1] = (uint8_t)addr;
                USBFS_ModeHidDebugBuf[2] = (uint8_t)(addr >> 8);
                USBFS_ModeHidDebugBuf[3] = (uint8_t)(addr >> 16);
                USBFS_ModeHidDebugBuf[4] = (uint8_t)(addr >> 24);
                USBFS_ModeHidDebugBuf[5] = read_len;
                /* Copy memory contents */
                volatile uint8_t *src = (volatile uint8_t *)addr;
                for (uint8_t i = 0; i < read_len; i++) {
                    USBFS_ModeHidDebugBuf[6 + i] = src[i];
                }
                USBFS_ModeHidDebugReady = 1;
            } else {
                USBFS_ModeHidLastStatus = STATUS_ERR_PARAM;
            }
            break;
        default:
            USBFS_ModeHidLastStatus = STATUS_ERR_PARAM;
            break;
    }
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
#define USBFS_CDC_ACM_IF_COMM          4u
#define USBFS_CDC_ACM_REQ_SET_LINE     0x20u
#define USBFS_CDC_ACM_REQ_GET_LINE     0x21u
#define USBFS_CDC_ACM_REQ_SET_CONTROL  0x22u
static uint8_t USBFS_CDC_LineCoding[7] = { 0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08 };
static volatile uint16_t USBFS_CDC_ControlLineState;
#endif

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
#define USBFS_CDC_ECM_IF_COMM             4u
#define USBFS_CDC_ECM_REQ_SET_MC_FILTERS  0x40u
#define USBFS_CDC_ECM_REQ_SET_PM_PATTERN  0x41u
#define USBFS_CDC_ECM_REQ_GET_PM_PATTERN  0x42u
#define USBFS_CDC_ECM_REQ_SET_PACKET      0x43u
#define USBFS_CDC_ECM_REQ_GET_STATISTIC   0x44u
static uint8_t USBFS_CDC_ECM_CtrlBuf[64];
static uint8_t USBFS_CDC_ECM_Stat[4] = { 0, 0, 0, 0 };
static volatile uint16_t USBFS_CDC_ECM_PacketFilter;
#endif

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
#define USBFS_CDC_NCM_IF_COMM             4u
#define USBFS_CDC_NCM_REQ_GET_NTB_PARAMS  0x80u
#define USBFS_CDC_NCM_REQ_GET_NET_ADDR    0x81u
#define USBFS_CDC_NCM_REQ_SET_NET_ADDR    0x82u
#define USBFS_CDC_NCM_REQ_GET_NTB_FMT     0x83u
#define USBFS_CDC_NCM_REQ_SET_NTB_FMT     0x84u
#define USBFS_CDC_NCM_REQ_GET_NTB_IN_SZ   0x85u
#define USBFS_CDC_NCM_REQ_SET_NTB_IN_SZ   0x86u
#define USBFS_CDC_NCM_REQ_GET_MAX_DGRAM   0x87u
#define USBFS_CDC_NCM_REQ_SET_MAX_DGRAM   0x88u
#define USBFS_CDC_NCM_REQ_GET_CRC_MODE    0x89u
#define USBFS_CDC_NCM_REQ_SET_CRC_MODE    0x8Au
/* NTB Parameters structure (28 bytes per CDC NCM 1.0 spec Table 6.3) */
static uint8_t USBFS_CDC_NCM_NtbParams[28] = {
    0x1C, 0x00,  /* wLength: 28 bytes */
    0x01, 0x00,  /* bmNtbFormatsSupported: 16-bit NTB only */
    0x00, 0x08, 0x00, 0x00,  /* dwNtbInMaxSize: 2048 bytes (0x00000800 little-endian) */
    0x04, 0x00,  /* wNdpInDivisor: 4 */
    0x00, 0x00,  /* wNdpInPayloadRemainder: 0 */
    0x04, 0x00,  /* wNdpInAlignment: 4 */
    0x00, 0x00,  /* wPadding1 (must be present: fixed layout) */
    0x00, 0x08, 0x00, 0x00,  /* dwNtbOutMaxSize: 2048 bytes (sized for s_target_rx_buf, the NTB reassembly buffer -- NOT an endpoint buffer) */
    0x04, 0x00,  /* wNdpOutDivisor: 4 */
    0x00, 0x00,  /* wNdpOutPayloadRemainder: 0 */
    0x04, 0x00,  /* wNdpOutAlignment: 4 */
    0x10, 0x00,  /* wNtbOutMaxDatagrams: 16 */
};
/* MAC address for the NCM interface: the same UID-derived address the
 * iMACAddress string descriptor reports (MAC_ROLE_TARGET_NIC), so a host that
 * asks for the address by class request and the one that parses the
 * descriptor cannot end up with two different MACs. */
#define USBFS_CDC_NCM_MacAddr  MAC_TARGET_NIC
#endif

/* Endpoint Buffer */
__attribute__ ((aligned(4))) uint8_t USBFS_EP0_Buf[ DEF_USBD_UEP0_SIZE ];     //ep0(64)
__attribute__ ((aligned(4))) uint8_t USBFS_EP1_Buf[ DEF_USB_EP1_FS_SIZE ];    //ep1_in(64)
__attribute__ ((aligned(4))) uint8_t USBFS_EP2_Buf[ DEF_USB_EP2_FS_SIZE ];    //ep2_in(64)
__attribute__ ((aligned(4))) uint8_t USBFS_EP3_Buf[ DEF_USB_EP3_FS_SIZE ];    //ep3_in(64)
__attribute__ ((aligned(4))) uint8_t USBFS_EP4_Buf[ DEF_USB_EP4_FS_SIZE ];    //ep4_in(64) - Media keys

#ifdef ENABLE_UAC
/* UAC ISO endpoint buffers: single-buffer, 64 bytes each. */
__attribute__ ((aligned(4))) uint8_t USBFS_EP5_Buf[ UAC_ISO_PACKET_SIZE ];     //ep5_in  ISO TX
__attribute__ ((aligned(4))) uint8_t USBFS_EP6_Buf[ UAC_ISO_PACKET_SIZE ];     //ep6_out ISO RX
#endif /* ENABLE_UAC */

/* USB IN Endpoint Busy Flag */
volatile uint8_t  USBFS_Endp_Busy[ DEF_UEP_NUM ];

/* USB Endpoint Busy Timeout Recovery
 *
 * If a USB transfer completion interrupt is lost (due to EMI, clock jitter,
 * etc.), the busy flag can remain set forever, causing the endpoint to stop
 * sending data. This mechanism records when each endpoint became busy and
 * provides a recovery function that can be called from the main loop to
 * detect and recover from stuck endpoints.
 *
 * Zero overhead in normal path: only compares when busy flag is set.
 */
#define USB_ENDPOINT_BUSY_TIMEOUT_MS  20  /* 20ms timeout (>> normal <1ms transfer) */
static uint32_t USBFS_Endp_Busy_StartTime[ DEF_UEP_NUM ];
volatile uint32_t USBFS_Endp_Timeout_Count[ DEF_UEP_NUM ];  /* Error counters for diagnostics */

/* External systick_ms from RGB.c (1ms timer tick) */
extern volatile uint32_t systick_ms;

/* EP6 OUT diagnostic — set in USBFS_IRQHandler, read by main loop */
volatile uint8_t  g_usbfs_ep6_int_flag = 0;  /* 1 = EP6 OUT interrupt fired */
volatile uint8_t  g_usbfs_ep6_tog_ok = 0;    /* last TOG_OK result */
volatile uint16_t g_usbfs_ep6_rx_len = 0;    /* last RX length */
volatile uint32_t g_usbfs_ep6_rx_count = 0;  /* total EP6 OUT interrupts (any TOG state) */
volatile uint16_t g_usbfs_ep7_in_count = 0;   /* total EP7 IN completions */
volatile uint16_t g_usbfs_ep5_in_count = 0;   /* total EP5 IN (ECM notification) completions */
/* EP5 OUT interrupts whose data toggle did not match the endpoint's expected
 * toggle.  The controller has already ACKed the packet by then, so the host
 * advances its toggle and never retransmits: the packet's payload is lost and
 * only the *next* packet (with the matching toggle) gets through.  Counted to
 * tell "the pipe is in sync" from "we lose one 64-byte chunk per event" --
 * a lost chunk in the middle of an NTB discards the whole NTB, because the
 * reassembler only resyncs on the 'NCMH' signature. */
volatile uint16_t g_usbfs_ep5_tog_bad_count = 0;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
/* Set when EP7 OUT was left NAKed because the host-bound queue is full
 * (USB backpressure); cleared on re-arm / reset. */
volatile uint8_t g_target_ep7_rx_held = 0;
#endif
volatile uint32_t g_usbfs_set_interface_if5_count = 0;  /* total SET_INTERFACE for IF5 */

/* NCM bridge diagnostic variables (from ncm_bridge.c) */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
extern volatile uint16_t g_target_ncm_notify_tx_count;
extern volatile uint8_t g_target_ncm_notify_state;
#endif

/******************************************************************************/
/* Interrupt Service Routine Declaration*/
void USBFS_IRQHandler(void) WCH_IRQ_FAST;
#if DEF_USBD_SPEED == DEF_USBD_SPEED_LOW
  #define RepDataLoadLen    8
#else
  #define RepDataLoadLen    64
#endif

/******************************************************************************/
/* Endpoint Buffer */
__attribute__((aligned(4))) UINT8 EP0_DatabufHD[64];      //ep0(64)
__attribute__((aligned(4))) UINT8 EP1_DatabufHD[64 + 64]; //ep1_out(64)+ep1_in(64)
__attribute__((aligned(4))) UINT8 EP2_DatabufHD[64 + 64]; //ep2_out(64)+ep2_in(64)
__attribute__((aligned(4))) UINT8 EP4_DatabufHD[64 + 64]; //ep4_out(64)+ep4_in(64)
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
/* NCM data endpoints are 64-byte bulk pipes. That is not a preference, it is
 * what the descriptors say: MyNcmCfgDescr declares wMaxPacketSize 0x40 for
 * both EP5 OUT and EP7 IN.  UEP5_DMA therefore holds exactly ONE received
 * packet -- the ISR passes USBFSD->RX_LEN (<= 64) to
 * NCM_Bridge_TargetRxDone(), and ncm_bridge.c reassembles the NTB from those
 * 64-byte packets into s_target_rx_buf.  Nothing ever DMAs a whole NTB.
 *
 * This block used to allocate 2048 bytes per endpoint "to match Linux
 * cdc_ncm's minimum requirement".  That minimum is dwNtbOutMaxSize, a size
 * negotiated in the NCM functional descriptor (usb_prop.c, still 2048); it
 * says how large an NTB the host may build, not how much the endpoint buffer
 * must hold.  Allocating it here cost 3968 bytes of .bss for nothing, which
 * mattered on the BLE builds where RAM is ~95% full.
 *
 * EP7 is bidirectional (TX|RX enabled) and single-buffered (no UEP_BUF_MOD),
 * so USBFS_Endp_DataUp() copy-loads TX data at offset 64 -- see the
 * buf_load_offset == 64 branch there.  Both directions hold one packet.
 */
#define NCM_EP_PKT_SIZE  64
__attribute__((aligned(4))) UINT8 EP5_DatabufHD[NCM_EP_PKT_SIZE];            //ep5_out RX (one packet)
__attribute__((aligned(4))) UINT8 EP6_DatabufHD[64 + 64];                    //ep6 notification
__attribute__((aligned(4))) UINT8 EP7_DatabufHD[NCM_EP_PKT_SIZE + NCM_EP_PKT_SIZE]; //ep7_out(64)+ep7_in(64)
#else
__attribute__((aligned(4))) UINT8 EP5_DatabufHD[64 + 64]; //ep5_out(64)+ep5_in(64)
__attribute__((aligned(4))) UINT8 EP6_DatabufHD[64 + 64]; //ep6_out(64)+ep6_in(64)
__attribute__((aligned(4))) UINT8 EP7_DatabufHD[64 + 64]; //ep7_out(64)+ep7_in(64)
#endif

PUINT8 pEP0_RAM_Addr; //ep0(64)
PUINT8 pEP1_RAM_Addr; //ep1_out(64)+ep1_in(64)
PUINT8 pEP2_RAM_Addr; //ep2_out(64)+ep2_in(64)
PUINT8 pEP3_RAM_Addr; //ep3_out(64)+ep3_in(64)
PUINT8 pEP4_RAM_Addr; //ep4_out(64)+ep4_in(64)
PUINT8 pEP5_RAM_Addr; //ep5_out(64)+ep5_in(64)
PUINT8 pEP6_RAM_Addr; //ep6_out(64)+ep6_in(64)
PUINT8 pEP7_RAM_Addr; //ep7_out(64)+ep7_in(64)

const UINT8    *pDescr;
volatile UINT8  USBFS_Dev_SetupReqCode = 0xFF;   /* USB2.0 full-speed device setup package command */
volatile UINT16 USBFS_Dev_SetupReqLen = 0x00;    /* USB2.0 full-speed device setup package length */
volatile UINT8  USBFS_Dev_SetupReqValueH = 0x00; /* USB2.0 full-speed device setup package value high byte */
volatile UINT8  USBFS_Dev_Config = 0x00;         /* USB2.0 full-speed device configuration value */
volatile UINT8  USBFS_Dev_Address = 0x00;        /* USB2.0 full-speed device address value */
volatile UINT8  USBFS_Dev_SleepStatus = 0x00;    /* USB2.0 full-speed device sleep state */
volatile UINT8  USBFS_Dev_EnumStatus = 0x00;     /* USB2.0 full-speed device enumeration status */
volatile UINT8  USBFS_Dev_Endp0_Tog = 0x01;      /* USB2.0 Full-speed device endpoint 0 sync flag*/
volatile UINT8  USBFS_Dev_Speed = 0x01;          /* USB2.0 Full-speed device speed */

volatile UINT16 USBFS_Endp1_Up_Flag = 0x00;   /* USB2.0 full-speed device endpoint 1 data upload status: 0: free; 1: upload; */
volatile UINT8  USBFS_Endp1_Down_Flag = 0x00; /* USB2.0 full-speed device endpoint 1 Pass successful logo */
volatile UINT8  USBFS_Endp1_Down_Len = 0x00;  /* USB2.0 full-speed device endpoint 1 download length */
volatile BOOL   USBFS_Endp1_T_Tog = 0;        /* USB2.0 full speed device endpoint 1 sends tog bit flip */
volatile BOOL   USBFS_Endp1_R_Tog = 0;

volatile UINT16 USBFS_Endp2_Up_Flag = 0x00;    /* USB2.0 full-speed device endpoint 2 Data upload status: 0: free; 1: upload; */
volatile UINT16 USBFS_Endp2_Up_LoadPtr = 0x00; /* USB2.0 full-speed device endpoint 2 Data upload loading offset */
volatile UINT8  USBFS_Endp2_Down_Flag = 0x00;  /* USB2.0 full-speed device endpoint 2 download success flag */
volatile BOOL   USBFS_Endp2_T_Tog = 0;         /* USB2.0 full speed device endpoint 2 sends tog bit flip */
volatile BOOL   USBFS_Endp2_R_Tog = 0;

volatile UINT32V Endp2_send_seq = 0x00;
volatile UINT8   DevConfig;
volatile UINT8   SetupReqCode;
volatile UINT16  SetupReqLen;

/******************************************************************************/
/* Device Descriptor */
const UINT8 MyDevDescrHD[] = {

    0x12, 0x01, 0x10, 0x01, 0xFF, 0x00, 0x00, DEF_USBD_UEP0_SIZE,
    0x86, 0x1A, 0x23, 0x75, 0x63, 0x02, 0x00, 0x02,
    0x00, 0x01};

/* Configration Descriptor */
const UINT8 MyCfgDescrHD[] =
    {
        0x09, 0x02, 0x27, 0x00, 0x01, 0x01, 0x00, 0x80, 0xf0, //Configure descriptor, interface descriptor, endpoint descriptor
        0x09, 0x04, 0x00, 0x00, 0x03, 0xff, 0x01, 0x02, 0x00,
        0x07, 0x05, 0x82, 0x02, 0x20, 0x00, 0x00, //Bulk upload endpoint
        0x07, 0x05, 0x02, 0x02, 0x20, 0x00, 0x00, //Bulk download endpoint
        0x07, 0x05, 0x81, 0x03, 0x08, 0x00, 0x01};

/* Language Descriptor */
const UINT8 MyLangDescrHD[] =
    {
        0x04, 0x03, 0x09, 0x04};

/* Manufactor Descriptor */
const UINT8 MyManuInfoHD[] =
    {
        0x0E, 0x03, 'w', 0, 'c', 0, 'h', 0, '.', 0, 'c', 0, 'n', 0};

/* Product Information */
const UINT8 MyProdInfoHD[] =
    {
        0x0C, 0x03, 'C', 0, 'H', 0, '1', 0, '0', 0, 'x', 0};

/* Product descriptor */
const uint8_t StrDesc[28] =
    {
        0x1C, 0x03, 0x55, 0x00, 0x53, 0x00, 0x42, 0x00,
        0x32, 0x00, 0x2E, 0x00, 0x30, 0x00, 0x2D, 0x00,
        0x53, 0x00, 0x65, 0x00, 0x72, 0x00, 0x69, 0x00,
        0x61, 0x00, 0x6C, 0x00};

const uint8_t Return1[2] = {0x31, 0x00};
const uint8_t Return2[2] = {0xC3, 0x00};
const uint8_t Return3[2] = {0x9F, 0xEE};

/* Microsoft OS 1.0 string descriptor (string index 0xEE).  Windows needs this
 * plus a CompatibleID feature descriptor with "WINNCM" before its in-box
 * UsbNcm host driver (usbncm.inf) will start the target-side CDC-NCM NIC;
 * without it the NIC sits at Code 56 (CM_PROB_NEED_CLASS_CONFIG). */
static const uint8_t MsOsStringDesc[18] = {
    0x12, 0x03,                                             /* len, STRING   */
    'M', 0x00, 'S', 0x00, 'F', 0x00, 'T', 0x00,
    '1', 0x00, '0', 0x00, '0', 0x00,                        /* "MSFT100"     */
    0x52,                                                   /* bMS_VendorCode: 0xC0/0x52 GET_MS_DESCRIPTOR */
    0x00                                                    /* bPad          */
};

/* Microsoft OS 1.0 CompatibleID feature descriptor (40 bytes).  Returned for
 * vendor request 0x52, wIndex = 0x0004.  bFirstInterface = 4 selects the
 * CDC-NCM function (IF4 comm + IF5 data, IAD first interface = 4). */
static const uint8_t MsOsCompatIdDesc[40] = {
    0x28, 0x00, 0x00, 0x00,                                 /* dwLength = 40 */
    0x00, 0x01,                                             /* bcdVersion 1.00 */
    0x04, 0x00,                                             /* wIndex = 4 (CompatibleID) */
    0x01,                                                   /* bCount = 1    */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,               /* reserved[7]   */
    0x04,                                                   /* bFirstInterface = 4 */
    0x00,                                                   /* reserved      */
    'W', 'I', 'N', 'N', 'C', 'M', 0x00, 0x00,               /* CompatibleID  */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,         /* SubCompatibleID */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00                      /* reserved[6]   */
};

void USBFS_IRQHandler(void) WCH_IRQ_FAST;
/*********************************************************************
 * @fn      USBFS_RCC_Init
 *
 * @brief   Initializes the usbfs clock configuration.
 *
 * @return  none
 */
void USBFS_RCC_Init( void )
{
    RCC_ClocksTypeDef RCC_ClocksStatus={0};
    RCC_GetClocksFreq(&RCC_ClocksStatus);
    if( RCC_ClocksStatus.SYSCLK_Frequency == 144000000 )
    {
        RCC_USBCLKConfig( RCC_USBCLKSource_PLLCLK_Div3 );
    }
    else if( RCC_ClocksStatus.SYSCLK_Frequency == 96000000 ) 
    {
        RCC_USBCLKConfig( RCC_USBCLKSource_PLLCLK_Div2 );
    }
    else if( RCC_ClocksStatus.SYSCLK_Frequency == 48000000 ) 
    {
        RCC_USBCLKConfig( RCC_USBCLKSource_PLLCLK_Div1 );
    }
#if defined(CH32V20x_D8W) || defined(CH32V20x_D8)
    else if ( RCC_ClocksStatus.SYSCLK_Frequency == 240000000 && RCC_USB5PRE_JUDGE() == SET )
    {
        RCC_USBCLKConfig( RCC_USBCLKSource_PLLCLK_Div5 );
    }
#endif
    RCC_AHBPeriphClockCmd( RCC_AHBPeriph_USBFS, ENABLE );
}

/*********************************************************************
 * @fn      USBFS_Device_Endp_Init
 *
 * @brief   Initializes USB device endpoints.
 *
 * @return  none
 */
void USBFS_Device_Endp_Init( void )
{
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    /* Combined ACM+ECM mode with USBFS stack (target-facing controller):
     * EP1: Keyboard HID IN (TX)
     * EP2: Mouse HID IN (TX)
     * EP3: Absolute mouse HID IN (TX)
     * EP4: Media HID IN (TX)
     * EP5: Target ECM interrupt IN (notification)
     * EP7: Target ECM bulk OUT + bulk IN
     * Host ACM/ECM live on the USBLIB controller and are not configured here.
     */
    USBFSD->UEP4_1_MOD = USBFS_UEP1_TX_EN | USBFS_UEP4_TX_EN;
    USBFSD->UEP2_3_MOD = USBFS_UEP2_TX_EN | USBFS_UEP3_TX_EN;
#else
    USBFSD->UEP4_1_MOD = USBFS_UEP1_TX_EN | USBFS_UEP4_TX_EN;
    USBFSD->UEP2_3_MOD = USBFS_UEP2_TX_EN | USBFS_UEP3_TX_EN;
#endif

#if defined(ENABLE_UAC) || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
    /* EP5: ISO IN  (Target→Host audio) or ACM interrupt IN (Host→Target).
     * EP6: ISO OUT (Host→Target audio) or ACM data OUT (Host→Target).
     * EP7: ACM data IN (Host→Target).
     *
     * NOTE: WCH USBFS BUF_MOD ping-pong hard-wires the second-half offset to
     * 64 bytes regardless of TX_LEN.  For 192-byte ISO packets this would alias
     * into the wrong memory, so we must NOT use BUF_MOD for large ISO packets.
     * Software double-buffering is handled in uac_handler.c instead. */
#ifdef ENABLE_UAC
    if (USB_ModeConfig_ActiveModeHasTargetUac() && !USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        USBFSD->UEP5_6_MOD = USBFS_UEP5_TX_EN | USBFS_UEP6_RX_EN;
#if USB_WORK_MODE_HOST_UAC_MIDI
        /* Mode 2 + embedded USB-MIDI: EP7 is bulk bidirectional for the
         * IF7 MIDI-Streaming interface (RX=0x07 MIDI OUT, TX=0x87 MIDI IN). */
        USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;
#else
        USBFSD_UEP_MOD( 3 ) = 0;
#endif
    }
    else
#endif
#if defined(ENABLE_UAC) && USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    if (USB_ModeConfig_ActiveModeHasTargetUac() && USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Mode 5 (HID+UAC+ECM): UAC ISO IN EP5 + ISO OUT EP6, Target ECM
         * notification on EP6 IN (the idle IN direction of EP6) and
         * bidirectional EP7 for the Target ECM data pair. */
        USBFSD->UEP5_6_MOD = USBFS_UEP5_TX_EN | USBFS_UEP6_RX_EN | USBFS_UEP6_TX_EN;
        USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() && USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        /* Combined ACM+ECM: Host ACM/ECM are on the USBLIB controller, so USBFS
         * only needs EP5 (Target ECM notification). EP6 is unused here.
         * Mode 7 adds Target ECM data on bidirectional EP7. */
        USBFSD->UEP5_6_MOD = USBFS_UEP5_TX_EN;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
        if (USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
            USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;  /* Target ECM: EP7 bidirectional */
        } else {
            USBFSD_UEP_MOD( 3 ) = 0;  /* Mode 6: no Target ECM, EP7 unused */
        }
#else
        USBFSD_UEP_MOD( 3 ) = 0;  /* Mode 6: no Target ECM, EP7 unused */
#endif
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    if (USB_ModeConfig_ActiveModeBridgeNcm()) {
        /* NCM bridge: EP6 IN (notification), EP5 OUT (data RX), EP7 IN (data TX) */
        USBFSD->UEP5_6_MOD = USBFS_UEP5_RX_EN | USBFS_UEP6_TX_EN;
        /* Try bidirectional EP7 like ECM mode - USBFS may require this for bulk */
        USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;
    }
    else
#endif
    if (USB_ModeConfig_ActiveModeHasTargetCdcAcm() || USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Target ACM/ECM only (no Host ACM+ECM): EP6 for Target data, EP7 for Target ECM IN */
        USBFSD->UEP5_6_MOD = USBFS_UEP5_TX_EN | USBFS_UEP6_RX_EN;
        USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN;
    }
    else {
        USBFSD->UEP5_6_MOD = 0;
        USBFSD_UEP_MOD( 3 ) = 0;
    }
#endif

    USBFSD->UEP0_DMA = (uint32_t)USBFS_EP0_Buf;
    USBFSD->UEP1_DMA = (uint32_t)USBFS_EP1_Buf;
    USBFSD->UEP2_DMA = (uint32_t)USBFS_EP2_Buf;
    USBFSD->UEP3_DMA = (uint32_t)USBFS_EP3_Buf;  /* HID AbsMouse IN */
    USBFSD->UEP4_DMA = (uint32_t)USBFS_EP4_Buf;
#if defined(ENABLE_UAC) || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
#ifdef ENABLE_UAC
    if (USB_ModeConfig_ActiveModeHasTargetUac() && !USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        USBFSD->UEP5_DMA = (uint32_t)USBFS_EP5_Buf;
        USBFSD->UEP6_DMA = (uint32_t)USBFS_EP6_Buf;
#if USB_WORK_MODE_HOST_UAC_MIDI
        /* EP7_DatabufHD: +0..63 RX (MIDI OUT), +64..127 TX (MIDI IN, DataUp
         * buf_load_offset==64 path for TX|RX enabled endpoints). */
        USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
#endif
    }
    else
#endif
#if defined(ENABLE_UAC) && USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    if (USB_ModeConfig_ActiveModeHasTargetUac() && USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Mode 5: EP6 buffer holds UAC ISO OUT (RX, +0..63) and the Target ECM
         * notification (TX at +64, DataUp TX|RX offset); EP7 is bidirectional. */
        USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
        USBFSD->UEP6_DMA = (uint32_t)EP6_DatabufHD;
        USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() && USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        /* Combined ACM+ECM: EP5 notification + EP7 Target ECM data.
         * Host ACM/ECM buffers belong to the USBLIB controller. */
        USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
        USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    if (USB_ModeConfig_ActiveModeBridgeNcm()) {
        /* NCM bridge: EP6 IN (notification), EP5 OUT (data RX), EP7 IN (data TX) */
        USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
        USBFSD->UEP6_DMA = (uint32_t)EP6_DatabufHD;
        USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
    }
    else
#endif
    if (USB_ModeConfig_ActiveModeHasTargetCdcAcm() || USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Target ACM/ECM only (no Host ACM+ECM) */
        USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
        USBFSD->UEP6_DMA = (uint32_t)EP6_DatabufHD;
        USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
    }
#endif

    USBFSD->UEP0_RX_CTRL = USBFS_UEP_R_RES_ACK;
    USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_RES_NAK;
    USBFSD->UEP1_TX_CTRL = USBFS_UEP_T_RES_NAK;
    USBFSD->UEP2_TX_CTRL = USBFS_UEP_T_RES_NAK;
    USBFSD->UEP3_TX_CTRL = USBFS_UEP_T_RES_NAK;  /* HID AbsMouse IN */
    USBFSD->UEP4_TX_CTRL = USBFS_UEP_T_RES_NAK;
#if defined(ENABLE_UAC) || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
    /* EP5 ISO IN: NAK until alt-setting 1 activated; TX_LEN=0 initially */
#ifdef ENABLE_UAC
    if (USB_ModeConfig_ActiveModeHasTargetUac() && !USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        USBFSD->UEP5_TX_LEN  = 0;
        USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_NAK;
#if USB_WORK_MODE_HOST_UAC_MIDI
        /* EP7 MIDI: TX NAK until midi_bridge uploads; RX armed (ACK) so
         * Target PC MIDI OUT packets are accepted right after enumeration. */
        USBFSD->UEP7_TX_LEN  = 0;
        USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
#endif
    }
    else
#endif
#if defined(ENABLE_UAC) && USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    if (USB_ModeConfig_ActiveModeHasTargetUac() && USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Mode 5: UAC IN idle (EP5), UAC OUT idle (EP6 RX), ECM notification
         * idle (EP6 IN TX), ECM data EP7 RX armed + TX idle. */
        USBFSD->UEP5_TX_LEN  = 0;
        USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_NAK;
        USBFSD->UEP6_TX_LEN  = 0;
        USBFSD->UEP6_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP7_TX_LEN  = 0;
        USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
        g_target_ep7_rx_held = 0;
#endif
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() && USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        /* Combined ACM+ECM: EP5 notification TX, EP6 unused.
         * Mode 7 adds Target ECM data on bidirectional EP7. */
        USBFSD->UEP5_TX_LEN  = 0;
        USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
        if (USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
            /* Target ECM: EP7 bidirectional */
            USBFSD->UEP7_TX_LEN  = 0;
            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
            USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
            g_target_ep7_rx_held = 0;
#endif
        }
#endif
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    if (USB_ModeConfig_ActiveModeBridgeNcm()) {
        /* NCM bridge: EP6 IN (notification), EP5 OUT (data RX), EP7 IN (data TX) */
        USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;  /* Not used */
        USBFSD->UEP5_RX_CTRL = USBFS_UEP_R_RES_NAK;  /* Will be ACKed on SET_INTERFACE */
        USBFSD->UEP6_TX_LEN  = 0;
        USBFSD->UEP6_TX_CTRL = USBFS_UEP_T_RES_NAK;  /* Notification endpoint */
        USBFSD->UEP7_TX_LEN  = 0;
        USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;  /* Data IN endpoint */
        USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_NAK;  /* RX not used but required for bulk */
        USBFS_Endp_Busy[DEF_UEP7] = 0;
    }
    else
#endif
    if (USB_ModeConfig_ActiveModeHasTargetCdcAcm() || USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Target ACM/ECM only (no Host ACM+ECM) */
        USBFSD->UEP5_TX_LEN  = 0;
        USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;
        USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_ACK;
        USBFSD->UEP7_TX_LEN  = 0;
        USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
    }
#endif

    /* Clear End-points Busy Status */
    for(uint8_t i=0; i<DEF_UEP_NUM; i++ )
    {
        USBFS_Endp_Busy[ i ] = 0;
    }
#if USB_WORK_MODE_HOST_UAC_MIDI
    /* Fresh enumeration: flush any stale MIDI events / statistics. */
    MIDI_Bridge_Init();
#endif
}

/*********************************************************************
 * @fn      USBFS_Device_Init
 *
 * @brief   Initializes USB device.
 *
 * @return  none
 */
void USBFS_Device_Init( FunctionalState sta )
{
    if( sta )
    {
        /* Reset USB module */
        USBFSH->BASE_CTRL = USBFS_UC_RESET_SIE | USBFS_UC_CLR_ALL;
        Delay_Us( 10 );
        USBFSH->BASE_CTRL = 0;

        /* Initialize USB device configuration */
        USBFS_Device_Endp_Init( );

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
        /* Force NCM endpoint configuration - USBFS_Device_Endp_Init may not set it correctly */
        if (USB_ModeConfig_ActiveModeBridgeNcm()) {
            USBFSD->UEP5_6_MOD = USBFS_UEP5_RX_EN | USBFS_UEP6_TX_EN;
            /* Try bidirectional EP7 like ECM mode - USBFS may require this for bulk */
            USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;
            USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
            USBFSD->UEP6_DMA = (uint32_t)EP6_DatabufHD;
            USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
            USBFSD->UEP6_TX_LEN = 0;
            USBFSD->UEP6_TX_CTRL = USBFS_UEP_T_RES_NAK;
            USBFSD->UEP5_RX_CTRL = USBFS_UEP_R_RES_ACK;
            USBFSD->UEP7_TX_LEN = 0;
            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
            USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_NAK;
            USBFS_Endp_Busy[DEF_UEP7] = 0;
        }
#endif

        USBFSD->INT_EN = USBFS_UIE_SUSPEND | USBFS_UIE_BUS_RST | USBFS_UIE_TRANSFER;

        /* Wait for power stability before enabling D+ pull-up */
        Delay_Ms( 100 );

        USBFSD->BASE_CTRL = USBFS_UC_DEV_PU_EN | USBFS_UC_INT_BUSY | USBFS_UC_DMA_EN;
        USBFSD->UDEV_CTRL = USBFS_UD_PD_DIS | USBFS_UD_PORT_EN;

        /* Preemption level 0, i.e. NOT preemptible by the BLE radio.
         *
         * f4e1536 moved USBFS to level 1 so the radio would no longer queue
         * behind this handler.  That is unsafe as long as the controller
         * answers IN tokens on its own until firmware rewrites UEP0_TX_CTRL:
         * the window between a completed IN packet and the handler disarming
         * the endpoint must stay at bare interrupt latency.  When the radio
         * preempts the handler that window grows to the radio's critical
         * section, and a host re-poll landing inside it is answered with the
         * previous packet (duplicate PID) -- or, while EP0_Buf is being
         * rewritten, with a half-old/half-new one.  Level 0 keeps the window
         * closed; see the EP0 IN branch in USBFS_IRQHandler (2026-12-15).
         * The earlier tail-clear of INT_FG stays fixed: claiming the flag at
         * branch entry is correct on its own and is what the EP0 fix builds
         * on. */
        NVIC_SetPriority( USBFS_IRQn, ( 0 << 7 ) );
        NVIC_EnableIRQ( USBFS_IRQn );
    }
    else
    {
        USBFSH->BASE_CTRL = USBFS_UC_RESET_SIE | USBFS_UC_CLR_ALL;
        Delay_Us( 10 );
        USBFSD->BASE_CTRL = 0;
        NVIC_DisableIRQ( USBFS_IRQn );
    }
}

/*********************************************************************
 * @fn      USBFS_Endp_DataUp
 *
 * @brief   usbfs device data upload
 *
 * @return  none
 */
uint8_t USBFS_Endp_DataUp(uint8_t endp, uint8_t *pbuf, uint16_t len, uint8_t mod)
{
    uint8_t endp_mode;
    uint8_t buf_load_offset;

    /* DMA config, endp_ctrl config, endp_len config */
    if( ( endp >= DEF_UEP1 ) && ( endp <= DEF_UEP7 ) )
    {
        if( USBFS_Endp_Busy[ endp ] == 0 )
        {
            if( (endp == DEF_UEP1) || (endp == DEF_UEP4) )
            {
                /* endp1/endp4 */
                endp_mode = USBFSD_UEP_MOD( 0 );
                if( endp == DEF_UEP1 )
                {
                    endp_mode = (uint8_t)( endp_mode >> 4 );
                }
            }
            else if( ( endp == DEF_UEP2 ) || ( endp == DEF_UEP3 ) )
            {
                /* endp2/endp3 */
                endp_mode = USBFSD_UEP_MOD( 1 );
                if( endp == DEF_UEP3 )
                {
                    endp_mode = (uint8_t)( endp_mode >> 4 );
                }
            }
            else if( ( endp == DEF_UEP5 ) || ( endp == DEF_UEP6 ) )
            {
                /* endp5/endp6 */
                endp_mode = USBFSD_UEP_MOD( 2 );
                if( endp == DEF_UEP6 )
                {
                    endp_mode = (uint8_t)( endp_mode >> 4 );
                }
            }
            else
            {
                /* endp7 */
                endp_mode = USBFSD_UEP_MOD( 3 );
            }

            if( endp_mode & USBFSD_UEP_TX_EN )
            {
                if( endp_mode & USBFSD_UEP_RX_EN )
                {
                    if( endp_mode & USBFSD_UEP_BUF_MOD )
                    {
                        if( USBFSD_UEP_TX_CTRL(endp) & USBFS_UEP_T_TOG )
                        {
                            buf_load_offset = 192;
                        }
                        else
                        {
                            buf_load_offset = 128;
                        }
                    }
                    else
                    {
                        buf_load_offset = 64;
                    }
                }
                else
                {
                    if( endp_mode & USBFSD_UEP_BUF_MOD )
                    {
                        /* double tx buffer */
                        if( USBFSD_UEP_TX_CTRL( endp ) & USBFS_UEP_T_TOG )
                        {
                            buf_load_offset = 64;
                        }
                        else
                        {
                            buf_load_offset = 0;
                        }
                    }
                    else
                    {
                        buf_load_offset = 0;
                    }
                }
                if( buf_load_offset == 0 )
                {
                    if( mod == DEF_UEP_DMA_LOAD )
                    {
                        /* DMA mode */
                        USBFSD_UEP_DMA( endp ) = (uint16_t)(uint32_t)pbuf;
                    }
                    else
                    {
                        /* copy mode */
                        memcpy( USBFSD_UEP_BUF( endp ), pbuf, len );
                    }
                }
                else
                {
                    memcpy( USBFSD_UEP_BUF( endp ) + buf_load_offset, pbuf, len );
                }
                /* Set end-point busy */
                USBFS_Endp_Busy[ endp ] = 0x01;
                /* Record time when busy flag was set for timeout detection */
                USBFS_Endp_Busy_StartTime[ endp ] = systick_ms;
                /* tx length */
                USBFSD_UEP_TLEN( endp ) = len;
                /* response ack */
                USBFSD_UEP_TX_CTRL( endp ) = ( USBFSD_UEP_TX_CTRL( endp ) & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_ACK;
            }
        }
        else
        {
            return NoREADY;
        }
    }
    else
    {
        return NoREADY;
    }
    return READY;
}

#if (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE) || USB_WORK_MODE_RUNTIME_PROFILES
/* Find the HID descriptor (bDescriptorType 0x21) belonging to interface
 * `if_num` inside the currently active configuration descriptor set.
 * Needed because the HID descriptors no longer sit at the legacy fixed
 * offsets of MyCfgDescr for every mode (mode 7 advertises 4 HID interfaces
 * from USBFS_StaticMode7CfgDescr / the runtime builder). */
static const uint8_t *USBFS_FindHidDescriptor(const uint8_t *cfg, uint16_t cfg_len, uint8_t if_num)
{
    uint16_t pos = 0;
    uint8_t cur_if = 0xFF;
    while (pos + 2 <= cfg_len) {
        uint8_t blen  = cfg[pos];
        uint8_t btype = cfg[pos + 1];
        if (blen == 0) break;
        if (btype == 0x04 && blen >= 9) {
            cur_if = cfg[pos + 2];               /* interface number */
        } else if (btype == 0x21 && cur_if == if_num) {
            return &cfg[pos];
        }
        pos = (uint16_t)(pos + blen);
    }
    return 0;
}
#endif

/*********************************************************************
 * @fn      USBFS_IRQHandler
 *
 * @brief   USB device transfer process.
 *
 * @return  none
 */
void USBFS_IRQHandler( void )
{
    uint8_t  intflag, intst, errflag;
    uint16_t len;

    intflag = USBFSD->INT_FG;
    intst = USBFSD->INT_ST;

    if( intflag & USBFS_UIF_TRANSFER )
    {
        /* Claim the flag *before* servicing it, not after.  INT_FG is
         * write-one-to-clear and this handler can now be preempted (the BLE
         * radio sits at preemption level 0, USBFS at 1).  A transfer that
         * completes while the switch below is running sets INT_FG again;
         * clearing it at the tail would then acknowledge an event this
         * invocation never processed -- the endpoint stays in
         * USBFS_Endp_Busy, is never re-armed, and that HID endpoint goes
         * silent for good while NCM/BLE keep working.  Clearing here leaves
         * such an event pending, so the controller re-enters immediately
         * after we return.  Only the bit this branch owns is cleared, so a
         * BUS_RST present in the same snapshot still gets its own pass. */
        USBFSD->INT_FG = USBFS_UIF_TRANSFER;

        /* Any transfer proves the bus is alive. */
        USB_TargetSuspendSeen = 0;
#if USBFS_TARGET_SOF_LIVENESS
        /* Update last activity time on any USB transfer */
        USBFS_LastActivityTime = systick_ms;
#endif

        switch( intst & USBFS_UIS_TOKEN_MASK )
        {
            /* data-in stage processing */
            case USBFS_UIS_TOKEN_IN:
                switch( intst & ( USBFS_UIS_TOKEN_MASK | USBFS_UIS_ENDP_MASK ) )
                {
                    /* end-point 0 data in interrupt */
                    case USBFS_UIS_TOKEN_IN | DEF_UEP0:
                        if( USBFS_SetupReqLen == 0 )
                        {
                            USBFSD->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_ACK;
                        }

                        if ( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) != USB_REQ_TYP_STANDARD )
                        {
                            /* Non-standard request endpoint 0 Data upload */
                        }
                        else
                        {
                            switch( USBFS_SetupReqCode )
                            {
                                case USB_GET_DESCRIPTOR:
                                {
                                    /* Disarm EP0 IN (NAK) before refilling EP0_Buf.
                                     *
                                     * The controller does not auto-NAK after an
                                     * IN packet: until firmware rewrites
                                     * UEP0_TX_CTRL it keeps answering IN tokens
                                     * with the same buffer, same length and the
                                     * same data toggle.  The host re-polls as
                                     * soon as it has ACKed a packet, so it
                                     * regularly arrives while this handler is
                                     * still copying the next 64 bytes.  Two
                                     * things go wrong then:
                                     *   - the in-flight packet is transmitted
                                     *     while EP0_Buf is being overwritten, so
                                     *     it goes out half old / half new;
                                     *   - that re-poll completes as a transfer
                                     *     and sets INT_FG again, so the next
                                     *     pass runs twice and pUSBFS_Descr skips
                                     *     a whole packet.  A 194-byte config
                                     *     descriptor then comes back shifted
                                     *     and/or short (Linux logs
                                     *     "descriptor too short (expected 194,
                                     *     got 192)"), which is what kept the
                                     *     NCM interfaces from binding.
                                     * Going to NAK first closes both holes: a
                                     * re-poll now sees NAK (no transfer event,
                                     * no extra pass) and nothing is transmitted
                                     * until the new packet is fully staged.
                                     * The toggle for the completed packet is
                                     * read first and written back explicitly --
                                     * the old `^=` was a read-modify-write of a
                                     * register the controller is updating. */
                                    uint8_t tog = USBFSD->UEP0_TX_CTRL & USBFS_UEP_T_TOG;
                                    USBFSD->UEP0_TX_CTRL = (uint8_t)( tog | USBFS_UEP_T_RES_NAK );

                                    len = USBFS_SetupReqLen >= DEF_USBD_UEP0_SIZE ? DEF_USBD_UEP0_SIZE : USBFS_SetupReqLen;
                                    memcpy( USBFS_EP0_Buf, pUSBFS_Descr, len );
                                    USBFS_SetupReqLen -= len;
                                    pUSBFS_Descr += len;

                                    USBFSD->UEP0_TX_LEN = len;
                                    USBFSD->UEP0_TX_CTRL = (uint8_t)( ( tog ^ USBFS_UEP_T_TOG ) | USBFS_UEP_T_RES_ACK );
                                    break;
                                }

                                case USB_SET_ADDRESS:
                                    USBFSD->DEV_ADDR = ( USBFSD->DEV_ADDR & USBFS_UDA_GP_BIT ) | USBFS_DevAddr;
                                    break;

                                default:
                                    break;
                            }
                        }
                        break;

                    /* end-point 1 data in interrupt */
                    case USBFS_UIS_TOKEN_IN | DEF_UEP1:
                        USBFSD->UEP1_TX_CTRL = ( USBFSD->UEP1_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP1_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP1 ] = 0;
                        break;

                    /* end-point 2 data in interrupt */
                    case USBFS_UIS_TOKEN_IN | DEF_UEP2:
                        USBFSD->UEP2_TX_CTRL = ( USBFSD->UEP2_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP2_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP2 ] = 0;
                        break;

                    /* end-point 3 data in interrupt */
                    case USBFS_UIS_TOKEN_IN | DEF_UEP3:
                        USBFSD->UEP3_TX_CTRL = ( USBFSD->UEP3_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP3_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP3 ] = 0;
                        break;

                    /* end-point 4 data in interrupt */
                    case USBFS_UIS_TOKEN_IN | DEF_UEP4:
                        USBFSD->UEP4_TX_CTRL = ( USBFSD->UEP4_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP4_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP4 ] = 0;
                        break;

#if defined(ENABLE_UAC) || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
                    case USBFS_UIS_TOKEN_IN | DEF_UEP5:
#ifdef ENABLE_UAC
                        if (USB_ModeConfig_ActiveModeHasTargetUac()) {
                            UAC_USBFS_EP5_TxDone();
                        }
                        else
#endif
                        {
                        g_usbfs_ep5_in_count++;
                        USBFSD->UEP5_TX_CTRL = ( USBFSD->UEP5_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP5_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP5 ] = 0;
                        }
                        break;

#if USB_WORK_MODE_HOST_UAC_MIDI || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
                    case USBFS_UIS_TOKEN_IN | DEF_UEP7:
                        /* Shared by Target ACM/ECM (modes 2/3/4/5/6/7), NCM
                         * (mode 8) and static MIDI: the transfer is done, so
                         * clear busy and NAK the endpoint until the next arm. */
                        g_usbfs_ep7_in_count++;
                        USBFSD->UEP7_TX_CTRL = ( USBFSD->UEP7_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                        USBFSD->UEP7_TX_CTRL ^= USBFS_UEP_T_TOG;
                        USBFS_Endp_Busy[ DEF_UEP7 ] = 0;
                        break;
#endif

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                    case USBFS_UIS_TOKEN_IN | DEF_UEP6:
                        /* EP6 IN completion: NCM bridge link notification, or
                         * mode 5 Target ECM notification (EP6 IN; UAC uses the
                         * OUT direction of EP6 only). */
                        if (USB_ModeConfig_ActiveModeBridgeNcm() ||
                            (USB_ModeConfig_ActiveModeHasTargetUac() &&
                             USB_ModeConfig_ActiveModeHasTargetCdcEcm())) {
                            USBFSD->UEP6_TX_CTRL = ( USBFSD->UEP6_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                            USBFSD->UEP6_TX_CTRL ^= USBFS_UEP_T_TOG;
                            USBFS_Endp_Busy[ DEF_UEP6 ] = 0;
                        }
                        break;

#endif
#endif

                    default :
                        break;
                }
                break;

            /* data-out stage processing */
            case USBFS_UIS_TOKEN_OUT:
                switch( intst & ( USBFS_UIS_TOKEN_MASK | USBFS_UIS_ENDP_MASK ) )
                {
                    /* end-point 0 data out interrupt */
                    case USBFS_UIS_TOKEN_OUT | DEF_UEP0:
                        if( intst & USBFS_UIS_TOG_OK )
                        {
                            if( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) != USB_REQ_TYP_STANDARD )
                            {
                                if( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) == USB_REQ_TYP_CLASS )
                                {
                                    switch( USBFS_SetupReqCode )
                                    {
                                        case HID_SET_REPORT:
                                            if( ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_MODE_HID_IF ) &&
                                                ( (uint8_t)( USBFS_SetupReqValue >> 8 ) == USBFS_HID_REPORT_TYPE_FEATURE ) &&
                                                ( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USBFS_MODE_HID_REPORT_ID ) )
                                            {
                                                USBFS_ModeHid_HandleSetReport( USBFS_EP0_Buf, USBFS_SetupReqLen );
                                            }
                                            else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == 0x00 )
                                            {
                                                Keyboard_SetLEDStatus(USBFS_EP0_Buf[ 0 ]);
                                            }
                                            USBFS_SetupReqLen = 0;
                                            break;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                        case USBFS_CDC_ACM_REQ_SET_LINE:
                                            if( USBFS_SetupReqLen > sizeof( USBFS_CDC_LineCoding ) )
                                            {
                                                USBFS_SetupReqLen = sizeof( USBFS_CDC_LineCoding );
                                            }
                                            memcpy( USBFS_CDC_LineCoding, USBFS_EP0_Buf, USBFS_SetupReqLen );
                                            USBFS_SetupReqLen = 0;
                                            break;
#endif
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                        case USBFS_CDC_ECM_REQ_SET_MC_FILTERS:
                                        case USBFS_CDC_ECM_REQ_SET_PM_PATTERN:
                                            if( USBFS_SetupReqLen > sizeof( USBFS_CDC_ECM_CtrlBuf ) )
                                            {
                                                USBFS_SetupReqLen = sizeof( USBFS_CDC_ECM_CtrlBuf );
                                            }
                                            memcpy( USBFS_CDC_ECM_CtrlBuf, USBFS_EP0_Buf, USBFS_SetupReqLen );
                                            USBFS_SetupReqLen = 0;
                                            break;
#endif
#ifdef ENABLE_UAC
                                        case 0x01:  /* UAC SET_CUR */
                                            if( USB_ModeConfig_ActiveModeHasTargetUac() &&
                                                ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_ENDP ) &&
                                                ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == UAC_USBFS_EP_IN_ADDR ||
                                                  (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == UAC_USBFS_EP_OUT_ADDR ) &&
                                                ( (uint8_t)( USBFS_SetupReqValue >> 8 ) == 0x01 ) )
                                            {
                                                USBFS_SetupReqLen = 0;
                                            }
                                            break;
#endif /* ENABLE_UAC */
                                        default:
                                            break;
                                    }
                                }
                            }
                            else
                            {
                                /* Standard request end-point 0 Data download */
                                /* Add your code here */
                            }
                        }
                        if( USBFS_SetupReqLen == 0 )
                        {
                            USBFSD->UEP0_TX_LEN  = 0;
                            USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_ACK;
                        }
                        break;

#if defined(ENABLE_UAC) || USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
                    case USBFS_UIS_TOKEN_OUT | DEF_UEP5:
                        /* NCM bridge mode: EP5 bulk OUT (NTB data from host) */
                        g_usbfs_ep5_in_count++;  /* Reuse counter for debug */
                        if (USB_ModeConfig_ActiveModeBridgeNcm()) {
                            if (intst & USBFS_UIS_TOG_OK) {
                                NCM_Bridge_TargetRxDone(EP5_DatabufHD, USBFSD->RX_LEN);
                                USBFSD->UEP5_RX_CTRL ^= USBFS_UEP_R_TOG;
                            }
                            else {
                                /* ACKed but discarded: one chunk of the NTB
                                 * byte stream is gone (see the counter's
                                 * comment).  Never flip the expected toggle
                                 * here -- that is what makes the pipe
                                 * converge again on the next packet. */
                                g_usbfs_ep5_tog_bad_count++;
                            }
                            USBFSD->UEP5_RX_CTRL = (USBFSD->UEP5_RX_CTRL & ~USBFS_UEP_R_RES_MASK) | USBFS_UEP_R_RES_ACK;
                        }
                        break;
#endif

                    case USBFS_UIS_TOKEN_OUT | DEF_UEP6:
#ifdef ENABLE_UAC
                        if (USB_ModeConfig_ActiveModeHasTargetUac()) {
                            UAC_USBFS_EP6_RxDone( USBFSD->RX_LEN );
                        }
                        else
#endif
                        {
                        /* Diagnostic: capture EP6 OUT interrupt state for main-loop LED display */
                        g_usbfs_ep6_int_flag = 1;
                        g_usbfs_ep6_tog_ok = (intst & USBFS_UIS_TOG_OK) ? 1 : 0;
                        g_usbfs_ep6_rx_len = USBFSD->RX_LEN;
                        g_usbfs_ep6_rx_count++;  /* count every OUT interrupt */

                        if( intst & USBFS_UIS_TOG_OK )
                        {
                            if (USB_ModeConfig_ActiveModeBridgeAcm()) {
                                ACM_Bridge_TargetRxDone( EP6_DatabufHD, USBFSD->RX_LEN );
                            }
                            else if (USB_ModeConfig_ActiveModeBridgeEcm()) {
                                ECM_Bridge_TargetRxDone( EP6_DatabufHD, USBFSD->RX_LEN );
                            }
                            USBFSD->UEP6_RX_CTRL ^= USBFS_UEP_R_TOG;
                        }
                        USBFSD->UEP6_RX_CTRL = ( USBFSD->UEP6_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_ACK;
                        }
                        break;

#if USB_WORK_MODE_HOST_UAC_MIDI
                    case USBFS_UIS_TOKEN_OUT | DEF_UEP7:
                        /* Mode 2 MIDI-Streaming: EP7 OUT (0x07) from Target PC.
                         * RX_LEN should be 4n bytes; MIDI_T2H_Push only keeps
                         * whole Event Packets and drops the remainder. */
                        if( intst & USBFS_UIS_TOG_OK )
                        {
                            MIDI_T2H_Push( EP7_DatabufHD, (uint16_t)USBFSD->RX_LEN );
                            USBFSD->UEP7_RX_CTRL ^= USBFS_UEP_R_TOG;
                        }
                        USBFSD->UEP7_RX_CTRL = ( USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_ACK;
                        break;
#endif
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM && (USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_TARGET_UAC)
                    case USBFS_UIS_TOKEN_OUT | DEF_UEP7:
                        /* Target ECM data OUT (target to device) on bidirectional
                         * EP7: combined host ACM+ECM modes (6/7) and mode 5
                         * (Target UAC + Target ECM, where EP5/EP6 belong to UAC). */
                        if (!(USB_ModeConfig_ActiveModeHasTargetCdcEcm() &&
                              ((USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
                                USB_ModeConfig_ActiveModeHasHostCdcEcm()) ||
                               USB_ModeConfig_ActiveModeHasTargetUac()))) {
                            break;
                        }
                        if( intst & USBFS_UIS_TOG_OK )
                        {
                            ECM_Bridge_TargetRxDone( EP7_DatabufHD, USBFSD->RX_LEN );
                            USBFSD->UEP7_RX_CTRL ^= USBFS_UEP_R_TOG;
                        }
                        /* Flow control: re-arm EP7 OUT only while the host-bound
                         * queue has room; otherwise leave it NAKed so the target
                         * PC's bulk OUT URBs wait instead of frames being dropped.
                         * USBFS_ECM_RxFlowPoll() re-arms it once the queue drains. */
                        if (ECM_Bridge_TargetRxCanAccept()) {
                            USBFSD->UEP7_RX_CTRL = ( USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_ACK;
                            g_target_ep7_rx_held = 0;
                        }
                        else {
                            USBFSD->UEP7_RX_CTRL = ( USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_NAK;
                            g_target_ep7_rx_held = 1;
                        }
                        break;
#endif
#endif

                    default:
                        break;
                }
                break;

            /* Setup stage processing */
            case USBFS_UIS_TOKEN_SETUP:
                USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_NAK;
                USBFSD->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_NAK;

                /* Store All Setup Values */
                USBFS_SetupReqType  = pUSBFS_SetupReqPak->bRequestType;
                USBFS_SetupReqCode  = pUSBFS_SetupReqPak->bRequest;
                USBFS_SetupReqLen   = pUSBFS_SetupReqPak->wLength;
                USBFS_SetupReqValue = pUSBFS_SetupReqPak->wValue;
                USBFS_SetupReqIndex = pUSBFS_SetupReqPak->wIndex;
                len = 0;
                errflag = 0;

                if( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) != USB_REQ_TYP_STANDARD )
                {
                    if( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) == USB_REQ_TYP_CLASS )
                    {
                        /* Class Request */
                        /* Class Request.  Endpoint-recipient class requests are UAC
                         * sampling-frequency controls; HID/CDC/NCM class requests are
                         * all interface-recipient.  HID request code GET_REPORT (0x01)
                         * collides numerically with UAC SET_CUR (0x01), so endpoint
                         * requests must be dispatched by recipient before the bRequest
                         * switch below, or the HID case would swallow SET_CUR and STALL. */
#if defined(ENABLE_UAC)
                        if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_ENDP )
                        {
                            /* UAC 1.0 endpoint sampling-frequency control. */
                            if( USB_ModeConfig_ActiveModeHasTargetUac() &&
                                ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == UAC_USBFS_EP_IN_ADDR ||
                                  (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == UAC_USBFS_EP_OUT_ADDR ) &&
                                ( (uint8_t)( USBFS_SetupReqValue >> 8 ) == 0x01 ) )
                            {
                                if( USBFS_SetupReqCode >= 0x81 && USBFS_SetupReqCode <= 0x84 )
                                {
                                    USBFS_EP0_Buf[0] = 0x80;  /* 16000 Hz = 0x003E80, LSB first */
                                    USBFS_EP0_Buf[1] = 0x3E;
                                    USBFS_EP0_Buf[2] = 0x00;
                                    if( USBFS_SetupReqLen > 3 ) USBFS_SetupReqLen = 3;
                                }
                                else if( USBFS_SetupReqCode == 0x01 )
                                {
                                    /* SET_CUR data stage is accepted in the EP0 OUT handler. */
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                            }
                            else
                            {
                                errflag = 0xFF;
                            }
                        }
                        else
#endif /* ENABLE_UAC */
                        switch( USBFS_SetupReqCode )
                        {
                            case HID_SET_REPORT:
                                if( ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) != 0x00 ) &&
                                    !( ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_MODE_HID_IF ) &&
                                       ( (uint8_t)( USBFS_SetupReqValue >> 8 ) == USBFS_HID_REPORT_TYPE_FEATURE ) &&
                                       ( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USBFS_MODE_HID_REPORT_ID ) ) )
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case HID_GET_REPORT:
                                if( ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_MODE_HID_IF ) &&
                                    ( (uint8_t)( USBFS_SetupReqValue >> 8 ) == USBFS_HID_REPORT_TYPE_FEATURE ) )
                                {
                                    uint8_t req_report_id = (uint8_t)( USBFS_SetupReqValue & 0xFF );
                                    if( req_report_id == USBFS_MODE_HID_REPORT_ID ) {
                                        USBFS_ModeHid_FillReport( USBFS_EP0_Buf );
                                        USBFS_SetupReqLen = USBFS_MODE_HID_REPORT_LEN;
                                    }
                                    else if( req_report_id == USBFS_MODE_HID_DEBUG_REPORT_ID && USBFS_ModeHidDebugReady ) {
                                        memcpy( USBFS_EP0_Buf, USBFS_ModeHidDebugBuf, USBFS_MODE_HID_REPORT_LEN );
                                        USBFS_SetupReqLen = USBFS_MODE_HID_REPORT_LEN;
                                        USBFS_ModeHidDebugReady = 0;  /* Clear flag after reading */
                                    }
                                    else {
                                        errflag = 0xFF;
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case HID_SET_IDLE:
                                if( USBFS_SetupReqIndex == 0x00 )
                                {
                                    USBFS_HidIdle[ 0 ] = (uint8_t)( USBFS_SetupReqValue >> 8 );
                                }
                                else if( USBFS_SetupReqIndex == 0x01 )
                                {
                                    USBFS_HidIdle[ 1 ] = (uint8_t)( USBFS_SetupReqValue >> 8 );
                                }
                                else if( USBFS_SetupReqIndex == 0x02 )
                                {
                                    USBFS_HidIdle[ 2 ] = (uint8_t)( USBFS_SetupReqValue >> 8 );
                                }
                                else if( USBFS_SetupReqIndex == 0x03 )
                                {
                                    USBFS_HidIdle[ 3 ] = (uint8_t)( USBFS_SetupReqValue >> 8 );
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case HID_SET_PROTOCOL:
                                if( USBFS_SetupReqIndex == 0x00 )
                                {
                                    USBFS_HidProtocol[ 0 ] = (uint8_t)USBFS_SetupReqValue;
                                }
                                else if( USBFS_SetupReqIndex == 0x01 )
                                {
                                    USBFS_HidProtocol[ 1 ] = (uint8_t)USBFS_SetupReqValue;
                                }
                                else if( USBFS_SetupReqIndex == 0x02 )
                                {
                                    USBFS_HidProtocol[ 2 ] = (uint8_t)USBFS_SetupReqValue;
                                }
                                else if( USBFS_SetupReqIndex == 0x03 )
                                {
                                    USBFS_HidProtocol[ 3 ] = (uint8_t)USBFS_SetupReqValue;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case HID_GET_IDLE:
                                if( USBFS_SetupReqIndex == 0x00 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidIdle[ 0 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x01 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidIdle[ 1 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x02 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidIdle[ 2 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x03 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidIdle[ 3 ];
                                    len = 1;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case HID_GET_PROTOCOL:
                                if( USBFS_SetupReqIndex == 0x00 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidProtocol[ 0 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x01 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidProtocol[ 1 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x02 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidProtocol[ 2 ];
                                    len = 1;
                                }
                                else if( USBFS_SetupReqIndex == 0x03 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = USBFS_HidProtocol[ 3 ];
                                    len = 1;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                            case USBFS_CDC_ACM_REQ_SET_LINE:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcAcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ACM_IF_COMM ) )
                                {
                                    if( USBFS_SetupReqLen > sizeof( USBFS_CDC_LineCoding ) )
                                    {
                                        USBFS_SetupReqLen = sizeof( USBFS_CDC_LineCoding );
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_ACM_REQ_GET_LINE:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcAcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ACM_IF_COMM ) )
                                {
                                    memcpy( USBFS_EP0_Buf, USBFS_CDC_LineCoding, sizeof( USBFS_CDC_LineCoding ) );
                                    if( USBFS_SetupReqLen > sizeof( USBFS_CDC_LineCoding ) )
                                    {
                                        USBFS_SetupReqLen = sizeof( USBFS_CDC_LineCoding );
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_ACM_REQ_SET_CONTROL:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcAcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ACM_IF_COMM ) )
                                {
                                    USBFS_CDC_ControlLineState = USBFS_SetupReqValue;
                                    USBFS_SetupReqLen = 0;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;
#endif

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                            case USBFS_CDC_ECM_REQ_SET_PACKET:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcEcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ECM_IF_COMM ) )
                                {
                                    USBFS_CDC_ECM_PacketFilter = USBFS_SetupReqValue;
                                    USBFS_SetupReqLen = 0;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_ECM_REQ_GET_STATISTIC:
                            case USBFS_CDC_ECM_REQ_GET_PM_PATTERN:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcEcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ECM_IF_COMM ) )
                                {
                                    memcpy( USBFS_EP0_Buf, USBFS_CDC_ECM_Stat, sizeof( USBFS_CDC_ECM_Stat ) );
                                    if( USBFS_SetupReqLen > sizeof( USBFS_CDC_ECM_Stat ) )
                                    {
                                        USBFS_SetupReqLen = sizeof( USBFS_CDC_ECM_Stat );
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_ECM_REQ_SET_MC_FILTERS:
                            case USBFS_CDC_ECM_REQ_SET_PM_PATTERN:
                                if( USB_ModeConfig_ActiveModeHasTargetCdcEcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_ECM_IF_COMM ) )
                                {
                                    if( USBFS_SetupReqLen > sizeof( USBFS_CDC_ECM_CtrlBuf ) )
                                    {
                                        USBFS_SetupReqLen = sizeof( USBFS_CDC_ECM_CtrlBuf );
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;
#endif

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
                            case USBFS_CDC_NCM_REQ_GET_NTB_PARAMS:
                                if( USB_ModeConfig_ActiveModeBridgeNcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_NCM_IF_COMM ) )
                                {
                                    memcpy( USBFS_EP0_Buf, USBFS_CDC_NCM_NtbParams, sizeof( USBFS_CDC_NCM_NtbParams ) );
                                    if( USBFS_SetupReqLen > sizeof( USBFS_CDC_NCM_NtbParams ) )
                                    {
                                        USBFS_SetupReqLen = sizeof( USBFS_CDC_NCM_NtbParams );
                                    }
                                    len = USBFS_SetupReqLen;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_NCM_REQ_GET_NET_ADDR:
                                if( USB_ModeConfig_ActiveModeBridgeNcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_NCM_IF_COMM ) )
                                {
                                    memcpy( USBFS_EP0_Buf, USBFS_CDC_NCM_MacAddr, MAC_ADDR_LEN );
                                    if( USBFS_SetupReqLen > MAC_ADDR_LEN )
                                    {
                                        USBFS_SetupReqLen = MAC_ADDR_LEN;
                                    }
                                    len = USBFS_SetupReqLen;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_NCM_REQ_GET_NTB_FMT:
                            case USBFS_CDC_NCM_REQ_GET_NTB_IN_SZ:
                            case USBFS_CDC_NCM_REQ_GET_MAX_DGRAM:
                            case USBFS_CDC_NCM_REQ_GET_CRC_MODE:
                                if( USB_ModeConfig_ActiveModeBridgeNcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_NCM_IF_COMM ) )
                                {
                                    uint32_t value = 0;
                                    uint16_t value_len = 2;

                                    switch( USBFS_SetupReqCode )
                                    {
                                        case USBFS_CDC_NCM_REQ_GET_NTB_IN_SZ:
                                            value = NCM_NTB_MAX_SIZE;
                                            value_len = 4;
                                            break;
                                        case USBFS_CDC_NCM_REQ_GET_MAX_DGRAM:
                                            value = 1514u;
                                            value_len = 2;
                                            break;
                                        default:
                                            /* NTB format 0 = NTB-16, CRC mode 0 = no CRC */
                                            break;
                                    }

                                    USBFS_EP0_Buf[0] = (uint8_t)value;
                                    USBFS_EP0_Buf[1] = (uint8_t)( value >> 8 );
                                    USBFS_EP0_Buf[2] = (uint8_t)( value >> 16 );
                                    USBFS_EP0_Buf[3] = (uint8_t)( value >> 24 );
                                    if( USBFS_SetupReqLen > value_len )
                                    {
                                        USBFS_SetupReqLen = value_len;
                                    }
                                    len = USBFS_SetupReqLen;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;

                            case USBFS_CDC_NCM_REQ_SET_NET_ADDR:
                            case USBFS_CDC_NCM_REQ_SET_NTB_FMT:
                            case USBFS_CDC_NCM_REQ_SET_NTB_IN_SZ:
                            case USBFS_CDC_NCM_REQ_SET_MAX_DGRAM:
                            case USBFS_CDC_NCM_REQ_SET_CRC_MODE:
                                if( USB_ModeConfig_ActiveModeBridgeNcm() &&
                                    ( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_INTERF ) &&
                                    ( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == USBFS_CDC_NCM_IF_COMM ) )
                                {
                                    /* Accept but ignore SET requests for now */
                                    USBFS_SetupReqLen = 0;
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                                break;
#endif

                            default:
                                errflag = 0xFF;
                                break;
                        }
                    }
                    else if( ( USBFS_SetupReqType & USB_REQ_TYP_MASK ) == USB_REQ_TYP_VENDOR )
                    {
                        /* Vendor Request */
                        switch( USBFS_SetupReqCode )
                        {
                            case 0x50:  /* DEBUG_MEM_READ */
                            /* bmRequestType: 0xC1 (vendor, device-to-host, device) */
                            /* bRequest: 0x50 (DEBUG_MEM_READ) */
                            /* wValue: address high (upper 16 bits) */
                            /* wIndex: address low (lower 16 bits) */
                            /* wLength: number of bytes to read */
                            {
                                uint32_t addr = ((uint32_t)USBFS_SetupReqValue << 16) | USBFS_SetupReqIndex;
                                uint16_t read_len = USBFS_SetupReqLen;
                                volatile uint8_t *src = (volatile uint8_t *)addr;
                                if( read_len > 64 ) read_len = 64;  /* Limit to EP0 buffer size */
                                /* Copy byte by byte to ensure completion */
                                for( uint16_t i = 0; i < read_len; i++ ) {
                                    USBFS_EP0_Buf[i] = src[i];
                                }
                                USBFS_SetupReqLen = read_len;  /* Tell common code how much to send */
                                len = read_len;
                            }
                            break;

                        case 0x51:  /* DEBUG_TEST - return fixed pattern */
                            {
                                USBFS_EP0_Buf[0] = 0xDE;
                                USBFS_EP0_Buf[1] = 0xAD;
                                USBFS_EP0_Buf[2] = 0xBE;
                                USBFS_EP0_Buf[3] = 0xEF;
                                USBFS_SetupReqLen = 4;  /* Tell common code how much to send */
                                len = 4;
                            }
                            break;

                        case 0x52:  /* GET_MS_DESCRIPTOR (Microsoft OS 1.0) */
                            /* wIndex = 0x0004 -> CompatibleID feature descriptor.
                             * Windows requests this (after reading string 0xEE)
                             * before binding the in-box UsbNcm host driver.
                             * NOTE: cap the response at the host's wLength —
                             * Windows may read the 16-byte header first; sending
                             * more than requested makes the query fail and the
                             * driver falls back to a generic class match. */
                            {
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
                                if( USB_ModeConfig_ActiveModeBridgeNcm() &&
                                    USBFS_SetupReqIndex == 0x0004 )
                                {
                                    memcpy( USBFS_EP0_Buf, MsOsCompatIdDesc, sizeof(MsOsCompatIdDesc) );
                                    if( USBFS_SetupReqLen > sizeof(MsOsCompatIdDesc) )
                                    {
                                        USBFS_SetupReqLen = sizeof(MsOsCompatIdDesc);
                                    }
                                    len = USBFS_SetupReqLen;
                                }
                                else
#endif
                                {
                                    errflag = 0xFF;
                                }
                            }
                            break;

                        default:
                            errflag = 0xFF;
                            break;
                    }
                }
                }
                else
                {
                    /* usb standard request processing */
                    switch( USBFS_SetupReqCode )
                    {
                        /* get device/configuration/string/report/... descriptors */
                        case USB_GET_DESCRIPTOR:
                            switch( (uint8_t)( USBFS_SetupReqValue >> 8 ) )
                            {
                                /* get usb device descriptor */
                                case USB_DESCR_TYP_DEVICE:
                                    pUSBFS_Descr = MyDevDescr;
                                    len = DEF_USBD_DEVICE_DESC_LEN;
                                    break;

                                /* get usb configuration descriptor */
                                case USB_DESCR_TYP_CONFIG:
                                    pUSBFS_Descr = USBFS_GetActiveConfigDescriptorData(&len);
                                    break;

                                /* get usb hid descriptor */
                                case USB_DESCR_TYP_HID:
#if (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE) || USB_WORK_MODE_RUNTIME_PROFILES
                                    {
                                        uint16_t cfg_len = 0;
                                        const uint8_t *cfg = USBFS_GetActiveConfigDescriptorData(&cfg_len);
                                        const uint8_t *hid = USBFS_FindHidDescriptor(cfg, cfg_len, (uint8_t)USBFS_SetupReqIndex);
                                        if (hid != 0)
                                        {
                                            pUSBFS_Descr = hid;
                                            len = 9;
                                        }
                                        else
                                        {
                                            errflag = 0xFF;
                                        }
                                    }
#else
                                    if( USBFS_SetupReqIndex == 0x00 )
                                    {
                                        pUSBFS_Descr = &MyCfgDescr[ 18 ];
                                        len = 9;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x01 )
                                    {
                                        pUSBFS_Descr = &MyCfgDescr[ 43 ];
                                        len = 9;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x02 )
                                    {
                                        pUSBFS_Descr = &MyCfgDescr[ 68 ];  // HID descriptor for absolute mouse
                                        len = 9;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x03 )
                                    {
                                        pUSBFS_Descr = &MyCfgDescr[ 93 ];  // HID descriptor for media keys
                                        len = 9;
                                    }
                                    else
                                    {
                                        errflag = 0xFF;
                                    }
#endif
                                    break;

                                /* get usb report descriptor */
                                case USB_DESCR_TYP_REPORT:
                                    if( USBFS_SetupReqIndex == 0x00 )
                                    {
                                        pUSBFS_Descr = KeyRepDesc;
                                        len = DEF_USBD_REPORT_DESC_LEN_KB;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x01 )
                                    {
                                        pUSBFS_Descr = MouseRepDesc;
                                        len = DEF_USBD_REPORT_DESC_LEN_REL_MS;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x02 )
                                    {
                                        pUSBFS_Descr = AbsMouseRepDesc;
                                        len = DEF_USBD_REPORT_DESC_LEN_ABS_MS;
                                    }
                                    else if( USBFS_SetupReqIndex == 0x03 )
                                    {
                                        pUSBFS_Descr = MediaKeyRepDesc;
                                        len = DEF_USBD_REPORT_DESC_LEN_MEDIA;
                                    }
                                    else
                                    {
                                        errflag = 0xFF;
                                    }
                                    break;

                                /* get usb string descriptor */
                                case USB_DESCR_TYP_STRING:
                                    switch( (uint8_t)( USBFS_SetupReqValue & 0xFF ) )
                                    {
                                        /* Descriptor 0, Language descriptor */
                                        case DEF_STRING_DESC_LANG:
                                            pUSBFS_Descr = MyLangDescr;
                                            len = DEF_USBD_LANG_DESC_LEN;
                                            break;

                                        /* Descriptor 1, Manufacturers String descriptor */
                                        case DEF_STRING_DESC_MANU:
                                            pUSBFS_Descr = MyManuInfo;
                                            len = DEF_USBD_MANU_DESC_LEN;
                                            break;

                                        /* Descriptor 2, Product String descriptor */
                                        case DEF_STRING_DESC_PROD:
                                            pUSBFS_Descr = MyProdInfo;
                                            len = DEF_USBD_PROD_DESC_LEN;
                                            break;

                                        /* Descriptor 3, Serial-number String descriptor */
                                        case DEF_STRING_DESC_SERN:
                                            pUSBFS_Descr = MySerNumInfo;
                                            len = DEF_USBD_SN_DESC_LEN;
                                            break;

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                        case 0x04:
                                            /* Host ECM MAC address string */
                                            if( USB_ModeConfig_ActiveModeHasHostCdcEcm() || USB_ModeConfig_ActiveModeHasTargetCdcEcm() )
                                            {
                                                pUSBFS_Descr = MyEcmMacInfo;
                                                len = DEF_USBD_ECM_MAC_DESC_LEN;
                                            }
                                            else
                                            {
                                                errflag = 0xFF;
                                            }
                                            break;

                                        case 0x05:
                                            /* Target ECM MAC address string (mode 7 only) */
                                            if( USB_ModeConfig_ActiveModeHasTargetCdcEcm() )
                                            {
                                                pUSBFS_Descr = MyTargetEcmMacInfo;
                                                len = DEF_USBD_ECM_MAC_DESC_LEN;
                                            }
                                            else
                                            {
                                                errflag = 0xFF;
                                            }
                                            break;
#endif

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
                                        case 0x06:
                                            /* NCM MAC address string */
                                            if( USB_ModeConfig_ActiveModeBridgeNcm() )
                                            {
                                                pUSBFS_Descr = MyNcmMacInfo;
                                                len = 0x1A;  /* 26 bytes */
                                            }
                                            else
                                            {
                                                errflag = 0xFF;
                                            }
                                            break;

                                        case 0xEE:
                                            /* Microsoft OS 1.0 string descriptor:
                                             * tells Windows the vendor-code request
                                             * that serves the WINNCM CompatibleID. */
                                            if( USB_ModeConfig_ActiveModeBridgeNcm() )
                                            {
                                                pUSBFS_Descr = MsOsStringDesc;
                                                len = sizeof(MsOsStringDesc);
                                            }
                                            else
                                            {
                                                errflag = 0xFF;
                                            }
                                            break;
#endif

                                        default:
                                            errflag = 0xFF;
                                            break;
                                    }
                                    break;

                                default :
                                    errflag = 0xFF;
                                    break;
                            }

                            /* Copy Descriptors to Endp0 DMA buffer */
                            if( USBFS_SetupReqLen > len )
                            {
                                USBFS_SetupReqLen = len;
                            }
                            len = ( USBFS_SetupReqLen >= DEF_USBD_UEP0_SIZE ) ? DEF_USBD_UEP0_SIZE : USBFS_SetupReqLen;
                            memcpy( USBFS_EP0_Buf, pUSBFS_Descr, len );
                            pUSBFS_Descr += len;
                            break;

                        /* Set usb address */
                        case USB_SET_ADDRESS:
                            USBFS_DevAddr = (uint8_t)( USBFS_SetupReqValue & 0xFF );
                            break;

                        /* Get usb configuration now set */
                        case USB_GET_CONFIGURATION:
                            USBFS_EP0_Buf[ 0 ] = USBFS_DevConfig;
                            if( USBFS_SetupReqLen > 1 )
                            {
                                USBFS_SetupReqLen = 1;
                            }
                            break;

                        /* Set usb configuration to use */
                        case USB_SET_CONFIGURATION:
                            USBFS_DevConfig = (uint8_t)( USBFS_SetupReqValue & 0xFF );
                            USBFS_DevEnumStatus = 0x01;
                            USBFS_Connect = 0x01;
                            break;

                        /* Clear or disable one usb feature */
                        case USB_CLEAR_FEATURE:
                            if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_DEVICE )
                            {
                                /* clear one device feature */
                                if( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USB_REQ_FEAT_REMOTE_WAKEUP )
                                {
                                    /* clear usb sleep status, device not prepare to sleep */
                                    USBFS_DevSleepStatus &= ~0x01;
                                }
                            	else
                                {
                                    errflag = 0xFF;
                                }
							}
                            else if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_ENDP )
                            {
                                if( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USB_REQ_FEAT_ENDP_HALT )
                                {
                                    /* Clear End-point Feature */
                                    switch( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) )
                                    {
                                        case ( DEF_UEP_IN | DEF_UEP1 ):
                                            /* Set End-point 1 OUT ACK */
                                            USBFSD->UEP1_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP2 ):
                                            /* Set End-point 2 IN NAK */
                                            USBFSD->UEP2_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP3 ):
                                            /* Set End-point 3 IN NAK */
                                            USBFSD->UEP3_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP4 ):
                                            /* Set End-point 4 IN NAK */
                                            USBFSD->UEP4_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                        case ( DEF_UEP_IN | DEF_UEP5 ):
                                            USBFSD->UEP5_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;

                                        case ( DEF_UEP_OUT | DEF_UEP6 ):
                                            USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_ACK;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP7 ):
                                            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            break;
#endif

                                        default:
                                            errflag = 0xFF;
                                            break;
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                            }
                            else
                            {
                                errflag = 0xFF;
                            }
                            break;

                        /* set or enable one usb feature */
                        case USB_SET_FEATURE:
                            if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_DEVICE )
                            {
                                /* Set Device Feature */
                                if( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USB_REQ_FEAT_REMOTE_WAKEUP )
                                {
                                    if( USBFS_GetActiveConfigAttributes() & 0x20 )
                                    {
                                        /* Set Wake-up flag, device prepare to sleep */
                                        USBFS_DevSleepStatus |= 0x01;
                                    }
                                    else
                                    {
                                        errflag = 0xFF;
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                            }
                            else if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_ENDP )
                            {
                                /* Set Endpoint Feature */
                                if( (uint8_t)( USBFS_SetupReqValue & 0xFF ) == USB_REQ_FEAT_ENDP_HALT )
                                {
                                    switch( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) )
                                    {
                                        case ( DEF_UEP_IN | DEF_UEP1 ):
                                            USBFSD->UEP1_TX_CTRL = ( USBFSD->UEP1_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP2 ):
                                            USBFSD->UEP2_TX_CTRL = ( USBFSD->UEP2_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP3 ):
                                            USBFSD->UEP3_TX_CTRL = ( USBFSD->UEP3_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP4 ):
                                            USBFSD->UEP4_TX_CTRL = ( USBFSD->UEP4_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                        case ( DEF_UEP_IN | DEF_UEP5 ):
                                            USBFSD->UEP5_TX_CTRL = ( USBFSD->UEP5_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;

                                        case ( DEF_UEP_OUT | DEF_UEP6 ):
                                            USBFSD->UEP6_RX_CTRL = ( USBFSD->UEP6_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_STALL;
                                            break;

                                        case ( DEF_UEP_IN | DEF_UEP7 ):
                                            USBFSD->UEP7_TX_CTRL = ( USBFSD->UEP7_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_STALL;
                                            break;
#endif

                                        default:
                                            errflag = 0xFF;
                                            break;
                                    }
                                }
                                else
                                {
                                    errflag = 0xFF;
                                }
                            }
                            else
                            {
                                errflag = 0xFF;
                            }
                            break;

                        /* This request allows the host to select another setting for the specified interface  */
                        case USB_GET_INTERFACE:
#ifdef ENABLE_UAC
                            if( USB_ModeConfig_ActiveModeHasTargetUac() && USBFS_SetupReqIndex == 5 )
                                USBFS_EP0_Buf[ 0 ] = g_uac_state.usbfs_as_in_alt;
                            else if( USB_ModeConfig_ActiveModeHasTargetUac() && USBFS_SetupReqIndex == 6 )
                                USBFS_EP0_Buf[ 0 ] = g_uac_state.usbfs_as_out_alt;
                            else
#endif /* ENABLE_UAC */
                                USBFS_EP0_Buf[ 0 ] = 0x00;
                            if( USBFS_SetupReqLen > 1 )
                            {
                                USBFS_SetupReqLen = 1;
                            }
                            break;

                        case USB_SET_INTERFACE:
#ifdef ENABLE_UAC
                            /* UAC AudioStreaming interfaces: IF5=AS_IN (EP5), IF6=AS_OUT (EP6) */
                            if( USB_ModeConfig_ActiveModeHasTargetUac() && USBFS_SetupReqIndex == 5 )
                            {
                                /* IF5 alternate setting: 0=idle, 1=active ISO IN */
                                g_uac_state.usbfs_as_in_alt = (uint8_t)(USBFS_SetupReqValue & 0xFF);
                                if( g_uac_state.usbfs_as_in_alt == 1 )
                                {
                                    /* Pre-fill both ping-pong halves so the very first
                                     * SOF fires a valid frame, not silence/garbage. */
                                    UAC_USBFS_EP5_Preload();
                                    USBFSD->UEP5_TX_LEN  = UAC_ISO_PACKET_SIZE;
                                    /* ISO IN: T_RES_NONE — host never sends ACK for isochronous */
                                    USBFSD->UEP5_TX_CTRL = ( USBFSD->UEP5_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NONE;
                                }
                                else
                                {
                                    USBFSD->UEP5_TX_LEN  = 0;
                                    USBFSD->UEP5_TX_CTRL = ( USBFSD->UEP5_TX_CTRL & ~USBFS_UEP_T_RES_MASK ) | USBFS_UEP_T_RES_NAK;
                                }
                            }
                            else if( USB_ModeConfig_ActiveModeHasTargetUac() && USBFS_SetupReqIndex == 6 )
                            {
                                /* IF6 alternate setting: 0=idle, 1=active ISO OUT */
                                g_uac_state.usbfs_as_out_alt = (uint8_t)(USBFS_SetupReqValue & 0xFF);
                                if( g_uac_state.usbfs_as_out_alt == 1 )
                                {
                                    /* ISO OUT: R_RES_NONE — device never sends NAK/ACK for isochronous */
                                    USBFSD->UEP6_RX_CTRL = ( USBFSD->UEP6_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_NONE;
                                }
                                else
                                {
                                    USBFSD->UEP6_RX_CTRL = ( USBFSD->UEP6_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_NAK;
                                }
                            }
#endif /* ENABLE_UAC */

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                            /* CDC-ECM data interface: alt=0 disables endpoints,
                             * alt=1 enables EP6 (bulk OUT) and EP7 (bulk IN).
                             * Interface number depends on configuration:
                             *   HID+ECM only: ECM data is IF5
                             *   HID+ACM+ECM:  ECM data is IF7 (ACM takes IF4/IF5)
                             *   HID+UAC+ECM:  ECM data is IF8 (UAC takes IF4-IF6)
                             *   HID+Host ACM+Host ECM+Target ECM (mode 7): Target ECM data is IF5
                             *     (Host ACM/ECM live on the USBLIB controller, not here) */
                            if (USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
                                /* Determine which interface number is the ECM data interface */
                                uint8_t ecm_data_if = 5;  /* Default: HID+ECM only (IF4 control, IF5 data) */
                                if (USB_ModeConfig_ActiveModeHasTargetCdcAcm()) {
                                    ecm_data_if += 2;  /* Target ACM adds 2 interfaces (4,5) */
                                }
                                if (USB_ModeConfig_ActiveModeHasTargetUac()) {
                                    ecm_data_if += 3;  /* Target UAC adds 3 interfaces (4,5,6 or 7,8,9) */
                                }

                                if (USBFS_SetupReqIndex == ecm_data_if) {
                                    uint8_t alt = (uint8_t)(USBFS_SetupReqValue & 0xFF);
                                    if (alt == 1) {
                                        /* Enable Target ECM endpoints.
                                         * Mode 7: Target ECM uses EP7 OUT (0x07) and EP7 IN (0x87) - bidirectional EP7.
                                         * Other modes with Target ECM: use EP6 OUT and EP7 IN.
                                         * Do NOT set UEP_R_TOG/UEP_T_TOG — bulk endpoints start at
                                         * DATA0; setting TOG would make the hardware expect DATA1
                                         * and reject the host's first DATA0 packet. */
                                        if ((USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
                                             USB_ModeConfig_ActiveModeHasHostCdcEcm()) ||
                                            USB_ModeConfig_ActiveModeHasTargetUac()) {
                                            /* Combined host ACM+ECM (6/7) or Target UAC+ECM (5):
                                             * Target ECM uses EP7 bidirectional */
                                            USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
                                            g_target_ep7_rx_held = 0;
                                            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            USBFSD->UEP7_TX_LEN  = 0;
                                            USBFS_Endp_Busy[DEF_UEP7] = 0;
                                        } else {
                                            /* Other modes: Target ECM uses EP6 OUT + EP7 IN */
                                            USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_ACK;
                                            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                            USBFSD->UEP7_TX_LEN  = 0;
                                            USBFS_Endp_Busy[DEF_UEP7] = 0;
                                        }
                                        /* Reset GARP flag so it gets re-queued on every activation. */
                                        g_target_garp_sent = 0;
                                        /* The host now polls the notification endpoint, so replay
                                         * the link-state sequence or the "connected" edge is lost. */
                                        ECM_Bridge_Target_RearmLinkNotify();
                                        /* Externally visible flag — ecm_bridge.c checks this
                                         * before sending through USBFS EP7. */
                                        g_target_ecm_data_if_active = 1;
                                    }
                                    else {
                                        /* Keep RX active even on alt=0 — macOS CDC ECM
                                           may deactivate then immediately reactivate, and we
                                           need to receive ARP requests during this window. */
                                        if ((USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
                                             USB_ModeConfig_ActiveModeHasHostCdcEcm()) ||
                                            USB_ModeConfig_ActiveModeHasTargetUac()) {
                                            /* Combined host ACM+ECM (6/7) or Target UAC+ECM (5):
                                             * Target ECM uses EP7 bidirectional */
                                            USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
                                            g_target_ep7_rx_held = 0;
                                        } else {
                                            /* Other modes: Target ECM uses EP6 OUT + EP7 IN */
                                            USBFSD->UEP6_RX_CTRL = USBFS_UEP_R_RES_ACK;
                                        }
                                        USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
                                        USBFSD->UEP7_TX_LEN  = 0;
                                        USBFS_Endp_Busy[DEF_UEP7] = 0;
                                        /* Keep active so GARP/ARP-reply TX path stays open */
                                        g_target_ecm_data_if_active = 1;
                                    }
                                }
                            }
#endif /* USB_WORK_MODE_COMPILES_TARGET_CDC_ECM */

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
                            /* CDC-NCM data interface: alt=0 disables endpoints,
                             * alt=1 enables EP5 (bulk OUT) and EP7 (bulk IN).
                             * NCM data interface is IF5 in mode 8 (HID+NCM bridge). */
                            if (USB_ModeConfig_ActiveModeBridgeNcm() && USBFS_SetupReqIndex == 5) {
                                g_usbfs_set_interface_if5_count++;
                                uint8_t alt = (uint8_t)(USBFS_SetupReqValue & 0xFF);
                                if (alt == 1) {
                                    /* Enable Target NCM endpoints.
                                     * EP5 OUT: bulk RX from host
                                     * EP7 IN: bulk TX to host
                                     * Explicitly reset data toggle to DATA0 to ensure
                                     * host and device are in sync. */
                                    USBFSD->UEP5_RX_CTRL = (USBFSD->UEP5_RX_CTRL & ~USBFS_UEP_R_TOG) | USBFS_UEP_R_RES_ACK;
                                    USBFSD->UEP7_TX_CTRL = (USBFSD->UEP7_TX_CTRL & ~USBFS_UEP_T_TOG) | USBFS_UEP_T_RES_NAK;
                                    USBFSD->UEP7_RX_CTRL = (USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_TOG) | USBFS_UEP_R_RES_NAK;
                                    USBFSD->UEP7_TX_LEN  = 0;
                                    USBFS_Endp_Busy[DEF_UEP7] = 0;
                                    /* Re-arm link notification so host sees link-up */
                                    NCM_Bridge_Target_SetDataAlt(1);
                                    g_target_ncm_data_if_active = 1;
                                }
                                else {
                                    /* Keep RX active even on alt=0 — host may deactivate
                                       then immediately reactivate, and we need to receive
                                       during this window. */
                                    USBFSD->UEP5_RX_CTRL = (USBFSD->UEP5_RX_CTRL & ~USBFS_UEP_R_TOG) | USBFS_UEP_R_RES_ACK;
                                    USBFSD->UEP7_TX_CTRL = (USBFSD->UEP7_TX_CTRL & ~USBFS_UEP_T_TOG) | USBFS_UEP_T_RES_NAK;
                                    USBFSD->UEP7_RX_CTRL = (USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_TOG) | USBFS_UEP_R_RES_NAK;
                                    USBFSD->UEP7_TX_LEN  = 0;
                                    USBFS_Endp_Busy[DEF_UEP7] = 0;
                                    NCM_Bridge_Target_SetDataAlt(0);
                                    g_target_ncm_data_if_active = 1;
                                }
                            }
#endif /* USB_WORK_MODE_COMPILES_BRIDGE_NCM */
                            break;

                        /* host get status of specified device/interface/end-points */
                        case USB_GET_STATUS:
                            USBFS_EP0_Buf[ 0 ] = 0x00;
                            USBFS_EP0_Buf[ 1 ] = 0x00;
                            if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_DEVICE )
                            {
                                if( USBFS_DevSleepStatus & 0x01 )
                                {
                                    USBFS_EP0_Buf[ 0 ] = 0x02;
                                }
                                else
                                {
                                    USBFS_EP0_Buf[ 0 ] = 0x00;
                                }
                            }
                            else if( ( USBFS_SetupReqType & USB_REQ_RECIP_MASK ) == USB_REQ_RECIP_ENDP )
                            {
                                if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP1 ) )
                                {
                                    if( ( USBFSD->UEP1_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP2 ) )
                                {
                                    if( ( USBFSD->UEP2_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP3 ) )
                                {
                                    if( ( USBFSD->UEP3_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP4 ) )
                                {
                                    if( ( USBFSD->UEP4_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                /* EP5/EP6/EP7 are the Target ECM notify + data pipes, so a
                                 * GET_STATUS(ENDPOINT) for them must not fall through to
                                 * errflag. Harmless but inert in the runtime-profile builds
                                 * shipped today, where COMPILES_TARGET_CDC_ACM is already 1. */
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ACM || USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP5 ) )
                                {
                                    if( ( USBFSD->UEP5_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_OUT | DEF_UEP6 ) )
                                {
                                    if( ( USBFSD->UEP6_RX_CTRL & USBFS_UEP_R_RES_MASK ) == USBFS_UEP_R_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
                                else if( (uint8_t)( USBFS_SetupReqIndex & 0xFF ) == ( DEF_UEP_IN | DEF_UEP7 ) )
                                {
                                    if( ( USBFSD->UEP7_TX_CTRL & USBFS_UEP_T_RES_MASK ) == USBFS_UEP_T_RES_STALL )
                                    {
                                        USBFS_EP0_Buf[ 0 ] = 0x01;
                                    }
                                }
#endif
                                else
                                {
                                    errflag = 0xFF;
                                }
                            }
                            else
                            {
                                errflag = 0xFF;
                            }
                            if( USBFS_SetupReqLen > 2 )
                            {
                                USBFS_SetupReqLen = 2;
                            }
                            break;

                        default:
                            errflag = 0xFF;
                            break;
                    }
                }

                /* errflag = 0xFF means a request not support or some errors occurred, else correct */
                if( errflag == 0xFF )
                {
                    /* if one request not support, return stall */
                    USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_STALL;
                    USBFSD->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_STALL;
                }
                else
                {
                    /* end-point 0 data Tx/Rx */
                    if( USBFS_SetupReqType & DEF_UEP_IN )
                    {
                        len = ( USBFS_SetupReqLen > DEF_USBD_UEP0_SIZE )? DEF_USBD_UEP0_SIZE : USBFS_SetupReqLen;
                        USBFS_SetupReqLen -= len;
                        USBFSD->UEP0_TX_LEN = len;
                        USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_ACK;
                    }
                    else
                    {
                        if( USBFS_SetupReqLen == 0 )
                        {
                            USBFSD->UEP0_TX_LEN = 0;
                            USBFSD->UEP0_TX_CTRL = USBFS_UEP_T_TOG | USBFS_UEP_T_RES_ACK;
                        }
                        else
                        {
                            USBFSD->UEP0_RX_CTRL = USBFS_UEP_R_TOG | USBFS_UEP_R_RES_ACK;
                        }
                    }
                }
                break;

            default :
                break;
        }
    }
    else if( intflag & USBFS_UIF_BUS_RST )
    {
        /* Claimed up front, same reason as the transfer branch above: the
         * endpoint re-init and bridge re-init below are long enough for a
         * fresh reset to land mid-handler. */
        USBFSD->INT_FG = USBFS_UIF_BUS_RST;

        /* usb reset interrupt processing */
        USB_TargetSuspendSeen = 0;

        USBFS_DevConfig = 0;
        USBFS_DevAddr = 0;
        USBFS_DevSleepStatus = 0;
        USBFS_DevEnumStatus = 0;
        USBFS_Connect = 0;

        USBFSD->DEV_ADDR = 0;
        USBFS_Device_Endp_Init( );

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
        /* Ensure NCM endpoint configuration is correct after reset */
        if (USB_ModeConfig_ActiveModeBridgeNcm()) {
            USBFSD->UEP5_6_MOD = USBFS_UEP5_RX_EN | USBFS_UEP6_TX_EN;
            USBFSD_UEP_MOD( 3 ) = USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;
            USBFSD->UEP5_DMA = (uint32_t)EP5_DatabufHD;
            USBFSD->UEP6_DMA = (uint32_t)EP6_DatabufHD;
            USBFSD->UEP7_DMA = (uint32_t)EP7_DatabufHD;
            USBFSD->UEP6_TX_LEN = 0;
            USBFSD->UEP6_TX_CTRL = USBFS_UEP_T_RES_NAK;
            USBFSD->UEP5_RX_CTRL = USBFS_UEP_R_RES_ACK;
            USBFSD->UEP7_TX_LEN = 0;
            USBFSD->UEP7_TX_CTRL = USBFS_UEP_T_RES_NAK;
            USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_NAK;
            USBFS_Endp_Busy[DEF_UEP7] = 0;
        }
#endif

        /* Restore critical control registers (consistent with USBFS_Device_Init) */
        USBFSD->INT_EN    = USBFS_UIE_SUSPEND | USBFS_UIE_BUS_RST | USBFS_UIE_TRANSFER;
        USBFSD->BASE_CTRL = USBFS_UC_DEV_PU_EN | USBFS_UC_INT_BUSY | USBFS_UC_DMA_EN;
        USBFSD->UDEV_CTRL = USBFS_UD_PD_DIS | USBFS_UD_PORT_EN;

        if (USB_ModeConfig_ActiveModeBridgeAcm()) {
            ACM_Bridge_Init();
        }
        else if (USB_ModeConfig_ActiveModeBridgeEcm()) {
            ECM_Bridge_InitTarget();
        }
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
        else if (USB_ModeConfig_ActiveModeBridgeNcm()) {
            NCM_Bridge_InitTarget();
            /* Force notification state to DOWN if not already set */
            extern volatile uint8_t g_target_ncm_notify_state;
            extern volatile uint32_t g_ncm_init_target_count;
            g_ncm_init_target_count++;
            if (g_target_ncm_notify_state == 0) {
                g_target_ncm_notify_state = 1;  /* NCM_NOTIFY_DOWN */
            }
            extern volatile uint32_t g_ncm_bus_reset_count;
            g_ncm_bus_reset_count++;
        }
#endif
    }
    else if( intflag & USBFS_UIF_SUSPEND )
    {
        USBFSD->INT_FG = USBFS_UIF_SUSPEND;
        Delay_Us(10);
        /* usb suspend interrupt processing */
        if( USBFSD->MIS_ST & USBFS_UMS_SUSPEND )
        {
            USBFS_DevSleepStatus |= 0x02;
            if( !USB_TargetSuspendSeen )
            {
                USB_TargetSuspendSeen = 1;
                USB_TargetSuspendSince = systick_ms;
            }
#if USBFS_TARGET_SOF_LIVENESS
            /* When entering suspend, mark as disconnected after timeout.
             * The host may have physically disconnected without BUS_RESET. */
            USBFS_LastActivityTime = systick_ms - USB_CONNECT_TIMEOUT_MS;
#endif
            /* Do NOT enter STOP mode here. STOP mode stops the entire MCU,
             * making it unable to respond to Host USB requests, which causes
             * the Host to disconnect the device (error -71 on reconnect).
             *
             * Instead, just reset the sleep status to keep USBFS in a
             * responsive state. The device will remain active and able to
             * handle USB requests even when the bus is idle/suspended. */
            USBFS_DevSleepStatus = 0;
        }
        else
        {
            USBFS_DevSleepStatus &= ~0x02;
            USB_TargetSuspendSeen = 0;
        }
    }
    else
    {
        /* other interrupts */
        USBFSD->INT_FG = intflag;
    }
}


/*********************************************************************
 * @fn      USBFS_Send_Resume
 *
 * @brief   Send usb k signal, Wake up usb host
 *
 * @return  none
 */
void USBFS_Send_Resume( void )
{
    USBFSD->UDEV_CTRL ^= USBFS_UD_LOW_SPEED;
    Delay_Ms( 8 );
    USBFSD->UDEV_CTRL ^= USBFS_UD_LOW_SPEED;
    Delay_Ms( 1 );

}
void DevEP2_IN_Deal(UINT8 l)
{
    USBFSD->UEP2_TX_LEN = l;
    USBFSD->UEP2_TX_CTRL = (USBFSD->UEP2_TX_CTRL & ~USBFS_UEP_T_RES_MASK) | USBFS_UEP_T_RES_ACK;
}
/*********************************************************************
 * @fn      USBSendData
 *
 * @brief   Send data to the host
 *
 * @return  none
 */
uint8_t USBSendData(void)
{
#ifdef ENABLE_BLE
    if(USBFSD->UEP2_TX_CTRL & USBFS_UEP_T_RES_MASK == USBFS_UEP_T_RES_ACK)
    {
        return 0x01;
    }
    if(RingMemBLE.CurrentLen > 32)
    {
        RingMemRead(&RingMemBLE, pEP2_IN_DataBuf, 32);
        DevEP2_IN_Deal(32);
    }
    else
    {
        uint8_t len = RingMemBLE.CurrentLen;
        RingMemRead(&RingMemBLE, pEP2_IN_DataBuf, len);
        DevEP2_IN_Deal(len);
    }
    return SUCCESS;
#else
    return 0x01;
#endif
}

/*********************************************************************
 * @fn      USBFS_CheckEndpointBusyTimeout
 *
 * @brief   Check USB endpoints for busy-flag timeout and recover.
 *
 *          If a USB transfer completion interrupt is lost (due to EMI,
 *          clock jitter, etc.), the USBFS_Endp_Busy flag can remain set
 *          forever, causing the endpoint to permanently stop sending data.
 *
 *          This function detects endpoints stuck in busy state for longer
 *          than USB_ENDPOINT_BUSY_TIMEOUT_MS and clears the busy flag.
 *          EP1 requires NAK evidence that its keyboard buffer is not armed.
 *
 *          Call this from the main loop (Main_Circulation) every iteration.
 *          Zero overhead in normal path: only compares when busy flag is set.
 *
 * @return  Total number of recovered endpoints (0 = no stuck endpoints)
 */
uint32_t USBFS_CheckEndpointBusyTimeout( void )
{
    uint32_t now = systick_ms;
    uint32_t recovered = 0;

    for( uint8_t ep = DEF_UEP1; ep < DEF_UEP_NUM; ep++ )
    {
        if( USBFS_Endp_Busy[ ep ] )
        {
            if( now - USBFS_Endp_Busy_StartTime[ ep ] > USB_ENDPOINT_BUSY_TIMEOUT_MS )
            {
                /* A keyboard polling gap is not a lost completion. Only NAK
                 * proves EP1 is no longer armed; STALL must also stay fenced. */
                if( ep == DEF_UEP1 &&
                    ( USBFSD_UEP_TX_CTRL( ep ) & USBFS_UEP_T_RES_MASK ) != USBFS_UEP_T_RES_NAK )
                {
                    continue;
                }
                USBFS_Endp_Busy[ ep ] = 0;
                USBFS_Endp_Timeout_Count[ ep ]++;
                recovered++;
            }
        }
    }

#if USBFS_TARGET_SOF_LIVENESS
    /* Check USB connection timeout: if no activity for too long, mark as disconnected.
     * This handles cases where the host physically disconnects without BUS_RESET. */
    if( USBFS_Connect && (now - USBFS_LastActivityTime > USB_CONNECT_TIMEOUT_MS) )
    {
        USBFS_Connect = 0;
        USBFS_DevEnumStatus = 0;
    }
#endif

    return recovered;
}

/*********************************************************************
 * @fn      USBFS_TargetIsOnline
 *
 * @brief   Debounced target presence: enumerated and the bus is alive.
 *          A bus suspended for longer than USB_TARGET_SUSPEND_OFFLINE_MS
 *          means the target is unplugged, powered off or asleep.
 *
 * @return  1 = online, 0 = gone
 */
uint8_t USBFS_TargetIsOnline( void )
{
    if( !USBFS_Connect )
    {
        return 0;
    }
    if( USB_TargetSuspendSeen &&
        ( systick_ms - USB_TargetSuspendSince >= USB_TARGET_SUSPEND_OFFLINE_MS ) )
    {
        return 0;
    }
    return 1;
}

/*********************************************************************
 * @fn      USBFS_PushConnectionStatusUpdate
 *
 * @brief   Push a 0x01 Get Info response when the debounced target presence
 *          changes. Runs from the main loop; the frame goes out through the
 *          normal CH9329 response path (USB serial / ECM / BLE).
 *
 * @return  none
 */
void USBFS_PushConnectionStatusUpdate(void)
{
    extern volatile uint8_t Keyboard_LED_Status;
    uint8_t online = USBFS_TargetIsOnline();
    uint8_t data[8] = {0};
    uint8_t packet[64];
    uint8_t index = 0;

    if( online == USB_TargetOnline )
    {
        return;  /* No change, nothing to push */
    }
    USB_TargetOnline = online;

    /* Build 0x01 Get Info response */
    data[0] = version;  /* Hardware version */
    data[1] = online;   /* Target online (enumerated and bus alive) */
    data[2] = Keyboard_GetLEDStatus() & 0x07;  /* LED status */
    data[3] = FIRMWARE_VERSION;  /* Firmware version */
    data[4] = CH9329_CAP_MOUSE_EXT;  /* Capability bitmap (same as GET_INFO reply) */
    data[5] = 0x00;  /* Reserved */
    data[6] = 0x00;  /* Reserved */
    data[7] = 0x00;  /* Reserved */

    /* Build CH9329 frame: 57 AB 00 81 08 <payload> <checksum> */
    packet[index++] = 0x57;  /* FRAME_HEAD1 */
    packet[index++] = 0xAB;  /* FRAME_HEAD2 */
    packet[index++] = 0x00;  /* Address */
    packet[index++] = CMD_GET_INFO | 0x80;  /* Command response (positive) */
    packet[index++] = 8;  /* Payload length */

    memcpy(&packet[index], data, 8);
    index += 8;

    /* Calculate checksum */
    uint8_t checksum = 0;
    for(uint8_t i = 0; i < index; i++) {
        checksum += packet[i];
    }
    packet[index++] = checksum;

    /* Push to response queue */
    Queue_Push_Response(packet, index);
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM && (USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_TARGET_UAC)
/* Main-loop side of the target-side RX backpressure: re-arm EP7 OUT once the
 * host-bound queue has drained below the arm limit.  Called from
 * ECM_Bridge_Poll(). */
void USBFS_ECM_RxFlowPoll(void)
{
    if (!g_target_ep7_rx_held || !ECM_Bridge_TargetRxCanAccept()) {
        return;
    }
    __disable_irq();
    if (g_target_ep7_rx_held && ECM_Bridge_TargetRxCanAccept()) {
        g_target_ep7_rx_held = 0;
        USBFSD->UEP7_RX_CTRL = ( USBFSD->UEP7_RX_CTRL & ~USBFS_UEP_R_RES_MASK ) | USBFS_UEP_R_RES_ACK;
    }
    __enable_irq();
}
#endif
