/********************************** (C) COPYRIGHT *******************************
 * File Name          : usb_endp.c
 * Author             : WCH
 * Version            : V1.0.0
 * Date               : 2021/08/08
 * Description        : Endpoint routines
*********************************************************************************
* Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
* Attention: This software (modified or not) and binary are used for 
* microcontroller manufactured by Nanjing Qinheng Microelectronics.
*******************************************************************************/ 
#include "usb_lib.h"
#include "usb_desc.h"
#include "usb_mem.h"
#include "hw_config.h"
#include "../../include/Version_selection.h"
#include "usb_istr.h"
#include "usb_pwr.h"
#include "usb_prop.h"
#include "UART.h"
#include "../../include/uac_handler.h"
#include "../../include/acm_bridge.h"
#include "../../include/ecm_bridge.h"
#include "../../include/ncm_bridge.h"
#include "../../include/usb_mode_config.h"
#include "../../include/midi_bridge.h"
#include "../../include/usbd_composite_km.h"
#include "../../include/km_ring.h"

uint8_t USBD_Endp1_Busy;
uint8_t USBD_Endp3_Busy;
uint8_t USBD_Endp2_Busy;  /* ECM INT busy (also used in ACM+ECM combined mode) */
uint8_t USBD_Endp6_Busy;  /* ECM bulk IN busy — EP6 is bidirectional in combined mode */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
uint8_t USBD_Endp4_Busy;  /* NCM bulk IN busy */
uint8_t USBD_Endp5_Busy;  /* NCM INT busy */
#endif
uint16_t USB_Rx_Cnt=0;

/* Debug counters for EP5_OUT_Callback */
volatile uint32_t g_ep5_out_call_count = 0;
volatile uint32_t g_ep5_out_total_bytes = 0; 

#if USB_WORK_MODE_COMPILES_BRIDGE_ACM || USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_CDC_ACM
/* CH9329 command frame validator - checks for any valid CH9329 command frame
 * Not limited to USB work mode command (0x30), accepts all CH9329 commands */
uint8_t USBD_IsCh9329ModeCommandFrame(const uint8_t *buf, uint16_t len)
{
    uint16_t frame_len;
    uint8_t sum = 0;
    uint16_t i;

    if (buf == 0 || len < 6) {
        return 0;
    }
    // Check header only (0x57 0xAB), accept any command
    if (buf[0] != CH9329_FRAME_HEAD1 || buf[1] != CH9329_FRAME_HEAD2) {
        return 0;
    }

    frame_len = (uint16_t)(6u + buf[4]);
    if (len < frame_len) {
        return 0;
    }

    // Verify checksum
    for (i = 0; i < (uint16_t)(frame_len - 1u); i++) {
        sum = (uint8_t)(sum + buf[i]);
    }
    return (sum == buf[frame_len - 1u]) ? 1u : 0u;
}
#endif

/*********************************************************************
 * @fn      EP2_IN_Callback
 *
 * @brief  Endpoint 1 IN.
 *
 * @return  none
 */
void EP1_IN_Callback (void)
{
    USBD_Endp1_Busy = 0;
}

/*********************************************************************
 * @fn      EP2_IN_Callback
 *
 * @brief  Endpoint 2 IN — ECM interrupt notification (combined ACM+ECM mode).
 *         Called when the interrupt transfer completes.
 *
 * @return  none
 */
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
void EP2_IN_Callback (void)
{
    /* Mode 6/7: ECM notification EP2; mode 9: NCM notification EP2. */
    if ((USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
         USB_ModeConfig_ActiveModeHasHostCdcEcm()) ||
        (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
         USB_ModeConfig_ActiveModeHasHostCdcNcm())) {
        USBD_Endp2_Busy = 0;
    }
}
#endif





/*********************************************************************
 * @fn      EP2_OUT_Callback
 *
 * @brief  Endpoint 2 OUT.
 *
 * @return  none
 */
void EP2_OUT_Callback (void)
{

#ifdef ENABLE_UAC
    if (!USB_ModeConfig_ActiveModeHasHostUac()) {
        return;
    }
    uint16_t len = GetEPRxCount(ENDP2);
    UAC_USBD_EP4_RxDone(len);
#else
	uint32_t len;
    len = GetEPRxCount( EP2_OUT & 0x7F );
    if (len > DEF_USB_FS_PACK_LEN) { len = DEF_USB_FS_PACK_LEN; }
    PMAToUserBufferCopy( &UART2_Tx_Buf[ ( Uart.Tx_LoadNum * DEF_USB_FS_PACK_LEN ) ], GetEPRxAddr( EP2_OUT & 0x7F ), len );
    Uart.Tx_PackLen[ Uart.Tx_LoadNum ] = len;
    Uart.Tx_LoadNum++;
    if( Uart.Tx_LoadNum >= DEF_UARTx_TX_BUF_NUM_MAX )
    {
        Uart.Tx_LoadNum = 0x00;
    }
    Uart.Tx_RemainNum++;

	if( Uart.Tx_RemainNum >= ( DEF_UARTx_TX_BUF_NUM_MAX - 2 ) )
    {
        Uart.USB_Down_StopFlag = 0x01;
    }
    else
    {
        SetEPRxValid( ENDP2 );
    }
#endif
}
/*********************************************************************
 * @fn      EP3_IN_Callback
 *
 * @brief  Endpoint 3 IN.
 *
 * @return  none
 */
void EP3_IN_Callback (void)
{
	USBD_Endp3_Busy = 0;
	Uart.USB_Up_IngFlag = 0x00;
}

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
/*********************************************************************
 * @fn      EP3_OUT_Callback
 *
 * @brief  Endpoint 3 OUT — CDC NCM bulk data (host → device), mode 8 only.
 *         Bulk OUT delivers one 64-byte packet per CTR interrupt while an
 *         NTB is up to NCM_NTB_MAX_SIZE, so packets are accumulated by
 *         NCM_Bridge_HostRxPacket and the completed NTB is parsed there
 *         (mirrors the USBFS-side NCM_Bridge_TargetRxDone reassembly).
 *
 * @return  none
 */
void EP3_OUT_Callback(void)
{
    if (USB_ModeConfig_ActiveModeBridgeNcm() &&
        !USB_ModeConfig_ActiveModeHasHostCdcAcm()) {
        uint8_t buf[64];            /* one bulk packet */
        uint32_t len;
        len = GetEPRxCount(ENDP3);
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        PMAToUserBufferCopy(buf, GetEPRxAddr(ENDP3), len);
        NCM_Bridge_HostRxPacket(buf, (uint16_t)len);
        SetEPRxCount(ENDP3, 64);
        SetEPRxValid(ENDP3);
    }
}
#endif



/*********************************************************************
 * @fn      EP4_IN_Callback
 *
 * @brief  Endpoint 4 IN — UAC ISO IN (Host audio → Target PC) or
 *         CDC NCM bulk IN (device → host NTB completion).
 *         Called when the host consumed one frame.
 *
 * @return  none
 */
void EP4_IN_Callback(void)
{
#ifdef ENABLE_UAC
    if (USB_ModeConfig_ActiveModeHasHostUac()) {
        UAC_USBD_EP3_TxDone();   /* loads next H→T frame into EP4 PMA buffer */
    }
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    if (USB_ModeConfig_ActiveModeBridgeNcm() &&
        !USB_ModeConfig_ActiveModeHasHostCdcAcm()) {
        USBD_Endp4_Busy = 0;
        /* Trigger next NTB transmission if pending */
        /* diagnostic: ISR poll disabled (main loop polls) */
    }
#endif
}

void EP4_OUT_Callback(void)
{
#ifdef ENABLE_UAC
    if (!USB_ModeConfig_ActiveModeHasHostUac()) {
        return;
    }
    uint16_t len = GetEPRxCount(ENDP4);
    UAC_USBD_EP4_RxDone(len);
    /* Keep ISO OUT RX status untouched, but refresh PMA receive count
     * so the next frame always has buffer space. */
    SetEPRxCount(ENDP5, DEF_USBD_MAX_PACK_SIZE);
#endif
}

void EP5_OUT_Callback(void)
{
    /* IMPORTANT: Always copy to ring buffer (UART2_Tx_Buf) in interrupt context.
     * Never call CH9329_RxBuffer_Add or other parsing functions directly from
     * interrupt — they may disable interrupts or take too long, causing USB HID
     * latency. The main loop (USB_DataRx_To_KMHandle) handles parsing and routing. */
    uint32_t len;
    len = GetEPRxCount( ENDP5 );
    if (len > DEF_USB_FS_PACK_LEN) { len = DEF_USB_FS_PACK_LEN; }
    PMAToUserBufferCopy( &UART2_Tx_Buf[ ( Uart.Tx_LoadNum * DEF_USB_FS_PACK_LEN ) ], GetEPRxAddr( ENDP5 ), len );
    Uart.Tx_PackLen[ Uart.Tx_LoadNum ] = len;
    Uart.Tx_LoadNum++;
    if( Uart.Tx_LoadNum >= DEF_UARTx_TX_BUF_NUM_MAX )
    {
        Uart.Tx_LoadNum = 0x00;
    }
    Uart.Tx_RemainNum++;

    // Debug counters for EP5 OUT
    g_ep5_out_call_count++;
    g_ep5_out_total_bytes += len;

	if( Uart.Tx_RemainNum >= ( DEF_UARTx_TX_BUF_NUM_MAX - 2 ) )
	{
        Uart.USB_Down_StopFlag = 0x01;
	}
    else
    {
        SetEPRxValid( ENDP5 );
    }
}

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
/*********************************************************************
 * @fn      EP5_IN_Callback
 *
 * @brief  Endpoint 5 IN — CDC NCM interrupt notification completion
 *         (mode 8 only; mode 9 routes NCM notification through EP2).
 *         Called when the host consumed a link status notification.
 *
 * @return  none
 */
void EP5_IN_Callback(void)
{
    if (USB_ModeConfig_ActiveModeBridgeNcm() &&
        !USB_ModeConfig_ActiveModeHasHostCdcAcm()) {
        USBD_Endp5_Busy = 0;
    }
}
#endif

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM || USB_WORK_MODE_HOST_UAC_MIDI
/*********************************************************************
 * @fn      EP6_IN_Callback
 *
 * @brief  Endpoint 6 IN completion.
 *         Combined ACM+ECM (mode 6/7): Host ECM bulk IN done.
 *         ACM+NCM (mode 9): Host NCM bulk IN done; feed next NTB chunk.
 *         Host MIDI (mode 2, static): EP6 IN bulk packet done.
 *
 * @return  none
 */
void EP6_IN_Callback(void)
{
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        (USB_ModeConfig_ActiveModeHasHostCdcEcm() ||
         USB_ModeConfig_ActiveModeHasHostCdcNcm())) {
        USBD_Endp6_Busy = 0;
    }
#endif
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        USB_ModeConfig_ActiveModeHasHostCdcNcm()) {
        /* Feed the next 64-byte NTB chunk as soon as the host takes one. */
        NCM_Bridge_Poll();
    }
#endif
#if USB_WORK_MODE_HOST_UAC_MIDI
    USBD_Endp6_Busy = 0;
#endif
}

/*********************************************************************
 * @fn      EP6_OUT_Callback
 *
 * @brief  Endpoint 6 OUT completion.
 *         Combined ACM+ECM (mode 6/7): Host ECM bulk data (32 B packets).
 *         ACM+NCM (mode 9): Host NCM bulk data (64 B NTB packets).
 *         Host MIDI (mode 2, static): push Event Packets into h2t mailbox.
 *
 * @return  none
 */
void EP6_OUT_Callback(void)
{
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        uint8_t buf[32];
        uint32_t len;
        len = GetEPRxCount( ENDP6 );
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        PMAToUserBufferCopy( buf, GetEPRxAddr( ENDP6 ), len );
        g_host_ep6_out_irq_count++;
        ECM_Bridge_HostRxDone( buf, (uint16_t)len );
        /* Flow control: re-arm EP6 OUT only while the target-bound queue has
         * room for the next frame plus the reserved control/BLE slot;
         * otherwise leave it NAKed so the host's bulk OUT URBs wait instead
         * of frames being dropped. ECM_Bridge_Poll() re-arms it on drain. */
        ECM_Bridge_HostRxArmOrHold();
    }
#endif
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        USB_ModeConfig_ActiveModeHasHostCdcNcm()) {
        uint8_t buf[64];
        uint32_t len;
        len = GetEPRxCount( ENDP6 );
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        PMAToUserBufferCopy( buf, GetEPRxAddr( ENDP6 ), len );
        NCM_Bridge_HostRxPacket( buf, (uint16_t)len );
        SetEPRxCount( ENDP6, 64 );
        SetEPRxValid( ENDP6 );
    }
#endif
#if USB_WORK_MODE_HOST_UAC_MIDI
    {
        uint8_t buf[USBD_HOST_MIDI_MPS];
        uint16_t len = GetEPRxCount( ENDP6 );
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        PMAToUserBufferCopy( buf, GetEPRxAddr( ENDP6 ), len );
        MIDI_H2T_Push( buf, len );
        /* Re-arm for the next bulk OUT packet (32-byte PMA slot). */
        SetEPRxCount( ENDP6, USBD_HOST_MIDI_MPS );
        SetEPRxValid( ENDP6 );
    }
#endif
}
#endif

/*********************************************************************
 * @fn      USBD_ENDPx_DataUp
 *
 * @brief  USBD ENDPx DataUp Function
 * 
 * @param   endp - endpoint num.
 *          *pbuf - A pointer points to data.
 *          len - data length to transmit.
 * 
 * @return  data up status.
 */
uint8_t USBD_ENDPx_DataUp( uint8_t endp, uint8_t *pbuf, uint16_t len )
{
    if( endp == ENDP1 )
    {
        if( len > DEF_USBD_MAX_PACK_SIZE )
        {
            return USB_ERROR;
        }
        if (USBD_Endp1_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP1_IN, pbuf, len );
        USBD_Endp1_Busy = 1;
        SetEPTxStatus( ENDP1, EP_TX_VALID );
    }
    else if( endp == ENDP3 )
	{
        /* ECM/NCM bridges and ACM CH9329 responses use 64-byte bulk packets. */
        uint16_t max_pack = (USB_ModeConfig_ActiveModeBridgeEcm() ||
                             USB_ModeConfig_ActiveModeBridgeNcm()) ? 64 : DEF_USBD_MAX_PACK_SIZE;
        if( len > max_pack )
        {
            return USB_ERROR;
        }
		if (USBD_Endp3_Busy)
		{
			return USB_ERROR;
		}
		USB_SIL_Write( EP3_IN, pbuf, len );
		USBD_Endp3_Busy = 1;
		SetEPTxStatus( ENDP3, EP_TX_VALID );
	}
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
    else if( endp == ENDP2 )
    {
        /* ECM notification (mode 6/7) or NCM notification (mode 9) on EP2 */
        if (!(USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
              (USB_ModeConfig_ActiveModeHasHostCdcEcm() ||
               USB_ModeConfig_ActiveModeHasHostCdcNcm())))
        {
            return USB_ERROR;
        }
        if (len > DEF_USBD_MAX_PACK_SIZE)
        {
            return USB_ERROR;
        }
        if (USBD_Endp2_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP2_IN, pbuf, len );
        USBD_Endp2_Busy = 1;
        SetEPTxStatus( ENDP2, EP_TX_VALID );
    }
    else if( endp == ENDP6 )
    {
        /* ECM (mode 6/7, 32-byte slot) or NCM (mode 9, 64-byte slot) bulk
         * IN — same bidirectional endpoint as the bulk OUT above. */
        uint16_t max_pack = USB_ModeConfig_ActiveModeHasHostCdcNcm() ? 64 : 32;
        if (!(USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
              (USB_ModeConfig_ActiveModeHasHostCdcEcm() ||
               USB_ModeConfig_ActiveModeHasHostCdcNcm())))
        {
            return USB_ERROR;
        }
        if (len > max_pack)
        {
            return USB_ERROR;
        }
        if (USBD_Endp6_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP6_IN, pbuf, len );
        USBD_Endp6_Busy = 1;
        SetEPTxStatus( ENDP6, EP_TX_VALID );
    }
#elif USB_WORK_MODE_HOST_UAC_MIDI
    else if( endp == ENDP6 )
    {
        /* Host MIDI-Streaming bulk IN (0x86), 32-byte PMA slot. */
        if (len > USBD_HOST_MIDI_MPS)
        {
            return USB_ERROR;
        }
        if (USBD_Endp6_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP6_IN, pbuf, len );
        USBD_Endp6_Busy = 1;
        SetEPTxStatus( ENDP6, EP_TX_VALID );
    }
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    else if( endp == ENDP5 )
    {
        /* NCM interrupt notification endpoint (mode 8) */
        if (!USB_ModeConfig_ActiveModeBridgeNcm() ||
            USB_ModeConfig_ActiveModeHasHostCdcAcm())
        {
            return USB_ERROR;
        }
        if (len > DEF_USBD_MAX_PACK_SIZE)
        {
            return USB_ERROR;
        }
        if (USBD_Endp5_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP5_IN, pbuf, len );
        USBD_Endp5_Busy = 1;
        SetEPTxStatus( ENDP5, EP_TX_VALID );
    }
    else if( endp == ENDP4 )
    {
        /* NCM bulk IN endpoint (mode 8) */
        if (!USB_ModeConfig_ActiveModeBridgeNcm() ||
            USB_ModeConfig_ActiveModeHasHostCdcAcm())
        {
            return USB_ERROR;
        }
        if (len > NCM_NTB_MAX_SIZE)
        {
            return USB_ERROR;
        }
        if (USBD_Endp4_Busy)
        {
            return USB_ERROR;
        }
        USB_SIL_Write( EP4_IN, pbuf, len );
        USBD_Endp4_Busy = 1;
        SetEPTxStatus( ENDP4, EP_TX_VALID );
    }
#endif

	else
	{
		return USB_ERROR;
	}
	return USB_SUCCESS;
}

/*******************************************************************************
 * USBLIB host-facing endpoint busy-flag watchdog
 *
 * Each USBD_ENDPx_DataUp() sets USBD_EndpN_Busy and relies on the endpoint's
 * CTR completion interrupt to clear it.  If that interrupt is ever lost, or
 * the pending packet is cancelled by a register write without a CTR, the
 * flag stays set forever and the endpoint never arms again (NCM stream stalls,
 * ACM replies, notifications).  Unlike the target-facing USBFS controller,
 * this host-facing stack had no recovery.
 *
 * Main-loop watchdog: an endpoint that reports busy for longer than
 * USBLIB_ENDPOINT_BUSY_TIMEOUT_MS is aborted (TX status forced to NAK, busy
 * flag cleared, bridge staging resynchronised).  The data toggle is left
 * untouched so the next packet stays in sync with the host.  The timeout is
 * deliberately generous: a healthy host polls bulk/interrupt IN within
 * milliseconds, so this only fires on a genuinely lost completion.
 ******************************************************************************/
#define USBLIB_ENDPOINT_BUSY_TIMEOUT_MS  2000u
static uint32_t s_usbd_busy_since[8];
volatile uint32_t g_usbd_busy_timeout_count[8];

extern volatile uint32_t systick_ms;

static uint8_t usbd_ep_busy_get(uint8_t ep)
{
    switch (ep)
    {
    case ENDP1: return USBD_Endp1_Busy;
    case ENDP2: return USBD_Endp2_Busy;
    case ENDP3: return USBD_Endp3_Busy;
    case ENDP6: return USBD_Endp6_Busy;
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    case ENDP4: return USBD_Endp4_Busy;
    case ENDP5: return USBD_Endp5_Busy;
#endif
    default:    return 0;
    }
}

static void usbd_ep_recover_tx(uint8_t ep)
{
    switch (ep)
    {
    case ENDP1:
        USBD_Endp1_Busy = 0;
        SetEPTxStatus(ENDP1, EP_TX_NAK);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
        /* Pure ECM/UAC+ECM modes use EP1 for the link notification. */
        if (USB_ModeConfig_ActiveModeBridgeEcm() &&
            !USB_ModeConfig_ActiveModeHasHostCdcAcm())
        {
            ECM_Bridge_HostLinkReset();
        }
#endif
        break;

    case ENDP2:
        /* Combined ACM+ECM (EP2 = ECM notify) or mode 9 (EP2 = NCM notify):
         * the poll re-arms the pending notification by itself. */
        USBD_Endp2_Busy = 0;
        SetEPTxStatus(ENDP2, EP_TX_NAK);
        break;

    case ENDP3:
        /* ACM / CH9329 response path (and pure ECM bulk IN in ECM modes).
         * Keep the data toggle: the host never took the aborted packet. */
        USBD_Endp3_Busy = 0;
        Uart.USB_Up_IngFlag = 0x00;
        SetEPTxStatus(ENDP3, EP_TX_NAK);
        USB_RespTxAbort();
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
        if (USB_ModeConfig_ActiveModeBridgeEcm() &&
            !USB_ModeConfig_ActiveModeHasHostCdcAcm())
        {
            ECM_Bridge_HostLinkReset();
        }
#endif
        break;

    case ENDP6:
        USBD_Endp6_Busy = 0;
        SetEPTxStatus(ENDP6, EP_TX_NAK);
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
        if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
            USB_ModeConfig_ActiveModeHasHostCdcEcm())
        {
            ECM_Bridge_HostLinkReset();
            break;
        }
#endif
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
        if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
            USB_ModeConfig_ActiveModeHasHostCdcNcm())
        {
            /* Drop the half-streamed NTB, abort the matching notification and
             * replay DOWN/UP/SPEED/BEACON so the host re-opens the pipes. */
            USBD_Endp2_Busy = 0;
            SetEPTxStatus(ENDP2, EP_TX_NAK);
            NCM_Bridge_HostLinkReset();
        }
#endif
        break;

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    case ENDP4:
        /* Mode 8 NCM bulk IN; the notification shares the resync. */
        USBD_Endp4_Busy = 0;
        USBD_Endp5_Busy = 0;
        SetEPTxStatus(ENDP4, EP_TX_NAK);
        SetEPTxStatus(ENDP5, EP_TX_NAK);
        NCM_Bridge_HostLinkReset();
        break;

    case ENDP5:
        /* Mode 8 NCM notification: next poll resends it. */
        USBD_Endp5_Busy = 0;
        SetEPTxStatus(ENDP5, EP_TX_NAK);
        break;
#endif

    default:
        break;
    }
}

/*********************************************************************
 * @fn      USBD_CheckEndpointBusyTimeout
 *
 * @brief   Recover host-facing endpoints whose busy flag is stuck.
 *          Call from the main loop every iteration.
 *
 * @return  number of endpoints recovered this call (0 = none stuck)
 */
uint32_t USBD_CheckEndpointBusyTimeout(void)
{
    uint32_t now = systick_ms;
    uint32_t recovered = 0;
    uint8_t ep;

    for (ep = ENDP1; ep <= ENDP6; ep++)
    {
        if (!usbd_ep_busy_get(ep))
        {
            s_usbd_busy_since[ep] = 0;
            continue;
        }
        if (s_usbd_busy_since[ep] == 0)
        {
            s_usbd_busy_since[ep] = (now != 0) ? now : 1u;
            continue;
        }
        if ((uint32_t)(now - s_usbd_busy_since[ep]) < USBLIB_ENDPOINT_BUSY_TIMEOUT_MS)
        {
            continue;
        }

        /* Serialise against the USBLIB completion ISR: it may have completed
         * the transfer between the check above and the abort. */
        NVIC_DisableIRQ(USB_LP_CAN1_RX0_IRQn);
        __asm volatile("" ::: "memory");
        if (usbd_ep_busy_get(ep))
        {
            usbd_ep_recover_tx(ep);
            g_usbd_busy_timeout_count[ep]++;
            recovered++;
        }
        NVIC_EnableIRQ(USB_LP_CAN1_RX0_IRQn);
        s_usbd_busy_since[ep] = 0;
    }

    return recovered;
}
