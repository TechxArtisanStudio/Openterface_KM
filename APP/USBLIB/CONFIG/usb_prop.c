/********************************** (C) COPYRIGHT *******************************
 * File Name          : usb_prop.c
 * Author             : WCH
 * Version            : V1.0.0
 * Date               : 2021/08/08
 * Description        : All processing related to Virtual Com Port Demo
*********************************************************************************
* Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
* Attention: This software (modified or not) and binary are used for 
* microcontroller manufactured by Nanjing Qinheng Microelectronics.
*******************************************************************************/ 
#include "usb_lib.h"
#include "usb_conf.h"
#include "usb_prop.h"
#include "usb_desc.h"
#include "../../include/Version_selection.h"
#include "usb_pwr.h"
#include "hw_config.h"
#include "UART.h"
#include "ch32v20x_usb.h"
#include "../../include/uac_desc.h"
#include "../../include/uac_handler.h"
#include "../../include/acm_bridge.h"
#include "../../include/ecm_bridge.h"
#include "../../include/usb_mode_config.h"
#include "../../include/mac_uid.h"
#include "../../include/midi_bridge.h"
#include "../../include/km_ring.h"

uint8_t Request = 0;

#if USB_WORK_MODE_COMPILES_HOST_CDC_ECM
#define USBD_CDC_ECM_REQ_SET_MC_FILTERS  0x40u
#define USBD_CDC_ECM_REQ_SET_PM_PATTERN  0x41u
#define USBD_CDC_ECM_REQ_GET_PM_PATTERN  0x42u
#define USBD_CDC_ECM_REQ_SET_PACKET      0x43u
#define USBD_CDC_ECM_REQ_GET_STATISTIC   0x44u
static uint8_t USBD_CDC_ECM_CtrlBuf[64];
static uint8_t USBD_CDC_ECM_Stat[4] = { 0, 0, 0, 0 };
static volatile uint16_t USBD_CDC_ECM_PacketFilter;
#endif

#include "../../include/ncm_bridge.h"

#if USB_WORK_MODE_COMPILES_HOST_CDC_NCM
/* CDC-NCM 1.0 class requests, in the numbering the specification and both
 * Linux cdc_ncm and AppleUSBDeviceNCM use.  The first implementation shifted
 * the upper block (0x87 = GET_NTB_INPUT_SIZE, 0x89 = GET_NTB_FORMAT,
 * 0x8A = GET_MAX_DATAGRAM_SIZE) which no peer actually sends; Apple's driver
 * probes the spec codes below, so both the read and write paths are needed. */
#define USBD_CDC_NCM_REQ_GET_NTB_PARAMS       0x80u
#define USBD_CDC_NCM_REQ_GET_NET_ADDRESS      0x81u
#define USBD_CDC_NCM_REQ_SET_NET_ADDRESS      0x82u
#define USBD_CDC_NCM_REQ_GET_NTB_FORMAT       0x83u
#define USBD_CDC_NCM_REQ_SET_NTB_FORMAT       0x84u
#define USBD_CDC_NCM_REQ_GET_NTB_INPUT_SIZE   0x85u
#define USBD_CDC_NCM_REQ_SET_NTB_INPUT_SIZE   0x86u
#define USBD_CDC_NCM_REQ_GET_MAX_DATAGRAM     0x87u
#define USBD_CDC_NCM_REQ_SET_MAX_DATAGRAM     0x88u
#define USBD_CDC_NCM_REQ_GET_CRC_MODE         0x89u
#define USBD_CDC_NCM_REQ_SET_CRC_MODE         0x8Au
#define USBD_CDC_NCM_REQ_SET_PACKET_FILTER    0x43u

/* GET_NTB_INPUT_SIZE response: dwNtbInMaxSize(4) + dwNtbOutMaxSize(4).
 * We advertise the same max on both directions.                          */
#define NCM_NTB_SIZE_LO  (uint8_t)((NCM_NTB_MAX_SIZE) >>  0)
#define NCM_NTB_SIZE_B1  (uint8_t)((NCM_NTB_MAX_SIZE) >>  8)
#define NCM_NTB_SIZE_B2  (uint8_t)((NCM_NTB_MAX_SIZE) >> 16)
#define NCM_NTB_SIZE_HI  (uint8_t)((NCM_NTB_MAX_SIZE) >> 24)
static uint8_t USBD_CDC_NCM_NtbInSize[8] = {
    NCM_NTB_SIZE_LO, NCM_NTB_SIZE_B1, NCM_NTB_SIZE_B2, NCM_NTB_SIZE_HI,
    NCM_NTB_SIZE_LO, NCM_NTB_SIZE_B1, NCM_NTB_SIZE_B2, NCM_NTB_SIZE_HI
};
static volatile uint16_t USBD_CDC_NCM_PacketFilter;
static uint8_t USBD_CDC_NCM_CtrlBuf[8];
/* NTB Parameters structure (28 bytes per CDC NCM 1.0 spec Table 6.3) —
 * byte-identical to the USBFS-side table that Linux cdc_ncm accepts.
 * Linux sends GET_NTB_PARAMETERS (0x80) during bind; without it the
 * driver fails with "failed GET_NTB_PARAMETERS; bind() failure". */
static uint8_t USBD_CDC_NCM_NtbParams[28] = {
    0x1C, 0x00,  /* wLength: 28 bytes */
    0x01, 0x00,  /* bmNtbFormatsSupported: 16-bit NTB only */
    0x00, 0x08, 0x00, 0x00,  /* dwNtbInMaxSize: 2048 bytes */
    0x04, 0x00,  /* wNdpInDivisor: 4 */
    0x00, 0x00,  /* wNdpInPayloadRemainder: 0 */
    0x04, 0x00,  /* wNdpInAlignment: 4 */
    0x00, 0x00,  /* wPadding1 */
    0x00, 0x08, 0x00, 0x00,  /* dwNtbOutMaxSize: 2048 bytes */
    0x04, 0x00,  /* wNdpOutDivisor: 4 */
    0x00, 0x00,  /* wNdpOutPayloadRemainder: 0 */
    0x04, 0x00,  /* wNdpOutAlignment: 4 */
    0x10, 0x00,  /* wNtbOutMaxDatagrams: 16 */
};
#endif

extern uint8_t USBD_Endp3_Busy;
extern uint8_t USBD_Endp1_Busy;
extern uint8_t USBD_Endp2_Busy;
extern uint8_t USBD_Endp6_Busy;
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
extern uint8_t USBD_Endp4_Busy;
extern uint8_t USBD_Endp5_Busy;
#endif

/* Re-arm EP3 (CDC-ACM / ECM bulk IN) after abandoning whatever transfer was
 * pending on it.
 *
 * The USBFS controller does not raise an IN-complete interrupt when firmware
 * rewrites EP3 TX status to NAK/DIS, so EP3_IN_Callback() never runs and
 * USBD_Endp3_Busy stays set forever.  Every later USBD_ENDPx_DataUp(ENDP3,...)
 * then fails with USB_ERROR: the CH9329 response queue and UART upload path
 * are wedged until the device is reset.  Clear the software busy flag and the
 * UART upload flag together with the hardware endpoint state. */
static void USBD_EP3_AbortTx(uint8_t tx_status)
{
    SetEPTxStatus(ENDP3, tx_status);
    USBD_Endp3_Busy = 0;
    Uart.USB_Up_IngFlag = 0x00;
}

DEVICE Device_Table =
{
	EP_NUM,
	1
};

DEVICE_PROP Device_Property =
{
	USBD_init,
	USBD_Reset,
	USBD_Status_In,
	USBD_Status_Out,
	USBD_Data_Setup,
	USBD_NoData_Setup,
	USBD_Get_Interface_Setting,
	USBD_GetDeviceDescriptor,
	USBD_GetConfigDescriptor,
	USBD_GetStringDescriptor,
	0,
	USBD_HOST_UEP0_SIZE
};

USER_STANDARD_REQUESTS User_Standard_Requests =
{
	USBD_GetConfiguration,
	USBD_SetConfiguration,
	USBD_GetInterface,
	USBD_SetInterface,
	USBD_GetStatus, 
	USBD_ClearFeature,
	USBD_SetEndPointFeature,
	USBD_SetDeviceFeature,
	USBD_SetDeviceAddress
};

ONE_DESCRIPTOR Device_Descriptor =
{
	(uint8_t*)USBD_DeviceDescriptor,
	USBD_SIZE_DEVICE_DESC
};

ONE_DESCRIPTOR Config_Descriptor =
{
#if USB_WORK_MODE_RUNTIME_PROFILES
	/* Filled in USBD_GetConfigDescriptor() from the active mode; the static
	 * configuration descriptor may not even be compiled in a runtime image. */
	(uint8_t*)0,
#elif USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
	(uint8_t*)USBD_AcmNcmConfigDescriptor,
#elif USB_WORK_MODE_BRIDGE_NCM
	(uint8_t*)USBD_NcmConfigDescriptor,
#else
	(uint8_t*)USBD_ConfigDescriptor,
#endif
	USBD_SIZE_CONFIG_DESC
};

ONE_DESCRIPTOR String_Descriptor[] =
{
	{(uint8_t*)USBD_StringLangID,  USBD_SIZE_STRING_LANGID},
	{(uint8_t*)USBD_StringVendor,  USBD_SIZE_STRING_VENDOR},
	{(uint8_t*)USBD_StringProduct, USBD_SIZE_STRING_PRODUCT},
  {(uint8_t*)USBD_StringSerial,  USBD_SIZE_STRING_SERIAL},
#if USB_WORK_MODE_RUNTIME_PROFILES
  /* Runtime descriptors reference fixed string indexes so the table does
   * not depend on which mode the image was built around: 4 = NCM MAC,
   * 5 = host ECM MAC (the runtime ECM descriptors use iMACAddress=5). */
  {(uint8_t*)USBD_StringNcmMac,  USBD_SIZE_STRING_NCM_MAC},
  {(uint8_t*)USBD_StringEcmMac,  USBD_SIZE_STRING_ECM_MAC},
#else
#if USB_WORK_MODE_COMPILES_HOST_CDC_ECM
  {(uint8_t*)USBD_StringEcmMac,  USBD_SIZE_STRING_ECM_MAC},
#endif
#if USB_WORK_MODE_BRIDGE_NCM
  /* Mode 8 / mode 9: index 4 = NCM MAC, referenced by iMACAddress=4 in the
   * USBLIB NCM configuration descriptor. */
  {(uint8_t*)USBD_StringNcmMac,  USBD_SIZE_STRING_NCM_MAC},
#endif
#endif
};

/*********************************************************************
 * @fn      USBD_SetConfiguration.
 *
 * @brief     Update the device state to configured.
 *
 * @return    None.
 */
void USBD_SetConfiguration(void)
{
  DEVICE_INFO *pInfo = &Device_Info;

  if (pInfo->Current_Configuration != 0)
  {
    bDeviceState = CONFIGURED;

    /* Enable EP3 IN endpoint immediately after configuration.
     * This ensures CH9329 responses can be sent without waiting for
     * CDC_SET_LINE_CODING request from the host. */
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm())
    {
        _ClearDTOG_TX(ENDP3);
        USBD_EP3_AbortTx(EP_TX_NAK);
        USB_RespTxAbort();
    }
  }
}

/*******************************************************************************
 * @fn         USBD_SetDeviceAddress.
 *
 * @brief      Update the device state to addressed.
 *
 * @return     None.
 */
void USBD_SetDeviceAddress (void)
{
  bDeviceState = ADDRESSED;
}


/*********************************************************************
 * @fn      USBD_SetDeviceFeature.
 *
 * @brief   SetDeviceFeature Routine.
 *
 * @return  none
 */
void USBD_SetDeviceFeature (void)
{

}



/*********************************************************************
 * @fn      USBD_ClearFeature.
 *
 * @brief   ClearFeature Routine.
 *
 * @return  none
 */
void USBD_ClearFeature(void)
{
    uint8_t epaddr = pInformation->USBwIndex0;
    uint8_t ep = (uint8_t)(epaddr & 0x0Fu);
    uint8_t tx_dis;

    if (ep == 0 || ep >= EP_NUM)
    {
        return;
    }

    if (epaddr & 0x80u)
    {
        /* IN endpoint.  USB 2.0: CLEAR_FEATURE(ENDPOINT_HALT) resets the data
         * toggle to DATA0 and leaves the endpoint ready.  The library's
         * Standard_ClearFeature() only clears the toggle when the endpoint
         * was in STALL, so a host clearing halt after an error (Windows
         * clear-halt) or restarting its pipe would keep the firmware on the
         * old parity and the first packet after the clear would be ACKed by
         * the controller and discarded.  Reset the device toggle here, drop
         * any pending transfer and resync the software state; the next
         * USBD_ENDPx_DataUp() then starts cleanly at DATA0. */
        tx_dis = (GetEPTxStatus(ep) == EP_TX_DIS) ? 1u : 0u;
        _ClearDTOG_TX(ep);
        if (tx_dis)
        {
            return;
        }

        switch (ep)
        {
        case ENDP1:
            USBD_Endp1_Busy = 0;
            SetEPTxStatus(ENDP1, EP_TX_NAK);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
            if (USB_ModeConfig_ActiveModeBridgeEcm() &&
                !USB_ModeConfig_ActiveModeHasHostCdcAcm())
            {
                ECM_Bridge_HostLinkReset();
            }
#endif
            break;

        case ENDP2:
            USBD_Endp2_Busy = 0;
            SetEPTxStatus(ENDP2, EP_TX_NAK);
            break;

        case ENDP3:
            /* USBD_EP3_AbortTx clears Endp3 busy + Uart upload flag. */
            USBD_EP3_AbortTx(EP_TX_NAK);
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
                USBD_Endp2_Busy = 0;
                SetEPTxStatus(ENDP2, EP_TX_NAK);
                NCM_Bridge_HostLinkReset();
            }
#endif
            break;

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
        case ENDP4:
            /* In runtime-profile images EP4 may be a UAC ISO IN endpoint. */
            if (!USB_ModeConfig_ActiveModeBridgeNcm() ||
                USB_ModeConfig_ActiveModeHasHostCdcAcm())
            {
                break;
            }
            USBD_Endp4_Busy = 0;
            USBD_Endp5_Busy = 0;
            SetEPTxStatus(ENDP4, EP_TX_NAK);
            SetEPTxStatus(ENDP5, EP_TX_NAK);
            NCM_Bridge_HostLinkReset();
            break;

        case ENDP5:
            if (!USB_ModeConfig_ActiveModeBridgeNcm() ||
                USB_ModeConfig_ActiveModeHasHostCdcAcm())
            {
                break;
            }
            USBD_Endp5_Busy = 0;
            SetEPTxStatus(ENDP5, EP_TX_NAK);
            break;
#endif

        default:
            break;
        }
    }
    else
    {
        /* OUT endpoint: reset the receive toggle to DATA0.  If it was halted,
         * Standard_ClearFeature() has already re-validated it; otherwise
         * leave the status alone (disabled endpoints stay disabled, and the
         * ACM EP5 re-arm is flow-controlled by Uart.USB_Down_StopFlag). */
        _ClearDTOG_RX(ep);
        if (_GetRxStallStatus(ep))
        {
            SetEPRxValid(ep);
        }
    }
}





/*********************************************************************
 * @fn      USBD_Status_In.
 *
 * @brief    USBD Status In Routine.
 *
 * @return   None.
 */
void USBD_Status_In(void)
{
    uint32_t Request_No = pInformation->USBbRequest;
    if (Type_Recipient == (CLASS_REQUEST | INTERFACE_RECIPIENT))
    {
        if (Request_No == CDC_SET_LINE_CODING)
        {
            if (!USB_ModeConfig_ActiveModeBridgeAcm())
            {
            UART2_USB_Init();
            }
            /* Enable ACM data IN endpoint (EP3) after line coding is set.
             * EP3 starts as EP_TX_DIS in USBD_Reset(); it must be enabled
             * so the host COM-port driver can read data.  Re-arming it here
             * aborts any pending IN packet (e.g. the boot GET_INFO reply)
             * without a completion interrupt, so USBD_EP3_AbortTx() also
             * resets USBD_Endp3_Busy; otherwise the response queue would
             * stay blocked forever.                                        */
            if (USB_ModeConfig_ActiveModeHasHostCdcAcm())
            {
                _ClearDTOG_TX(ENDP3);
                USBD_EP3_AbortTx(EP_TX_NAK);
                USB_RespTxAbort();
            }
        }
    }
}

/*******************************************************************************
 * @fn       USBD_Status_Out
 *
 * @brief    USBD Status OUT Routine.
 *
 * @return   None.
 */
void USBD_Status_Out(void)
{
    
}

/*******************************************************************************
 * @fn       USBD_init.
 *
 * @brief    init routine.
 * 
 * @return   None.
 */
void USBD_init(void)
{
  uint8_t	i;

  /* Fill the iMACAddress strings from the UID before the Host can enumerate
   * us (the pull-up is only enabled at the end of this function). */
  USBD_MacString_Init();

  pInformation->Current_Configuration = 0;
  PowerOn();
  for (i=0;i<8;i++) _SetENDPOINT(i,_GetENDPOINT(i) & 0x7F7F & EPREG_MASK);//all clear
  _SetISTR((uint16_t)0x00FF);//all clear
  USB_SIL_Init();
  bDeviceState = UNCONNECTED;
  
  USB_Port_Set(DISABLE, DISABLE);	
  Delay_Ms(20);
  USB_Port_Set(ENABLE, ENABLE);    
}

/*******************************************************************************
 * @fn      USBD_SetInterface_Impl
 *
 * @brief   Called by the USB stack when a SET_INTERFACE request completes.
 *          Enables or disables EP3 (ISO IN) and EP4 (ISO OUT) depending on
 *          whether the host selected alternate setting 1 (active) or 0 (idle).
 *          pInformation->USBwIndex0  = interface number
 *          pInformation->USBwValue0  = alternate setting
 *
 * @return  None.
 */
void USBD_SetInterface_Impl(void)
{
    uint8_t iface = pInformation->USBwIndex0;
    uint8_t alt   = pInformation->USBwValue0;

#ifdef ENABLE_UAC
    /* IF3 = AudioStreaming IN (EP4 ISO IN, 0x84 �?Target mic �?Host PC)
     * Host opens this interface to receive microphone audio.           */
  if (USB_ModeConfig_ActiveModeHasHostUac() && iface == 3)
    {
        if (alt == 1)
        {
        UAC_T2H_Reset();
            /* Prime EP4 with a silence frame so the first ISO IN token
             * from Windows gets a valid (zero) payload immediately.
             * Without this the endpoint never produces its first packet
             * and Windows does not show the device in the audio mixer.  */
            static const uint8_t silence[64] = {0};
            UserToPMABufferCopy((uint8_t*)silence, ENDP4_ISO_TXADDR, 64);
            UserToPMABufferCopy((uint8_t*)silence, ENDP4_ISO_TXADDR1, 64);
            SetEPDblBuffCount(ENDP4, EP_DBUF_IN, 64);
            _ClearDTOG_RX(ENDP4);
            _ClearDTOG_TX(ENDP4);
            SetEPTxStatus(ENDP4, EP_TX_VALID);
        }
        else
        {
            SetEPTxCount(ENDP4, 0);
            SetEPTxStatus(ENDP4, EP_TX_DIS);
        }
        g_uac_state.usbd_as_in_alt = alt;
    }
    /* IF4 = AudioStreaming OUT (EP2 ISO OUT, 0x02 �?Host PC �?Target spk)
     * Host opens this interface to send playback audio.               */
    else if (USB_ModeConfig_ActiveModeHasHostUac() && iface == 4)
    {
        if (alt == 1)
        {
        UAC_H2T_Reset();
          /* Activate EP2 ISO OUT double buffer: arm both PMA slots. */
          SetEPDblBuffCount(ENDP2, EP_DBUF_OUT, 64);
          _ClearDTOG_RX(ENDP2);
          _ClearDTOG_TX(ENDP2);
            SetEPRxStatus(ENDP2, EP_RX_VALID);
        }
        else
        {
            SetEPRxStatus(ENDP2, EP_RX_DIS);
        }
        g_uac_state.usbd_as_out_alt = alt;
    }
#endif /* ENABLE_UAC */

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
    /* IF1 = CDC-ECM Data interface. alt=0: endpoints disabled;
     * alt=1: enable EP3 (bulk IN) and EP5 (bulk OUT).
     * NOTE: In combined ACM+ECM mode (mode 6), IF1 is ACM data interface,
     * not ECM. This code should only run in pure ECM bridge mode (mode 4). */
    if (USB_ModeConfig_ActiveModeBridgeEcm() && !USB_ModeConfig_ActiveModeHasHostCdcAcm() && iface == 1) {
        /* The status writes below cancel any armed-but-uncompleted EP3 (ECM
         * bulk IN) transfer without a CTR; resync busy flag and bridge
         * staging so the next activation can arm again. */
        USBD_Endp3_Busy = 0;
        ECM_Bridge_HostLinkReset();
        if (alt == 1) {
            /* Clear data toggle for fresh endpoint */
            _ClearDTOG_TX(ENDP3);
            _ClearDTOG_RX(ENDP3);
            USBD_EP3_AbortTx(EP_TX_NAK);
            SetEPRxAddr(ENDP5, ENDP5_BULK_RXADDR);
            SetEPRxCount(ENDP5, 64);
            _ClearDTOG_RX(ENDP5);
            SetEPRxStatus(ENDP5, EP_RX_VALID);
            /* Mark interface as active so poll_host_tx() can send GARP/DHCP replies */
            extern volatile uint8_t g_host_ecm_data_if_active;
            g_host_ecm_data_if_active = 1;
        } else {
            USBD_EP3_AbortTx(EP_TX_DIS);
            SetEPRxStatus(ENDP5, EP_RX_DIS);
            extern volatile uint8_t g_host_ecm_data_if_active;
            g_host_ecm_data_if_active = 0;
        }
    }
#endif

#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    /* NCM bridge data interface (mode 8 / mode 9): IF1.
     *   Mode 8: EP3 bulk OUT (host->device NTBs), EP4 bulk IN (NTBs to host).
     *   Mode 9: EP6 bidirectional bulk (64-byte PMA slots), matching the
     *           ECM endpoint numbers mode 7 uses. */
    if (USB_ModeConfig_ActiveModeBridgeNcm() && iface == 1) {
        extern volatile uint8_t g_host_ncm_data_if_active;
        if (alt == 1) {
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
            _ClearDTOG_RX(ENDP6);
            _ClearDTOG_TX(ENDP6);
            SetEPRxAddr(ENDP6, ENDP6_NCM_RXADDR);
            SetEPRxCount(ENDP6, 64);
            SetEPRxStatus(ENDP6, EP_RX_VALID);
            SetEPTxAddr(ENDP6, ENDP6_NCM_TXADDR);
            SetEPTxStatus(ENDP6, EP_TX_NAK);
#else
            _ClearDTOG_RX(ENDP3);
            _ClearDTOG_TX(ENDP4);
            SetEPRxAddr(ENDP3, ENDP3_NCM_RXADDR);
            SetEPRxCount(ENDP3, 64);
            SetEPRxStatus(ENDP3, EP_RX_VALID);
            SetEPTxStatus(ENDP4, EP_TX_NAK);
#endif
            g_host_ncm_data_if_active = 1;
        } else {
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
            SetEPRxStatus(ENDP6, EP_RX_DIS);
            SetEPTxStatus(ENDP6, EP_TX_DIS);
#else
            SetEPRxStatus(ENDP3, EP_RX_DIS);
            SetEPTxStatus(ENDP4, EP_TX_DIS);
#endif
            g_host_ncm_data_if_active = 0;
        }
        /* The register writes above cancel any armed packet without a CTR,
         * so the software busy flags would stay set forever and
         * host_tx_feed()/the notify poll would never arm again. */
        NCM_Bridge_HostLinkReset();
    }
#endif

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    /* Combined ACM+ECM mode: IF3 = CDC-ECM Data interface.
     * alt=0: EP6 (bidirectional bulk) disabled;
     * alt=1: enable EP6 in both directions.
     * EP6 is armed only here (not in USBD_Reset), as CDC-ECM requires. */
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        USB_ModeConfig_ActiveModeHasHostCdcEcm() && iface == 3) {
        /* The register writes below cancel any armed-but-uncompleted EP6
         * transfer without a CTR; resync the software busy flag and bridge
         * staging state so the next activation can arm again. */
        USBD_Endp6_Busy = 0;
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
        ECM_Bridge_HostLinkReset();
#endif
        if (alt == 1) {
            _ClearDTOG_TX(ENDP6);
            _ClearDTOG_RX(ENDP6);
            SetEPTxAddr(ENDP6, ENDP6_TX_ECM_ADDR);
            SetEPTxStatus(ENDP6, EP_TX_NAK);
            SetEPRxAddr(ENDP6, ENDP6_RX_ECM_ADDR);
            SetEPRxCount(ENDP6, 32);
            SetEPRxStatus(ENDP6, EP_RX_VALID);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
            extern volatile uint8_t g_host_ecm_data_if_active;
            g_host_ecm_data_if_active = 1;
#endif
        } else {
            SetEPTxStatus(ENDP6, EP_TX_DIS);
            SetEPRxStatus(ENDP6, EP_RX_DIS);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
            extern volatile uint8_t g_host_ecm_data_if_active;
            g_host_ecm_data_if_active = 0;
#endif
        }
    }
#endif
}

/*******************************************************************************
 * @fn      USBD_Reset
 *
 * @brief   USBD reset routine
 *
 * @return  None.
 */
void USBD_Reset(void)
{
  pInformation->Current_Configuration = 0;
  pInformation->Current_Feature = USBD_GetActiveConfigAttributes();
  pInformation->Current_Interface = 0;

  SetBTABLE(BTABLE_ADDRESS);

  /* Endpoint layout follows the active runtime mode, not the single mode
   * the image was compiled around.  Every endpoint is explicitly configured
   * so a mode switch never inherits a previous mode's endpoint type/state. */

  /* EP0: control endpoint */
  SetEPType(ENDP0, EP_CONTROL);
  SetEPTxStatus(ENDP0, EP_TX_STALL);
  SetEPRxAddr(ENDP0, ENDP0_RXADDR);
  SetEPTxAddr(ENDP0, ENDP0_TXADDR);
  Clear_Status_Out(ENDP0);
  SetEPRxCount(ENDP0, Device_Property.MaxPacketSize);
  SetEPRxValid(ENDP0);
  _ClearDTOG_RX(ENDP0);
  _ClearDTOG_TX(ENDP0);

  /* EP1: interrupt IN (CDC ACM/ECM/NCM notification endpoint) */
  SetEPType(ENDP1, EP_INTERRUPT);
  SetEPTxStatus(ENDP1, EP_TX_NAK);
  SetEPTxAddr(ENDP1, ENDP1_TXADDR);
  SetEPRxStatus(ENDP1, EP_RX_DIS);
  _ClearDTOG_TX(ENDP1);
  _ClearDTOG_RX(ENDP1);

  /* EP2: UAC ISO OUT (mode 2/5), combined-mode ECM interrupt IN (6/7)
   * or mode 9 NCM interrupt IN (notification). */
#ifdef ENABLE_UAC
  if (USB_ModeConfig_ActiveModeHasHostUac())
  {
    SetEPType(ENDP2, EP_ISOCHRONOUS);
    SetEPDoubleBuff(ENDP2);
    SetEPTxStatus(ENDP2, EP_TX_DIS);
    SetEPDblBuffAddr(ENDP2, ENDP2_ISO_RXADDR, ENDP2_ISO_RXADDR1);
    SetEPDblBuffCount(ENDP2, EP_DBUF_OUT, 64);
    SetEPRxStatus(ENDP2, EP_RX_DIS);
    _ClearDTOG_RX(ENDP2);
    _ClearDTOG_TX(ENDP2);
  }
  else
#endif
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
  if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
      USB_ModeConfig_ActiveModeHasHostCdcEcm())
  {
    /* EP2: ECM interrupt IN (notification) */
    SetEPType(ENDP2, EP_INTERRUPT);
    SetEPTxStatus(ENDP2, EP_TX_NAK);
    SetEPTxAddr(ENDP2, ENDP2_TX_ECM_ADDR);
    SetEPRxStatus(ENDP2, EP_RX_DIS);
    _ClearDTOG_TX(ENDP2);
    _ClearDTOG_RX(ENDP2);
  }
  else
#endif
#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
      USB_ModeConfig_ActiveModeHasHostCdcNcm())
  {
    /* EP2: mode 9 NCM interrupt IN (notification) */
    SetEPType(ENDP2, EP_INTERRUPT);
    SetEPTxStatus(ENDP2, EP_TX_NAK);
    SetEPTxAddr(ENDP2, ENDP2_NCM_TXADDR);
    SetEPRxStatus(ENDP2, EP_RX_DIS);
    _ClearDTOG_TX(ENDP2);
    _ClearDTOG_RX(ENDP2);
  }
  else
#endif
  {
    SetEPType(ENDP2, EP_INTERRUPT);
    SetEPTxStatus(ENDP2, EP_TX_DIS);
    SetEPRxStatus(ENDP2, EP_RX_DIS);
    _ClearDTOG_TX(ENDP2);
    _ClearDTOG_RX(ENDP2);
  }

  /* EP3: NCM bulk OUT (mode 8) or CDC bulk IN (all ACM/ECM modes,
   * including mode 9 whose ACM bulk IN lives on EP3). */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM && !USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  if (USB_ModeConfig_ActiveModeBridgeNcm() &&
      !USB_ModeConfig_ActiveModeHasHostCdcAcm())
  {
    /* Mode 8: EP3 OUT = NCM bulk RX (host -> device NTBs).  Packets are
     * accumulated by NCM_Bridge_HostRxPacket; the endpoint is armed here and
     * formally enabled when the host selects data interface alt setting 1. */
    SetEPType(ENDP3, EP_BULK);
    SetEPRxAddr(ENDP3, ENDP3_NCM_RXADDR);
    SetEPRxCount(ENDP3, 64);
    SetEPRxStatus(ENDP3, EP_RX_DIS);
    SetEPTxStatus(ENDP3, EP_TX_DIS);
    _ClearDTOG_TX(ENDP3);
    _ClearDTOG_RX(ENDP3);
  }
  else
#endif
  {
    /* EP3: CDC-ACM / ECM bulk IN (host PC side). Start disabled per CDC-ECM
     * spec; enabled when the host selects data interface alt setting 1 or
     * sends SET_LINE_CODING.  Mode 9 uses it as the ACM bulk IN. */
    SetEPType(ENDP3, EP_BULK);
    SetEPTxStatus(ENDP3, EP_TX_DIS);
    SetEPTxAddr(ENDP3, ENDP3_TXADDR);
    SetEPRxStatus(ENDP3, EP_RX_DIS);
    _ClearDTOG_TX(ENDP3);
    _ClearDTOG_RX(ENDP3);
  }

  /* EP4: UAC ISO IN (mode 2/5) or NCM bulk IN (mode 8) */
#ifdef ENABLE_UAC
  if (USB_ModeConfig_ActiveModeHasHostUac())
  {
    SetEPType(ENDP4, EP_ISOCHRONOUS);
    SetEPDoubleBuff(ENDP4);
    SetEPDblBuffAddr(ENDP4, ENDP4_ISO_TXADDR, ENDP4_ISO_TXADDR1);
    SetEPDblBuffCount(ENDP4, EP_DBUF_IN, 64);
    _ClearDTOG_RX(ENDP4);
    _ClearDTOG_TX(ENDP4);
    SetEPTxStatus(ENDP4, EP_TX_DIS);
    SetEPRxStatus(ENDP4, EP_RX_DIS);

    /* Clear UAC bridge buffers and state flags so stale audio data from a
     * previous session cannot be forwarded after re-enumeration.          */
    UAC_Init();
  }
  else
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM && !USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  if (USB_ModeConfig_ActiveModeBridgeNcm() &&
      !USB_ModeConfig_ActiveModeHasHostCdcAcm())
  {
    /* EP4 IN = NCM bulk TX (device -> host NTBs), streamed in 64-byte packets */
    SetEPType(ENDP4, EP_BULK);
    SetEPTxAddr(ENDP4, ENDP4_NCM_TXADDR);
    SetEPTxStatus(ENDP4, EP_TX_DIS);
    SetEPRxStatus(ENDP4, EP_RX_DIS);
    _ClearDTOG_TX(ENDP4);
    _ClearDTOG_RX(ENDP4);
  }
  else
#endif
  {
    SetEPType(ENDP4, EP_BULK);
    SetEPTxStatus(ENDP4, EP_TX_DIS);
    SetEPRxStatus(ENDP4, EP_RX_DIS);
    _ClearDTOG_TX(ENDP4);
    _ClearDTOG_RX(ENDP4);
  }

  /* EP5: NCM notification IN (mode 8) or CDC bulk OUT (ACM/ECM modes). */
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM && !USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  if (USB_ModeConfig_ActiveModeBridgeNcm() &&
      !USB_ModeConfig_ActiveModeHasHostCdcAcm())
  {
    /* EP5 IN = NCM notification (interrupt); EP5 OUT is unused in mode 8. */
    SetEPType(ENDP5, EP_INTERRUPT);
    SetEPTxAddr(ENDP5, ENDP5_NCM_TXADDR);
    SetEPTxStatus(ENDP5, EP_TX_NAK);
    SetEPRxStatus(ENDP5, EP_RX_DIS);
    _ClearDTOG_TX(ENDP5);
    _ClearDTOG_RX(ENDP5);
  }
  else
#endif
  {
    /* EP5 is the CDC-ACM bulk OUT endpoint (or the ECM data OUT endpoint in
     * ECM-only modes).  In ECM-only modes (no host ACM), EP5 is the ECM data
     * endpoint and starts disabled; enabled by SET_INTERFACE(IF1, alt 1).
     * Otherwise EP5 is the ACM bulk-OUT endpoint and must be enabled
     * immediately (mode 6/7 combined ACM+ECM and mode 9 ACM+NCM). */
    SetEPType(ENDP5, EP_BULK);
    SetEPRxAddr(ENDP5, ENDP5_BULK_RXADDR);
    SetEPRxCount(ENDP5, USB_ModeConfig_ActiveModeBridgeEcm() ? 64 : DEF_USBD_MAX_PACK_SIZE);
    _ClearDTOG_RX(ENDP5);
    _ClearDTOG_TX(ENDP5);
    SetEPRxStatus(ENDP5, (USB_ModeConfig_ActiveModeBridgeEcm() &&
                          !USB_ModeConfig_ActiveModeHasHostCdcAcm()) ? EP_RX_DIS : EP_RX_VALID);
    SetEPTxStatus(ENDP5, EP_TX_DIS);
  }

#if USB_WORK_MODE_HOST_UAC_MIDI
  /* Static mode 2 with embedded USB-MIDI: EP6 bulk, bidirectional 32 bytes.
   * EP6 OUT armed right away; EP6 IN NAK until midi_bridge uploads. */
  SetEPType(ENDP6, EP_BULK);
  SetEPRxAddr(ENDP6, ENDP6_MIDI_RXADDR);
  SetEPRxCount(ENDP6, USBD_HOST_MIDI_MPS);
  SetEPTxAddr(ENDP6, ENDP6_MIDI_TXADDR);
  _ClearDTOG_RX(ENDP6);
  _ClearDTOG_TX(ENDP6);
  SetEPRxStatus(ENDP6, EP_RX_VALID);
  SetEPTxStatus(ENDP6, EP_TX_NAK);
#elif USB_WORK_MODE_RUNTIME_PROFILES
  /* Runtime image never embeds MIDI (it is a static mode-2 feature). */
  SetEPType(ENDP6, EP_BULK);
  SetEPRxStatus(ENDP6, EP_RX_DIS);
  SetEPTxStatus(ENDP6, EP_TX_DIS);
  _ClearDTOG_RX(ENDP6);
  _ClearDTOG_TX(ENDP6);
#endif

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
  /* Combined ACM+ECM: EP6 is ECM bulk bidirectional.  Start disabled per
   * CDC-ECM spec; armed when the host selects the ECM data interface alt 1. */
  if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
      USB_ModeConfig_ActiveModeHasHostCdcEcm())
  {
    SetEPType(ENDP6, EP_BULK);
    SetEPRxAddr(ENDP6, ENDP6_RX_ECM_ADDR);
    SetEPRxCount(ENDP6, 32);
    SetEPTxAddr(ENDP6, ENDP6_TX_ECM_ADDR);
    _ClearDTOG_RX(ENDP6);
    _ClearDTOG_TX(ENDP6);
    SetEPRxStatus(ENDP6, EP_RX_DIS);
    SetEPTxStatus(ENDP6, EP_TX_DIS);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
    extern volatile uint8_t g_host_ecm_data_if_active;
    g_host_ecm_data_if_active = 0;
#endif
  }
#endif

#if USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  /* Mode 9: EP6 is the NCM bulk endpoint (bidirectional, 64-byte PMA slots).
   * Neither direction is enabled until the host selects the NCM data
   * interface alt setting 1. */
  if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
      USB_ModeConfig_ActiveModeHasHostCdcNcm())
  {
    SetEPType(ENDP6, EP_BULK);
    SetEPRxAddr(ENDP6, ENDP6_NCM_RXADDR);
    SetEPRxCount(ENDP6, 64);
    SetEPTxAddr(ENDP6, ENDP6_NCM_TXADDR);
    _ClearDTOG_RX(ENDP6);
    _ClearDTOG_TX(ENDP6);
    SetEPRxStatus(ENDP6, EP_RX_DIS);
    SetEPTxStatus(ENDP6, EP_TX_DIS);

    /* Cancel any armed-but-never-completed packet and resync busy flags. */
    NCM_Bridge_HostLinkReset();
  }
#endif

  SetDeviceAddress(0);

  USB_RespTxAbort();
  USBD_Endp1_Busy = 0;
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  USBD_Endp2_Busy = 0;
#endif
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_HOST_UAC_MIDI || USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  USBD_Endp6_Busy = 0;
#endif
#if USB_WORK_MODE_HOST_UAC_MIDI
  MIDI_Bridge_Init();
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
  extern uint8_t USBD_Endp4_Busy;   /* defined in usb_endp.c */
  extern uint8_t USBD_Endp5_Busy;   /* defined in usb_endp.c */
  USBD_Endp4_Busy = 0;
  USBD_Endp5_Busy = 0;
#endif
  if (USB_ModeConfig_ActiveModeBridgeAcm())
  {
    ACM_Bridge_Init();
  }
  else if (USB_ModeConfig_ActiveModeBridgeEcm())
  {
    ECM_Bridge_Init();
  }
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
  else if (USB_ModeConfig_ActiveModeBridgeNcm())
  {
    NCM_Bridge_Init();
  }
#endif

  bDeviceState = ATTACHED;
}

/*******************************************************************************
 * @fn      USBD_GetDeviceDescriptor.
 *
 * @brief   Gets the device descriptor.
 *
 * @param   Length.
 *
 * @return  The address of the device descriptor.
 */
uint8_t *USBD_GetDeviceDescriptor(uint16_t Length)
{
  return Standard_GetDescriptorData(Length, &Device_Descriptor);
}

/*******************************************************************************
 * @fn       USBD_GetConfigDescriptor.
 *
 * @brief    get the configuration descriptor.
 *
 * @param    Length.
 *
 * @return   The address of the configuration descriptor.
 */
uint8_t *USBD_GetConfigDescriptor(uint16_t Length)
{
  uint16_t config_len;
  Config_Descriptor.Descriptor = (uint8_t *)USBD_GetActiveConfigDescriptorData(&config_len);
  Config_Descriptor.Descriptor_Size = config_len;
  return Standard_GetDescriptorData(Length, &Config_Descriptor);
}

/*******************************************************************************
 * @fn        USBD_GetStringDescriptor
 *
 * @brief     Gets the string descriptors according to the needed index
 *
 * @param     Length.
 *
 * @return    The address of the string descriptors.
 */
uint8_t *USBD_GetStringDescriptor(uint16_t Length)
{
  uint8_t wValue0 = pInformation->USBwValue0;
  if (wValue0 >= (sizeof(String_Descriptor) / sizeof(String_Descriptor[0])))
  {
    return NULL;
  }
  else
  {
    return Standard_GetDescriptorData(Length, &String_Descriptor[wValue0]);
  }
}

/*********************************************************************
 * @fn      USBD_Get_Interface_Setting.
 *
 * @brief  test the interface and the alternate setting according to the
 *                  supported one.
 *
 * @param  Interface: interface number.
 *                  AlternateSetting: Alternate Setting number.
 *
 * @return USB_UNSUPPORT or USB_SUCCESS.
 */
RESULT USBD_Get_Interface_Setting(uint8_t Interface, uint8_t AlternateSetting)
{
#if USB_WORK_MODE_RUNTIME_PROFILES
  if (USB_ModeConfig_ActiveModeHasHostCdcNcm())
  {
    /* NCM: IF0 comm (alt0), IF1 data (alt0/1) */
    if (Interface == 0)
    {
      if (AlternateSetting > 0)
        return USB_UNSUPPORT;
    }
    else if (Interface == 1)
    {
      if (AlternateSetting > 1)
        return USB_UNSUPPORT;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
  else if (USB_ModeConfig_ActiveModeHasHostCdcAcm() && USB_ModeConfig_ActiveModeHasHostCdcEcm())
  {
    /* Combined ACM+ECM: IF0/IF1=ACM (alt0), IF2=ECM comm (alt0), IF3=data (alt0/1) */
    if (Interface == 0 || Interface == 1 || Interface == 2)
    {
      if (AlternateSetting > 0)
        return USB_UNSUPPORT;
    }
    else if (Interface == 3)
    {
      if (AlternateSetting > 1)
        return USB_UNSUPPORT;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
  else if (USB_ModeConfig_ActiveModeHasHostCdcEcm() && USB_ModeConfig_ActiveModeHasHostUac())
  {
    /* ECM + UAC: IF0=comm (alt0), IF1=data (alt0/1),
     * IF2=AudioControl (alt0), IF3/IF4=AS IN/OUT (alt0/1) */
    if (Interface == 0 || Interface == 2)
    {
      if (AlternateSetting > 0)
        return USB_UNSUPPORT;
    }
    else if (Interface == 1 || Interface == 3 || Interface == 4)
    {
      if (AlternateSetting > 1)
        return USB_UNSUPPORT;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
  else if (USB_ModeConfig_ActiveModeHasHostCdcEcm())
  {
    if (Interface == 0)
    {
      if (AlternateSetting > 0)
        return USB_UNSUPPORT;
    }
    else if (Interface == 1)
    {
      if (AlternateSetting > 1)
        return USB_UNSUPPORT;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
  else if (USB_ModeConfig_ActiveModeHasHostUac())
  {
    if (Interface <= 2)
    {
      if (AlternateSetting > 0)
        return USB_UNSUPPORT;
    }
    else if (Interface <= 4)
    {
      if (AlternateSetting > 1)
        return USB_UNSUPPORT;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
  else if (Interface > 1 || AlternateSetting > 0)
  {
    return USB_UNSUPPORT;
  }
#elif USB_WORK_MODE_HAS_HOST_CDC_ACM && USB_WORK_MODE_HAS_HOST_CDC_ECM
  /* Static combined ACM+ECM: IF0/IF1=ACM (alt0), IF2=ECM comm (alt0), IF3=ECM data (alt0/1) */
  if (Interface == 0 || Interface == 2)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 1)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 3)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
  else
  {
    return USB_UNSUPPORT;
  }
#elif USB_WORK_MODE_HAS_HOST_CDC_ECM && USB_WORK_MODE_HAS_HOST_UAC
  /* Static mode 5 (host ECM + UAC): IF0=comm (alt0), IF1=data (alt0/1),
   * IF2=AudioControl (alt0), IF3/IF4=AS IN/OUT (alt0/1).  Without this branch
   * the plain ECM-only fallback below rejected SET_INTERFACE(IF3/IF4, alt 1),
   * so USBD_SetInterface_Impl never armed the UAC endpoints / alt flags and
   * the audio bridge stayed dead in the static mode 5 image. */
  if (Interface == 0 || Interface == 2)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 1 || Interface == 3 || Interface == 4)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
  else
  {
    return USB_UNSUPPORT;
  }
#elif USB_WORK_MODE_HAS_HOST_CDC_ECM
  if (Interface == 0)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 1)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
  else
  {
    return USB_UNSUPPORT;
  }
#elif USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
  /* Mode 9: IF0/IF1 = NCM (comm alt0, data alt0/1), IF2/IF3 = ACM (alt0) */
  if (Interface == 0 || Interface == 2 || Interface == 3)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 1)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
  else
  {
    return USB_UNSUPPORT;
  }
#elif USB_WORK_MODE_BRIDGE_NCM
  /* Mode 8: IF0 = NCM comm (alt 0 only), IF1 = NCM data (alt 0/1) */
  if (Interface == 0)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface == 1)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
  else
  {
    return USB_UNSUPPORT;
  }
#else
#ifdef ENABLE_UAC
  /* Interface layout:
   *   IF0: CDC Comm              — alt 0 only
   *   IF1: CDC Data              — alt 0 only
   *   IF2: AudioControl          — alt 0 only
   *   IF3: AS IN  (EP4 ISO IN)   — alt 0+1
  *   IF4: AS OUT (EP2 ISO OUT)  — alt 0+1 */
  if (Interface <= 2)
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
  else if (Interface <= 4)
  {
    if (AlternateSetting > 1)
      return USB_UNSUPPORT;
  }
#if USB_WORK_MODE_HOST_UAC_MIDI
  else if (Interface == 5)          /* IF5 MIDI-Streaming: alt 0 only */
  {
    if (AlternateSetting > 0)
      return USB_UNSUPPORT;
  }
#endif
  else
  {
    return USB_UNSUPPORT;
  }
#else
  if (Interface > 1 || AlternateSetting > 0)
  {
    return USB_UNSUPPORT;
  }
#endif
#endif

  return USB_SUCCESS;
}

/*********************************************************************
 * @fn      USB_CDC_GetLineCoding.
 *
 * @brief   send the linecoding structure to the PC host.
 *
 * @param   Length
 *
 * @return  Inecoding structure base address.
 */
uint8_t *USB_CDC_GetLineCoding( uint16_t Length )
{
    if( Length == 0 )
    {
        pInformation->Ctrl_Info.Usb_wLength = 7;
        return( NULL );
    }
    return (uint8_t *)&Uart.Com_Cfg[ 0 ];
}

/*********************************************************************
 * @fn      USB_CDC_SetLineCoding.
 *
 * @brief   Set the linecoding structure fields.
 *
 * @param   Length
 *
 * @return  Inecoding structure base address.
 */
uint8_t *USB_CDC_SetLineCoding( uint16_t Length )
{
    if( Length == 0 )
    {
        pInformation->Ctrl_Info.Usb_wLength = 7;
        return( NULL );
    }
    return(uint8_t *)&Uart.Com_Cfg[ 0 ];
}


/* UAC 1.0 sampling frequency buffer used for GET_CUR / SET_CUR responses.
 * Value = 16000 Hz in 24-bit little-endian (UAC format).
 * Both GET and SET share this buffer: SET overwrites it (value is ignored). */
static uint8_t uac_sam_freq[3] = { 0x40, 0x3E, 0x00 };  /* 0x003E40 = 16000 */

/* CopyRoutine for UAC sampling-frequency class requests (GET and SET). */
static uint8_t *UAC_GetSamFreq(uint16_t Length)
{
    if (Length == 0) {
        /* First call: report available data length. */
        pInformation->Ctrl_Info.Usb_wLength = sizeof(uac_sam_freq);
        return NULL;
    }
    return uac_sam_freq;
}

#if USB_WORK_MODE_COMPILES_HOST_CDC_ECM
static uint8_t *USBD_CDC_ECM_GetStat(uint16_t Length)
{
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = sizeof(USBD_CDC_ECM_Stat);
    return NULL;
  }
  return USBD_CDC_ECM_Stat;
}

static uint8_t *USBD_CDC_ECM_SetCtrl(uint16_t Length)
{
  if (Length == 0)
  {
    uint16_t requested = pInformation->USBwLength;
    if (requested > sizeof(USBD_CDC_ECM_CtrlBuf))
    {
      requested = sizeof(USBD_CDC_ECM_CtrlBuf);
    }
    pInformation->Ctrl_Info.Usb_wLength = requested;
    return NULL;
  }
  return USBD_CDC_ECM_CtrlBuf;
}
#endif

#if USB_WORK_MODE_COMPILES_HOST_CDC_NCM
static uint8_t *USBD_CDC_NCM_GetNtbInputSize(uint16_t Length)
{
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = sizeof(USBD_CDC_NCM_NtbInSize);
    return NULL;
  }
  return USBD_CDC_NCM_NtbInSize;
}

static uint8_t *USBD_CDC_NCM_GetNtbParams(uint16_t Length)
{
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = sizeof(USBD_CDC_NCM_NtbParams);
    return NULL;
  }
  return USBD_CDC_NCM_NtbParams;
}

static uint8_t *USBD_CDC_NCM_SetNtbInputSize(uint16_t Length)
{
  if (Length == 0)
  {
    uint16_t requested = pInformation->USBwLength;
    if (requested > sizeof(USBD_CDC_NCM_CtrlBuf))
    {
      requested = sizeof(USBD_CDC_NCM_CtrlBuf);
    }
    pInformation->Ctrl_Info.Usb_wLength = requested;
    return NULL;
  }
  /* Accept but don't actually change our NTB size — fixed at NCM_NTB_MAX_SIZE. */
  return USBD_CDC_NCM_CtrlBuf;
}

static uint8_t *USBD_CDC_NCM_GetNetAddress(uint16_t Length)
{
  /* Same address the iMACAddress string descriptor reports: both come from
   * MacUid_Get(MAC_ROLE_HOST_NIC), so they cannot drift apart.  The host
   * adopts it as its interface MAC; the firmware keeps sending frames with
   * MAC_ROLE_HOST_PEER as the source. */
  const uint8_t *mac = MAC_HOST_NIC;
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = MAC_ADDR_LEN;
    return NULL;
  }
  return (uint8_t *)mac;
}

static uint8_t *USBD_CDC_NCM_GetNtbFormat(uint16_t Length)
{
  static const uint8_t ntb_format[2] = { 0x00, 0x00 };  /* NTB-16 only */
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = sizeof(ntb_format);
    return NULL;
  }
  return (uint8_t *)ntb_format;
}

static uint8_t *USBD_CDC_NCM_GetCrcMode(uint16_t Length)
{
  static const uint8_t crc_mode[2] = { 0x00, 0x00 };    /* no CRC */
  if (Length == 0)
  {
    pInformation->Ctrl_Info.Usb_wLength = sizeof(crc_mode);
    return NULL;
  }
  return (uint8_t *)crc_mode;
}

static uint8_t *USBD_CDC_NCM_GetMaxDatagram(uint16_t Length)
{
  static uint8_t max_dg[2];
  if (Length == 0)
  {
    /* wMaxDatagramSize: single datagram per NTB in Phase 1. */
    uint16_t val = NCM_NTB_MAX_SIZE - NCM_NTB_HEADER_SIZE - 8 - 4;
    max_dg[0] = (uint8_t)(val >> 0);
    max_dg[1] = (uint8_t)(val >> 8);
    pInformation->Ctrl_Info.Usb_wLength = sizeof(max_dg);
    return NULL;
  }
  return max_dg;
}
#endif

/*********************************************************************
 * @fn      USBD_Data_Setup
 *
 * @brief    handle the data class specific requests
 *
 * @param    Request Nb.
 *
 * @return   USB_UNSUPPORT or USB_SUCCESS.
 */
RESULT USBD_Data_Setup(uint8_t RequestNo)
{
  uint32_t Request_No = pInformation->USBbRequest;
  uint8_t *(*CopyRoutine)(uint16_t);
  CopyRoutine = NULL;
  if (Type_Recipient == (STANDARD_REQUEST | INTERFACE_RECIPIENT))
  {
    return USB_UNSUPPORT;
  }
  else if (Type_Recipient == (CLASS_REQUEST | INTERFACE_RECIPIENT))
  {
#if USB_WORK_MODE_COMPILES_HOST_CDC_ECM
  if (USB_ModeConfig_ActiveModeHasHostCdcEcm() &&
    (Request_No == USBD_CDC_ECM_REQ_GET_STATISTIC || Request_No == USBD_CDC_ECM_REQ_GET_PM_PATTERN))
    {
      CopyRoutine = &USBD_CDC_ECM_GetStat;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcEcm() &&
         (Request_No == USBD_CDC_ECM_REQ_SET_MC_FILTERS || Request_No == USBD_CDC_ECM_REQ_SET_PM_PATTERN))
    {
      CopyRoutine = &USBD_CDC_ECM_SetCtrl;
    }
    else
#endif
#if USB_WORK_MODE_COMPILES_HOST_CDC_NCM
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_NTB_PARAMS)
    {
      CopyRoutine = &USBD_CDC_NCM_GetNtbParams;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_NET_ADDRESS)
    {
      CopyRoutine = &USBD_CDC_NCM_GetNetAddress;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_NTB_FORMAT)
    {
      CopyRoutine = &USBD_CDC_NCM_GetNtbFormat;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_NTB_INPUT_SIZE)
    {
      CopyRoutine = &USBD_CDC_NCM_GetNtbInputSize;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_MAX_DATAGRAM)
    {
      CopyRoutine = &USBD_CDC_NCM_GetMaxDatagram;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_GET_CRC_MODE)
    {
      CopyRoutine = &USBD_CDC_NCM_GetCrcMode;
    }
    else if (USB_ModeConfig_ActiveModeHasHostCdcNcm() &&
        Request_No == USBD_CDC_NCM_REQ_SET_NTB_INPUT_SIZE)
    {
      CopyRoutine = &USBD_CDC_NCM_SetNtbInputSize;
    }
    else
#endif
    /* CDC-ACM line coding.  Must be served whenever this mode exposes an ACM
     * function, including combined ACM+ECM (mode 6/7) and any ACM+NCM
     * combination: the host ACM driver sends SET/GET_LINE_CODING on open and
     * STALLs the control pipe if they are refused.  Only modes that have no
     * ACM at all (pure ECM/NCM bridge) reject these requests. */
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() ||
        (!USB_ModeConfig_ActiveModeHasHostCdcEcm() &&
         !USB_ModeConfig_ActiveModeHasHostCdcNcm()))
    {
    if (Request_No == CDC_GET_LINE_CODING)
    {
      CopyRoutine = &USB_CDC_GetLineCoding;
    }
    else if (Request_No == CDC_SET_LINE_CODING)
    {
      CopyRoutine = &USB_CDC_SetLineCoding;
    }
    else
    {
      return USB_UNSUPPORT;
    }
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
#ifdef ENABLE_UAC
  /* UAC 1.0 class-to-endpoint requests: GET_CUR/SET_CUR for sampling frequency.
   * bRequestType recipient bits = 0x02 (endpoint), type bits = 0x20 (class).
   * Windows usbaudio.sys sends these after SET_INTERFACE(alt=1) to confirm the
   * active sampling rate.  Respond with the fixed 16 kHz value. */
  else if (Type_Recipient == (CLASS_REQUEST | ENDPOINT_RECIPIENT))
  {
    uint8_t endpoint = pInformation->USBwIndex0;
    uint8_t control = pInformation->USBwValue1;
    if (USB_ModeConfig_ActiveModeHasHostUac() &&
      (control == 0x01) &&
        (endpoint == UAC_USBD_EP_IN_ADDR || endpoint == UAC_USBD_EP_OUT_ADDR))
    {
      CopyRoutine = &UAC_GetSamFreq;
    }
    else
    {
      return USB_UNSUPPORT;
    }
  }
#endif
  if (CopyRoutine)
  {
    pInformation->Ctrl_Info.CopyData = CopyRoutine;
    pInformation->Ctrl_Info.Usb_wOffset = 0;
    (*CopyRoutine)( 0 );
  }
  else
  {
    return( USB_UNSUPPORT );
  }
  return USB_SUCCESS;
}

/*******************************************************************************
 * @fn      USBD_NoData_Setup.
 *
 * @brief   handle the no data class specific requests.
 *
 * @param   Request Nb.
 *
 * @return  USB_UNSUPPORT or USB_SUCCESS.
 */
RESULT USBD_NoData_Setup(uint8_t RequestNo)      
{
  uint32_t Request_No = pInformation->USBbRequest;

  if (Type_Recipient == (CLASS_REQUEST | INTERFACE_RECIPIENT))
  {
#if USB_WORK_MODE_COMPILES_HOST_CDC_ECM
    if (USB_ModeConfig_ActiveModeHasHostCdcEcm() && Request_No == USBD_CDC_ECM_REQ_SET_PACKET)
    {
      USBD_CDC_ECM_PacketFilter = pInformation->USBwValue;
      return USB_SUCCESS;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcEcm() && !USB_ModeConfig_ActiveModeHasHostCdcAcm()
        && !USB_ModeConfig_ActiveModeHasHostCdcNcm())
    {
      return USB_UNSUPPORT;
    }
#endif
#if USB_WORK_MODE_COMPILES_HOST_CDC_NCM
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && Request_No == USBD_CDC_NCM_REQ_SET_PACKET_FILTER)
    {
      USBD_CDC_NCM_PacketFilter = pInformation->USBwValue;
      return USB_SUCCESS;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && Request_No == USBD_CDC_NCM_REQ_SET_NET_ADDRESS)
    {
      /* Accepted and ignored: the device keeps its descriptor MAC. */
      return USB_SUCCESS;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && Request_No == USBD_CDC_NCM_REQ_SET_NTB_FORMAT)
    {
      /* We only support 16-bit NTB format (wValue == 0). Reject 32-bit. */
      if (pInformation->USBwValue == 0)
      {
        return USB_SUCCESS;
      }
      return USB_UNSUPPORT;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && Request_No == USBD_CDC_NCM_REQ_SET_MAX_DATAGRAM)
    {
      return USB_SUCCESS;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && Request_No == USBD_CDC_NCM_REQ_SET_CRC_MODE)
    {
      /* No CRC support; only the "no CRC" setting is acceptable. */
      if (pInformation->USBwValue == 0)
      {
        return USB_SUCCESS;
      }
      return USB_UNSUPPORT;
    }
    if (USB_ModeConfig_ActiveModeHasHostCdcNcm() && !USB_ModeConfig_ActiveModeHasHostCdcAcm()
        && !USB_ModeConfig_ActiveModeHasHostCdcEcm())
    {
      return USB_UNSUPPORT;
    }
#endif
    /* CDC-ACM control signals */
    if (Request_No == CDC_SET_LINE_CTLSTE)
    {
      return USB_SUCCESS;
    }
    if (Request_No == CDC_SEND_BREAK)
    {
      return USB_SUCCESS;
    }
    return USB_UNSUPPORT;
  }             
  return USB_SUCCESS;
}
