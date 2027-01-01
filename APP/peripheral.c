/********************************** (C) COPYRIGHT *******************************
 * File Name          : peripheral.C
 * Author             : WCH
 * Version            : V1.0
 * Date               : 2018/12/10
 * Description        : Peripheral slave multi-connection application, initialize 
 *                      broadcast connection parameters, then broadcast, after connecting 
 *                      to the host, request to update connection parameters, 
 *                      and transmit data through custom services.
 *********************************************************************************
 * Copyright (c) 2021 Nanjing Qinheng Microelectronics Co., Ltd.
 * Attention: This software (modified or not) and binary are used for 
 * microcontroller manufactured by Nanjing Qinheng Microelectronics.
 *******************************************************************************/

/*********************************************************************
 * INCLUDES
 */
#include "include/Version_selection.h"
/* Cumulative notify counters for the 0x33/0x11 diagnostics frame. Defined
 * unconditionally: BLE_Eth_GetDebugStats references them in every product
 * (0 without BLE, where the increment sites below are compiled out). */
volatile uint16_t g_ble_notify_ok_cum;
volatile uint16_t g_ble_notify_fail_cum;
/* Passes that stopped with chunks still queued because the per-pass budget
 * (BLE_ETH_TX_CHUNKS_PER_PASS) was spent. Reported in 0x33/0x16: a high count
 * means the pump, not the link, is pacing the tunnel. */
volatile uint16_t g_ble_tx_budget_hit;

#ifdef ENABLE_BLE
#include <ch32v20x_usbfs_device.h>
#include "config.h"
#include "devinfoservice.h"
#include "gattprofile.h"
#include "peripheral.h"
#include "ota.h"               /* CMD_OTA_* (0x40-0x44) */
#include "ble_uuids.h"
#include "ble_usb_service.h"
#include "include/ble_eth_protocol.h"
#include "include/usb_mode_config.h"
#include "include/default_target_config.h"
#include "include/ble_name_config.h"
#include "include/ble_pair_config.h"
#include "usbd_composite_km.h"
#include "include/ecm_bridge.h"
#include "include/ncm_bridge.h"
#include "include/km_ring.h"        /* USB_SendFromQueues() */
#include "RGB.h"

/*********************************************************************
 * MACROS
 */

/*********************************************************************
 * CONSTANTS
 */

// How often to perform periodic event
#define SBP_PERIODIC_EVT_PERIOD              1600

/* One-time invite passkey (P1). RAM-only: it survives reconnects while the
 * device stays powered, and is cleared on factory reset or consumption. */
#define INVITE_TTL_MIN_SEC                   30u
#define INVITE_TTL_MAX_SEC                   600u

/* Deferred advertising restart. The role layer tears advertising down
 * asynchronously: a GAP_END_DISCOVERABLE_DONE_EVENT arriving after we have
 * re-enabled advertising clears the enable flag again (AdvertOffTime == 0),
 * so the restart must wait until that event has been processed. 320 ticks
 * = 200 ms at the 0.625 ms tick. */
#define SBP_ADV_RESTART_DELAY                320u

/* Advertising start verification, retry and idle watchdog.  GAPRole_SetParameter(
 * GAPROLE_ADVERT_ENABLED, TRUE) always returns SUCCESS, so the only reliable
 * success signal is the role state after the make-discoverable procedure had
 * time to complete.  160 ticks = 100 ms verify after a start, 800 ticks =
 * 500 ms between retries after a failure, 1600 ticks = 1 s health poll while
 * advertising is healthy (catches a later asynchronous stop).  60 failed
 * restarts in a row (30 s) end the cycle; the next visibility refresh or
 * disconnect starts over. */
#define SBP_ADV_VERIFY_DELAY                 160u
#define SBP_ADV_RETRY_DELAY                  800u
#define SBP_ADV_WATCH_DELAY                  1600u
#define SBP_ADV_RETRY_MAX                    60u

/* Fallback deadline for the extended-advertising experiment: while connected,
 * the window first tries BLE 5.0 EXT connectable advertising on the live link
 * so the previous owner never has to drop. If no second link arrived within
 * this deadline (5 s), the old link is dropped anyway and the proven idle
 * legacy advertising takes over. 5000 ms / 0.625 ms = 8000 ticks. */
/* Delay before the handover window drops the old owner's link. Only lets the
 * command response leave over the same link (a connection event is at most
 * 40 ms; this is a transport bound, not a race guess). 640 ticks = 400 ms.
 * The BLE 5.0 EXT-advertising experiment (keep the old link and advertise
 * extended connectable) was tested on hardware: neither iOS nor Android can
 * connect through it, so the disconnect is unconditional. */
#define SBP_SHARE_DISCONNECT_DELAY           640u

/* Handover window bounds for 0x22 0x0D. While the window is open the previous
 * owner is locked out, so it must stay short and user-triggered. Issuing an
 * invite (0x22 0x0A) opens the window automatically with this default. */
#define HANDOVER_WINDOW_MIN_SEC              10u
#define HANDOVER_WINDOW_MAX_SEC              60u
#define HANDOVER_WINDOW_DEFAULT_SEC          30u

/* LED warning starts this long before the window expires. */
#define HANDOVER_WINDOW_WARN_SEC             3u

/* Advertising interval while the window is open, in 0.625 ms units
 * (32 = 20 ms, the spec minimum for connectable legacy advertising).
 * Lets phones find the device in one or two scan sweeps instead of
 * waiting for the normal 50 ms cadence. */
#define HANDOVER_ADV_INTERVAL                32u

/* TMOS clock/timer unit: 1600 ticks per second (0.625 ms per tick,
 * see the TMOS_GetSystemClock contract in wchble.h). */
#define TMOS_TICKS_PER_SEC                   1600u

// Keep BLE-Eth notifications below large ATT payload sizes that corrupt on some hosts.
#define BLE_ETH_SAFE_NOTIFY_LEN              244

// How often to perform read rssi event
#define SBP_READ_RSSI_EVT_PERIOD             3200

// Parameter update delay (TMOS ticks, 0.625 ms each): 320 = 200 ms. The
// request is only sent when the link is worse than desired (see
// Peripheral_ConnParamsGood), and early so the LL procedure finishes before
// BLE-Eth traffic starts. A procedure that runs during a data burst can be
// delivered after its instant and the peer drops the link with 0x28.
#define SBP_PARAM_UPDATE_DELAY               320

// PHY update delay
#define SBP_PHY_UPDATE_DELAY                 2400

/* Delay before the peripheral asks the central to encrypt (TMOS ticks,
 * 0.625 ms each): 640 = 400 ms.  The request must not race a host that is
 * already starting encryption on its own for a bonded link: a Security
 * Request delivered after the link is encrypted makes BlueZ issue a second
 * LE Start Encryption, i.e. an LL key refresh.  Under CDC-NCM USB load that
 * refresh occasionally desynchronises the WCH LL packet counters and the
 * link dies with 0x3d (MIC failure).  Waiting lets an auto-encrypting host
 * finish first; linkDB_State(LINK_ENCRYPTED) then suppresses the request.
 * Hosts that wait for the peripheral still get the request, 0.4 s later. */
#define SBP_SECURITY_REQ_DELAY               640u

// What is the advertising interval when device is discoverable (units of 625us, 80=50ms)
#define DEFAULT_ADVERTISING_INTERVAL         80

// Limited discoverable mode advertises for 30.72s, and then stops
// General discoverable mode advertises indefinitely
#define DEFAULT_DISCOVERABLE_MODE            GAP_ADTYPE_FLAGS_GENERAL

// Minimum connection interval (units of 1.25ms, 6=7.5ms)
// iOS rejects anything below 15ms for non-HID app accessories, so asking for
// 12.5ms meant the interval request was refused and the link stayed at the
// 30ms default — half the connection events, double the cursor lag. A
// 12.5-15ms range was measured too: macOS did not shorten the interval, so
// keep the single 15ms value both hosts accept.
#define DEFAULT_DESIRED_MIN_CONN_INTERVAL    12

// Maximum connection interval (units of 1.25ms, 100=125ms)
#define DEFAULT_DESIRED_MAX_CONN_INTERVAL   12

// Slave latency to use parameter update
#define DEFAULT_DESIRED_SLAVE_LATENCY        0

// Supervision timeout value (units of 10ms, 100=1s)
#define DEFAULT_DESIRED_CONN_TIMEOUT         100

// Company Identifier: WCH
#define WCH_COMPANY_ID                       0x07D7

/*********************************************************************
 * TYPEDEFS
 */

/*********************************************************************
 * GLOBAL VARIABLES
 */

/*********************************************************************
 * EXTERNAL VARIABLES
 */

/*********************************************************************
 * EXTERNAL FUNCTIONS
 */

/*********************************************************************
 * LOCAL VARIABLES
 */
uint8_t Peripheral_TaskID = INVALID_TASK_ID; // Task ID for internal task/event processing

#ifndef BLE_DEVICE_NAME
#define BLE_DEVICE_NAME "KVM-GO"
#endif

// GAP - SCAN RSP data (max size = 31 bytes)
static uint8_t scanRspData[31] = {0};

// Current TX power level (tracked at runtime)
static uint8_t g_current_tx_power = BLE_TX_POWER;

// Test mode flag (1 = test mode active, 0 = normal mode)
static uint8_t g_test_mode_active = 0;
static uint8_t scanRspDataLen = 0;

// GAP - Advertisement prefix: Flags + service UUIDs. The local name is
// appended by Peripheral_RebuildAdvertData() only when it still fits in the
// 31-byte legacy advertisement; the scan response always carries the name.
//
// Dual-service transition (BLE_GATT_LEGACY_UUID_COMPAT): the legacy 16-bit
// UUID stays in the advertisement next to the 128-bit family UUID so existing
// host apps and tools keep discovering the unit. See
// docs/ble-gatt-uuid-migration-plan.md.
static const uint8_t advUuidPrefix[] = {
    // Flags; this sets the device to use limited discoverable
    // mode (advertises for 30 seconds at a time) instead of general
    // discoverable mode (advertises indefinitely)
    0x02, // length of this data
    GAP_ADTYPE_FLAGS,
    DEFAULT_DISCOVERABLE_MODE | GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED,

#if BLE_GATT_LEGACY_UUID_COMPAT
    // Legacy 16-bit service UUID (more list: the 128-bit UUID follows)
    0x03,                  // length of this data
    GAP_ADTYPE_16BIT_MORE, // some of the UUID's, but not all
    LO_UINT16(BLE_GATT_LEGACY_SERVICE_UUID),
    HI_UINT16(BLE_GATT_LEGACY_SERVICE_UUID),
#endif

    // Shared 128-bit family service UUID (slot 0001)
    0x11, // length of this data: 1 type byte + 16 UUID bytes
    GAP_ADTYPE_128BIT_COMPLETE,
    BLE_GATT_UUID_SERVICE_128_LE_BYTES
};

/* Guard the byte count: a braced UUID macro inside this list compiles but
 * silently shrinks the advertisement to 10 bytes, which centrals cannot parse. */
typedef char adv_uuid_prefix_size_check[
    (sizeof(advUuidPrefix) == (3u + 2u + 16u + (BLE_GATT_LEGACY_UUID_COMPAT ? 4u : 0u))) ? 1 : -1];

// GAP - Advertisement data (max size = 31 bytes, though this is
// best kept short to conserve power while advertising)
static uint8_t advertData[31];
static uint8_t advertDataLen = 0; // Set by Peripheral_RebuildAdvertData()

// GAP GATT Attributes
static uint8_t attDeviceName[GAP_DEVICE_NAME_LEN] = {0};

// Connection item list
static peripheralConnItem_t peripheralConnList;

static uint16_t peripheralMTU = ATT_MTU_SIZE;

/* One-time invite passkey issued by 0x22 0x0A. Consumed by the first pairing
 * that uses it, so it can only authorise one new phone. While an invite is
 * live the device advertises openly (forced ALL policy + full name) so the
 * invited phone can scan and connect; issuing the code never disturbs an
 * existing connection. Pairing may equally use the preset fixed PIN, with or
 * without an invite. */
static uint32_t g_inviteToken = 0;
static uint32_t g_inviteExpireTicks = 0;
static uint8_t  g_inviteValid = 0;

/* Peer address of the current connection, refreshed on every adopt. While a
 * handover window is open it identifies the previous owner, so the owner's
 * window-bound reconnect can be told apart from the invited phone (0xFF addr
 * type = no connection seen yet). */
static uint8_t g_owner_addr_type = 0xFF;
static uint8_t g_owner_addr[B_ADDR_LEN] = {0};

/* Handover window (0x22 0x0D). While open the device advertises openly for
 * the invited phone and the previous owner's reconnect is refused by an
 * immediate disconnect. The window is short (10..60 s) and user-triggered;
 * when it lapses the normal visibility policy resumes and the owner can
 * reconnect. */
static uint8_t  g_window_open = 0;
static uint32_t g_windowExpireTicks = 0;

/* Second peripheral slot: a shared-control peer accepted while the primary
 * link is up. Only the handle is tracked — the primary link owns the tunneled
 * data path and the per-link timers. */
static uint16_t g_second_conn_handle = GAP_CONNHANDLE_INIT;

/* BLE-Eth notification retry backoff. app_usb_notify() fails when the BLE
 * stack has no free TX buffer; retrying immediately just spins the task.
 * Values are TMOS ticks (0.625 ms each). */
/* The pool frees a slot roughly once per connection event (15 ms), so retry
 * well inside that so the next slot is used as soon as it opens. The slower
 * fallback only exists to stop a stuck pool from spinning the task. */
#define BLE_ETH_NOTIFY_RETRY_MS   8   /* 5 ms */
#define BLE_ETH_NOTIFY_MAX_FAILS  3
#define BLE_ETH_NOTIFY_SLOW_TICKS 24  /* 15 ms, one connection interval */
#define BLE_ETH_ACK_HOLD_POLL_TICKS 16  /* 10 ms, re-check a held DATA ACK */

/* Notifications this pump may emit per TMOS pass before yielding.  A full
 * drain of the tunnel queue holds the main loop for as long as the queue is
 * deep, and the NCM bridge queue behind it is only two frames (~3 kB, ~5.5 ms
 * at measured throughput).  Four chunks is ~1 kB, well inside that slack, and
 * the remainder is re-armed one tick later. */
#define BLE_ETH_TX_CHUNKS_PER_PASS   4
static uint8_t g_ble_eth_notify_fails;

RingMemParm_t RingMemUSB;
uint8_t       RingMemUSBBuf[512];
RingMemParm_t RingMemBLE;
uint8_t       RingMemBLEBuf[512];

// BLE LED status — 0=default(SD card), 1=advertising, 2=connected, 3=disconnected, 4=error,
// 5=pairing succeeded, 6=pairing failed (5/6 are transient feedback, see SBP_PAIR_LED_EVT)
uint8_t g_ble_led_state = 0;

/* TMOS ticks (0.625 ms) the pairing feedback owns the LED before the
 * connection state takes it back. */
#define PERIPHERAL_PAIR_FEEDBACK_TICKS 1600

// Flag to route CH9329 responses via BLE notification instead of USB EP3
static uint8_t g_ble_ch9329_response = 0;

/* Link the command being dispatched arrived on. GAP_CONNHANDLE_INIT means the
 * origin can no longer be identified (a frame that went through the deferred
 * RingMemBLE path), which the authority gate treats as untrusted. */
static uint16_t g_current_link = GAP_CONNHANDLE_INIT;

/* Link that proved knowledge of the long-term PIN with 0x22 0x0E. The unlock
 * is per-connection: dropping the link clears it, so it can never leak to the
 * next peer that reuses the handle. */
static uint16_t g_authorized_link = GAP_CONNHANDLE_INIT;

/* M2: link that finished SMP pairing while a one-time invite code was live.
 * Such a peer is a guest: it keeps the KVM path (HID / BLE-Eth) but every
 * management command is refused. The handle is remembered for the lifetime of
 * that link only — dropping the link clears it, which is safe because a guest
 * bond never reaches SNV (see g_guest_ram_mode) and therefore cannot come back
 * after a power cycle. */
static uint16_t g_guest_link = GAP_CONNHANDLE_INIT;

/* M2: set once 0x22 0x0A has handed out an invite code. From that point the
 * bond manager stops persisting to SNV, so the guest's bond lives in RAM and
 * disappears with the power rail. It stays set until the next boot or a
 * factory reset: restoring GAPBOND_BOND_AUTO early would let a later bond
 * update flush the whole RAM table — guest included — back to Flash. */
static uint8_t g_guest_ram_mode = 0;

/* M2: set the moment an invite actually produced a bond. From then on
 * g_guest_ram_mode is latched for the rest of the power cycle — see
 * Peripheral_ClearInvite(). */
static uint8_t g_guest_bond_seen = 0;

/* Handle that is running SMP right now. The ROM reports PAIRING_STATE_BONDED
 * both when a bond is created *and* when an already-bonded peer reconnects, so
 * BONDED alone cannot separate a guest from the owner coming back. STARTED can:
 * it only fires when SMP actually runs. */
static uint16_t g_pairing_link = GAP_CONNHANDLE_INIT;

/* Bond count captured when the invite was issued. A reconnect leaves it alone;
 * a new bond — owner or guest — moves it up. Used as a second opinion for
 * Peripheral_IsNewBond(). */
static uint8_t g_invite_bond_base = 0;

/* M2: identity of the guest, captured at pairing time so the verdict outlives
 * the link it was made on. iOS routinely drops and reopens the GATT link right
 * after SMP, and a verdict keyed on the connection handle alone dies with the
 * old link — the guest then comes back holding owner rights. Measured on
 * KeyMod-T: the invited phone renamed the unit seconds after pairing, because
 * the rename ran on a handle the verdict never reached. The address lives in
 * RAM beside the verdict and dies with the power cycle, exactly like the bond
 * it describes. */
static uint8_t g_guest_addr[B_ADDR_LEN] = {0};
static uint8_t g_guest_addr_valid = 0;

/* Peer address SMP is running against, taken from PasscodeCB. The pairing
 * callback itself only hands back a handle, so this is the one place the
 * guest's address can be learned. */
static uint8_t g_pairing_addr[B_ADDR_LEN] = {0};

/* Link that queued the bytes currently sitting in RingMemBLE. The drain runs
 * in the USB task context, long after the BLE handler returned, so without
 * this the gate would see an untraceable frame and could not tell an owner's
 * split command from a guest's. */
static uint16_t g_ring_link = GAP_CONNHANDLE_INIT;

/* Set when a factory reset had to be requested while a link was up.
 * GAPBOND_ERASE_ALLBONDS is deferred by the ROM until every link is gone, so
 * erasing and rebooting in the same breath lost the erase and the old bonds
 * came back after the reset (observed on KeyMod-T: 0x22 0x02 answered 0x00 but
 * the bond count stayed at 2). The flag keeps SBP_SYSTEM_RESET_EVT from
 * rebooting until the links are down and the erase has actually landed. */
static uint8_t g_erase_bonds_pending = 0;
static uint8_t g_erase_retries = 0;

/* Brute-force guard. The PIN is six digits (10^6 values) and a guest link is
 * encrypted, so without a cap a guest could simply enumerate it. Five wrong
 * tries retire the link; reconnecting resets the counter. */
#define BLE_AUTHORITY_MAX_UNLOCK_FAILS 5u
static uint16_t g_unlock_fail_link = GAP_CONNHANDLE_INIT;
static uint8_t  g_unlock_fails = 0;

/* A visibility change while a link is up is deferred: the stack rejects
 * advertising-parameter changes on an active connection. */
static uint8_t g_adv_visibility_pending = 0;

/* Set while an advertising restart is scheduled through SBP_ADV_RESTART_EVT. */
static uint8_t g_adv_start_pending = 0;

/* Advertising is wanted while idle (a visibility apply asked for it and no
 * link is up).  Cleared when a link is adopted, test mode starts, or the
 * retry budget runs out. */
static uint8_t g_adv_want_on = 0;
static uint8_t g_adv_retry_count = 0;
/*********************************************************************
 * LOCAL FUNCTIONS
 */
static void Peripheral_ProcessTMOSMsg(tmos_event_hdr_t *pMsg);
static void peripheralStateNotificationCB(gapRole_States_t newState, gapRoleEvent_t *pEvent);
static void performPeriodicTask(void);
static void simpleProfileChangeCB(uint8_t paramID, uint8_t *pValue, uint16_t len);
static void peripheralParamUpdateCB(uint16_t connHandle, uint16_t connInterval,
                                    uint16_t connSlaveLatency, uint16_t connTimeout);
static void peripheralInitConnItem(peripheralConnItem_t *peripheralConnList);
static void peripheralRssiCB(uint16_t connHandle, int8_t rssi);
static void peripheralChar4Notify(uint8_t *pValue, uint16_t len);
static void Peripheral_RebuildAdvertData(uint8_t hide_name);
static void Peripheral_ApplyAdvVisibility(void);
static void Peripheral_RefreshAdvVisibility(void);
static uint8_t Peripheral_AdvIsRunning(void);
static void Peripheral_StartAdvertising(void);
static uint8_t Peripheral_InviteActive(void);
static void Peripheral_OpenHandoverWindow(uint8_t seconds);
static uint8_t Peripheral_WindowOpen(void);
static void Peripheral_SetAdvInterval(uint16_t units);
static void Peripheral_CloseHandoverWindow(void);
static void Peripheral_AdoptConnection(gapEstLinkReqEvent_t *event);
static uint8_t Peripheral_ConnParamsGood(void);
static uint8_t Peripheral_NotifyHandle(uint16_t conn_handle, uint8_t *SendBuf, uint8_t len);
static uint8_t Peripheral_NotifyAllConns(uint8_t *SendBuf, uint8_t len);
void        ble_usb_ServiceEvt(uint16_t connection_handle, ble_usb_evt_t *p_evt);
int         RingMem_Protection(uint8_t enable);
static void ble_eth_event_handler(ble_eth_evt_t *evt);
static void ble_eth_tx_event_trigger(void);
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
static uint8_t bridge_tx_handler(const uint8_t *data, uint16_t len);
#endif

static uint8_t Peripheral_IsCh9329ModeCommandFrame(const uint8_t *buf, uint16_t len)
{
    uint16_t frame_len;
    uint8_t sum = 0;
    uint16_t index;

    if (buf == NULL || len < 6) {
        return 0;
    }
    if (buf[0] != CH9329_FRAME_HEAD1 || buf[1] != CH9329_FRAME_HEAD2 || buf[3] != CMD_USB_WORK_MODE) {
        return 0;
    }

    frame_len = (uint16_t)(6u + buf[4]);
    if (len < frame_len) {
        return 0;
    }

    for (index = 0; index < (uint16_t)(frame_len - 1u); index++) {
        sum = (uint8_t)(sum + buf[index]);
    }
    return (sum == buf[frame_len - 1u]) ? 1u : 0u;
}

/* BLE-Eth ECM IP commands reuse the CH9329 0x22/0x23 command bytes, which are
 * also used by CH9329 BLE-security and BLE-set-name. Disambiguate on payload
 * shape so the BLE-Eth handlers stay reachable. CH9329 security frames carry a
 * single sub-command byte (0x01..0x03), CH9329 name frames carry name text,
 * whereas BLE-Eth GET carries one sub-command (0x00..0x06) and BLE-Eth SET
 * carries 9/13/21 bytes. BLE-Eth "reset to defaults" uses sub-command 0x04:
 * 0x03 must stay with CH9329 (bond count), otherwise a bond query would reset
 * the stored ECM IP configuration. */
static uint8_t Peripheral_IsBleEthEcmIpFrame(const uint8_t *buf, uint16_t len)
{
    if (buf == NULL || len < 6) {
        return 0;
    }
    if (buf[0] != CH9329_FRAME_HEAD1 || buf[1] != CH9329_FRAME_HEAD2) {
        return 0;
    }
    if (len < (uint16_t)(6u + buf[4])) {
        return 0;
    }

    switch (buf[3]) {
        case BLE_ETH_CMD_GET_ECM_IP:  /* 0x23 */
            return (buf[4] == 1u && buf[5] <= 0x06u) ? 1u : 0u;

        case BLE_ETH_CMD_SET_ECM_IP:  /* 0x22 */
            if (buf[4] == 1u) {
                return (buf[5] == 0x04u) ? 1u : 0u;
            }
            return (buf[4] == 9u || buf[4] == 13u || buf[4] == 21u) ? 1u : 0u;

        default:
            return 0;
    }
}

/* BLE-Eth command bytes owned by BLE_Eth_Parse(). These bytes do not collide
 * with CH9329 commands, so a frame carrying one must never also be written to
 * RingMemBLE: that would feed tunneled payload bytes into the HID/CH9329
 * parser and corrupt both streams. 0x22/0x23 are shared with CH9329 and are
 * disambiguated by Peripheral_IsBleEthEcmIpFrame() before this check. */
static uint8_t Peripheral_IsBleEthCommandByte(uint8_t cmd)
{
    switch (cmd)
    {
        case BLE_ETH_CMD_CONNECT:
        case BLE_ETH_CMD_DATA:
        case BLE_ETH_CMD_DISCONNECT:
        case BLE_ETH_CMD_PING:
        case BLE_ETH_CMD_NET_PING:
        case BLE_ETH_CMD_INFO:
        case BLE_ETH_CMD_SET_DEFAULT:
        case BLE_ETH_CMD_GET_DEFAULT:
            return 1;

        default:
            return 0;
    }
}

/*********************************************************************
 * @fn      Peripheral_IsCh9329CommandByte
 *
 * @brief   Check if a command byte is a CH9329 command that should be
 *          handled locally by the device (not forwarded to USB host).
 *
 * @param   cmd - Command byte to check
 *
 * @return  1 if CH9329 command, 0 otherwise (BLE-Eth or unknown)
 */
uint8_t Peripheral_IsCh9329CommandByte(uint8_t cmd)
{
    switch (cmd)
    {
        case CMD_GET_INFO:             /* 0x01 - Query device status: board version,
                                        *        USB enumeration state, keyboard LED
                                        *        indicators, and firmware version. */

        case CMD_SEND_KB_GENERAL_DATA: /* 0x02 - Send a standard USB HID keyboard
                                        *        report (modifier keys + 6 keycodes). */

        case CMD_SEND_KB_MEDIA_DATA:   /* 0x03 - Send media / consumer control keys
                                        *        (play, volume, brightness) or ACPI
                                        *        power keys (sleep, shutdown, wake). */

        case CMD_SEND_MS_ABS_DATA:     /* 0x04 - Send absolute-position mouse / stylus
                                        *        report (X, Y coordinates in device
                                        *        units, buttons, wheel). */

        case CMD_SEND_MS_REL_DATA:     /* 0x05 - Send relative-motion mouse report
                                        *        (delta X, delta Y, buttons, wheel). */

        case CMD_GET_PARA_CFG:         /* 0x08 - Read back the device's CH9329
                                        *        parameter configuration block
                                        *        (fixed 44-byte compatibility reply). */

        case CMD_SD_SWITCH:            /* 0x17 - Switch or query the SD card routing
                                        *        path (Openterface extension). */

        case CMD_DS18B20_GET_TEMP:     /* 0x18 - Issue a temperature measurement
                                        *        command to the DS18B20 onewire
                                        *        sensor (Openterface extension). */

        case CMD_BLE_ADV_PARAM:        /* 0x19 - Control BLE advertising parameters
                                        *        such as channel map selection and
                                        *        continuous-TX test mode (extension). */

        case CMD_BLE_SECURITY:         /* 0x22 - Manage BLE security / pairing:
                                        *        erase bonds, query bond count,
                                        *        set or read the pairing PIN
                                        *        (extension). */

        case CMD_BLE_SET_NAME:         /* 0x23 - Set BLE device name (persisted to
                                        *        Flash) or reset to factory default
                                        *        "KVM-GO" (Openterface extension). */

        case CMD_SET_ECM_IP_CONFIG:    /* 0x26 - Set ECM network IP configuration
                                        *        (host IP, dev IP, subnet, target IPs).
                                        *        Persisted to Flash (Openterface extension). */

        case CMD_GET_ECM_IP_CONFIG:    /* 0x27 - Get ECM network IP configuration
                                        *        from RAM cache, no Flash access
                                        *        (Openterface extension). */

        case CMD_USB_WORK_MODE:        /* 0x30 - Query or change the active USB
                                        *        personality (HID+ACM, HID+UAC+ACM,
                                        *        HID+ACM-Bridge, HID+ECM-Bridge)
                                        *        and trigger a reboot if changed. */

        case CMD_SYSTEM_RESET:         /* 0x31 - Trigger a system reset / reboot.
                                        *        Optionally reset BLE name to factory
                                        *        default "KVM-GO" if payload is 0x00. */

        case CMD_ENTER_ISP_MODE:       /* 0x32 - Prepare for ISP mode entry.
                                        *        Host uses control board to physically
                                        *        enter ISP mode (BOOT HIGH + power cycle). */

        case CMD_ISP_DEBUG:            /* 0x33 - ISP bootloader entry investigation.
                                        *        Phase 1 diagnostics to verify if
                                        *        CH32V208 supports software-triggered
                                        *        ROM bootloader entry. */

        case CMD_OTA_INFO:             /* 0x40 - Signed OTA: report installed
                                        *        version, rollback floor, limits
                                        *        and active session state. */

        case CMD_OTA_START:            /* 0x41 - Signed OTA: validate the 64-byte
                                        *        package header and open a session
                                        *        into the STAGING partition. */

        case CMD_OTA_DATA:             /* 0x42 - Signed OTA: append up to 128 bytes
                                        *        at the running offset; written to
                                        *        STAGING in 256-byte pages. */

        case CMD_OTA_APPLY:            /* 0x43 - Signed OTA: verify the staged
                                        *        image and reset into the bootloader
                                        *        to apply it. */

        case CMD_OTA_ABORT:            /* 0x44 - Signed OTA: abandon the current
                                        *        upload session. */
            return 1;

        default:
            return 0;
    }
}

/* HID reports: keyboard, media keys, absolute/relative mouse. The client
 * pushes these at input rate, so replying to each one would burn the
 * peripheral's TX budget and back-pressure the inbound writes. */
static uint8_t Peripheral_IsHidReportCommandByte(uint8_t cmd)
{
    switch (cmd)
    {
        case CMD_SEND_KB_GENERAL_DATA:
        case CMD_SEND_KB_MEDIA_DATA:
        case CMD_SEND_MS_ABS_DATA:
        case CMD_SEND_MS_REL_DATA:
            return 1;

        default:
            return 0;
    }
}

/*********************************************************************
 * @fn      Peripheral_SetBleCh9329Response
 *
 * @brief   Select where CH9329 responses go (USB queue, BLE, or nowhere).
 *
 * @param   mode - BLE_CH9329_RESP_USB / _BLE / _NONE
 */
void Peripheral_SetBleCh9329Response(uint8_t mode)
{
    g_ble_ch9329_response = mode;
}

/*********************************************************************
 * @fn      Peripheral_GetBleCh9329Response
 *
 * @brief   Check if BLE CH9329 response routing is enabled.
 *
 * @return  1 if enabled, 0 if disabled
 */
uint8_t Peripheral_GetBleCh9329Response(void)
{
    return g_ble_ch9329_response;
}

/*********************************************************************
 * @fn      Peripheral_SetCurrentLink
 *
 * @brief   Tag the BLE link a command arrived on. Set at the top of the GATT
 *          write handler and left in place while the command is dispatched
 *          synchronously; the deferred ring path sets GAP_CONNHANDLE_INIT.
 *
 * @param   conn_handle - link the frame arrived on, or GAP_CONNHANDLE_INIT
 */
void Peripheral_SetCurrentLink(uint16_t conn_handle)
{
    g_current_link = conn_handle;
}

/*********************************************************************
 * @fn      Peripheral_GetRingLink
 *
 * @brief   Link that owns the bytes queued in RingMemBLE, for the deferred
 *          path that parses them from the USB task. Returns PERIPHERAL_NO_LINK
 *          when nothing is queued or the link has since dropped (handles are
 *          reused, so a stale one must never be trusted).
 *
 * @return  connection handle, or PERIPHERAL_NO_LINK
 */
uint16_t Peripheral_GetRingLink(void)
{
    if (g_ring_link == GAP_CONNHANDLE_INIT) {
        return PERIPHERAL_NO_LINK;
    }
    if (g_ring_link != peripheralConnList.connHandle &&
        g_ring_link != g_second_conn_handle) {
        return PERIPHERAL_NO_LINK;
    }
    return g_ring_link;
}

/*********************************************************************
 * @fn      Peripheral_AuthorityAllowed
 *
 * @brief   Gate for credential / identity / configuration commands over BLE.
 *          USB is always trusted (plugging in is proof of possession and the
 *          recovery path). Over BLE only the link that paired with a one-time
 *          invite code is refused; every other link — in practice the phones
 *          and computers that paired with the long-term PIN — is allowed.
 *
 *          See the history note below for why the earlier criteria (bond
 *          count, then a PIN unlock) were dropped.
 */
uint8_t Peripheral_AuthorityAllowed(void)
{
    uint8_t link_known;

    /* M1 (2026-12-09): pairing is the credential. A peer that finished SMP
     * pairing already proved it knows either the long-term PIN or a valid
     * one-time invite code, so a bonded link needs no second proof.
     *
     * v1 counted bonds and locked the owner out on the first share. v2 asked
     * every link to re-prove the PIN with 0x22 0x0E, which turned "already
     * paired" into "not trusted" and made rename/invite look broken on a
     * shared unit. Both are gone.
     *
     * M2 (2026-12-09): the one distinction that is still meaningful is the
     * one the device witnesses at pairing time. Widget a one-time invite and
     * the bond is a guest; use the long-term PIN and it is the owner. The
     * guest handle is recorded in Peripheral_PairStateCB and cleared when the
     * link drops, so this is a per-link property, not a per-connection proof.
     */
    link_known = (g_current_link != GAP_CONNHANDLE_INIT &&
                  g_current_link != PERIPHERAL_NO_LINK) ? 1u : 0u;

    if (Peripheral_GetBleCh9329Response() == BLE_CH9329_RESP_USB)
    {
        /* USB, or a frame dispatched synchronously inside a BLE write that
         * already carried its link. Untagged means the USB wire. */
        if (!link_known || g_current_link != g_guest_link)
        {
            return 1u;
        }
        return 0u;
    }
    if (!link_known)
    {
        /* BLE frame whose link cannot be named: the deferred ring path, or one
         * that arrived after its link dropped. Fails closed — this is the
         * escape route a guest would otherwise use by splitting a frame so it
         * is parsed later with no owner attached. */
        return 0u;
    }
    (void)g_authorized_link;
    return (g_current_link == g_guest_link) ? 0u : 1u;
}

/*********************************************************************
 * PROFILE CALLBACKS
 */

// GAP Role Callbacks
static gapRolesCBs_t Peripheral_PeripheralCBs = {
    peripheralStateNotificationCB, // Profile State Change Callbacks
    peripheralRssiCB,              // When a valid RSSI is read from controller (not used by application)
    peripheralParamUpdateCB
};

// Broadcast Callbacks
static gapRolesBroadcasterCBs_t Broadcaster_BroadcasterCBs = {
    NULL, // Not used in peripheral role
    NULL  // Receive scan request callback
};

// GAP Bond Manager Callbacks
static void Peripheral_PairStateCB(uint16_t connectionHandle, uint8_t state, uint8_t status);
static void Peripheral_PasscodeCB(uint8_t *deviceAddr, uint16_t connectionHandle,
                                  uint8_t uiInputs, uint8_t uiOutputs);

static gapBondCBs_t Peripheral_BondMgrCBs = {
    Peripheral_PasscodeCB, // Supplies either a live invite code or the preset PIN
    Peripheral_PairStateCB // Pairing / Bonding state Callback
};

// Simple GATT Profile Callbacks
static simpleProfileCBs_t Peripheral_SimpleProfileCBs = {
    simpleProfileChangeCB // Characteristic value change callback
};

/*********************************************************************
 * @fn      Peripheral_RefreshPairingMode
 *
 * @brief   Allow new pairings only while a bond slot is free. Existing bonds
 *          keep reconnecting: they encrypt from a stored LTK and never send a
 *          pairing request, so NO_PAIRING does not touch them.
 *
 * @return  none
 */
#if (BLE_PAIR_MAX_BONDS > BLE_SNV_NUM)
#error "BLE_PAIR_MAX_BONDS exceeds BLE_SNV_NUM: the ROM has no sector for the extra slots"
#endif
static void Peripheral_RefreshPairingMode(void)
{
    uint8_t bondCount = 0;
    uint8_t pairMode;

    (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &bondCount);
    /* Pairing is accepted exactly while a bond slot is free. Existing bonds
     * keep reconnecting: they encrypt from a stored LTK and never send a
     * pairing request, so NO_PAIRING does not touch them. Sharing the device
     * with another phone therefore requires a free slot.
     *
     * A live invite bypasses the limit on purpose. Since M2 the guest's bond
     * is never written to SNV, so it occupies no slot at all; refusing the
     * pairing because the owner's slots are full would break sharing on a
     * unit that is already shared with everyone it can hold. */
    pairMode = ((bondCount >= BLE_PairConfig_GetMaxBonds()) && !Peripheral_InviteActive())
                   ? GAPBOND_PAIRING_MODE_NO_PAIRING
                   : GAPBOND_PAIRING_MODE_WAIT_FOR_REQ;
    (void)GAPBondMgr_SetParameter(GAPBOND_PERI_PAIRING_MODE, sizeof(uint8_t), &pairMode);
}

/*********************************************************************
 * @fn      Peripheral_RebuildAdvertData
 *
 * @brief   Rebuild advertising + scan response data from the current name.
 *
 * @param   hide_name - 1 to omit the name from advertising data (only the
 *          white-listed phones can read it from the scan response).
 *
 * @return  none
 */
static void Peripheral_RebuildAdvertData(uint8_t hide_name)
{
    uint8_t nameLen = (uint8_t)strlen(g_ble_name.name);
    uint8_t deviceNameLen = (uint8_t)(sizeof(attDeviceName) - 1u);

    if (nameLen > 20u) nameLen = 20u;
    if (deviceNameLen > 20u) deviceNameLen = 20u;

    tmos_memset(attDeviceName, 0, sizeof(attDeviceName));
    tmos_memcpy(attDeviceName, g_ble_name.name, deviceNameLen);

    /* Flags + service UUIDs first, then the name only if it still fits in
     * the 31-byte legacy advertisement (21 bytes used in single-service mode,
     * 25 in the dual-service transition, so names longer than 8 characters
     * travel in the scan response only). */
    advertDataLen = 0u;
    if (sizeof(advUuidPrefix) <= sizeof(advertData))
    {
        tmos_memcpy(advertData, advUuidPrefix, sizeof(advUuidPrefix));
        advertDataLen = (uint8_t)sizeof(advUuidPrefix);
    }
    if (!hide_name && ((uint16_t)advertDataLen + 2u + nameLen) <= (uint16_t)sizeof(advertData))
    {
        advertData[advertDataLen++] = (uint8_t)(nameLen + 1u);
        advertData[advertDataLen++] = GAP_ADTYPE_LOCAL_NAME_COMPLETE;
        tmos_memcpy(&advertData[advertDataLen], g_ble_name.name, nameLen);
        advertDataLen = (uint8_t)(advertDataLen + nameLen);
    }

    /* Name stays in the scan response: white-listed phones still see it. */
    scanRspDataLen = 0u;
    scanRspData[scanRspDataLen++] = (uint8_t)(nameLen + 1u);
    scanRspData[scanRspDataLen++] = GAP_ADTYPE_LOCAL_NAME_COMPLETE;
    tmos_memcpy(&scanRspData[scanRspDataLen], g_ble_name.name, nameLen);
    scanRspDataLen = (uint8_t)(scanRspDataLen + nameLen);

    scanRspData[scanRspDataLen++] = 0x05;
    scanRspData[scanRspDataLen++] = GAP_ADTYPE_SLAVE_CONN_INTERVAL_RANGE;
    scanRspData[scanRspDataLen++] = LO_UINT16(DEFAULT_DESIRED_MIN_CONN_INTERVAL);
    scanRspData[scanRspDataLen++] = HI_UINT16(DEFAULT_DESIRED_MIN_CONN_INTERVAL);
    scanRspData[scanRspDataLen++] = LO_UINT16(DEFAULT_DESIRED_MAX_CONN_INTERVAL);
    scanRspData[scanRspDataLen++] = HI_UINT16(DEFAULT_DESIRED_MAX_CONN_INTERVAL);

    /* Legacy scan response is 31 bytes. A 20-byte name plus the connection
     * interval field leaves 2 bytes - one short of the 3-byte TX power
     * structure - so drop that optional item instead of truncating the name. */
    if ((uint16_t)scanRspDataLen + 3u <= (uint16_t)sizeof(scanRspData))
    {
        scanRspData[scanRspDataLen++] = 0x02;
        scanRspData[scanRspDataLen++] = GAP_ADTYPE_POWER_LEVEL;
        scanRspData[scanRspDataLen++] = 0x00;
    }

    GGS_SetParameter(GGS_DEVICE_NAME_ATT, (uint16_t)(strlen(g_ble_name.name) + 1u),
                     (void *)g_ble_name.name);
    /* Advertise the same connection parameters we actually want (15 ms, no
     * latency, 1 s supervision). The WCH library default for the GAP
     * Peripheral Preferred Connection Parameters attribute (0x2A04) is
     * 100-200 ms / 10 s; BlueZ reads it and renegotiates the link to ~195 ms,
     * which breaks the latency assumptions of the BLE tunnel and makes
     * Peripheral_ConnParamsGood() reject the link. */
    {
        gapPeriConnectParams_t ppcp;
        ppcp.intervalMin = DEFAULT_DESIRED_MIN_CONN_INTERVAL;
        ppcp.intervalMax = DEFAULT_DESIRED_MAX_CONN_INTERVAL;
        ppcp.latency     = DEFAULT_DESIRED_SLAVE_LATENCY;
        ppcp.timeout     = DEFAULT_DESIRED_CONN_TIMEOUT;
        (void)GGS_SetParameter(GGS_PERI_CONN_PARAM_ATT, (uint8_t)sizeof(ppcp), &ppcp);
    }
    (void)GAPRole_SetParameter(GAPROLE_SCAN_RSP_DATA, scanRspDataLen, scanRspData);
    (void)GAPRole_SetParameter(GAPROLE_ADVERT_DATA, advertDataLen, advertData);
}

/*********************************************************************
 * @fn      Peripheral_ApplyAdvVisibility
 *
 * @brief   Apply the configured visibility policy to the advertising set.
 *          Must be called with no active connection.
 *
 * @details The enable step is deferred through SBP_ADV_RESTART_EVT. Stopping
 *          advertising is asynchronous in the role layer: if we set the
 *          enable flag back to TRUE in the same call, the role's own
 *          GAP_END_DISCOVERABLE_DONE_EVENT can arrive afterwards and clear
 *          the flag again, leaving the device permanently silent. Scheduling
 *          the restart 200 ms out guarantees that event has been processed.
 *
 * @return  none
 */
static void Peripheral_ApplyAdvVisibility(void)
{
    uint8_t bondCount = 0;
    uint8_t restricted;
    uint8_t policy;
    uint8_t adv_enable = FALSE;

    (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &bondCount);
    restricted = ((BLE_PairConfig_GetVisibility() == BLE_PAIR_VISIBILITY_BONDED) &&
                  (bondCount > 0u)) ? 1u : 0u;
    /* A live invite or an open handover window always advertises openly: the
     * invited phone is not bonded yet, so a whitelist would block its scan
     * and connection requests. */
    if (Peripheral_InviteActive() || g_window_open) {
        restricted = 0u;
    }

    /* Filter policy and advertising data only take effect after a stop/start. */
    (void)GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(adv_enable), &adv_enable);

    if (restricted)
    {
        uint8_t auto_sync = TRUE;
        policy = GAP_FILTER_POLICY_WHITE;
        /* Rebuild the white list from the bond records on every policy refresh
         * so newly added bonds are included and erased ones are dropped. */
        (void)GAPBondMgr_SetParameter(GAPBOND_AUTO_SYNC_WL, sizeof(auto_sync), &auto_sync);
        /* Phones rotate their private addresses; the resolving list lets the
         * controller match them against the stored IRKs. */
        (void)GAPBondMgr_SetParameter(GAPBOND_AUTO_SYNC_RL, sizeof(auto_sync), &auto_sync);
    }
    else
    {
        policy = GAP_FILTER_POLICY_ALL;
    }
    (void)GAPRole_SetParameter(GAPROLE_ADV_FILTER_POLICY, sizeof(policy), &policy);

    Peripheral_RebuildAdvertData(restricted);

    /* Deferred restart: see the function comment. If a link comes up before
     * the event fires, the handler skips the restart and the terminate path
     * re-applies the policy when that link goes away. */
    g_adv_want_on = 0u;
    g_adv_retry_count = 0u;
    (void)tmos_stop_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT);
    g_adv_start_pending = 1u;
    (void)tmos_start_task(Peripheral_TaskID, SBP_ADV_RESTART_EVT, SBP_ADV_RESTART_DELAY);
}

/*********************************************************************
 * @fn      Peripheral_AdvIsRunning
 *
 * @brief   Report whether the role layer is really advertising.
 *
 * @details GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, TRUE) returns
 *          SUCCESS even when it only stores the flag.  A late asynchronous
 *          GAP_END_DISCOVERABLE_DONE_EVENT zeroes gapRole_AdvEnabled again
 *          and the device stays silent (seen after concurrent USB load:
 *          no advertising for 8-43 s after a disconnect).  Only the role
 *          state plus the enable flag tell whether advertising is active.
 *
 * @return  1 when advertising, 0 otherwise
 */
static uint8_t Peripheral_AdvIsRunning(void)
{
    uint8_t enabled = FALSE;
    uint8_t state = 0;

    (void)GAPRole_GetParameter(GAPROLE_ADVERT_ENABLED, &enabled);
    (void)GAPRole_GetParameter(GAPROLE_STATE, &state);
    return (enabled && ((state & 0x0Fu) == GAPROLE_ADVERTISING)) ? 1u : 0u;
}

/*********************************************************************
 * @fn      Peripheral_StartAdvertising
 *
 * @brief   Enable advertising and arm the verification/retry event.
 *
 * @return  none
 */
static void Peripheral_StartAdvertising(void)
{
    uint8_t adv_enable = TRUE;

    g_adv_want_on = 1u;
    (void)GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(adv_enable), &adv_enable);
    (void)tmos_start_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT, SBP_ADV_VERIFY_DELAY);
}

/*********************************************************************
 * @fn      Peripheral_RefreshAdvVisibility
 *
 * @brief   Refresh advertising visibility after a bond, disconnect or
 *          configuration change. Defers while a link is up.
 *
 * @return  none
 */
static void Peripheral_RefreshAdvVisibility(void)
{
    if (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT)
    {
        g_adv_visibility_pending = 1u;
        return;
    }
    g_adv_visibility_pending = 0u;
    Peripheral_ApplyAdvVisibility();
}

/*********************************************************************
 * @fn      Peripheral_SetBondPersistence
 *
 * @brief   Turn SNV persistence for new bonds on or off.
 *
 * @details GAPBOND_BOND_AUTO is a table-wide switch, so it has to be set
 *          from the pairing that is about to run rather than once per invite.
 *          M2 arms it off when 0x22 0x0A hands out a code and used to leave it
 *          off until the next boot; that latched the guest rule onto every
 *          later pairing in the same power cycle, including the owner's. The
 *          measurement that ended that design: on KeyMod-T, pairing with 666666
 *          after a guest session produced a RAM-only bond, the rename reboot
 *          destroyed it, and the phone was then locked out with a pairing error
 *          it had no way to clear.
 *
 *          PasscodeCB now decides per pairing: the invite is live, so the
 *          bond stays in RAM; otherwise the peer proved the long-term PIN and
 *          the bond must survive a power cycle.
 *
 * @return  none
 */
static void Peripheral_SetBondPersistence(uint8_t on)
{
    uint8_t bond_auto = on ? TRUE : FALSE;

    (void)GAPBondMgr_SetParameter(GAPBOND_BOND_AUTO, sizeof(uint8_t), &bond_auto);
    g_guest_ram_mode = on ? 0u : 1u;
}

/*********************************************************************
 * @fn      Peripheral_ClearInvite
 *
 * @brief   Drop the one-time invite code. Called after a successful pairing,
 *          on explicit cancel, and on factory reset.
 */
static void Peripheral_ClearInvite(void)
{
    g_inviteToken = 0;
    g_inviteExpireTicks = 0;
    g_inviteValid = 0;
    /* M2: an invite that expired or was cancelled never produced a guest, so
     * bond persistence can go back to the ROM default right away — there is
     * nothing in RAM to protect. A window that a guest did open is left alone
     * here: PasscodeCB re-decides on the next pairing, and restoring the flag
     * now would only risk flushing the guest's RAM record into SNV. */
    if (g_guest_ram_mode && !g_guest_bond_seen)
    {
        Peripheral_SetBondPersistence(1);
    }
}

static uint8_t Peripheral_InviteActive(void)
{
    if (!g_inviteValid) {
        return 0;
    }
    /* Signed difference keeps the comparison correct across clock wrap. */
    return ((int32_t)(TMOS_GetSystemClock() - g_inviteExpireTicks) < 0) ? 1u : 0u;
}

static uint16_t Peripheral_InviteRemainingSec(void)
{
    if (!Peripheral_InviteActive()) {
        return 0;
    }
    return (uint16_t)((g_inviteExpireTicks - TMOS_GetSystemClock()) / TMOS_TICKS_PER_SEC);
}

/* TRUE when the given peer address belongs to the connection that was up when
 * the invite was issued (i.e. the previous owner). */
static uint8_t Peripheral_IsOwnerAddr(uint8_t addr_type, const uint8_t *addr)
{
    return ((g_owner_addr_type == addr_type) &&
            (tmos_memcmp(g_owner_addr, addr, B_ADDR_LEN) == TRUE)) ? 1u : 0u;
}

/*********************************************************************
 * @fn      Peripheral_WindowOpen
 *
 * @brief   TRUE while the handover window (0x22 0x0D) is open.
 */
static uint8_t Peripheral_WindowOpen(void)
{
    if (!g_window_open) {
        return 0;
    }
    return ((int32_t)(TMOS_GetSystemClock() - g_windowExpireTicks) < 0) ? 1u : 0u;
}

/*********************************************************************
 * @fn      Peripheral_SetAdvInterval
 *
 * @brief   Set the advertising interval (both bounds to the same value,
 *          units of 625 us). The window runs at the spec-minimum cadence;
 *          the normal policy restores DEFAULT_ADVERTISING_INTERVAL.
 */
static void Peripheral_SetAdvInterval(uint16_t units)
{
    (void)GAP_SetParamValue(TGAP_DISC_ADV_INT_MIN, units);
    (void)GAP_SetParamValue(TGAP_DISC_ADV_INT_MAX, units);
}

/*********************************************************************
 * @fn      Peripheral_CloseHandoverWindow
 *
 * @brief   Close the handover window: clear the state, revoke the pending
 *          old-link drop and the closing-soon LED warning, restore the
 *          normal advertising cadence and pairing mode. Callers add the
 *          visibility refresh they need (deferred on a live link).
 *
 * @return  none
 */
static void Peripheral_CloseHandoverWindow(void)
{
    if (!g_window_open) {
        return;
    }
    g_window_open = 0u;
    (void)tmos_stop_task(Peripheral_TaskID, SBP_SHARE_DISCONNECT_EVT);
    (void)tmos_stop_task(Peripheral_TaskID, SBP_WINDOW_WARN_EVT);
    Peripheral_SetAdvInterval(DEFAULT_ADVERTISING_INTERVAL);
    Peripheral_RefreshPairingMode();
}

/*********************************************************************
 * @fn      Peripheral_OpenHandoverWindow
 *
 * @brief   Open the handover window for the invited phone. Called by the
 *          invite command (0x22 0x0A, default duration) and by the explicit
 *          window command (0x22 0x0D, app-supplied duration).
 *
 *          Bonds are never erased. Two states, no timing guess:
 *
 *          - Idle: advertise connectably right away (legacy ADV_IND, forced
 *            open by the visibility guards).
 *          - Connected: the old link is dropped ~400 ms after the command
 *            response has left, then the idle path advertises. Keeping the
 *            old link while a second phone connects is not possible on this
 *            ROM: legacy advertising while connected is forced to NONCONN,
 *            and the BLE 5.0 extended-connectable experiment failed on
 *            hardware (neither iOS nor Android could connect through it).
 *
 *          When the window lapses the normal visibility policy resumes and
 *          the owner simply reconnects.
 *
 * @return  none
 */
static void Peripheral_OpenHandoverWindow(uint8_t seconds)
{
    g_windowExpireTicks = TMOS_GetSystemClock() + (uint32_t)seconds * TMOS_TICKS_PER_SEC;
    g_window_open = 1u;

    /* Fast advertising cadence for the window: phones find the device in one
     * or two scan sweeps. Restored by Peripheral_CloseHandoverWindow(). */
    Peripheral_SetAdvInterval(HANDOVER_ADV_INTERVAL);

    Peripheral_RefreshPairingMode();

    /* Both parties see the deadline coming: a fast LED blink for the last
     * HANDOVER_WINDOW_WARN_SEC seconds. Stopped with the window. */
    (void)tmos_start_task(Peripheral_TaskID, SBP_WINDOW_WARN_EVT,
                          (uint32_t)(seconds - HANDOVER_WINDOW_WARN_SEC) * TMOS_TICKS_PER_SEC);

    if (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT)
    {
        /* The command response needs a moment to leave over the same link
         * (a connection event is at most 40 ms; 400 ms is a transport bound,
         * not a race guess). The SBP_SHARE_DISCONNECT_EVT handler then drops
         * the link, and the terminate path opens the advertising. */
        (void)tmos_start_task(Peripheral_TaskID, SBP_SHARE_DISCONNECT_EVT,
                              SBP_SHARE_DISCONNECT_DELAY);
        /* Keep the periodic task armed so the window expires on time. */
        (void)tmos_start_task(Peripheral_TaskID, SBP_PERIODIC_EVT, SBP_PERIODIC_EVT_PERIOD);
    }
    else
    {
        Peripheral_RefreshAdvVisibility();
        /* The periodic task normally tracks the link; keep it alive here so
         * the window expires (and advertising policy resets) while idle. */
        (void)tmos_start_task(Peripheral_TaskID, SBP_PERIODIC_EVT, SBP_PERIODIC_EVT_PERIOD);
    }
}

/*********************************************************************
 * @fn      Peripheral_PasscodeCB
 *
 * @brief   Supply the passkey during BLE pairing. While a live invite code
 *          exists it is used instead of the persistent PIN; after a successful
 *          bond PairStateCB consumes it. Otherwise the preset PIN is returned,
 *          which keeps the previous fixed-PIN behaviour intact.
 */
static void Peripheral_PasscodeCB(uint8_t *deviceAddr, uint16_t connectionHandle,
                                  uint8_t uiInputs, uint8_t uiOutputs)
{
    uint32_t passcode;

    (void)uiInputs;
    (void)uiOutputs;

    /* Remember who is pairing: the state callback only reports a handle, and
     * the handle is gone by the time the guest reconnects. The compare is on
     * the six address bytes alone — PasscodeCB gets no address type. */
    if (deviceAddr != NULL)
    {
        tmos_memcpy(g_pairing_addr, deviceAddr, B_ADDR_LEN);
        g_pairing_link = connectionHandle;
    }

    /* M2: persistence is decided per pairing, before SMP writes anything.
     * A live invite means this is the guest's exchange, so its bond stays in
     * RAM and the power cycle ends it. Anything else means the peer sent the
     * long-term PIN, and that bond has to reach SNV: leaving the flag off
     * because a guest passed through earlier in the same power cycle locks the
     * owner out after the next reboot (see Peripheral_SetBondPersistence). */
    if (Peripheral_InviteActive())
    {
        Peripheral_SetBondPersistence(0);
        passcode = g_inviteToken;
    }
    else
    {
        Peripheral_SetBondPersistence(1);
        passcode = BLE_PairConfig_GetEffectivePin();
    }
    (void)GAPBondMgr_PasscodeRsp(connectionHandle, SUCCESS, passcode);
}

/*********************************************************************
 * @fn      Peripheral_IsNewBond
 *
 * @brief   Did this pairing create a bond, or did an existing one just get
 *          reused? Only a new bond can be evidence of a guest.
 *
 * @return  1 when SMP ran on this handle, or the bond table grew since the
 *          invite was issued.
 */
static uint8_t Peripheral_IsNewBond(uint16_t connectionHandle)
{
    uint8_t count = 0;

    if (g_pairing_link == connectionHandle)
    {
        return 1u;
    }
    /* Fallback for a stack that skips STARTED: a new bond grows the table, a
     * reconnect leaves it where it was. */
    (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &count);
    return (count > g_invite_bond_base) ? 1u : 0u;
}

/*********************************************************************
 * @fn      Peripheral_PairStateCB
 *
 * @brief   Bond manager pairing state callback: LED feedback plus slot
 *          bookkeeping.
 *
 * @return  none
 */
static void Peripheral_PairStateCB(uint16_t connectionHandle, uint8_t state, uint8_t status)
{
    if (state == GAPBOND_PAIRING_STATE_STARTED)
    {
        /* SMP is running on this handle, so whatever bond comes out of it is
         * new. A reconnect that reuses an existing bond never gets here — but
         * the ROM *does* report PAIRING_STATE_BONDED for it, which is why the
         * guest verdict cannot be taken from BONDED alone (measured on
         * KeyMod-T: the owner's own phone reconnected during an invite window
         * and was judged a guest, losing rename and re-share). */
        g_pairing_link = connectionHandle;
        return;
    }

    if ((state == GAPBOND_PAIRING_STATE_COMPLETE ||
         state == GAPBOND_PAIRING_STATE_BONDED) && status == SUCCESS)
    {
        /* M2: the credential used at this exact moment is the only guest
         * evidence the device will ever have. A live invite plus a pairing
         * that actually ran means this peer joined as a guest, so its link is
         * marked and every management command on it is refused; the KVM path
         * is left alone.
         *
         * Both COMPLETE and BONDED count as "the pairing finished". 0x22 0x0A
         * arms GAPBOND_BOND_AUTO=0, and a stack that stops persisting is free
         * to stop reporting the flash-save stages — the guest verdict must not
         * hang on which of the two callbacks arrives. The handle alone is not
         * enough either: iOS reopens the GATT link right after SMP, so the
         * peer address is recorded here and re-applied on every new link in
         * Peripheral_LinkEstablished().
         *
         * Consume the invite only when a new bond really appeared: an owner
         * reconnect in the middle of a share must not burn the code the guest
         * is about to use. The handover window closes either way. The link is
         * still up, so advertising changes apply on disconnect. */
        if (Peripheral_InviteActive() && Peripheral_IsNewBond(connectionHandle))
        {
            g_guest_link = connectionHandle;
            g_guest_bond_seen = 1;
            tmos_memcpy(g_guest_addr, g_pairing_addr, B_ADDR_LEN);
            g_guest_addr_valid = 1;
            Peripheral_ClearInvite();
        }
        else if (g_pairing_link == connectionHandle)
        {
            /* M2: SMP really ran and the invite did not claim it, so the peer
             * sent the long-term PIN. That is the strongest owner evidence the
             * device ever gets, and it has to retire the address marker.
             *
             * Without this the marker is sticky for the whole power cycle: a
             * phone that joined as a guest earlier and then re-paired with the
             * long-term code kept its old address in g_guest_addr, so
             * Peripheral_LinkEstablished() re-applied the guest verdict on
             * every reconnect and rename answered 0xE7 on a link that had just
             * proved the owner PIN (measured on KeyMod-T: rename refused right
             * after a successful 666666 pairing).
             *
             * The guard is g_pairing_link, not BONDED: a guest reconnecting on
             * its RAM bond also reports BONDED, and promoting it here would
             * hand a spent code the owner's rights. */
            g_guest_addr_valid = 0;
            tmos_memset(g_guest_addr, 0, B_ADDR_LEN);
            if (g_guest_link == connectionHandle)
            {
                g_guest_link = GAP_CONNHANDLE_INIT;
            }
        }
        g_pairing_link = GAP_CONNHANDLE_INIT;
        Peripheral_CloseHandoverWindow();
        g_ble_led_state = 5; /* pairing succeeded */
        tmos_start_task(Peripheral_TaskID, SBP_PAIR_LED_EVT, PERIPHERAL_PAIR_FEEDBACK_TICKS);
        Peripheral_RefreshPairingMode();
        /* The link is still up; the policy is applied on disconnect. */
        Peripheral_RefreshAdvVisibility();
    }
    else if (state == GAPBOND_PAIRING_STATE_COMPLETE && status != SUCCESS)
    {
        /* A failed pairing must not leave a handle looking like "SMP is
         * running on it": the next BONDED on that handle is a plain reconnect
         * and could otherwise be mistaken for a fresh guest. */
        if (g_pairing_link == connectionHandle)
        {
            g_pairing_link = GAP_CONNHANDLE_INIT;
        }
        g_ble_led_state = 6; /* wrong PIN or rejected pairing */
        tmos_start_task(Peripheral_TaskID, SBP_PAIR_LED_EVT, PERIPHERAL_PAIR_FEEDBACK_TICKS);
    }
}

/*********************************************************************
 * @fn      Peripheral_FactoryResetSecurity
 *
 * @brief   Erase every bond, drop the PIN override, restore a single bond
 *          slot and make the device visible to every scanner again. Shared
 *          by the 0x22 erase command and the 5 s button hold.
 *
 * @return  none
 */
void Peripheral_FactoryResetSecurity(void)
{
    uint8_t auto_sync = TRUE;
    uint8_t bond_auto = TRUE;
    uint8_t links_up;

    links_up = (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT ||
                g_second_conn_handle != GAP_CONNHANDLE_INIT) ? 1u : 0u;

    (void)GAPBondMgr_SetParameter(GAPBOND_ERASE_ALLBONDS, 0, NULL);
    /* The ROM defers that erase while a link is active. Remember the debt so
     * the reset path can settle it after the links drop instead of rebooting
     * over an unerased SNV. */
    g_erase_bonds_pending = links_up;
    /* Re-sync with an empty bond table, dropping stale white-list / resolving
     * list entries from the previous owner. */
    (void)GAPBondMgr_SetParameter(GAPBOND_AUTO_SYNC_WL, sizeof(auto_sync), &auto_sync);
    (void)GAPBondMgr_SetParameter(GAPBOND_AUTO_SYNC_RL, sizeof(auto_sync), &auto_sync);
    /* M2: a reset wipes both the RAM bonds and the guest bookkeeping, so
     * persistence goes back to the ROM default. */
    (void)GAPBondMgr_SetParameter(GAPBOND_BOND_AUTO, sizeof(uint8_t), &bond_auto);
    g_guest_ram_mode = 0;
    g_guest_bond_seen = 0;
    g_guest_link = GAP_CONNHANDLE_INIT;
    g_pairing_link = GAP_CONNHANDLE_INIT;
    g_invite_bond_base = 0;
    g_guest_addr_valid = 0;
    tmos_memset(g_guest_addr, 0, B_ADDR_LEN);
    tmos_memset(g_pairing_addr, 0, B_ADDR_LEN);
    (void)BLE_PairConfig_ResetAll();
    Peripheral_ClearInvite();
    Peripheral_CloseHandoverWindow();
    Peripheral_RefreshPairingMode();
    Peripheral_RefreshAdvVisibility();
}

/*********************************************************************
 * PUBLIC FUNCTIONS
 */

/*********************************************************************
 * @fn      Peripheral_Init
 *
 * @brief   Initialization function for the Peripheral App Task.
 *          This is called during initialization and should contain
 *          any application specific initialization (ie. hardware
 *          initialization/setup, table initialization, power up
 *          notificaiton ... ).
 *
 * @param   task_id - the ID assigned by TMOS.  This ID should be
 *                    used to send messages and set timers.
 *
 * @return  none
 */
void Peripheral_Init()
{
    Peripheral_TaskID = TMOS_ProcessEventRegister(Peripheral_ProcessEvent);

    // 【Compile-time guarantee】KVM-GO: true initialization; MiniKVM: empty macro expansion
    BLE_NameConfig_Init();
    BLE_PairConfig_Init();

    // Setup the GAP Peripheral Role Profile
    {
        uint8_t  initial_advertising_enable = FALSE;
        uint16_t desired_min_interval = DEFAULT_DESIRED_MIN_CONN_INTERVAL;
        uint16_t desired_max_interval = DEFAULT_DESIRED_MAX_CONN_INTERVAL;

        /* Advertising data is built by Peripheral_ApplyAdvVisibility() after
         * the bond count has been read, so the first advertising burst already
         * honours the configured visibility policy. */
        GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(uint8_t), &initial_advertising_enable);
        GAPRole_SetParameter(GAPROLE_MIN_CONN_INTERVAL, sizeof(uint16_t), &desired_min_interval);
        GAPRole_SetParameter(GAPROLE_MAX_CONN_INTERVAL, sizeof(uint16_t), &desired_max_interval);
    }

    {
        uint16_t advInt = DEFAULT_ADVERTISING_INTERVAL;

        // Set advertising interval
        GAP_SetParamValue(TGAP_DISC_ADV_INT_MIN, advInt);
        GAP_SetParamValue(TGAP_DISC_ADV_INT_MAX, advInt);

        // Enable scan req notify
        GAP_SetParamValue(TGAP_ADV_SCAN_REQ_NOTIFY, ENABLE);
    }

    // Setup the GAP Bond Manager
    {
        uint32_t passkey = BLE_PairConfig_GetEffectivePin();
        uint8_t  pairMode = GAPBOND_PAIRING_MODE_WAIT_FOR_REQ;
        uint8_t  mitm = TRUE;
        uint8_t  bonding = TRUE;
        uint8_t  ioCap = GAPBOND_IO_CAP_DISPLAY_ONLY;
        uint8_t  eraseAuto = FALSE;
        uint8_t  bondAuto = TRUE;

        GAPBondMgr_SetParameter(GAPBOND_PERI_DEFAULT_PASSCODE, sizeof(uint32_t), &passkey);
        GAPBondMgr_SetParameter(GAPBOND_PERI_PAIRING_MODE, sizeof(uint8_t), &pairMode);
        GAPBondMgr_SetParameter(GAPBOND_PERI_MITM_PROTECTION, sizeof(uint8_t), &mitm);
        GAPBondMgr_SetParameter(GAPBOND_PERI_IO_CAPABILITIES, sizeof(uint8_t), &ioCap);
        GAPBondMgr_SetParameter(GAPBOND_PERI_BONDING_ENABLED, sizeof(uint8_t), &bonding);
        /* The ROM default is ON: a pairing that overflows the bond table would
         * silently erase every trusted phone. Slots are gated by
         * Peripheral_RefreshPairingMode() instead. */
        GAPBondMgr_SetParameter(GAPBOND_ERASE_AUTO, sizeof(uint8_t), &eraseAuto);
        GAPBondMgr_SetParameter(GAPBOND_BOND_AUTO, sizeof(uint8_t), &bondAuto);

        Peripheral_RefreshPairingMode();
    }

    // Initialize GATT attributes
    GGS_AddService(GATT_ALL_SERVICES);           // GAP
    GATTServApp_AddService(GATT_ALL_SERVICES);   // GATT attributes
    DevInfo_AddService();                        // Device Information Service
    ble_usb_add_service(ble_usb_ServiceEvt);

    // Setup the SimpleProfile Characteristic Values
    {
        uint8_t charValue1[SIMPLEPROFILE_CHAR1_LEN] = {1};
        uint8_t charValue2[SIMPLEPROFILE_CHAR2_LEN] = {2};
        // uint8_t charValue3[SIMPLEPROFILE_CHAR3_LEN] = {3};
        // uint8_t charValue4[SIMPLEPROFILE_CHAR4_LEN] = {4};
        // uint8_t charValue5[SIMPLEPROFILE_CHAR5_LEN] = {1, 2, 3, 4, 5};

        SimpleProfile_SetParameter(SIMPLEPROFILE_CHAR1, SIMPLEPROFILE_CHAR1_LEN, charValue1);
        SimpleProfile_SetParameter(SIMPLEPROFILE_CHAR2, SIMPLEPROFILE_CHAR2_LEN, charValue2);
        // SimpleProfile_SetParameter(SIMPLEPROFILE_CHAR3, SIMPLEPROFILE_CHAR3_LEN, charValue3);
        // SimpleProfile_SetParameter(SIMPLEPROFILE_CHAR4, SIMPLEPROFILE_CHAR4_LEN, charValue4);
        // SimpleProfile_SetParameter(SIMPLEPROFILE_CHAR5, SIMPLEPROFILE_CHAR5_LEN, charValue5);
    }

    // Init Connection Item — must precede the visibility refresh, which
    // checks the connection handle before touching advertising parameters.
    peripheralInitConnItem(&peripheralConnList);

    // Start advertising with the configured policy applied (name attribute is
    // now registered, so Peripheral_RebuildAdvertData() can update it).
    Peripheral_RefreshAdvVisibility();

    // Register callback with SimpleGATTprofile
    SimpleProfile_RegisterAppCBs(&Peripheral_SimpleProfileCBs);

    // Register receive scan request callback
    GAPRole_BroadcasterSetCB(&Broadcaster_BroadcasterCBs);

    // Setup a delayed profile startup
    tmos_set_event(Peripheral_TaskID, SBP_START_DEVICE_EVT);

    RingMemInit(&RingMemUSB, RingMemUSBBuf, 512, RingMem_Protection);
    RingMemInit(&RingMemBLE, RingMemBLEBuf, 512, RingMem_Protection);

    /* Initialize BLE-Eth tunneling protocol */
    BLE_Eth_Init(ble_eth_event_handler);

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
    /* Hook the active Ethernet bridge into the BLE-Eth reverse path.  In
     * runtime-profile builds both bridges are compiled and the active mode
     * decides which one serves the tunnel. */
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
    ECM_Bridge_SetBleTxCallback(ble_eth_tx_event_trigger);
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    NCM_Bridge_SetBleTxCallback(ble_eth_tx_event_trigger);
#endif
    BLE_Eth_SetEcmtxCb(bridge_tx_handler);
#endif
}

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
/* Send an Ethernet frame from BLE-Eth to the active bridge.  Returns the
 * bridge queue result so the tunnel can avoid advancing TCP sequence numbers
 * for frames that were dropped. */
static uint8_t bridge_tx_handler(const uint8_t *data, uint16_t len)
{
#if USB_WORK_MODE_COMPILES_BRIDGE_NCM
    if (USB_ModeConfig_ActiveModeBridgeNcm())
    {
        return NCM_Bridge_SendRawFrame(data, len);
    }
#endif
#if USB_WORK_MODE_COMPILES_BRIDGE_ECM
    if (USB_ModeConfig_ActiveModeBridgeEcm())
    {
        return ECM_Bridge_SendRawFrame(data, len);
    }
#endif
    return 0;
}
#endif

/* Trigger BLE-Eth TX event when target frame data is pushed via BLE */
static void ble_eth_tx_event_trigger(void)
{
    tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);
}

/*********************************************************************
 * @fn      peripheralInitConnItem
 *
 * @brief   Init Connection Item
 *
 * @param   peripheralConnList -
 *
 * @return  NULL
 */
static void peripheralInitConnItem(peripheralConnItem_t *peripheralConnList)
{
    peripheralConnList->connHandle = GAP_CONNHANDLE_INIT;
    peripheralConnList->connInterval = 0;
    peripheralConnList->connSlaveLatency = 0;
    peripheralConnList->connTimeout = 0;
}

/*********************************************************************
 * @fn      Peripheral_GetConnHandle
 *
 * @brief   Get the current BLE connection handle
 *
 * @return  Connection handle, or GAP_CONNHANDLE_INIT if not connected
 */
uint16_t Peripheral_GetConnHandle(void)
{
    return peripheralConnList.connHandle;
}

/*********************************************************************
 * @fn      Peripheral_ProcessEvent
 *
 * @brief   Peripheral Application Task event processor.  This function
 *          is called to process all events for the task.  Events
 *          include timers, messages and any other user defined events.
 *
 * @param   task_id - The TMOS assigned task ID.
 * @param   events - events to process.  This is a bit map and can
 *                   contain more than one event.
 *
 * @return  events not processed
 */
volatile uint32_t g_dbg_pe_cnt = 0;
volatile uint16_t g_dbg_pe_events = 0;
volatile uint16_t g_dbg_term_cnt = 0;
volatile uint8_t  g_dbg_term_reason = 0xEE;
volatile uint8_t  g_dbg_term_status = 0xEE;
volatile uint16_t g_dbg_term_handle = 0xFFFF;
volatile uint32_t g_dbg_term_ms = 0;

uint16_t Peripheral_ProcessEvent(uint8_t task_id, uint16_t events)
{
    g_dbg_pe_cnt++; g_dbg_pe_events = events;
    //  VOID task_id; // TMOS required parameter that isn't used in this function

    if(events & SYS_EVENT_MSG)
    {
        uint8_t *pMsg;

        if((pMsg = tmos_msg_receive(Peripheral_TaskID)) != NULL)
        {
            Peripheral_ProcessTMOSMsg((tmos_event_hdr_t *)pMsg);
            // Release the TMOS message
            tmos_msg_deallocate(pMsg);
        }
        // return unprocessed events
        return (events ^ SYS_EVENT_MSG);
    }

    if(events & SBP_START_DEVICE_EVT)
    {
        // Start the Device
        GAPRole_PeripheralStartDevice(Peripheral_TaskID, &Peripheral_BondMgrCBs, &Peripheral_PeripheralCBs);
        return (events ^ SBP_START_DEVICE_EVT);
    }

    if(events & SBP_PERIODIC_EVT)
    {
        // Restart timer
        if(SBP_PERIODIC_EVT_PERIOD)
        {
            tmos_start_task(Peripheral_TaskID, SBP_PERIODIC_EVT, SBP_PERIODIC_EVT_PERIOD);
        }
        // Perform periodic application task
        performPeriodicTask();
        return (events ^ SBP_PERIODIC_EVT);
    }

    if(events & SBP_PARAM_UPDATE_EVT)
    {
        // Send connect param update request only if the link is still worse
        // than desired (the host may have updated the parameters meanwhile).
        if (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT &&
            !Peripheral_ConnParamsGood()) {
            GAPRole_PeripheralConnParamUpdateReq(peripheralConnList.connHandle,
                                                 DEFAULT_DESIRED_MIN_CONN_INTERVAL,
                                                 DEFAULT_DESIRED_MAX_CONN_INTERVAL,
                                                 DEFAULT_DESIRED_SLAVE_LATENCY,
                                                 DEFAULT_DESIRED_CONN_TIMEOUT,
                                                 Peripheral_TaskID);
        }

        return (events ^ SBP_PARAM_UPDATE_EVT);
    }

    if(events & SBP_PHY_UPDATE_EVT)
    {
        // start phy update

        return (events ^ SBP_PHY_UPDATE_EVT);
    }

    if(events & SBP_READ_RSSI_EVT)
    {
        GAPRole_ReadRssiCmd(peripheralConnList.connHandle);
        tmos_start_task(Peripheral_TaskID, SBP_READ_RSSI_EVT, SBP_READ_RSSI_EVT_PERIOD);
        return (events ^ SBP_READ_RSSI_EVT);
    }

    if(events & SBP_PROCESS_USBDATA_EVT)
    {
        while(RingMemUSB.CurrentLen)
        {
            uint8_t buf[peripheralMTU - 3];
            if(RingMemUSB.CurrentLen > peripheralMTU - 3)
            {
                RingMemCopy(&RingMemUSB, buf, peripheralMTU - 3);
                if(Peripheral_NotifyAllConns(buf, peripheralMTU - 3))
                {
                    tmos_start_task(Peripheral_TaskID, SBP_PROCESS_USBDATA_EVT, 80);
                    break;
                }
                RingMemDelete(&RingMemUSB, peripheralMTU - 3);
            }
            else
            {
                RingMemCopy(&RingMemUSB, buf, RingMemUSB.CurrentLen);
                if(Peripheral_NotifyAllConns(buf, RingMemUSB.CurrentLen))
                {
                    tmos_start_task(Peripheral_TaskID, SBP_PROCESS_USBDATA_EVT, 80);
                    break;
                }
                RingMemDelete(&RingMemUSB, RingMemUSB.CurrentLen);
            }
        }
        return (events ^ SBP_PROCESS_USBDATA_EVT);
    }

    if(events & SBP_PROCESS_BLEDATA_EVT)
    {
        if(RingMemBLE.CurrentLen)
        {
            USBSendData();
            tmos_start_task(Peripheral_TaskID, SBP_PROCESS_BLEDATA_EVT, 5);
        }
        return (events ^ SBP_PROCESS_BLEDATA_EVT);
    }

    if(events & SBP_PROCESS_BLEETH_TX_EVT)
    {
        /* Send pending BLE-Eth frames over BLE notification */
        uint8_t tx_buf[256];
        uint16_t max_notify_len = (peripheralMTU > 3) ? (uint16_t)(peripheralMTU - 3) : 0;
        uint16_t len;

        if (peripheralConnList.connHandle == GAP_CONNHANDLE_INIT) {
            g_ble_eth_notify_fails = 0;
            return (events ^ SBP_PROCESS_BLEETH_TX_EVT);
        }

        if (max_notify_len > BLE_ETH_SAFE_NOTIFY_LEN) {
            max_notify_len = BLE_ETH_SAFE_NOTIFY_LEN;
        }

        /* PumpTick wants milliseconds; TMOS ticks are 625 us. The 64-bit
         * intermediate matters: a 32-bit ticks*625 wraps every ~72 min of
         * uptime and would poison the hold deadline (ACK could be held
         * indefinitely -- a TUN-1-style stall). ms wraps every ~49.7 days,
         * which PumpTick's signed wrap-safe comparison handles. */
        BLE_Eth_PumpTick((uint32_t)((uint64_t)TMOS_GetSystemClock() * 625U / 1000U));

        uint8_t sent = 0;

        while ((len = BLE_Eth_GetNextTxChunk(tx_buf, max_notify_len)) > 0) {
            if (app_usb_notify(tx_buf, (uint8_t)len) != SUCCESS) {
                /* The chunk is not consumed, so the queue still holds it. This
                 * event must stay armed: a host blocked waiting for the ACK
                 * that is stuck in this queue issues no further write, so no
                 * other event source would ever flush it and the tunnel
                 * deadlocks. Back off rather than give up. */
                g_ble_eth_notify_fails++;
                g_ble_notify_fail_cum++;
                tmos_start_task(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT,
                                g_ble_eth_notify_fails < BLE_ETH_NOTIFY_MAX_FAILS
                                    ? BLE_ETH_NOTIFY_RETRY_MS
                                    : BLE_ETH_NOTIFY_SLOW_TICKS);
                break;
            }
            g_ble_eth_notify_fails = 0;
            g_ble_notify_ok_cum++;
            BLE_Eth_ConsumeTxChunk(len);
            if (++sent >= BLE_ETH_TX_CHUNKS_PER_PASS) {
                /* Budget spent: hand the CPU back and finish on the next
                 * tick. Re-arming wins over the ACK hold below, which would
                 * otherwise defer the rest of the queue by 10 ms. */
                g_ble_tx_budget_hit++;
                tmos_start_task(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT, 1);
                return (events ^ SBP_PROCESS_BLEETH_TX_EVT);
            }
        }

        if (BLE_Eth_AckHeld()) {
            /* A success ACK is waiting for the rest of its message so it can
             * be merged into one notification; poll again shortly. Data
             * chunks are unaffected and were served above. */
            tmos_start_task(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT,
                            BLE_ETH_ACK_HOLD_POLL_TICKS);
        }
        return (events ^ SBP_PROCESS_BLEETH_TX_EVT);
    }

    if(events & SBP_SYSTEM_RESET_EVT)
    {
        /* A pending bond erase has to settle before the reboot, otherwise the
         * ROM drops it and the old bonds survive the factory reset. Drop the
         * links first, then erase once the stack reports no connection. */
        if (g_erase_bonds_pending)
        {
            if (++g_erase_retries > 20u)
            {
                /* The link refuses to go away (should not happen). Reboot
                 * anyway rather than leave the unit stuck; the erase is
                 * retried on the next factory reset. */
                g_erase_bonds_pending = 0;
                g_erase_retries = 0;
            }
            else if (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT)
            {
                (void)GAPRole_TerminateLink(peripheralConnList.connHandle);
                (void)tmos_start_task(Peripheral_TaskID, SBP_SYSTEM_RESET_EVT, 320);
                return (events ^ SBP_SYSTEM_RESET_EVT);
            }
            else if (g_second_conn_handle != GAP_CONNHANDLE_INIT)
            {
                (void)GAPRole_TerminateLink(g_second_conn_handle);
                (void)tmos_start_task(Peripheral_TaskID, SBP_SYSTEM_RESET_EVT, 320);
                return (events ^ SBP_SYSTEM_RESET_EVT);
            }
            if (g_erase_bonds_pending)
            {
                g_erase_bonds_pending = 0;
                g_erase_retries = 0;
                (void)GAPBondMgr_SetParameter(GAPBOND_ERASE_ALLBONDS, 0, NULL);
                (void)tmos_start_task(Peripheral_TaskID, SBP_SYSTEM_RESET_EVT, 160);
                return (events ^ SBP_SYSTEM_RESET_EVT);
            }
        }
        /* System reset after BLE notification has been sent */
        NVIC_SystemReset();
        return (events ^ SBP_SYSTEM_RESET_EVT);
    }

    if(events & SBP_WINDOW_WARN_EVT)
    {
        /* The handover window is about to lapse: fast LED blink so both
         * people see the deadline. SBP_PAIR_LED_EVT restores the normal
         * state when the window actually expires. */
        g_ble_led_state = 7;
        (void)tmos_start_task(Peripheral_TaskID, SBP_PAIR_LED_EVT,
                              HANDOVER_WINDOW_WARN_SEC * TMOS_TICKS_PER_SEC);
        return (events ^ SBP_WINDOW_WARN_EVT);
    }

    if(events & SBP_PAIR_LED_EVT)
    {
        /* Pairing feedback is over; hand the LED back to the link state. */
        g_ble_led_state = (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT) ? 2 : 1;
        return (events ^ SBP_PAIR_LED_EVT);
    }

    if(events & SBP_ADV_RESTART_EVT)
    {
        /* Deferred advertising restart after a visibility apply. Skipped when
         * a link came up in the meantime: the terminate path re-applies the
         * policy and schedules a fresh restart when that link goes away. */
        if (g_adv_start_pending)
        {
            g_adv_start_pending = 0u;
            if (peripheralConnList.connHandle == GAP_CONNHANDLE_INIT)
            {
                g_adv_retry_count = 0u;
                Peripheral_StartAdvertising();
            }
            else
            {
                g_adv_want_on = 0u;
            }
        }
        return (events ^ SBP_ADV_RESTART_EVT);
    }

    if(events & SBP_ADV_RETRY_EVT)
    {
        /* Verify the deferred start really took effect.  The WCH role layer
         * can clear its enable flag asynchronously (late END_DISCOVERABLE),
         * leaving the device silent after a disconnect; retry every 500 ms
         * until the role reports advertising again, and keep a 1 s health
         * poll once it does. */
        if (g_adv_start_pending)
        {
            /* A fresher visibility apply is pending; let it restart instead. */
        }
        else if (g_adv_want_on &&
                 !g_test_mode_active &&
                 peripheralConnList.connHandle == GAP_CONNHANDLE_INIT)
        {
            uint8_t role_state = 0;
            (void)GAPRole_GetParameter(GAPROLE_STATE, &role_state);
            role_state &= 0x0Fu;

            if (role_state == GAPROLE_CONNECTED ||
                role_state == GAPROLE_CONNECTED_ADV)
            {
                /* A link is up; advertising is not wanted.  The link
                 * established callback clears g_adv_want_on. */
            }
            else if (Peripheral_AdvIsRunning())
            {
                g_adv_retry_count = 0u;
                (void)tmos_start_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT, SBP_ADV_WATCH_DELAY);
            }
            else if (g_adv_retry_count < SBP_ADV_RETRY_MAX)
            {
                uint8_t adv_enable = FALSE;
                g_adv_retry_count++;
                /* Toggle: a stale enable flag makes a plain TRUE a no-op in
                 * the role layer (old==new==TRUE returns immediately), and
                 * the FALSE half also ends any discoverable instance the
                 * stack still thinks is running. */
                (void)GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(adv_enable), &adv_enable);
                adv_enable = TRUE;
                (void)GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(adv_enable), &adv_enable);
                (void)tmos_start_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT, SBP_ADV_RETRY_DELAY);
            }
            else
            {
                /* Budget spent; the next visibility refresh or disconnect
                 * restarts the cycle. */
                g_adv_want_on = 0u;
            }
        }
        return (events ^ SBP_ADV_RETRY_EVT);
    }

    if(events & SBP_SHARE_DISCONNECT_EVT)
    {
        /* Handover window fallback: the extended-advertising experiment had
         * its 5 s chance on the live link; if no second link arrived, drop
         * the previous owner's link so the proven idle legacy advertising
         * can run for the rest of the window. Guarded on the window still
         * being open so a stale event never kills a fresh link. */
        if (g_window_open && peripheralConnList.connHandle != GAP_CONNHANDLE_INIT)
        {
            (void)GAPRole_TerminateLink(peripheralConnList.connHandle);
        }
        return (events ^ SBP_SHARE_DISCONNECT_EVT);
    }

    if(events & SBP_SECURITY_REQ_EVT)
    {
        /* Slave Security Request: encrypts bonded links and starts pairing
         * (PIN entry) on first, unpaired connections — for the primary link
         * and the shared-control peer alike.  Skipped when the link is
         * already encrypted (host auto-encryption won the race) so that the
         * host never starts a redundant key refresh; see
         * SBP_SECURITY_REQ_DELAY. */
        if(peripheralConnList.connHandle != GAP_CONNHANDLE_INIT &&
           !linkDB_State(peripheralConnList.connHandle, LINK_ENCRYPTED))
        {
            (void)GAPBondMgr_PeriSecurityReq(peripheralConnList.connHandle);
        }
        if(g_second_conn_handle != GAP_CONNHANDLE_INIT &&
           !linkDB_State(g_second_conn_handle, LINK_ENCRYPTED))
        {
            (void)GAPBondMgr_PeriSecurityReq(g_second_conn_handle);
        }
        return (events ^ SBP_SECURITY_REQ_EVT);
    }

    // Discard unknown events
    return 0;
}

/*********************************************************************
 * @fn      Peripheral_ProcessGAPMsg
 *
 * @brief   Process an incoming task message.
 *
 * @param   pMsg - message to process
 *
 * @return  none
 */
static void Peripheral_ProcessGAPMsg(gapRoleEvent_t *pEvent)
{
    switch(pEvent->gap.opcode)
    {
        case GAP_SCAN_REQUEST_EVENT:
        {
            break;
        }

        case GAP_PHY_UPDATE_EVENT:
        {
            break;
        }

        default:
            break;
    }
}

/*********************************************************************
 * @fn      Peripheral_ProcessTMOSMsg
 *
 * @brief   Process an incoming task message.
 *
 * @param   pMsg - message to process
 *
 * @return  none
 */
static void Peripheral_ProcessTMOSMsg(tmos_event_hdr_t *pMsg)
{
    switch(pMsg->event)
    {
        case GAP_MSG_EVENT:
        {
            Peripheral_ProcessGAPMsg((gapRoleEvent_t *)pMsg);
            break;
        }

        case GATT_MSG_EVENT:
        {
            gattMsgEvent_t *pMsgEvent;

            pMsgEvent = (gattMsgEvent_t *)pMsg;
            if(pMsgEvent->method == ATT_MTU_UPDATED_EVENT)
            {
                peripheralMTU = pMsgEvent->msg.exchangeMTUReq.clientRxMTU;
            }
            break;
        }

        default:
            break;
    }
}

/*********************************************************************
 * @fn      Peripheral_LinkEstablished
 *
 * @brief   Process link established.
 *
 * @param   pEvent - event to process
 *
 * @return  none
 */
/*********************************************************************
 * @fn      Peripheral_AdoptConnection
 *
 * @brief   Initialise the single-link state for a newly accepted connection.
 *          Shared by the normal first connection and the share-window takeover.
 *
 * @return  none
 */
/* True when the link already runs at parameters at least as good as the ones
 * we would request. Requesting a connection parameter update is itself a link
 * layer procedure with an instant: when the link is busy the request or its
 * update can be delivered after the instant has passed and the peer then
 * terminates the connection with 0x28 (Instant Passed). Only ask for a change
 * when the current parameters are actually worse than the target ones. */
static uint8_t Peripheral_ConnParamsGood(void)
{
    if (peripheralConnList.connInterval == 0u) return 0u;
    if (peripheralConnList.connInterval > DEFAULT_DESIRED_MAX_CONN_INTERVAL) return 0u;
    if (peripheralConnList.connSlaveLatency != DEFAULT_DESIRED_SLAVE_LATENCY) return 0u;
    if (peripheralConnList.connTimeout < DEFAULT_DESIRED_CONN_TIMEOUT) return 0u;
    return 1u;
}

static void Peripheral_AdoptConnection(gapEstLinkReqEvent_t *event)
{
    /* A link is up: advertising is over, stop any pending verify/retry. */
    g_adv_want_on = 0u;
    g_adv_retry_count = 0u;
    (void)tmos_stop_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT);

    peripheralConnList.connHandle = event->connectionHandle;
    peripheralConnList.connInterval = event->connInterval;
    peripheralConnList.connSlaveLatency = event->connLatency;
    peripheralConnList.connTimeout = event->connTimeout;
    peripheralMTU =  ATT_MTU_SIZE;

    /* Remember who is on the link: while a handover invite is live this is
     * the previous owner, and every other peer is the invited phone. */
    g_owner_addr_type = event->devAddrType;
    tmos_memcpy(g_owner_addr, event->devAddr, B_ADDR_LEN);

    // Set timer for periodic event
    tmos_start_task(Peripheral_TaskID, SBP_PERIODIC_EVT, SBP_PERIODIC_EVT_PERIOD);

    // Ask for better connection parameters only when the link is worse than
    // desired; hosts that already connect at 15 ms / latency 0 need no LL
    // parameter procedure (and skipping it avoids the 0x28 Instant Passed
    // drop that a procedure colliding with a BLE-Eth burst can cause).
    if (!Peripheral_ConnParamsGood()) {
        tmos_start_task(Peripheral_TaskID, SBP_PARAM_UPDATE_EVT, SBP_PARAM_UPDATE_DELAY);
    }

    // Start read rssi
    tmos_start_task(Peripheral_TaskID, SBP_READ_RSSI_EVT, SBP_READ_RSSI_EVT_PERIOD);

    /* Require encryption from our side as soon as the link exists. Without
     * this the link stays plaintext until the host's first FFF2/CCCD access
     * bounces with ATT 0x0F, and the host does not necessarily retry: iOS
     * drops the pending CCCD write (the app re-subscribes once after 0.5 s),
     * so every mouse report in that window is lost. Asking here encrypts a
     * bonded link within one connection event and raises the PIN prompt
     * immediately on an unpaired first connection. */
    tmos_start_task(Peripheral_TaskID, SBP_SECURITY_REQ_EVT, SBP_SECURITY_REQ_DELAY);

    // Auto-connect to default target if configured
    if (DefaultTargetConfig_IsEnabled()) {
        BLE_Eth_AutoConnect();
    }
}

/*********************************************************************
 * @fn      Peripheral_LinkEstablished
 *
 * @brief   Process link established. The app supports two simultaneous
 *          links: the primary (peripheralConnList, owning the tunneled data
 *          path and per-link timers) and one shared-control peer
 *          (g_second_conn_handle). Anything beyond that is dropped.
 *
 *          While the handover window (0x22 0x0D) is open, the previous
 *          owner's reconnect is refused with an immediate disconnect — the
 *          only reliable rejection the ROM offers — so the invited phone
 *          keeps its advertising window. When the window is closed or the
 *          peer is not the owner, the link is accepted.
 *
 * @return  none
 */
static void Peripheral_LinkEstablished(gapRoleEvent_t *pEvent)
{
    gapEstLinkReqEvent_t *event = (gapEstLinkReqEvent_t *)pEvent;
    /* Snapshot before AdoptConnection() overwrites the cached owner address. */
    uint8_t is_owner = Peripheral_IsOwnerAddr(event->devAddrType, event->devAddr);
    uint8_t window = Peripheral_WindowOpen();

    /* M2: the guest verdict has to survive the link it was made on. iOS drops
     * and reopens the GATT link right after SMP, and a reconnected guest comes
     * back on a fresh handle with no evidence attached — the invite is already
     * spent, so nothing else identifies it and it would be handed owner rights
     * (measured on KeyMod-T: the invited phone renamed the unit seconds after
     * pairing).
     *
     * The recorded address is the only handle-independent identity available,
     * so it is re-checked here. Benchmark result that must stay in mind: on
     * macOS the reported peer address does *not* survive a reconnect — opening
     * a handover window and reconnecting was accepted instead of terminated,
     * i.e. Peripheral_IsOwnerAddr() saw a different address. A privacy address
     * that rotates between connections makes this check a no-op rather than a
     * wrong verdict, so it is kept as a best-effort net for stacks that do
     * report a stable identity address, and the design must not depend on it. */
    if (g_guest_addr_valid &&
        tmos_memcmp(g_guest_addr, event->devAddr, B_ADDR_LEN) == TRUE)
    {
        g_guest_link = event->connectionHandle;
    }

    // See if already connected
    if(peripheralConnList.connHandle != GAP_CONNHANDLE_INIT)
    {
        if (window && is_owner)
        {
            /* The previous owner must not take the window back before the
             * invited phone had its chance. Adopt is unnecessary — just drop
             * the link; the terminate path re-opens the advertising. */
            (void)GAPRole_TerminateLink(event->connectionHandle);
        }
        else if (g_second_conn_handle == GAP_CONNHANDLE_INIT &&
                 event->connectionHandle != peripheralConnList.connHandle)
        {
            /* Shared-control peer on the second peripheral slot. The device
             * only advertises while idle, so this link arrived outside the
             * window flow; nothing window-related is pending. */
            g_second_conn_handle = event->connectionHandle;
            /* Encrypt a bonded peer right away; raise the PIN prompt on an
             * unpaired one. Same reasoning as in AdoptConnection(). */
            tmos_start_task(Peripheral_TaskID, SBP_SECURITY_REQ_EVT, SBP_SECURITY_REQ_DELAY);
        }
        else
        {
            /* Both slots occupied (or a duplicate event): no room. */
            (void)GAPRole_TerminateLink(event->connectionHandle);
        }
    }
    else
    {
        if (window && is_owner)
        {
            /* Idle + window open + the previous owner reconnecting: adopt
             * (the role already completed the link, so the app must own the
             * handle to tear it down) and drop the link right away. The
             * terminate path then re-opens the advertising. */
            Peripheral_AdoptConnection(event);
            (void)GAPRole_TerminateLink(event->connectionHandle);
        }
        else
        {
            Peripheral_AdoptConnection(event);
        }
    }
}

/*********************************************************************
 * @fn      Peripheral_LinkTerminated
 *
 * @brief   Process link terminated.
 *
 * @param   pEvent - event to process
 *
 * @return  none
 */
static void Peripheral_LinkTerminated(gapRoleEvent_t *pEvent)
{
    gapTerminateLinkEvent_t *event = (gapTerminateLinkEvent_t *)pEvent;

    g_dbg_term_cnt++;
    g_dbg_term_reason = event->reason;
    g_dbg_term_status = event->hdr.status;
    g_dbg_term_handle = event->connectionHandle;
    g_dbg_term_ms = systick_ms;

    /* An unlock is bound to the link that proved the PIN. Handles are reused
     * after a disconnect, so drop it here rather than risk the next peer
     * inheriting management authority. */
    if (event->connectionHandle == g_authorized_link)
    {
        g_authorized_link = GAP_CONNHANDLE_INIT;
    }
    if (event->connectionHandle == g_unlock_fail_link)
    {
        g_unlock_fail_link = GAP_CONNHANDLE_INIT;
        g_unlock_fails = 0;
    }
    /* M2: the guest verdict belongs to the link, and handles are reused. A
     * guest that reconnects before the power cycle comes back on a new handle
     * — indistinguishable from an owner at this layer, which is the accepted
     * limit of the RAM-bond design (see the M2 plan). Clearing here keeps a
     * reused handle from inheriting the verdict of the peer that owned it
     * before. */
    if (event->connectionHandle == g_guest_link)
    {
        g_guest_link = GAP_CONNHANDLE_INIT;
    }
    if (event->connectionHandle == g_pairing_link)
    {
        g_pairing_link = GAP_CONNHANDLE_INIT;
    }

    if(event->connectionHandle == peripheralConnList.connHandle)
    {
        if (g_second_conn_handle != GAP_CONNHANDLE_INIT)
        {
            /* The shared-control peer outlives the primary link: promote it
             * so the app keeps working (HID/notify path, MTU, RSSI, param
             * updates are all primary-scoped). The tunneled BLE-Eth session
             * died with the old link, so drop its state; the promoted peer
             * re-establishes it. The per-link timers keep running — they
             * service whichever link is primary. */
            peripheralConnList.connHandle = g_second_conn_handle;
            g_second_conn_handle = GAP_CONNHANDLE_INIT;
            peripheralConnList.connInterval = 0;
            peripheralConnList.connSlaveLatency = 0;
            peripheralConnList.connTimeout = 0;
            peripheralMTU = ATT_MTU_SIZE;
            BLE_Eth_OnLinkLost();
            g_ble_eth_notify_fails = 0;
        }
        else
        {
            peripheralConnList.connHandle = GAP_CONNHANDLE_INIT;
            peripheralConnList.connInterval = 0;
            peripheralConnList.connSlaveLatency = 0;
            peripheralConnList.connTimeout = 0;
            tmos_stop_task(Peripheral_TaskID, SBP_PERIODIC_EVT);
            tmos_stop_task(Peripheral_TaskID, SBP_READ_RSSI_EVT);
            tmos_stop_task(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);
            tmos_stop_task(Peripheral_TaskID, SBP_SECURITY_REQ_EVT);

            /* Drop tunnel state and any queued notifications for the dead link. */
            BLE_Eth_OnLinkLost();
            g_ble_eth_notify_fails = 0;

            /* Re-apply the visibility policy. A pairing on the old link may
             * have changed the bond count while the stack refused advertising
             * updates. An open handover window keeps the device openly
             * discoverable; the periodic task stays armed so the window can
             * expire while the device is idle. */
            if (g_window_open)
            {
                tmos_start_task(Peripheral_TaskID, SBP_PERIODIC_EVT, SBP_PERIODIC_EVT_PERIOD);
            }
            if (g_adv_visibility_pending)
            {
                g_adv_visibility_pending = 0u;
                Peripheral_ApplyAdvVisibility();
            }
            else
            {
                Peripheral_RefreshAdvVisibility();
            }
        }
    }
    else if(event->connectionHandle == g_second_conn_handle)
    {
        /* The shared-control peer went away; the primary link is untouched
         * and no advertising change is involved (the stack keeps advertising
         * parameters untouched while any link exists). */
        g_second_conn_handle = GAP_CONNHANDLE_INIT;
    }
}

/*********************************************************************
 * @fn      peripheralRssiCB
 *
 * @brief   RSSI callback.
 *
 * @param   connHandle - connection handle
 * @param   rssi - RSSI
 *
 * @return  none
 */
static void peripheralRssiCB(uint16_t connHandle, int8_t rssi)
{
    (void)connHandle;
    (void)rssi;
}

/*********************************************************************
 * @fn      peripheralParamUpdateCB
 *
 * @brief   Parameter update complete callback
 *
 * @param   connHandle - connect handle
 *          connInterval - connect interval
 *          connSlaveLatency - connect slave latency
 *          connTimeout - connect timeout
 *
 * @return  none
 */
static void peripheralParamUpdateCB(uint16_t connHandle, uint16_t connInterval,
                                    uint16_t connSlaveLatency, uint16_t connTimeout)
{
    if(connHandle == peripheralConnList.connHandle)
    {
        peripheralConnList.connInterval = connInterval;
        peripheralConnList.connSlaveLatency = connSlaveLatency;
        peripheralConnList.connTimeout = connTimeout;

    }
    else
    {
    }
}

/*********************************************************************
 * @fn      peripheralStateNotificationCB
 *
 * @brief   Notification from the profile of a state change.
 *
 * @param   newState - new state
 *
 * @return  none
 */
static void peripheralStateNotificationCB(gapRole_States_t newState, gapRoleEvent_t *pEvent)
{
    switch(newState & GAPROLE_STATE_ADV_MASK)
    {
        case GAPROLE_STARTED:
            g_ble_led_state = 0;
            break;

        case GAPROLE_ADVERTISING:
            if(pEvent->gap.opcode == GAP_LINK_TERMINATED_EVENT)
            {
                Peripheral_LinkTerminated(pEvent);
                g_ble_led_state = 3;  // disconnected → red
            }
            else if(pEvent->gap.opcode == GAP_MAKE_DISCOVERABLE_DONE_EVENT)
            {
                g_ble_led_state = 1;  // advertising → blue
            }
            break;

        case GAPROLE_CONNECTED:
            if(pEvent->gap.opcode == GAP_LINK_ESTABLISHED_EVENT)
            {
                Peripheral_LinkEstablished(pEvent);
                g_ble_led_state = 2;  // connected → green
            }
            break;

        case GAPROLE_CONNECTED_ADV:
            if(pEvent->gap.opcode == GAP_MAKE_DISCOVERABLE_DONE_EVENT)
            {
            }
            break;

        case GAPROLE_WAITING:
            if(pEvent->gap.opcode == GAP_END_DISCOVERABLE_DONE_EVENT)
            {
            }
            else if(pEvent->gap.opcode == GAP_LINK_TERMINATED_EVENT)
            {
                Peripheral_LinkTerminated(pEvent);
                g_ble_led_state = 3;  // disconnected → red
            }
            else if(pEvent->gap.opcode == GAP_LINK_ESTABLISHED_EVENT)
            {
                if(pEvent->gap.hdr.status != SUCCESS)
                {
                }
                else
                {
                }
            }
            else
            {
            }
            break;

        case GAPROLE_ERROR:
            g_ble_led_state = 4;  // error → solid red
            break;

        default:
            break;
    }
}

/*********************************************************************
 * @fn      performPeriodicTask
 *
 * @brief   Perform a periodic application task. This function gets
 *          called every five seconds as a result of the SBP_PERIODIC_EVT
 *          TMOS event. In this example, the value of the third
 *          characteristic in the SimpleGATTProfile service is retrieved
 *          from the profile, and then copied into the value of the
 *          the fourth characteristic.
 *
 * @param   none
 *
 * @return  none
 */
static void performPeriodicTask(void)
{
    /* Process BLE-Eth ARP timeouts */
    if (BLE_Eth_PeriodicTick()) {
        tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);
    }

    /* Close a lapsed handover window: the invited phone's chance is over,
     * the normal visibility policy resumes and the previous owner can
     * reconnect. While a link is up the refresh is deferred to the
     * disconnect path, so a no-op here is fine. */
    if (g_window_open && !Peripheral_WindowOpen())
    {
        Peripheral_CloseHandoverWindow();
        Peripheral_RefreshAdvVisibility();
        /* The periodic task only runs while it has something to watch; stop
         * it again if the device is idle. */
        if (peripheralConnList.connHandle == GAP_CONNHANDLE_INIT)
        {
            tmos_stop_task(Peripheral_TaskID, SBP_PERIODIC_EVT);
        }
    }

    /* Retire a lapsed invite. Deferred while a link is up; applied from the
     * disconnect path. */
    if (g_inviteValid && !Peripheral_InviteActive())
    {
        Peripheral_ClearInvite();
        Peripheral_RefreshPairingMode();
        Peripheral_RefreshAdvVisibility();
    }
}

/*********************************************************************
 * @fn      peripheralChar4Notify
 *
 * @brief   Prepare and send simpleProfileChar4 notification
 *
 * @param   pValue - data to notify
 *          len - length of data
 *
 * @return  none
 */
static void peripheralChar4Notify(uint8_t *pValue, uint16_t len)
{
    attHandleValueNoti_t noti;
    if(len > (peripheralMTU - 3))
    {
        return;
    }
    noti.len = len;
    noti.pValue = GATT_bm_alloc(peripheralConnList.connHandle, ATT_HANDLE_VALUE_NOTI, noti.len, NULL, 0);
    if(noti.pValue)
    {
        tmos_memcpy(noti.pValue, pValue, noti.len);
        if(simpleProfile_Notify(peripheralConnList.connHandle, &noti) != SUCCESS)
        {
            GATT_bm_free((gattMsg_t *)&noti, ATT_HANDLE_VALUE_NOTI);
        }
    }
}

/*********************************************************************
 * @fn      simpleProfileChangeCB
 *
 * @brief   Callback from SimpleBLEProfile indicating a value change
 *
 * @param   paramID - parameter ID of the value that was changed.
 *          pValue - pointer to data that was changed
 *          len - length of data
 *
 * @return  none
 */
static void simpleProfileChangeCB(uint8_t paramID, uint8_t *pValue, uint16_t len)
{
    switch(paramID)
    {
        case SIMPLEPROFILE_CHAR1:
        {
            uint8_t newValue[SIMPLEPROFILE_CHAR1_LEN];
            tmos_memcpy(newValue, pValue, len);
            break;
        }

        // case SIMPLEPROFILE_CHAR3:
        // {
        //     uint8_t newValue[SIMPLEPROFILE_CHAR3_LEN];
        //     tmos_memcpy(newValue, pValue, len);
        //     PRINT("profile ChangeCB CHAR3..\n");
        //     break;
        // }

        default:
            // should not reach here!
            break;
    }
}

/*********************************************************************
 * @fn      ble_usb_ServiceEvt
 *
 * @brief   ble usb service callback handler
 *
 * @return  none
 */
volatile uint32_t g_dbg_bleev_cnt = 0;
volatile uint16_t g_dbg_bleev_type = 0;

void ble_usb_ServiceEvt(uint16_t connection_handle, ble_usb_evt_t *p_evt)
{
    g_dbg_bleev_cnt++; g_dbg_bleev_type = (uint16_t)p_evt->type;
    /* Commands are dispatched synchronously below, so tagging the link here
     * gives the authority gate a trustworthy origin for the whole call. */
    Peripheral_SetCurrentLink(connection_handle);

    switch(p_evt->type)
    {
        case BLE_USB_EVT_TX_NOTI_DISABLED:
            break;
        case BLE_USB_EVT_TX_NOTI_ENABLED:
            break;
        case BLE_USB_EVT_BLE_DATA_RECIEVED:
        {
            /* Backstop for the GATT_ENCRYPT_WRITE permissions: the ROM stack
             * enforces them, but that code is not inspectable, so nothing that
             * reaches this handler may be unencrypted. */
            if(!linkDB_State(connection_handle, LINK_ENCRYPTED))
            {
                break;
            }

            const uint8_t *data = p_evt->data.p_data;
            uint16_t len = p_evt->data.length;
            uint8_t has_frame_header = (len >= 6 &&
                                        data[0] == CH9329_FRAME_HEAD1 &&
                                        data[1] == CH9329_FRAME_HEAD2);

            /* Route BLE-Eth frames exclusively to the tunnel parser. Feeding
             * them into RingMemBLE/CH9329 as well would let ring buffer
             * drainage and the CH9329 parser consume tunneled TCP payload as
             * HID data, and CH9329 responses would leak into the tunnel. */
            if (has_frame_header &&
                (Peripheral_IsBleEthCommandByte(data[3]) ||
                 Peripheral_IsBleEthEcmIpFrame(data, len)))
            {
                /* Tag the origin like the CH9329 branch does so authority
                 * checks inside the BLE-Eth parser can see this came from BLE. */
                Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_BLE);
                BLE_Eth_Parse(data, len);
                Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_USB);
                tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);
            }
            else if (has_frame_header && Peripheral_IsCh9329CommandByte(data[3]))
            {
                /* CH9329 command from BLE. Only commands that carry state get
                 * a reply: an ACK per HID report competes with the inbound
                 * stream for the TX slot of every connection event, which is
                 * what made the iOS cursor trail the finger by seconds. */
                Peripheral_SetBleCh9329Response(Peripheral_IsHidReportCommandByte(data[3])
                                                    ? BLE_CH9329_RESP_NONE
                                                    : BLE_CH9329_RESP_BLE);
                CH9329_DataParser((uint8_t *)data, len);
                Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_USB);

                /* A HID report is parsed and queued *here*, i.e. inside the
                 * TMOS pass the main loop pumps at its tail, so left to
                 * USB_SendFromQueues() at the head of the next iteration it
                 * waits out the rest of this pass plus every bridge poll. Arm
                 * the endpoint now instead: this already runs in the main
                 * context (ble_usb_ServiceEvt is dispatched from
                 * TMOS_SystemProcess, never from an ISR) and
                 * USBFS_Endp_DataUp() only writes the PMA buffer and the
                 * endpoint status, so there is nothing to serialise against.
                 * Restricted to HID reports: a command's response leaves on
                 * the USBD controller and is not latency-critical. */
                if (Peripheral_IsHidReportCommandByte(data[3])) {
                    USB_SendFromQueues();
                }
            }
            else
            {
                /* Unrecognised frame — let both parsers see it for backward
                 * compatibility with non-CH9329 legacy streams. Still BLE
                 * origin: keep the authority gate aware of it. */
                Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_BLE);
                BLE_Eth_Parse(data, len);
                Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_USB);
                tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);

                if(Peripheral_IsCh9329ModeCommandFrame(data, len))
                {
                    CH9329_RxBuffer_Add((uint8_t *)data, len);
                }
                else if(RingMemWrite(&RingMemBLE, (uint8_t *)data, len) != SUCCESS)
                {
                }
                else
                {
                    g_ring_link = connection_handle;
                    tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEDATA_EVT);
                }
            }

            break;
        }
        default:
            break;
    }
}

/*********************************************************************
 * @fn      ble_eth_event_handler
 *
 * @brief   BLE-Eth protocol event callback. Handles tunnel events from
 *          the BLE-Eth protocol layer and bridges data to/from USB.
 *
 * @return  none
 */
static void ble_eth_event_handler(ble_eth_evt_t *evt)
{
    switch (evt->type) {
    case BLE_ETH_EVT_DATA_READY:
        /* Reassembled TCP data from BLE host -> wrap in Ethernet/IPv4/TCP -> ECM */
        BLE_Eth_SendDataToEth(evt->info.data.conn_id,
                              evt->info.data.data, evt->info.data.len);
        break;

    case BLE_ETH_EVT_CONN_OPENED:
        break;

    case BLE_ETH_EVT_CONN_CLOSED:
        break;

    case BLE_ETH_EVT_FRAME_RX:
        /* Raw frame received (for debugging or advanced handling) */
        break;

    case BLE_ETH_EVT_ERROR:
        break;
    }
}

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM
/*********************************************************************
 * @fn      BLE_Eth_PushFromBridge
 *
 * @brief   Push data from the ECM bridge (target side) back to BLE host.
 *          This is the reverse path: target TCP data -> BLE notification.
 *          Called by ECM_Bridge_TargetRxDone or USB data handlers.
 *
 * @param   conn_id  Connection ID (must match an active tunnel).
 * @param   data     TCP payload data from target.
 * @param   len      Data length.
 *
 * @return  none
 */
void BLE_Eth_PushFromBridge(uint8_t conn_id, const uint8_t *data, uint16_t len)
{
    if (BLE_Eth_PushTargetData(conn_id, data, len)) {
        tmos_set_event(Peripheral_TaskID, SBP_PROCESS_BLEETH_TX_EVT);
    }
}
#endif /* USB_WORK_MODE_COMPILES_BRIDGE_ECM || USB_WORK_MODE_COMPILES_BRIDGE_NCM */

/*********************************************************************
 * @fn      Peripheral_ScheduleSystemReset
 *
 * @brief   Schedule a system reset after a delay to allow BLE notifications
 *          to be transmitted.
 *
 * @param   delay_ms - Delay in milliseconds before reset (min 100ms)
 *
 * @return  none
 */
void Peripheral_ScheduleSystemReset(uint16_t delay_ms)
{
    /* TMOS timer tick is 625us, convert ms to ticks */
    tmosTimer ticks = (delay_ms * 1000) / 625;
    if (ticks < 160) ticks = 160;  // Minimum 100ms
    (void)tmos_start_task(Peripheral_TaskID, SBP_SYSTEM_RESET_EVT, ticks);
}

/*********************************************************************
 * @fn      Peripheral_NotifyHandle
 *
 * @brief   Send a USB-serial payload as FFF1 notification to one link.
 *
 * @return  SUCCESS or FAILURE
 */
static uint8_t Peripheral_NotifyHandle(uint16_t conn_handle, uint8_t *SendBuf, uint8_t l)
{
    uint8_t result = FAILURE;
    attHandleValueNoti_t noti;

    if (conn_handle == GAP_CONNHANDLE_INIT || l > (peripheralMTU - 3)) {
        return bleInvalidMtuSize;
    }
    noti.len = l;
    noti.pValue = GATT_bm_alloc(conn_handle, ATT_HANDLE_VALUE_NOTI, noti.len, NULL, 0);
    if(noti.pValue != NULL)
    {
        tmos_memcpy(noti.pValue, SendBuf, noti.len);
        result = ble_usb_notify(conn_handle, &noti, 0);
        if(result != SUCCESS)
        {
            GATT_bm_free((gattMsg_t *)&noti, ATT_HANDLE_VALUE_NOTI);
        }
    }
    return result;
}

/*********************************************************************
 * @fn      Peripheral_NotifyAllConns
 *
 * @brief   Notify a USB-serial payload to every connected phone. The primary
 *          link is authoritative — its failure triggers the caller's retry
 *          path — while the shared-control peer gets a best-effort copy that
 *          must never block the primary stream.
 *
 * @return  FAILURE (nonzero) when the primary notification failed
 */
static uint8_t Peripheral_NotifyAllConns(uint8_t *SendBuf, uint8_t len)
{
    uint8_t result = app_usb_notify(SendBuf, len);

    if (result == SUCCESS && g_second_conn_handle != GAP_CONNHANDLE_INIT) {
        (void)Peripheral_NotifyHandle(g_second_conn_handle, SendBuf, len);
    }
    return result;
}

/*********************************************************************
 * @fn      app_usb_notify
 *
 * @brief   app usb service callback handler
 *
 * @return  Success or Failure
 */
uint8_t app_usb_notify(uint8_t *SendBuf, uint8_t l)
{
    uint8_t result = FAILURE;

    static attHandleValueNoti_t noti;

    if (l > (peripheralMTU - 3)) {
        return bleInvalidMtuSize;
    }
    noti.len = l;
    noti.pValue = GATT_bm_alloc(peripheralConnList.connHandle, ATT_HANDLE_VALUE_NOTI, noti.len, NULL, 0);
    if(noti.pValue != NULL)
    {
        tmos_memcpy(noti.pValue, SendBuf, noti.len);
        result = ble_usb_notify(peripheralConnList.connHandle, &noti, 0);
        if(result != SUCCESS)
        {
            GATT_bm_free((gattMsg_t *)&noti, ATT_HANDLE_VALUE_NOTI);
        }
    }
    return result;
}

/*********************************************************************
 * @fn      RingMem_Protection
 *
 * @brief   Protect RingMem
 *
 * @return  Success or Failure
 */
int RingMem_Protection(uint8_t enable)
{
    if(enable)
    {
        __disable_irq();
    }
    else
    {
        __enable_irq();
    }
}

/*********************************************************************
 * @fn      Peripheral_SecurityCommand
 *
 * @brief   Handle BLE security commands (pairing, bonding, etc.)
 *          Called from CH9329 command dispatcher for CMD_BLE_SECURITY (0x22)
 *
 * @param   addr     - Device address
 * @param   cmd_code - Command code (0x22)
 * @param   pdata    - Pointer to command data (sub-command byte)
 * @param   data_len - Length of command data
 *
 * @return  none
 */
void Peripheral_SecurityCommand(uint8_t addr, uint8_t cmd_code, uint8_t *pdata, uint8_t data_len)
{
    uint8_t response[12];
    uint8_t status = STATUS_SUCCESS;
    uint8_t bond_count = 0;
    uint8_t max_bonds;
    uint8_t visibility;
    uint8_t seconds;
    uint16_t ttl;
    uint16_t remaining;
    uint32_t pin;
    uint8_t i;

    if (data_len < 1) {
        status = STATUS_ERR_PARAM;
        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
        return;
    }

    switch (pdata[0]) {
        case 0x01:
            /* Pairing windows are gone: a pairing request is accepted while a
             * slot is free and rejected otherwise. */
            status = STATUS_ERR_PARAM;
            CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
            return;

        case 0x02:  /* Erase all bonds + PIN override + slot limit + visibility */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            Peripheral_FactoryResetSecurity();
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            /* Give the reply time to leave before the reboot drops the link. */
            Peripheral_ScheduleSystemReset(500);
            return;

        case 0x03:  /* Bond status: count + configured slot limit */
            (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &bond_count);
            response[0] = STATUS_SUCCESS;
            response[1] = bond_count;
            response[2] = BLE_PairConfig_GetMaxBonds();
            CH9329_SendResponse(addr, cmd_code, response, 3, 1);
            return;

        case 0x04:  /* Set PIN override: exactly six ASCII digits */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len != 7) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            pin = 0;
            for (i = 0; i < 6; i++) {
                if (pdata[1 + i] < '0' || pdata[1 + i] > '9') {
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    return;
                }
                pin = pin * 10u + (uint32_t)(pdata[1 + i] - '0');
            }
            if (BLE_PairConfig_SetPin(pin) != BLE_PAIR_OK) {
                status = STATUS_ERR_FLASH_PROGRAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            /* Applies to the next pairing; existing bonds are untouched. */
            (void)GAPBondMgr_SetParameter(GAPBOND_PERI_DEFAULT_PASSCODE, sizeof(uint32_t), &pin);
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            return;

        case 0x05:  /* Set slot limit — USB only, it changes the access model */
            if (Peripheral_GetBleCh9329Response() != BLE_CH9329_RESP_USB) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len < 2) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            max_bonds = pdata[1];
            if (max_bonds < BLE_PAIR_MIN_BONDS) max_bonds = BLE_PAIR_MIN_BONDS;
            if (max_bonds > BLE_PAIR_MAX_BONDS) max_bonds = BLE_PAIR_MAX_BONDS;
            if (BLE_PairConfig_SetMaxBonds(max_bonds) != BLE_PAIR_OK) {
                status = STATUS_ERR_FLASH_PROGRAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            Peripheral_RefreshPairingMode();
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            return;

        case 0x06:  /* Read slot limit */
            response[0] = STATUS_SUCCESS;
            response[1] = BLE_PairConfig_GetMaxBonds();
            CH9329_SendResponse(addr, cmd_code, response, 2, 1);
            return;

        case 0x07:  /* Read the effective PIN as six ASCII digits */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            pin = BLE_PairConfig_GetEffectivePin();
            response[0] = STATUS_SUCCESS;
            for (i = 0; i < 6; i++) {
                response[6 - i] = (uint8_t)('0' + (pin % 10u));
                pin /= 10u;
            }
            CH9329_SendResponse(addr, cmd_code, response, 7, 1);
            return;

        case 0x08:  /* Set post-pairing visibility — USB only, access model */
            if (Peripheral_GetBleCh9329Response() != BLE_CH9329_RESP_USB) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len < 2) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            visibility = pdata[1];
            if (BLE_PairConfig_SetVisibility(visibility) != BLE_PAIR_OK) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            Peripheral_RefreshAdvVisibility();
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            return;

        case 0x09:  /* Read post-pairing visibility */
            response[0] = STATUS_SUCCESS;
            response[1] = BLE_PairConfig_GetVisibility();
            CH9329_SendResponse(addr, cmd_code, response, 2, 1);
            return;

        case 0x0A:  /* Issue a one-time invite passkey */
            /* Only the owner may hand out a code: a guest that got in with one
             * is refused here, so a share cannot be re-shared. */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len < 3) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            /* M1: no factory-PIN refusal here. Pairing already proved the peer,
             * and refusing 0x0A while the code is still 666666 left a fresh
             * unit unable to share at all — the operator would see a bare 0xE7
             * with nothing pointing at "set a private PIN first". */
            ttl = (uint16_t)pdata[1] | ((uint16_t)pdata[2] << 8);
            if (ttl < INVITE_TTL_MIN_SEC) ttl = INVITE_TTL_MIN_SEC;
            if (ttl > INVITE_TTL_MAX_SEC) ttl = INVITE_TTL_MAX_SEC;
            g_inviteToken = tmos_rand() % 1000000u;
            g_inviteExpireTicks = TMOS_GetSystemClock() + (uint32_t)ttl * TMOS_TICKS_PER_SEC;
            g_inviteValid = 1;
            /* Snapshot the bond table so a later BONDED can be classified: a
             * count above this base means the invite really produced a bond. */
            {
                uint8_t bond_base = 0;
                (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &bond_base);
                g_invite_bond_base = bond_base;
                g_pairing_link = GAP_CONNHANDLE_INIT;
            }
            /* M2: from here on the bond manager keeps new bonds in RAM instead
             * of SNV, so whoever pairs with this code leaves nothing behind
             * once the power rail drops. Armed at issue time rather than at the
             * pairing itself because the two are seconds apart and a bond that
             * lands in between must not be persisted either. Restored by
             * Peripheral_ClearInvite() only if no guest bond was ever created;
             * see the comment there. */
            {
                uint8_t bond_auto = FALSE;
                (void)GAPBondMgr_SetParameter(GAPBOND_BOND_AUTO, sizeof(uint8_t), &bond_auto);
                g_guest_ram_mode = 1;
            }
            /* Issuing the code IS the handover trigger. On a live link the
             * handover window opens right away with the default duration,
             * dropping the old link ~400 ms after this response leaves: a
             * peripheral that advertises while connected can only send
             * NONCONN advertising — phones never offer to connect to it —
             * so the second phone can only join while the device is idle.
             * When the device is already idle the invite simply forces open
             * advertising through the visibility guard. 0x22 0x0D stays
             * available to re-open the window later without a new code. */
            Peripheral_RefreshPairingMode();
            if (peripheralConnList.connHandle != GAP_CONNHANDLE_INIT) {
                Peripheral_OpenHandoverWindow(HANDOVER_WINDOW_DEFAULT_SEC);
            } else {
                Peripheral_RefreshAdvVisibility();
            }
            response[0] = STATUS_SUCCESS;
            pin = g_inviteToken;
            for (i = 0; i < 6; i++) {
                response[6 - i] = (uint8_t)('0' + (pin % 10u));
                pin /= 10u;
            }
            response[7] = LO_UINT16(ttl);
            response[8] = HI_UINT16(ttl);
            CH9329_SendResponse(addr, cmd_code, response, 9, 1);
            return;

        case 0x0B:  /* Cancel the outstanding invite / handover window */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            Peripheral_ClearInvite();
            Peripheral_CloseHandoverWindow();
            /* A pending link drop is revoked with the window. If the link is
             * still up nothing else changes; if the device is idle the
             * normal visibility policy resumes immediately and the previous
             * owner can reconnect. */
            Peripheral_RefreshAdvVisibility();
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            return;

        case 0x0C:  /* Invite status: active flag + remaining seconds + window */
            remaining = Peripheral_InviteRemainingSec();
            response[0] = STATUS_SUCCESS;
            response[1] = Peripheral_InviteActive() ? 1u : 0u;
            response[2] = LO_UINT16(remaining);
            response[3] = HI_UINT16(remaining);
            response[4] = Peripheral_WindowOpen() ? 1u : 0u;
            CH9329_SendResponse(addr, cmd_code, response, 5, 1);
            return;

        case 0x0D:  /* Open the handover window: drop the old link and let the
                     * invited phone (or a fixed-PIN user) connect. */
            if (!Peripheral_AuthorityAllowed()) {
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len < 2) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            seconds = pdata[1];
            if (seconds < HANDOVER_WINDOW_MIN_SEC) seconds = HANDOVER_WINDOW_MIN_SEC;
            if (seconds > HANDOVER_WINDOW_MAX_SEC) seconds = HANDOVER_WINDOW_MAX_SEC;
            Peripheral_OpenHandoverWindow(seconds);
            response[0] = STATUS_SUCCESS;
            response[1] = seconds;
            CH9329_SendResponse(addr, cmd_code, response, 2, 1);
            return;

        case 0x0E:  /* Unlock management authority on this link with the
                     * long-term PIN. This is the key to the authority gate, so
                     * it must stay reachable on a link that has no authority
                     * yet (no Peripheral_AuthorityAllowed() check here). */
            if (g_current_link == GAP_CONNHANDLE_INIT) {
                /* Deferred ring path: the link cannot be attributed, so an
                 * unlock could not be bound to a connection. */
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (g_unlock_fail_link != g_current_link) {
                g_unlock_fail_link = g_current_link;
                g_unlock_fails = 0;
            }
            if (g_unlock_fails >= BLE_AUTHORITY_MAX_UNLOCK_FAILS) {
                /* Budget spent on this connection; reconnect to try again. */
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            if (data_len != 7) {
                status = STATUS_ERR_PARAM;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            pin = 0;
            for (i = 0; i < 6; i++) {
                if (pdata[1 + i] < '0' || pdata[1 + i] > '9') {
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    return;
                }
                pin = pin * 10u + (uint32_t)(pdata[1 + i] - '0');
            }
            if (pin != BLE_PairConfig_GetEffectivePin()) {
                g_unlock_fails++;
                status = STATUS_ERR_DENIED;
                CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                return;
            }
            g_authorized_link = g_current_link;
            g_unlock_fails = 0;
            response[0] = STATUS_SUCCESS;
            CH9329_SendResponse(addr, cmd_code, response, 1, 1);
            return;

        default:
            status = STATUS_ERR_PARAM;
            CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
            return;
    }
}

/*********************************************************************
 * @fn      Peripheral_BleAdvParamCommand
 *
 * @brief   Handle BLE advertising parameter commands
 *          Called from CH9329 command dispatcher for CMD_BLE_ADV_PARAM (0x19)
 *
 * @param   addr     - Device address
 * @param   cmd_code - Command code (0x19)
 * @param   pdata    - Pointer to command data
 * @param   data_len - Length of command data
 *
 * @return  none
 *
 * Command format:
 *   pdata[0] = sub-command: 0x00=get, 0x01=set
 *   pdata[1] = param type:
 *              0x01 = channel map (bit0=CH37, bit1=CH38, bit2=CH39)
 *              0x02 = TX power (LL_TX_POWER_xxx values)
 *   pdata[2] = value (set only)
 *
 * Response format:
 *   Success: [param_type, current_value]
 *   Error:   [error_code]
 */
void Peripheral_BleAdvParamCommand(uint8_t addr, uint8_t cmd_code, uint8_t *pdata, uint8_t data_len)
{
    uint8_t response[4];
    uint8_t status = STATUS_SUCCESS;

    if (data_len < 2) {
        status = STATUS_ERR_PARAM;
        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
        return;
    }

    uint8_t sub_cmd = pdata[0];
    uint8_t param_type = pdata[1];

    switch (param_type) {
        case 0x01:  // Channel map control
        {
            switch (sub_cmd) {
                case 0x00:  // Get current channel map
                {
                    uint8_t channel_map = 0;
                    GAPRole_GetParameter(GAPROLE_ADV_CHANNEL_MAP, &channel_map);
                    response[0] = param_type;      // param type
                    response[1] = channel_map & 0x07;  // current value (3 bits)
                    CH9329_SendResponse(addr, cmd_code, response, 2, 1);
                    break;
                }

                case 0x01:  // Set channel map
                {
                    if (data_len < 3) {
                        status = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    // Check if already connected - cannot change adv params while connected
                    if (Peripheral_GetConnHandle() != GAP_CONNHANDLE_INIT) {
                        status = STATUS_ERR_FRAME;  // Device is connected, cannot change adv params
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    uint8_t new_channel_map = pdata[2] & 0x07;  // Only use lower 3 bits
                    // Ensure at least one channel is enabled
                    if (new_channel_map == 0) {
                        new_channel_map = 0x07;  // Default to all channels
                    }

                    // Stop advertising first
                    uint8_t adv_enable = FALSE;
                    GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(uint8_t), &adv_enable);

                    // Set new channel map (BLE stack handles timing internally)
                    GAPRole_SetParameter(GAPROLE_ADV_CHANNEL_MAP, sizeof(uint8_t), &new_channel_map);

                    // Restart advertising with the visibility policy applied
                    Peripheral_RefreshAdvVisibility();

                    response[0] = param_type;      // param type
                    response[1] = new_channel_map; // new value
                    CH9329_SendResponse(addr, cmd_code, response, 2, 1);
                    break;
                }

                default:
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
            }
            break;
        }

        case 0x02:  // TX power control
        {
            switch (sub_cmd) {
                case 0x00:  // Get current TX power
                {
                    // Return the current TX power value (tracked at runtime)
                    response[0] = param_type;      // param type
                    response[1] = g_current_tx_power;   // current value
                    CH9329_SendResponse(addr, cmd_code, response, 2, 1);
                    break;
                }

                case 0x01:  // Set TX power
                {
                    if (data_len < 3) {
                        status = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    // Check if already connected - cannot change TX power while connected
                    if (Peripheral_GetConnHandle() != GAP_CONNHANDLE_INIT) {
                        status = STATUS_ERR_FRAME;  // Device is connected, cannot change TX power
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    uint8_t new_power = pdata[2];

                    // Validate power value - must be one of the defined levels
                    uint8_t valid = 0;
                    switch (new_power) {
                        case LL_TX_POWEER_MINUS_18_DBM:  // 0x01
                        case LL_TX_POWEER_MINUS_10_DBM:  // 0x03
                        case LL_TX_POWEER_MINUS_5_DBM:   // 0x05
                        case LL_TX_POWEER_MINUS_3_DBM:   // 0x07
                        case LL_TX_POWEER_0_DBM:         // 0x09
                        case LL_TX_POWEER_1_DBM:         // 0x0B
                        case LL_TX_POWEER_2_DBM:         // 0x0D
                        case LL_TX_POWEER_3_DBM:         // 0x11
                        case LL_TX_POWEER_4_DBM:         // 0x15
                        case LL_TX_POWEER_5_DBM:         // 0x1B
                        case LL_TX_POWEER_6_DBM:         // 0x25
                        case LL_TX_POWEER_7_DBM:         // 0x3F
                            valid = 1;
                            break;
                        default:
                            valid = 0;
                            break;
                    }

                    if (!valid) {
                        status = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    // Set new TX power level
                    LL_SetTxPowerLevel(new_power);
                    g_current_tx_power = new_power;  // Track the current value

                    response[0] = param_type;      // param type
                    response[1] = new_power;       // new value
                    CH9329_SendResponse(addr, cmd_code, response, 2, 1);
                    break;
                }

                default:
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
            }
            break;
        }

        case 0x03:  // BLE Test Mode (using LL Test API)
        {
            switch (sub_cmd) {
                case 0x00:  // Start test mode - continuous TX at selected frequency
                {
                    bStatus_t ret;
                    uint8_t tx_channel;
                    uint8_t tx_power;

                    // Check if already connected
                    if (Peripheral_GetConnHandle() != GAP_CONNHANDLE_INIT) {
                        status = STATUS_ERR_FRAME;
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    // Check frequency band and power parameters (pdata[2], pdata[3]) - required for start
                    if (data_len < 4) {
                        status = STATUS_ERR_PARAM;
                        CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                        return;
                    }

                    // Map frequency band to TX channel
                    // Test channel formula: freq = 2402 + 2 * channel (MHz)
                    // 0 = Low (CH37, 2402 MHz) -> test channel 0
                    // 1 = Medium (2440 MHz) -> test channel 19
                    // 2 = High (CH39, 2480 MHz) -> test channel 39
                    switch (pdata[2]) {
                        case 0:
                            tx_channel = 0;   // 2402 MHz
                            break;
                        case 1:
                            tx_channel = 19;  // 2440 MHz
                            break;
                        case 2:
                            tx_channel = 39;  // 2480 MHz
                            break;
                        default:
                            status = STATUS_ERR_PARAM;
                            CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                            return;
                    }

                    // Validate and set TX power (pdata[3])
                    // Power value must be one of the defined levels
                    tx_power = pdata[3];
                    switch (tx_power) {
                        case LL_TX_POWEER_MINUS_18_DBM:  // 0x01 = -18 dBm
                        case LL_TX_POWEER_MINUS_10_DBM:  // 0x03 = -10 dBm
                        case LL_TX_POWEER_MINUS_5_DBM:   // 0x05 = -5 dBm
                        case LL_TX_POWEER_MINUS_3_DBM:   // 0x07 = -3 dBm
                        case LL_TX_POWEER_0_DBM:         // 0x09 = 0 dBm
                        case LL_TX_POWEER_1_DBM:         // 0x0B = +1 dBm
                        case LL_TX_POWEER_2_DBM:         // 0x0D = +2 dBm
                        case LL_TX_POWEER_3_DBM:         // 0x11 = +3 dBm
                        case LL_TX_POWEER_4_DBM:         // 0x15 = +4 dBm
                        case LL_TX_POWEER_5_DBM:         // 0x1B = +5 dBm
                        case LL_TX_POWEER_6_DBM:         // 0x25 = +6 dBm
                        case LL_TX_POWEER_7_DBM:         // 0x3F = +7 dBm
                            break;  // Valid power level
                        default:
                            status = STATUS_ERR_PARAM;
                            CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                            return;
                    }

                    // Step 1: Stop advertising and wait for it to fully stop
                    uint8_t adv_enable = FALSE;
                    GAPRole_SetParameter(GAPROLE_ADVERT_ENABLED, sizeof(uint8_t), &adv_enable);

                    // Step 2: Set TX power (user specified)
                    LL_SetTxPowerLevel(tx_power);
                    g_current_tx_power = tx_power;

                    // Step 3: Start transmitter test with optimized parameters
                    // Using BLE 5.x test command (opcode 0x2034)
                    // Parameters: TX_Channel, Test_Data_Length, Packet_Payload, PHY
                    uint8_t test_params[4];
                    test_params[0] = tx_channel;  // TX_Channel: 0/1/2
                    test_params[1] = 255;         // Test_Data_Length: 255 bytes (max for BLE 5.x)
                    test_params[2] = 4;           // Packet_Payload: 4 = 11111111 (continuous carrier)
                    test_params[3] = 1;           // PHY: 1 = LE 1M PHY

                    ret = API_LE_TransmitterTestCmd(test_params, 0x2034);

                    if (ret != 0) {
                        // BLE 5.x command failed, try BLE 4.x command (opcode 0x201E)
                        // For BLE 4.x, max length is 37 bytes
                        uint8_t test_params_v4[3];
                        test_params_v4[0] = tx_channel;  // TX_Channel: 0/1/2
                        test_params_v4[1] = 37;          // Test_Data_Length: 37 bytes (max for BLE 4.x)
                        test_params_v4[2] = 4;           // Packet_Payload: 4 = 11111111 (continuous carrier)
                        ret = API_LE_TransmitterTestCmd(test_params_v4, 0x201E);
                    }

                    // Set test mode flag
                    g_test_mode_active = 1;
                    /* Radio is in TX test mode: no advertising verify/retry. */
                    g_adv_want_on = 0u;
                    (void)tmos_stop_task(Peripheral_TaskID, SBP_ADV_RETRY_EVT);

                    response[0] = param_type;
                    response[1] = (ret == 0) ? 0x01 : 0x02;  // 0x01=success, 0x02=test started with fallback
                    response[2] = ret;   // Return status code
                    response[3] = tx_power;  // Return actual TX power used
                    CH9329_SendResponse(addr, cmd_code, response, 4, 1);
                    break;
                }

                case 0x01:  // Stop test mode
                {
                    bStatus_t ret;

                    // Step 1: End transmitter test
                    ret = API_LE_TestEndCmd();

                    // Step 2: Restore default TX power
                    LL_SetTxPowerLevel(BLE_TX_POWER);
                    g_current_tx_power = BLE_TX_POWER;

                    // Step 3: Restart advertising with the visibility policy applied
                    Peripheral_RefreshAdvVisibility();

                    // Step 4: Clear test mode flag
                    g_test_mode_active = 0;

                    response[0] = param_type;
                    response[1] = 0x00;  // test stopped
                    response[2] = ret;   // Return status code
                    CH9329_SendResponse(addr, cmd_code, response, 3, 1);
                    break;
                }

                default:
                    status = STATUS_ERR_PARAM;
                    CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
                    break;
            }
            break;
        }

        default:
            status = STATUS_ERR_PARAM;
            CH9329_SendResponse(addr, cmd_code, &status, 1, 0);
            break;
    }
}

/*********************************************************************
 * @fn      Peripheral_UpdateBLEAdvertisingData
 *
 * @brief   Update BLE advertising data and scan response with current device name
 *
 * @details Rebuilds both advertising and scan response data through the
 *          common visibility helper, so a name change cannot leak the name
 *          back into advertising data while it is hidden from strangers.
 *
 * @param   none
 *
 * @return  none
 */
void Peripheral_UpdateBLEAdvertisingData(void)
{
    Peripheral_RefreshAdvVisibility();
}

#endif /* ENABLE_BLE */

/*********************************************************************
*********************************************************************/
