#include "ch32v20x_usbfs_device.h"
#include "usbd_composite_km.h"
#include "UART.h"
#include "usb_lib.h"
#include "usb_desc.h"
#include "usb_prop.h"
#include "usb_pwr.h"
#include "peripheral.h"
#include "include/keyboard_handler.h"
#include "include/mouse_handler.h"
#include "sd_switch.h"
#include "CH32_TEMP.h"
#include "km_ring.h"
#include "Version_selection.h"
#include "include/usb_mode_config.h"
#include "include/ble_name_config.h"
#include "include/ecm_ip_config.h"
#include "include/ecm_bridge.h"
#include "include/acm_bridge.h"
#include "include/flash_isp_debug.h"
#include "include/fw_debug.h"
#include "include/ncm_bridge.h"
#include "ota.h"
/* 0x33/0x11, 0x33/0x12, 0x33/0x16 and 0x33/0x17 diagnostics call
 * BLE_Eth_GetDebugStats / BLE_Eth_GetConnSnapshot / BLE_Eth_GetTxTimingStats /
 * BLE_Eth_GetTxTimingHist. Without this include those were implicit
 * declarations: the MRS GCC treats them as warnings so the build passed and
 * linking succeeded (BRIDGE_TUNNEL keeps the symbols alive), but any GCC
 * new enough to make implicit declarations an error breaks the build. The
 * header stubs the API out itself when the tunnel is disabled. */
#include "include/ble_eth_protocol.h"

#if USB_WORK_MODE_COMPILES_BRIDGE_ACM || USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_HOST_CDC_ACM
/* External function from usb_endp.c - validates CH9329 command frames */
extern uint8_t USBD_IsCh9329ModeCommandFrame(const uint8_t *buf, uint16_t len);
#endif

/* External variable from ch32v20x_usbfs_device.c - needs to be reset after STOP mode wakeup */
extern volatile uint8_t USBFS_DevSleepStatus;

/* Save/restore the WCH global interrupt enable bit (CSR 0x800 bit 3) around
 * short ring-buffer bookkeeping critical sections. */
static inline uint32_t km_ring_irq_save(void)
{
    uint32_t csr;
    __asm volatile ("csrr %0, 0x800" : "=r"(csr));
    __disable_irq();
    return (csr >> 3) & 0x1u;
}

static inline void km_ring_irq_restore(uint32_t state)
{
    if (state) {
        __enable_irq();
    }
}
/*******************************************************************************/
/* Global Variable Definition */

/*********************************************************************
 * @fn      USB_Sleep_Wakeup_CFG
 *
 * @brief   Configure USB wake up mode
 *
 * @return  none
 */
void USB_Sleep_Wakeup_CFG( void )
{
    EXTI_InitTypeDef EXTI_InitStructure = { 0 };

    EXTI_InitStructure.EXTI_Line = EXTI_Line20;
    EXTI_InitStructure.EXTI_Mode = EXTI_Mode_Event;
    EXTI_InitStructure.EXTI_Trigger = EXTI_Trigger_Rising;
    EXTI_InitStructure.EXTI_LineCmd = ENABLE;
    EXTI_Init( &EXTI_InitStructure );
}

/*********************************************************************
 * @fn      MCU_Sleep_Wakeup_Operate
 *
 * @brief   Perform sleep operation
 *
 * @return  none
 */
void MCU_Sleep_Wakeup_Operate( void )
{
    __disable_irq();
    EXTI_ClearFlag( EXTI_Line12 | EXTI_Line13 | EXTI_Line14 | EXTI_Line15 );
    EXTI_ClearFlag( EXTI_Line4 | EXTI_Line5 | EXTI_Line6 | EXTI_Line7 );

    PWR_EnterSTOPMode(PWR_Regulator_LowPower,PWR_STOPEntry_WFE);
    SystemInit();
    SystemCoreClockUpdate();
    USBFS_RCC_Init();

    /* Fully re-initialize USBFS (all registers lost during STOP mode) */
    USBFS_Device_Init(ENABLE);

    /* Reset sleep status to prevent immediate re-entry into STOP mode.
     * Without this, USBFS_DevSleepStatus remains 0x03 after wakeup,
     * causing the next SUSPEND interrupt to trigger STOP mode again,
     * leading to enumeration failures. */
    USBFS_DevSleepStatus = 0;

    if( EXTI_GetFlagStatus( EXTI_Line12 | EXTI_Line13 | EXTI_Line14 | EXTI_Line15 ) != RESET  )
    {
        EXTI_ClearFlag( EXTI_Line12 | EXTI_Line13 | EXTI_Line14 | EXTI_Line15 );
        USBFS_Send_Resume( );
    }
    else if( EXTI_GetFlagStatus( EXTI_Line4 | EXTI_Line5 | EXTI_Line6 | EXTI_Line7 ) != RESET )
    {
        EXTI_ClearFlag( EXTI_Line4 | EXTI_Line5 | EXTI_Line6 | EXTI_Line7 );
        USBFS_Send_Resume( );
    }
    __enable_irq( );
}

 extern uint8_t sd_card_channel_state; 

/* CH9329_SendResponse enqueues the response packet instead of sending directly.
 * Peripheral_SetBleCh9329Response selects the path: USB EP3 queue (default),
 * FFF1 notification, or dropped (HID reports over BLE). */
void CH9329_SendResponse(uint8_t addr, uint8_t cmd_code, uint8_t* pdata,
                         uint8_t len, uint8_t resp_mode)
{
    uint8_t packet[64];
    uint8_t index = 0;

    /* Debug output removed - was causing latency in hot path */
    /* PRINT("CH9329_SendResponse: cmd=0x%02X, len=%d, ble_resp=%d\n", cmd_code, len, Peripheral_GetBleCh9329Response()); */

    if (len > 58) len = 58; // max 58 bytes payload (64 - 6 header+checksum)
    packet[index++] = 0x57; // FRAME_HEAD1
    packet[index++] = 0xAB; // FRAME_HEAD2
    packet[index++] = addr;
    packet[index++] = cmd_code | (resp_mode ? 0x80 : 0xC0);
    packet[index++] = len;

    if (pdata && len > 0) {
        memcpy(&packet[index], pdata, len);
        index += len;
    }

    uint8_t checksum = 0;
    for (uint8_t i = 0; i < index; i++) checksum += packet[i];
    packet[index++] = checksum;

#ifdef ENABLE_BLE
    /* BLE-originated commands answer over BLE; HID reports are answered
     * nowhere because the ACK stream would crowd out the inbound writes. */
    {
        uint8_t ble_resp_mode = Peripheral_GetBleCh9329Response();
        if (ble_resp_mode == BLE_CH9329_RESP_NONE)
        {
            return;
        }
        if (ble_resp_mode == BLE_CH9329_RESP_BLE)
        {
            app_usb_notify(packet, index);
            return;
        }
    }
#endif

    /* CH9329-over-ECM: capture the reply for the TCP wrapper instead of
     * pushing it onto resp_queue (which may contain stale entries from
     * other consumers, shifting replies by a command). */
    if (g_ecm_bridge_processing_ch9329) {
        if (index <= sizeof(g_ecm_ch9329_resp_buf)) {
            memcpy(g_ecm_ch9329_resp_buf, packet, index);
            g_ecm_ch9329_resp_len = index;
        }
        return;
    }

    Queue_Push_Response(packet, index);
}
//      Dedicated "Get Info" Command Response
void CH9329_Cmd_GetInfo_Reply(uint8_t addr)
{
    uint8_t data[8] = {0};

    /* Protocol requires a fixed 8-byte payload */

    /* Hardware selector: mirrors the board version (1 = KVM-GO,
     * 2 = MiniKVM, 3 = KeyMod). */
    data[0] = version;
    /* Device connection / enumeration status
     * USBFS_Connect is set on SET_CONFIGURATION and cleared on BUS_RESET.
     * The reported byte additionally treats a bus that stays suspended as
     * "gone" (unplug/power-off/sleep), with a short debounce. */
    if (USBFS_TargetIsOnline()) {
        data[1] = 0x01;   // Connected (enumerated and bus alive)
    } else {
        data[1] = 0x00;   // Not connected
    }
    data[2] = Keyboard_GetLEDStatus() & 0x07; // bit2-bit0: LED status
    data[3] = FIRMWARE_VERSION; // Firmware version
    data[4] = CH9329_CAP_MOUSE_EXT; // Capability bitmap: bit0 = mouse Button4/5 + AC Pan extension
    data[5] = 0x00; // Reserved
    data[6] = 0x00; // Reserved
    data[7] = 0x00; // Reserved
    CH9329_SendResponse(addr, CMD_GET_INFO , data, 8, 1);
}

static void CH9329_Cmd_USBWorkMode(uint8_t addr, uint8_t cmd_code, uint8_t *pdata, uint8_t data_len)
{
    uint8_t response[12];
    uint16_t flags;
    uint32_t capability_mask;
    uint8_t status = STATUS_SUCCESS;

    if (data_len > 0) {
        switch (pdata[0]) {
        case 0x00:
            break;
        case 0x01:
            if (data_len < 2) {
                status = STATUS_ERR_PARAM;
            }
            else {
                uint16_t requested_flags = 0;
                if (data_len >= 4) {
                    requested_flags = (uint16_t)pdata[2] | ((uint16_t)pdata[3] << 8);
                }
                if (!USB_ModeConfig_Write(pdata[1], requested_flags)) {
                    status = STATUS_ERR_PARAM;
                }
            }
            break;
        case 0x02:
            if (!USB_ModeConfig_Clear()) {
                status = STATUS_ERR_FRAME;
            }
            break;
        case 0x03:
            CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
            USB_ModeConfig_Reboot();
            return;
        default:
            status = STATUS_ERR_PARAM;
            break;
        }
    }

    flags = USB_ModeConfig_GetFlags();
    capability_mask = USB_ModeConfig_GetCapabilityMask();
    response[0] = status;
    response[1] = USB_ModeConfig_GetCompiledMode();
    response[2] = USB_ModeConfig_GetActiveMode();
    response[3] = USB_ModeConfig_GetStoredMode();
    response[4] = USB_ModeConfig_GetStatus();
    response[5] = (uint8_t)flags;
    response[6] = (uint8_t)(flags >> 8);
    response[7] = (uint8_t)capability_mask;
    response[8] = (uint8_t)(capability_mask >> 8);
    response[9] = (uint8_t)(capability_mask >> 16);
    response[10] = (uint8_t)(capability_mask >> 24);
    response[11] = 0;
    CH9329_SendResponse(addr, cmd_code, response, sizeof(response), 1);
}


// -------------------- CH9329 Command Dispatcher --------------------
/*********************************************************************
 * @fn      CH9329_DispatchCommand
 *
 * @brief   Dispatch and handle CH9329 commands
 *
 * @param   addr - Device address
 * @param   cmd_code - Command code
 * @param   pdata - Pointer to command data
 * @param   data_len - Length of command data
 *
 * @return  none
 */
void CH9329_DispatchCommand(uint8_t addr, uint8_t cmd_code, uint8_t* pdata, uint8_t data_len)
{
    switch (cmd_code)
    {   
        //cmd=01,Obtain information such as chip version
        case CMD_GET_INFO:
            CH9329_Cmd_GetInfo_Reply(addr);
            break;
        //cmd=02,Send USB keyboard regular data
        case CMD_SEND_KB_GENERAL_DATA:
        {
            uint8_t st;
            if (data_len != 8) {
                st = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
            } else {
                Keyboard_HandleData(addr, cmd_code, pdata, data_len);
                st = STATUS_SUCCESS;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 1);
            }
        }
        break;
        //cmd=03,Send USB media keyboard data
        case CMD_SEND_KB_MEDIA_DATA:
        {
            uint8_t st;
            if (data_len < 2) {
                st = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
            } else {
                Keyboard_HandleMediaData(addr, cmd_code, pdata, data_len);
                st = STATUS_SUCCESS;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 1);
            }
        }
        break;
        //cmd=04,Send USB absolute mouse data
        case CMD_SEND_MS_ABS_DATA:
        {
            uint8_t st;
            if (data_len < 7) {
                st = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
            } else {
                Mouse_HandleAbsoluteData(addr, cmd_code, pdata, data_len);
                st = STATUS_SUCCESS;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 1);
            }
        }
        break;
        //cmd=05,Send USB relative mouse data
        case CMD_SEND_MS_REL_DATA:
        {
            uint8_t st;
            if (data_len < 5) {
                st = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
            } else {
                Mouse_HandleRelativeData(addr, cmd_code, pdata, data_len);
                st = STATUS_SUCCESS;
                CH9329_SendResponse(addr, cmd_code, &st, 1, 1);
            }
        }
        break;
        //cmd=17,Switch and return SD card status
        case CMD_SD_SWITCH:
            SD_USB_Switch(addr, cmd_code, pdata, data_len);
            break;
        //cmd=18,Return temperture
        case CMD_DS18B20_GET_TEMP:
            // Always pass length = 5 to DS18B20 command handler
            Temp_Command(addr, cmd_code, pdata, 5);
            break;
        case CMD_USB_WORK_MODE:
            CH9329_Cmd_USBWorkMode(addr, cmd_code, pdata, data_len);
            break;
        //cmd=22,BLE security control (pairing window / bond management)
        case CMD_BLE_SECURITY:
#ifdef ENABLE_BLE
            Peripheral_SecurityCommand(addr, cmd_code, pdata, data_len);
#else
        {
            uint8_t err = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &err, 1, 0);
        }
#endif
            break;
        //cmd=0x19,BLE advertising parameter control (get/set channel map)
        case CMD_BLE_ADV_PARAM:
#ifdef ENABLE_BLE
            Peripheral_BleAdvParamCommand(addr, cmd_code, pdata, data_len);
#else
        {
            uint8_t err = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &err, 1, 0);
        }
#endif
            break;
        //cmd=0x23,BLE name configuration (set name / reset to factory)
        case CMD_BLE_SET_NAME:
#if (ENABLE_BLE_NAME_CONFIG == 1)
            {
                uint8_t status = STATUS_SUCCESS;
                char name[21] = {0};

#ifdef ENABLE_BLE
                /* A shared device must not be renamed by the guest. */
                if (!Peripheral_AuthorityAllowed()) {
                    status = STATUS_ERR_DENIED;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
                }
#endif

                /* Debug output removed - was causing latency in command path */
                /* PRINT("CMD_BLE_SET_NAME reached! data_len=%d\n", data_len); */

                if (data_len == 0 || pdata[0] == 0x00) {
                    // Empty payload or 0x00 is not allowed for setting name
                    status = STATUS_ERR_PARAM;
                }
                else {  // Set new name
                    // Safely copy name (max 20 bytes + null terminator)
                    uint8_t copy_len = (data_len > 20) ? 20 : data_len;
                    memcpy(name, pdata, copy_len);
                    name[copy_len] = '\0';  // Ensure null termination

                    // Perform Flash write BEFORE sending response
                    BLE_NameConfig_Status_t set_status = BLE_NameConfig_Set(name);
                    switch (set_status) {
                        case BLE_NAME_OK:
                            status = STATUS_SUCCESS;
                            break;
                        case BLE_NAME_ERR_NULL_NAME:
                        case BLE_NAME_ERR_INVALID_LENGTH:
                            status = STATUS_ERR_PARAM;
                            break;
                        case BLE_NAME_ERR_FLASH_ERASE:
                            status = STATUS_ERR_FLASH_ERASE;
                            break;
                        case BLE_NAME_ERR_FLASH_PROGRAM:
                            status = STATUS_ERR_FLASH_PROGRAM;
                            break;
                        case BLE_NAME_ERR_FLASH_VERIFY:
                            status = STATUS_ERR_FLASH_VERIFY;
                            break;
                    }
                }

                // Send response AFTER Flash operation with appropriate error code
                // Use resp_mode=1 (0x80) for success, resp_mode=0 (0xC0) for error
                uint8_t resp_mode = (status == STATUS_SUCCESS) ? 1 : 0;
                CH9329_SendResponse(addr, cmd_code, &status, 1, resp_mode);

                // Update advertising data and reboot if name changed successfully
                if (status == STATUS_SUCCESS) {
                    Peripheral_UpdateBLEAdvertisingData();
                    // Give BLE stack time to notify, then reboot
                    Peripheral_ScheduleSystemReset(500);
                }
            }
#else
        {
            uint8_t err = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &err, 1, 0);
        }
#endif
            break;
        case CMD_SYSTEM_RESET:
            {
                uint8_t status = STATUS_SUCCESS;

#ifdef ENABLE_BLE
                /* Payload 0x00 resets the BLE name, and a guest must not be
                 * able to reboot or rename the shared device. */
                if (!Peripheral_AuthorityAllowed()) {
                    status = STATUS_ERR_DENIED;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
                }
#endif

#ifdef ENABLE_BLE
                // Check if payload contains 0x00 (reset to default name)
                if (data_len > 0 && pdata[0] == 0x00) {
                    // Reset BLE name to factory default BEFORE sending response
                    BLE_NameConfig_Status_t reset_status = BLE_NameConfig_Reset();
                    if (reset_status == BLE_NAME_OK) {
                        status = STATUS_SUCCESS;
                        Peripheral_UpdateBLEAdvertisingData();
                    } else {
                        status = STATUS_ERR_FLASH_ERASE;
                    }
                }
#endif

                // Send response AFTER Flash operation with appropriate error code
                uint8_t resp_mode = (status == STATUS_SUCCESS) ? 1 : 0;
                CH9329_SendResponse(addr, cmd_code, &status, 1, resp_mode);
#ifdef ENABLE_BLE
                // Schedule reset after 500ms to allow BLE notification to be sent
                Peripheral_ScheduleSystemReset(500);
#else
                // No BLE, reset immediately
                NVIC_SystemReset();
#endif
            }
            break;

        // Prepare for ISP mode entry (Phase 2 - uses control board)
        case CMD_ENTER_ISP_MODE:
        {
            uint8_t status = STATUS_SUCCESS;

#if FIRMWARE_DEBUG
            printf("\r\n=== CMD_ENTER_ISP_MODE received ===\r\n");
            printf("Preparing for ISP mode entry...\r\n");
            printf("Host should now use control board to enter ISP mode:\r\n");
            printf("  python3 tools/ctrl_board.py isp on\r\n");
#endif

            // Send success response
            CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
        }
        break;

        // ISP bootloader entry investigation (Phase 1 diagnostics)
        case CMD_ISP_DEBUG:
        {
            uint8_t status = STATUS_SUCCESS;
            uint8_t sub_cmd = (data_len > 0) ? pdata[0] : 0x00;

#if FIRMWARE_DEBUG
            printf("\r\n=== CMD_ISP_DEBUG received (sub_cmd=0x%02X) ===\r\n", sub_cmd);
#endif

            switch (sub_cmd) {
#if FIRMWARE_DEBUG
                /* Phase-1 ISP flash diagnostics: development builds only */
                case 0x00:  // Run Phase 1 diagnostics (safe, no reset)
                    printf("Running Phase 1 diagnostics...\r\n");
                    FLASH_RunPhase1Diagnostics();
                    break;

                case 0x01:  // Enter bootloader (DANGEROUS - will reset if successful)
                    printf("WARNING: Attempting to enter bootloader...\r\n");
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
                    Delay_Ms(100);  // Wait for response to be sent
                    FLASH_EnterBootloader();
                    // Should not reach here if successful
                    status = STATUS_ERR_FRAME;  // If we get here, it failed
                    break;

                case 0x02:  // Dump FLASH registers only
                    FLASH_DumpRegisters();
                    break;

                case 0x03:  // Test MODE bit only
                    FLASH_TestModeBit();
                    break;

                case 0x04:  // Scan for BOOT_MODEKEYR
                    FLASH_ScanForBootModeRegister();
                    break;
#endif /* FIRMWARE_DEBUG */

                case 0x10:  // NCM host-side diagnostics (memory readout, no printf)
                {
                    uint8_t diag[64];
                    uint16_t diag_len = NCM_Bridge_GetHostDiagnostics(diag, sizeof(diag));

                    if (diag_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, diag, (uint8_t)diag_len, 1);
                    }
                }
                break;

                case 0x11:  // BLE-Eth tunnel debug stats (28 bytes, fits 58B limit)
                {
                    uint8_t dbg[58];
                    uint16_t dbg_len = 0;
                    BLE_Eth_GetDebugStats(dbg, sizeof(dbg), &dbg_len);

                    if (dbg_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, dbg, (uint8_t)dbg_len, 1);
                    }
                }
                break;

                case 0x12:  // BLE-Eth conn-slot snapshot (2 slots x 16B = 32B;
                            // buffer sized for 8 in case MAX_CONNECTIONS grows)
                {
                    uint8_t snap[128];
                    uint16_t snap_len = 0;
                    BLE_Eth_GetConnSnapshot(snap, sizeof(snap), &snap_len);

                    if (snap_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, snap, (uint8_t)snap_len, 1);
                    }
                }
                break;

                case 0x13:  // NCM bridge/target-RX diagnostics (39 bytes)
                {
                    uint8_t bdiag[64];
                    uint16_t bdiag_len = NCM_Bridge_GetBridgeDiagnostics(bdiag, sizeof(bdiag));

                    if (bdiag_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, bdiag, (uint8_t)bdiag_len, 1);
                    }
                }
                break;

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
                case 0x14:  // Read captive-portal DNS hijack config
                {
                    uint8_t pconf[6];
                    ECM_IPConfig_GetPortal(&pconf[0], &pconf[1], &pconf[2]);
                    CH9329_SendResponse(addr, cmd_code, pconf, 6, 1);
                }
                break;

                case 0x15:  // Write captive-portal DNS hijack config
                {
                    // payload: [enabled, mode, ip0, ip1, ip2, ip3]
                    if (data_len < 7) {  // 1 byte sub_cmd + 6 bytes data
                        status = STATUS_ERR_PARAM;
                    } else if (ECM_IPConfig_SetPortal(pdata[1], pdata[2],
                                                      &pdata[3]) != ECM_IP_CONFIG_OK) {
                        status = STATUS_ERR_PARAM;
                    }
                }
                break;
#endif

                case 0x16:  // BLE-Eth TX timing snapshot (32 bytes)
                {
                    uint8_t tstats[58];
                    uint16_t tstats_len = 0;
                    BLE_Eth_GetTxTimingStats(tstats, sizeof(tstats), &tstats_len);

                    if (tstats_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, tstats, (uint8_t)tstats_len, 1);
                    }
                }
                break;

                case 0x17:  // BLE-Eth TX timing histograms (38 bytes)
                {
                    uint8_t thist[58];
                    uint16_t thist_len = 0;
                    BLE_Eth_GetTxTimingHist(thist, sizeof(thist), &thist_len);

                    if (thist_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, thist, (uint8_t)thist_len, 1);
                    }
                }
                break;

                case 0x18:  // Reset BLE-Eth TX timing counters
                    BLE_Eth_ResetTxTimingStats();
                    break;

                case 0x19:  // TCP window advertised to the target (32 bytes)
                {
                    uint8_t wstats[58];
                    uint16_t wstats_len = 0;
                    BLE_Eth_GetTcpWindowStats(wstats, sizeof(wstats), &wstats_len);

                    if (wstats_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, wstats, (uint8_t)wstats_len, 1);
                    }
                }
                break;

                case 0x1A:  // Upload-direction counters (6 bytes)
                {
                    uint8_t ustats[8];
                    uint16_t ustats_len = 0;
                    BLE_Eth_GetUplinkStats(ustats, sizeof(ustats), &ustats_len);

                    if (ustats_len == 0) {
                        uint8_t err = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &err, 1, 1);
                    } else {
                        CH9329_SendResponse(addr, cmd_code, ustats, (uint8_t)ustats_len, 1);
                    }
                }
                break;

                default:
#if FIRMWARE_DEBUG
                    printf("Unknown ISP_DEBUG sub_cmd: 0x%02X\r\n", sub_cmd);
#endif
                    status = STATUS_ERR_PARAM;
                    break;
            }

            // Send response (except for the sub-commands that already sent
            // their own diagnostic payload)
            if (
#if FIRMWARE_DEBUG
                sub_cmd != 0x01 &&
#endif
                sub_cmd != 0x10 && sub_cmd != 0x13 &&
                sub_cmd != 0x14 && sub_cmd != 0x16 && sub_cmd != 0x17 &&
                sub_cmd != 0x19 && sub_cmd != 0x1A) {
                CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
            }
        }
        break;

        //cmd=08,Get parameter configuration(Only used for matching with ch9329)
        case CMD_GET_PARA_CFG:
        {
            uint8_t response[] = {
                0x80, 0x80, 0x00, 0x00, 0x01, 0xC2, 
                0x00, 0x08, 0x00, 0x00, 0x03, 0x86, 
                0x1A, 0x29, 0xE1, 0x00, 0x00, 0x00, 
                0x01, 0x00, 0x0D, 0x00, 0x00, 0x00, 
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00
            };

            // Send parameter configuration response
            CH9329_SendResponse(addr, cmd_code, response, sizeof(response), 1);
        }
        break;

        // ECM IP configuration commands (0x26/0x27)
        case CMD_SET_ECM_IP_CONFIG:
        {
#ifdef ENABLE_BLE
            /* A shared device must not have its network reconfigured by the
             * guest. USB always passes (recovery path). */
            if (!Peripheral_AuthorityAllowed()) {
                uint8_t denied = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &denied, 1, 0);
                break;
            }
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
            uint8_t status = STATUS_SUCCESS;
            bool send_response_now = true;

            if (data_len < 1) {
                status = STATUS_ERR_PARAM;
                // send_response_now remains true to send error response
            } else {
                uint8_t sub_cmd = pdata[0];

                switch (sub_cmd) {
                    case 0x00: // Set All
                        if (data_len != 21) { // 1 byte sub_cmd + 20 bytes data
                            status = STATUS_ERR_PARAM;
                            // send_response_now remains true to send error response
                        } else {
                            ECM_IPConfig_t config = {
                                .record_version = ECM_IP_CONFIG_VERSION,
                                .host_ip = { pdata[1], pdata[2], pdata[3], pdata[4] },
                                .dev_ip = { pdata[5], pdata[6], pdata[7], pdata[8] },
                                .subnet_mask = { pdata[9], pdata[10], pdata[11], pdata[12] },
                                .target_host_ip = { pdata[13], pdata[14], pdata[15], pdata[16] },
                                .target_dev_ip = { pdata[17], pdata[18], pdata[19], pdata[20] },
                                .portal_enabled = 0,
                                .portal_mode = 0,
                                .portal_ip = { 0, 0, 0, 0 }
                            };

                            // Preserve the portal config across IP updates:
                            // carry over the current values from the cache.
                            {
                                ECM_IPConfig_t cur;
                                ECM_IPConfig_GetCurrent(&cur);
                                config.portal_enabled = cur.portal_enabled;
                                config.portal_mode = cur.portal_mode;
                                memcpy(config.portal_ip, cur.portal_ip, 4);
                            }

                            USB_DEBUG("SET_ECM_IP: sub_cmd=0x00 (Set All)\r\n");
                            USB_DEBUG("  New Host IP: %d.%d.%d.%d\r\n", config.host_ip[0], config.host_ip[1], config.host_ip[2], config.host_ip[3]);
                            USB_DEBUG("  New Dev IP: %d.%d.%d.%d\r\n", config.dev_ip[0], config.dev_ip[1], config.dev_ip[2], config.dev_ip[3]);
                            USB_DEBUG("  New Target Host IP: %d.%d.%d.%d\r\n", config.target_host_ip[0], config.target_host_ip[1], config.target_host_ip[2], config.target_host_ip[3]);
                            USB_DEBUG("  New Target Dev IP: %d.%d.%d.%d\r\n", config.target_dev_ip[0], config.target_dev_ip[1], config.target_dev_ip[2], config.target_dev_ip[3]);

                            // Validate config first
                            if (!ECM_IPConfig_Validate(&config)) {
                                USB_DEBUG("SET_ECM_IP: validation failed!\r\n");
                                status = STATUS_ERR_PARAM;
                                // send_response_now remains true to send error response
                            } else {
                                USB_DEBUG("SET_ECM_IP: validation passed, sending response\r\n");
                                // Send success response immediately
                                CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
                                // Then perform Flash write operation
                                USB_DEBUG("SET_ECM_IP: writing to Flash...\r\n");
                                uint8_t result = ECM_IPConfig_Set(&config);
                                status = (result == ECM_IP_CONFIG_OK) ? STATUS_SUCCESS : result;
                                USB_DEBUG("SET_ECM_IP: Flash write result=%d\r\n", result);
                                // Update ECM bridge with new IP config
                                if (result == ECM_IP_CONFIG_OK) {
                                    USB_DEBUG("SET_ECM_IP: updating bridge IP config\r\n");
                                    ECM_Bridge_UpdateIPConfig();
                                }
                                // Note: We don't send another response here as we already sent success
                                // Flash errors will need to be detected by user via GET commands
                                send_response_now = false; // Already sent response
                            }
                        }
                        break;

                    case 0x01: // Set Host Side
                        if (data_len != 13) { // 1 byte sub_cmd + 12 bytes data
                            status = STATUS_ERR_PARAM;
                            // send_response_now remains true to send error response
                        } else {
                            // Create temporary config to validate
                            ECM_IPConfig_t temp_config;
                            ECM_IPConfig_GetCurrent(&temp_config);
                            memcpy(temp_config.host_ip, &pdata[1], 4);
                            memcpy(temp_config.dev_ip, &pdata[5], 4);
                            memcpy(temp_config.subnet_mask, &pdata[9], 4);

                            // Validate config first
                            if (!ECM_IPConfig_Validate(&temp_config)) {
                                status = STATUS_ERR_PARAM;
                                // send_response_now remains true to send error response
                            } else {
                                // Send success response immediately
                                CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
                                // Then perform Flash write operation
                                uint8_t result = ECM_IPConfig_SetHostSide(&pdata[1], &pdata[5], &pdata[9]);
                                status = (result == ECM_IP_CONFIG_OK) ? STATUS_SUCCESS : result;
                                // Update ECM bridge with new IP config
                                if (result == ECM_IP_CONFIG_OK) {
                                    ECM_Bridge_UpdateIPConfig();
                                }
                                // Note: We don't send another response here as we already sent success
                                // Flash errors will need to be detected by user via GET commands
                                send_response_now = false; // Already sent response
                            }
                        }
                        break;

                    case 0x02: // Set Target Side
                        if (data_len != 9) { // 1 byte sub_cmd + 8 bytes data
                            status = STATUS_ERR_PARAM;
                            // send_response_now remains true to send error response
                        } else {
                            // Create temporary config to validate
                            ECM_IPConfig_t temp_config;
                            ECM_IPConfig_GetCurrent(&temp_config);
                            memcpy(temp_config.target_host_ip, &pdata[1], 4);
                            memcpy(temp_config.target_dev_ip, &pdata[5], 4);

                            // Validate config first
                            if (!ECM_IPConfig_Validate(&temp_config)) {
                                status = STATUS_ERR_PARAM;
                                // send_response_now remains true to send error response
                            } else {
                                // Send success response immediately
                                CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
                                // Then perform Flash write operation
                                uint8_t result = ECM_IPConfig_SetTargetSide(&pdata[1], &pdata[5]);
                                status = (result == ECM_IP_CONFIG_OK) ? STATUS_SUCCESS : result;
                                // Update ECM bridge with new IP config
                                if (result == ECM_IP_CONFIG_OK) {
                                    ECM_Bridge_UpdateIPConfig();
                                }
                                // Note: We don't send another response here as we already sent success
                                // Flash errors will need to be detected by user via GET commands
                                send_response_now = false; // Already sent response
                            }
                        }
                        break;

                    case 0x03: // Reset to Default
                        if (data_len != 1) {
                            status = STATUS_ERR_PARAM;
                            // send_response_now remains true to send error response
                        } else {
                            // Reset to default is always valid (we know the default config is valid)
                            // Send success response immediately
                            CH9329_SendResponse(addr, cmd_code, &status, 1, 1);
                            // Then perform Flash write operation
                            uint8_t result = ECM_IPConfig_Reset();
                            status = (result == ECM_IP_CONFIG_OK) ? STATUS_SUCCESS : result;
                            // Note: We don't send another response here as we already sent success
                            // Flash errors will need to be detected by user via GET commands
                            send_response_now = false; // Already sent response
                        }
                        break;

                    default:
                        status = STATUS_ERR_PARAM;
                        // send_response_now remains true to send error response
                        break;
                }
            }

            // Send response if we haven't sent it yet (for error cases or if we deferred sending)
            if (send_response_now) {
                CH9329_SendResponse(addr, cmd_code, &status, 1, (status == STATUS_SUCCESS) ? 1 : 0);
            }
#else
            uint8_t st = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
#endif
        }
        break;

        case CMD_GET_ECM_IP_CONFIG:
        {
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
            extern volatile uint8_t g_host_ecm_data_if_active;
            extern volatile uint8_t g_target_ecm_data_if_active;

            uint8_t status = STATUS_SUCCESS;

            /* Documented form is "no payload" and means get-all. A single byte
             * selects a subset; anything longer is malformed. */
            if (data_len > 1) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                break;
            }

            uint8_t sub_cmd = (data_len == 1) ? pdata[0] : 0x00;
            uint8_t response[21]; // Max: 1 byte status + 20 bytes data

            switch (sub_cmd) {
                case 0x00: // Get All
                {
                    ECM_IPConfig_t config;
                    ECM_IPConfig_Get(&config);
                    response[0] = STATUS_SUCCESS;
                    memcpy(&response[1], config.host_ip, 4);
                    memcpy(&response[5], config.dev_ip, 4);
                    memcpy(&response[9], config.subnet_mask, 4);
                    memcpy(&response[13], config.target_host_ip, 4);
                    memcpy(&response[17], config.target_dev_ip, 4);
                    CH9329_SendResponse(addr, cmd_code, response, 21, 1);
                }
                break;

                case 0x01: // Get Host Side
                {
                    ECM_IPConfig_t config;
                    ECM_IPConfig_Get(&config);
                    response[0] = STATUS_SUCCESS;
                    memcpy(&response[1], config.host_ip, 4);
                    memcpy(&response[5], config.dev_ip, 4);
                    memcpy(&response[9], config.subnet_mask, 4);
                    CH9329_SendResponse(addr, cmd_code, response, 13, 1);
                }
                break;

                case 0x02: // Get Target Side
                {
                    ECM_IPConfig_t config;
                    ECM_IPConfig_Get(&config);
                    response[0] = STATUS_SUCCESS;
                    memcpy(&response[1], config.target_host_ip, 4);
                    memcpy(&response[5], config.target_dev_ip, 4);
                    CH9329_SendResponse(addr, cmd_code, response, 9, 1);
                }
                break;

                case 0x03: // Get ECM Bridge Status
                {
                    response[0] = STATUS_SUCCESS;
                    response[1] = USBFS_TargetIsOnline();      // Target connection status
                    response[2] = g_host_ecm_data_if_active;   // Host ECM active
                    response[3] = g_target_ecm_data_if_active; // Target ECM active
                    CH9329_SendResponse(addr, cmd_code, response, 4, 1);
                }
                break;

                default:
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
            }
#else
            uint8_t st = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
#endif
        }
        break;

        /* Route I firmware update (app-side DFU into the STAGING partition).
         * USB is always trusted; BLE is allowed only on an encrypted,
         * non-guest link; OTA_SourceAllowed() also rejects the network-bridge
         * tunnel. */
        case CMD_OTA_INFO:
        case CMD_OTA_START:
        case CMD_OTA_DATA:
        case CMD_OTA_APPLY:
        case CMD_OTA_ABORT:
        {
            if (!OTA_SourceAllowed()) {
                uint8_t denied = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &denied, 1, 0);
                break;
            }
            OTA_HandleCommand(addr, cmd_code, pdata, data_len);
        }
        break;

        default:
        {
            uint8_t st = STATUS_ERR_CMD;
            CH9329_SendResponse(addr, cmd_code, &st, 1, 0);
        }
        break;
    }
}

int CH9329_DataParser(uint8_t* buf, uint16_t len)
{
    // Check that buffer is at least long enough for header + minimal fields
    if (len < 6) return 0;

    // Verify frame header
    if (buf[0] != CH9329_FRAME_HEAD1 || buf[1] != CH9329_FRAME_HEAD2) {
        // Not a valid frame header �� skip one byte and try again
        return 1;
    }

    uint8_t addr     = buf[2];
    uint8_t cmd_code = buf[3];
    uint8_t data_len = buf[4];
    uint16_t frame_total_len = 2 + 1 + 1 + 1 + (uint16_t)data_len + 1;

    // Wait until the full frame is received
    if (len < frame_total_len) return 0;

    uint8_t *pdata = &buf[5];
    uint8_t recv_sum = buf[5 + data_len];

    // Calculate checksum
    uint8_t sum = 0;
    for (uint16_t i = 0; i < frame_total_len - 1; i++) {
        sum += buf[i];
    }

    USB_DEBUG("CH9329: cmd=0x%02X, addr=0x%02X, data_len=%d, frame_len=%d\r\n",
              cmd_code, addr, data_len, frame_total_len);
    USB_DEBUG("CH9329: checksum calc=0x%02X, recv=0x%02X\r\n", sum, recv_sum);

    if (sum != recv_sum) {
        // Checksum mismatch �� treat as invalid frame, skip full length
        USB_DEBUG("CH9329: checksum mismatch!\r\n");
        return frame_total_len;
    }

    // Valid frame �� dispatch command
    USB_DEBUG("CH9329: dispatching command 0x%02X\r\n", cmd_code);
    CH9329_DispatchCommand(addr, cmd_code, pdata, data_len);
    return frame_total_len;
}

static uint8_t rx_buf[RX_BUF_SIZE];
static uint16_t rx_start = 0;  /* offset of the first unparsed byte */
static uint16_t rx_len = 0;    /* number of valid bytes from rx_start */

void CH9329_RxBuffer_Add(uint8_t *data, uint16_t len) {
    if (len == 0 || data == NULL) return;

    USB_DEBUG("CH9329_RxBuffer_Add: len=%d\r\n", len);
    if (len >= 6) {
        USB_DEBUG("  Header: %02X %02X %02X %02X %02X %02X\r\n",
                  data[0], data[1], data[2], data[3], data[4], data[5]);
    }

    /* NOTE: This function must ONLY be called from the main loop (USB_DataRx_To_KMHandle),
     * NEVER from interrupt context. Interrupt handlers should copy data to the ring buffer
     * (UART2_Tx_Buf) and let the main loop parse it here.
     *
     * Do NOT use __disable_irq() here — it would block USB HID interrupts during parsing,
     * causing keyboard/mouse latency. The ring buffer approach ensures safe data transfer
     * from interrupt to main loop without disabling interrupts. */

    /* Reset the cursor whenever the buffer empties so rx_start cannot drift to
     * the end of the array across many small frames. */
    if (rx_len == 0) rx_start = 0;

    /* Compact only when the tail cannot hold the new bytes:
     * at most one memmove per Add (amortized O(1)). */
    if ((uint32_t)rx_start + rx_len + len > RX_BUF_SIZE) {
        if ((uint32_t)rx_len + len > RX_BUF_SIZE) {
            /* Still too big even after compaction: drop the oldest bytes so the
             * newest data survives. */
            uint16_t drop = (uint16_t)((uint32_t)rx_len + len - RX_BUF_SIZE);
            rx_start += drop;
            rx_len -= drop;
        }
        if (rx_len > 0) memmove(rx_buf, rx_buf + rx_start, rx_len);
        rx_start = 0;
    }

    /* Append new data */
    memcpy(rx_buf + rx_start + rx_len, data, len);
    rx_len += len;

    /* Parse frame by frame: a consumed frame only advances rx_start — no
     * shuffling. CH9329_DataParser runs on contiguous memory and is unchanged. */
    while (rx_len > 0) {
        int consumed = CH9329_DataParser(rx_buf + rx_start, rx_len);
        if (consumed < 0) {
            /* Parsing error — clear buffer */
            rx_start = 0;
            rx_len = 0;
            break;
        } else if (consumed == 0) {
            /* Incomplete frame — wait for more data */
            break;
        } else {
            rx_start += (uint16_t)consumed;
            rx_len -= (uint16_t)consumed;
        }
    }
}

void USB_DataRx_To_KMHandle(void) {
    // Step 1: Handle data from BLE ring buffer
#ifdef ENABLE_BLE
    /* These bytes were queued by the BLE write handler (frames it did not
     * dispatch synchronously). Tag the batch as BLE and hand the gate the link
     * that queued it, so a management command cannot hide behind the deferred
     * path: a guest's frame stays a guest's frame, and a frame whose link is
     * gone comes back as PERIPHERAL_NO_LINK, which the gate refuses. */
    Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_BLE);
    Peripheral_SetCurrentLink(Peripheral_GetRingLink());
    while (RingMemBLE.CurrentLen > 0) {
        uint8_t temp[64];
        uint8_t len = (RingMemBLE.CurrentLen > sizeof(temp)) ? sizeof(temp) : (uint8_t)RingMemBLE.CurrentLen;
        if (RingMemRead(&RingMemBLE, temp, len) == SUCCESS) {
            CH9329_RxBuffer_Add(temp, len);
        } else {
            break;
        }
    }
    Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_USB);
    /* Hand the tag back before step 2 touches the wire. g_ring_link is only
     * written when a BLE write is deferred, so it outlives the bytes it
     * describes: a guest that sent one report leaves its handle sitting there,
     * and without this line the next EP5 frame — which came from USB — inherits
     * that handle and is judged as guest-originated. The gate then answers
     * 0xE7 on the one transport that is supposed to be unconditional, exactly
     * when the owner plugs in to fix a shared unit. Nothing queued means
     * NO_LINK, which the gate treats as "the wire". */
    Peripheral_SetCurrentLink(PERIPHERAL_NO_LINK);
#endif /* ENABLE_BLE */

    // Step 2: Handle data from UART2 transmit buffer (EP5 OUT ring buffer)
    while (Uart.Tx_RemainNum) {
        if (Uart.Tx_CurPackLen == 0x00) {
            /* The EP5 OUT ISR updates Tx_LoadNum/Tx_RemainNum; take a
             * consistent snapshot without blocking USB interrupts for long
             * (only the ring bookkeeping below is inside the critical section).
             * Without this, the ISR increment and the main-loop decrement of
             * Tx_RemainNum race (load/add/store), silently losing a packet and
             * desynchronising the ECM frame reassembler. */
            uint32_t irq = km_ring_irq_save();
            Uart.Tx_CurPackLen = Uart.Tx_PackLen[Uart.Tx_DealNum];
            Uart.Tx_CurPackPtr = Uart.Tx_DealNum * DEF_USB_FS_PACK_LEN;
            km_ring_irq_restore(irq);
            if (Uart.Tx_CurPackLen == 0x00) {
                break;
            }
        }

        uint8_t temp[255];
        uint8_t copy_len = (Uart.Tx_CurPackLen > sizeof(temp)) ? sizeof(temp) : (uint8_t)Uart.Tx_CurPackLen;

        for (uint16_t i = 0; i < copy_len; i++) {
            temp[i] = UART2_Tx_Buf[Uart.Tx_CurPackPtr++];
        }

        /* Route data based on active USB mode:
         * - CH9329 command frames go to CH9329 parser
         * - Other data routes to ACM/ECM bridges per active mode */
#if USB_WORK_MODE_COMPILES_BRIDGE_ACM || USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_HOST_CDC_ACM
        if (USBD_IsCh9329ModeCommandFrame(temp, copy_len)) {
            CH9329_RxBuffer_Add(temp, copy_len);
        }
#if USB_WORK_MODE_COMPILES_BRIDGE_ACM
        else if (USB_ModeConfig_ActiveModeBridgeAcm()) {
            ACM_Bridge_HostRxDone(temp, copy_len);
        }
#endif
#if USB_WORK_MODE_COMPILES_HOST_CDC_ACM
        else if (USB_ModeConfig_ActiveModeHasHostCdcAcm()) {
            /* Host CDC ACM mode: all non-CH9329 data goes to CH9329 parser
             * (legacy behavior — CH9329 parser handles it) */
            CH9329_RxBuffer_Add(temp, copy_len);
        }
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
        else if (USB_ModeConfig_ActiveModeBridgeEcm()) {
            ECM_Bridge_HostRxDone(temp, copy_len);
        }
#endif
        /* Other modes: silently drop non-CH9329 data */
#else
        /* No bridge modes compiled — all data goes to CH9329 parser */
        CH9329_RxBuffer_Add(temp, copy_len);
#endif

        {
            uint32_t irq = km_ring_irq_save();
            Uart.Tx_CurPackLen -= copy_len;
            if (Uart.Tx_CurPackLen == 0) {
                Uart.Tx_PackLen[Uart.Tx_DealNum] = 0;
                Uart.Tx_DealNum = (Uart.Tx_DealNum + 1) % DEF_UARTx_TX_BUF_NUM_MAX;
                if (Uart.Tx_RemainNum > 0) {
                    Uart.Tx_RemainNum--;
                }
            }
            km_ring_irq_restore(irq);
        }
    }

    /* Re-enable EP5 OUT if it was stopped due to buffer full */
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_HOST_CDC_ACM || USB_WORK_MODE_COMPILES_BRIDGE_ACM || USB_WORK_MODE_COMPILES_BRIDGE_ECM
    {
        uint32_t irq = km_ring_irq_save();
        if ((Uart.USB_Down_StopFlag == 0x01) && (Uart.Tx_RemainNum < 2)) {
            SetEPRxValid(ENDP5);
            Uart.USB_Down_StopFlag = 0x00;
        }
        km_ring_irq_restore(irq);
    }
#endif
}


// -------------------- Keyboard Compatibility Functions --------------------
// These functions provide backward compatibility for existing code

/*********************************************************************
 * @fn      CH9329_SetAutoReleaseMode
 *
 * @brief   Configure keyboard auto-release behavior (backward compatibility)
 *
 * @param   sender_handles_release - true if sender will handle releases, false for auto-release
 *
 * @return  none
 */
void CH9329_SetAutoReleaseMode(bool sender_handles_release) {
    Keyboard_SetAutoReleaseMode(sender_handles_release);
}

/*********************************************************************
 * @fn      CH9329_GetAutoReleaseMode
 *
 * @brief   Get current keyboard auto-release mode (backward compatibility)
 *
 * @return  true if sender handles releases, false if auto-release is enabled
 */
bool CH9329_GetAutoReleaseMode(void) {
    return Keyboard_GetAutoReleaseMode();
}

/*********************************************************************
 * @fn      CH9329_ResetAutoDetection
 *
 * @brief   Reset auto-detection and re-enable auto-release mode (backward compatibility)
 *
 * @return  none
 */
void CH9329_ResetAutoDetection(void) {
    Keyboard_ResetAutoDetection();
}

/*********************************************************************
 * @fn      Keyboard_SetLEDStatus (Backward Compatibility)
 *
 * @brief   Set keyboard LED status (backward compatibility wrapper)
 *
 * @param   led_status - LED status byte
 *
 * @return  none
 */
void KB_SetLEDStatus(uint8_t led_status) {
    Keyboard_SetLEDStatus(led_status);
}

/*********************************************************************
 * @fn      Keyboard_GetLEDStatus (Backward Compatibility)
 *
 * @brief   Get current keyboard LED status (backward compatibility wrapper)
 *
 * @return  Current LED status byte
 */
uint8_t KB_GetLEDStatus(void) {
    return Keyboard_GetLEDStatus();
}

// -------------------- Mouse Compatibility Functions --------------------
// These functions provide backward compatibility for existing code

/*********************************************************************
 * @fn      CH9329_HandleRelativeMouse (Backward Compatibility)
 *
 * @brief   Handle relative mouse data (backward compatibility wrapper)
 *
 * @param   addr - Device address
 * @param   cmd_code - Command code
 * @param   data - Mouse data
 * @param   data_len - Length of data
 *
 * @return  none
 */
void CH9329_HandleRelativeMouse(uint8_t addr, uint8_t cmd_code, uint8_t* data, uint8_t data_len) {
    Mouse_HandleRelativeData(addr, cmd_code, data, data_len);
}

/*********************************************************************
 * @fn      CH9329_HandleAbsoluteMouse (Backward Compatibility)
 *
 * @brief   Handle absolute mouse data (backward compatibility wrapper)
 *
 * @param   addr - Device address
 * @param   cmd_code - Command code
 * @param   data - Mouse data
 * @param   data_len - Length of data
 *
 * @return  none
 */
void CH9329_HandleAbsoluteMouse(uint8_t addr, uint8_t cmd_code, uint8_t* data, uint8_t data_len) {
    Mouse_HandleAbsoluteData(addr, cmd_code, data, data_len);
}