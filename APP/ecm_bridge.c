#include "include/ecm_bridge.h"
#include "include/Version_selection.h"
#include "include/usb_mode_config.h"
#include "include/ecm_ip_config.h"
#include "include/mac_uid.h"

#if USB_WORK_MODE_COMPILES_BRIDGE_ECM

#include "ch32v20x_usbfs_device.h"
#include "usb_lib.h"
#include "usb_conf.h"

/* External systick_ms from RGB.c (1ms timer tick) */
extern volatile uint32_t systick_ms;

#include "usb_desc.h"
#include "usb_prop.h"
#include "usb_pwr.h"
#include "include/usbd_composite_km.h"
#include "include/km_ring.h"
#include "include/ble_eth_protocol.h"
#include "include/ram_lanes.h"
#include <string.h>

#define ECM_BRIDGE_MTU_FRAME_SIZE       1514u
#define ECM_BRIDGE_QUEUE_DEPTH          3u
/* Keep one slot of each queue available for firmware-generated
 * frames (ARP/ICMP/DHCP replies, GARP, BLE-Eth tunnel frames).  A bulk
 * RX endpoint (host-side EP6 OUT, target-side EP7 OUT) is only re-armed
 * while the pending count is within this limit; count includes the
 * frame currently being transmitted, so re-arming up to DEPTH-2 leaves
 * one slot for an incoming frame and one for a control/BLE frame. */
#define ECM_BRIDGE_RX_ARM_LIMIT         (ECM_BRIDGE_QUEUE_DEPTH - 2u)
/* One transport chunk. A frame is emitted as a run of full-MPS packets; the
 * host ends the bulk URB on the first short packet, so every chunk except the
 * last must equal the bulk endpoint's wMaxPacketSize (a 32-byte chunk on a
 * 64-byte endpoint becomes a short packet and the host treats it as a
 * complete, truncated Ethernet frame). The ZLP covers frames whose length is
 * an exact multiple of the MPS. */
#define ECM_BRIDGE_TX_CHUNK_MAX         64u
/* CH9329 response wrapped in Ethernet/IPv4/TCP: 14 + 20 + 20 + 64 = 118 B. */
#define ECM_CH9329_TCP_REPLY_MAX        128u
/* DHCP reply: 14 eth + 20 ip + 8 udp + 300-byte padded DHCP message = 342 B. */
#define ECM_DHCP_REPLY_MAX              352u

/* Bulk endpoint MPS that the active configuration descriptors advertise. */
static uint16_t ecm_usbd_packet_size(void)
{
    /* Combined host ACM+ECM (static or active runtime mode) advertises the
     * EP6 data pair at 32 bytes: the PMA RX/TX slots and the
     * USBD_ENDPx_DataUp cap are 32 bytes, so the bridge must never hand EP6
     * a larger chunk.  ECM-only modes (and UAC+ECM) use 64. */
    if (USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
        USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        return 32u;
    }
    return 64u;
}

/* Target-side USBFS bulk MPS: the runtime ECM blocks and the combined
 * host-ACM+ECM static block advertise 32 bytes.  Static mode 5 (HID + UAC +
 * Target ECM) is also built by USBFS_BuildRuntimeConfigDescriptor(): its
 * UAC+ECM layout puts the ECM data pair on EP7 bulk with a 32-byte MPS, so
 * the bridge must chunk at 32 there too (otherwise the host sees babble and
 * disables the port).  Every other static configuration advertises 64. */
#if USB_WORK_MODE_RUNTIME_PROFILES || USB_WORK_MODE_HAS_HOST_ACM_AND_ECM || \
    (USB_WORK_MODE_HAS_TARGET_UAC && USB_WORK_MODE_HAS_TARGET_CDC_ECM)
#define ECM_BRIDGE_USBFS_MPS            32u
#else
#define ECM_BRIDGE_USBFS_MPS            64u
#endif
#define ECM_BRIDGE_TARGET_COMM_IF       4u
/* Host-side ECM communication interface number on the USBLIB controller:
 *   IF0-IF1: CDC ACM
 *   IF2-IF3: CDC ECM (host side)
 * So combined ACM+ECM uses IF2; ECM-only modes (and UAC+ECM) keep ECM at
 * IF0/IF1.  Follows the active mode so one runtime image works for both. */
static uint8_t ecm_host_combined_mode(void)
{
    return (uint8_t)(USB_ModeConfig_ActiveModeHasHostCdcAcm() &&
                     USB_ModeConfig_ActiveModeHasHostCdcEcm());
}
#define ECM_BRIDGE_HOST_COMM_IF (ecm_host_combined_mode() ? 2u : 0u)
#define ECM_BRIDGE_LINK_SPEED_BPS       12000000u
#define ECM_ETH_TYPE_IPV4               0x0800u
#define ECM_ETH_TYPE_VLAN               0x8100u
#define ECM_ETH_TYPE_QINQ               0x88A8u
#define ECM_IPV4_PROTO_TCP              0x06u
#define ECM_IPV4_PROTO_UDP              0x11u
#define ECM_IPV4_PROTO_ICMP             0x01u

/* ICMP constants */
#define ECM_ICMP_ECHO_REPLY             0u
#define ECM_ICMP_ECHO_REQUEST           8u
#define ECM_ETH_HEADER_LEN              14u
#define ECM_IPV4_HEADER_LEN_OFFSET      16u  /* IP total_length offset within IP header */
#define ECM_IPV4_MIN_HEADER_LEN         20u
#define ECM_TCP_MIN_HEADER_LEN          20u
#define ECM_CH9329_MIN_FRAME_LEN        6u
#define ECM_ARP_FRAME_LEN               42u  /* 14 eth + 28 arp */

/* DHCP constants */
#define ECM_DHCP_CLIENT_PORT            68u
#define ECM_DHCP_SERVER_PORT            67u
#define ECM_DHCP_MAGIC_COOKIE           0x63825363u

/* DHCP message types */
#define ECM_DHCP_DISCOVER               1u
#define ECM_DHCP_OFFER                  2u
#define ECM_DHCP_REQUEST                3u
#define ECM_DHCP_ACK                    5u
#define ECM_DHCP_NAK                    6u

/* DHCP option codes */
#define ECM_DHCP_OPT_SUBNET             1u
#define ECM_DHCP_OPT_ROUTER             3u
#define ECM_DHCP_OPT_DNS                6u
#define ECM_DHCP_OPT_REQUESTED_IP       50u
#define ECM_DHCP_OPT_LEASE_TIME         51u
#define ECM_DHCP_OPT_MSG_TYPE           53u
#define ECM_DHCP_OPT_SERVER_ID          54u
#define ECM_DHCP_OPT_END                255u

/* Runtime network parameters (populated from ECM_IPConfig module) */
static uint8_t ecm_host_ip[4];
static uint8_t ecm_dev_ip[4];
static uint8_t ecm_subnet_mask[4];
static uint8_t ecm_target_host_ip[4];
static uint8_t ecm_target_dev_ip[4];

/* Firmware-side peer identity on the CDC ECM link. The iMACAddress descriptor
   string becomes the Host's interface MAC, so ARP replies must use a distinct
   peer MAC or the Host ignores them as self-MAC replies.  Both addresses now
   come from the chip UID (mac_uid.h): role 0x32 for the peer, 0x01 for the
   address the Host adopts, same 4-byte prefix either way. */
#define ECM_DEV_MAC          MAC_HOST_PEER

/* Firmware-side peer identity on the Target CDC ECM link (USBFS side).
 * Must DIFFER from the target descriptor MAC served by MyTargetEcmMacInfo:
 * the Target OS adopts that descriptor MAC as its own interface address, so
 * any ARP/GARP/ICMP frame we emit with the same source MAC is dropped as a
 * self-MAC frame and the target can never be ARP-resolved.  Role 0x33 vs 0x00
 * guarantees that split per unit. */
#define ECM_TARGET_DEV_MAC   MAC_TARGET_PEER

typedef struct {
    uint8_t data[ECM_BRIDGE_MTU_FRAME_SIZE];
    uint16_t len;
} ECM_Frame_t;

typedef struct {
    /* Storage is supplied by the owner so queues can have different depths. */
    ECM_Frame_t *frames;
    uint8_t depth;
    volatile uint8_t rd;
    volatile uint8_t wr;
    volatile uint8_t count;
    /* Set while the main loop is transmitting the head frame. queue_push()
     * must not flush or overwrite that slot. */
    volatile uint8_t in_flight;
    /* Incremented by queue_clear() so an in-progress TX can detect that its
     * head frame belongs to an aborted session. */
    volatile uint16_t gen;
    volatile uint32_t overflow;
} ECM_FrameQueue_t;

/* One transport chunk copied out of the queue under a critical section.
 * The USB transfer is issued from this local copy so an ISR push/clear cannot
 * modify the bytes after they have been handed to the controller. */
typedef struct {
    uint8_t  data[ECM_BRIDGE_TX_CHUNK_MAX];
    uint16_t len;        /* bytes in data (0 for a terminating ZLP) */
    uint16_t frame_len;  /* total length of the frame being transmitted */
    uint16_t gen;        /* queue generation the frame belongs to */
    uint8_t  zlp;
    const ECM_Frame_t *head;
} ECM_TxChunk_t;

/* WCH __disable_irq()/__enable_irq() operate on CSR 0x800 (bit 3 = MIE), not
 * on mstatus. Save/restore that bit so a critical section entered from an ISR
 * does not re-enable interrupts on exit. */
static inline uint32_t ecm_irq_save(void)
{
    uint32_t csr;
    __asm volatile ("csrr %0, 0x800" : "=r"(csr));
    __disable_irq();
    return (csr >> 3) & 0x1u;
}

static inline void ecm_irq_restore(uint32_t state)
{
    if (state) {
        __enable_irq();
    }
}

typedef struct {
    uint8_t data[ECM_BRIDGE_MTU_FRAME_SIZE];
    uint16_t len;
    uint16_t expected_len;
    uint8_t drop;
    volatile uint32_t overflow;
} ECM_RxFrame_t;

typedef uint8_t (*ECM_FrameHandler_t)(const uint8_t *data, uint16_t len);

/* Forward declaration */
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
static uint8_t handle_target_frame(const uint8_t *data, uint16_t len);
static uint8_t handle_target_dhcp_packet(const uint8_t *frame, uint16_t frame_len);
static uint8_t handle_target_icmp_packet(const uint8_t *frame, uint16_t frame_len);
#endif
static uint8_t handle_dhcp_packet(const uint8_t *frame, uint16_t frame_len);
static uint8_t handle_icmp_packet(const uint8_t *frame, uint16_t frame_len);
static uint8_t queue_push(ECM_FrameQueue_t *queue, const uint8_t *data, uint16_t len);
static void queue_clear(ECM_FrameQueue_t *queue);
static void put_be16(uint8_t *data, uint16_t value);
static void put_u16(uint8_t *data, uint16_t value);

/* Priority queue for frames injected by firmware/BLE-Eth toward the target PC.
 * These frames used to share g_host_to_target with the bulk Host->Target
 * stream. Under ECM bulk load that queue is deliberately kept almost full by
 * the host, so a BLE-Eth message split into MSS + tail segments lost the tail
 * (the retry window could not free a slot while a 1514 B bulk frame was in
 * flight) and the TCP stream silently lost 16 bytes. A separate queue drained
 * ahead of the bulk stream isolates tunnel traffic from bulk congestion; the
 * bulk queue keeps its own reserved slot for ARP/ICMP/DHCP replies. */
/* Three slots hold a burst of three MSS-sized tunnel segments.  A fourth
 * slot never helped a BLE send window larger than that (BLE_Eth retries
 * through ECM_Bridge_Poll()), and its 1516 bytes pushed the runtime-profile
 * image past the top of RAM. */
#define ECM_BRIDGE_PRIO_QUEUE_DEPTH     3u

static RAM_LANE_ECM ECM_Frame_t g_target_to_host_frames[ECM_BRIDGE_QUEUE_DEPTH];
static ECM_FrameQueue_t g_target_to_host = {
    .frames = g_target_to_host_frames,
    .depth = ECM_BRIDGE_QUEUE_DEPTH,
};
static RAM_LANE_ECM ECM_RxFrame_t g_host_rx_frame;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
static RAM_LANE_ECM ECM_Frame_t g_host_to_target_frames[ECM_BRIDGE_QUEUE_DEPTH];
static ECM_FrameQueue_t g_host_to_target = {
    .frames = g_host_to_target_frames,
    .depth = ECM_BRIDGE_QUEUE_DEPTH,
};
static RAM_LANE_ECM ECM_Frame_t g_prio_to_target_frames[ECM_BRIDGE_PRIO_QUEUE_DEPTH];
static ECM_FrameQueue_t g_prio_to_target = {
    .frames = g_prio_to_target_frames,
    .depth = ECM_BRIDGE_PRIO_QUEUE_DEPTH,
};
/* Queue the current partial frame belongs to (bulk or priority). */
static ECM_FrameQueue_t *g_target_tx_cur = &g_host_to_target;
static RAM_LANE_ECM ECM_RxFrame_t g_target_rx_frame;
static uint16_t g_target_tx_offset;
static uint16_t g_target_tx_gen;
static uint8_t g_target_zlp_pending;
static uint32_t g_target_notify_hold_until_ms;
#endif
static uint16_t g_host_tx_offset;
static uint16_t g_host_tx_gen;
static uint8_t g_host_zlp_pending;
static uint8_t g_host_notify_state;
static uint32_t g_host_notify_last_send_ms;  /* Timestamp of last notification send */
static uint32_t g_host_notify_hold_until_ms; /* Keep link down until this timestamp */
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
/* Set when EP6 OUT was left NAKed because the target-bound queue is
 * full (USB backpressure); cleared on re-arm / link reset. */
volatile uint8_t g_host_ep6_rx_held = 0;
#endif

/* Host OSes only restart DHCP when the carrier loss lasts long enough for
 * their link debounce to fire. A single notification slot (~50 ms) is too
 * short, so hold NETWORK_CONNECTION=0 for this long before link-up. */
#define ECM_LINK_DOWN_HOLD_MS 800u

/* How often to re-assert NETWORK_CONNECTION=1 once the link sequence finished.
 * A Linux host only starts polling the notification endpoint from
 * usbnet_open(), so a one-shot up edge can be missed; usbnet_link_change() even
 * discards it while the interface is not yet IFF_UP. Once carrier is off, a
 * POINTTOPOINT driver unlinks its RX URBs, so the interface is dead in both
 * directions until it sees another up edge. */
#define ECM_LINK_UP_BEACON_MS 1000u

/* g_target_notify_state / g_host_notify_state values */
#define ECM_NOTIFY_DOWN     1u   /* NETWORK_CONNECTION = 0, pending */
#define ECM_NOTIFY_UP       2u   /* NETWORK_CONNECTION = 1, pending */
#define ECM_NOTIFY_SPEED    3u   /* CONNECTION_SPEED_CHANGE, pending */
#define ECM_NOTIFY_BEACON   4u   /* steady state: re-assert NETWORK_CONNECTION = 1 */

/* Soft re-enumeration of the Mac-facing USBLIB controller after a host-side
 * IP change. macOS keeps the ECM interface and its neighbour/route state
 * across a carrier bounce, so the new address only becomes reachable once the
 * device re-enumerates — which is what a physical replug does. The delay lets
 * the CH9329 reply leave first; only the USBLIB side is cycled, so the target
 * PC keeps its HID and ECM links. */
#define ECM_HOST_REENUM_DELAY_MS 500u
#define ECM_HOST_REENUM_LOW_MS   150u
static uint8_t  g_host_reenum_state;   /* 0 idle, 1 wait to detach, 2 detached */
static uint32_t g_host_reenum_at_ms;

/* Same treatment for the target-facing USBFS controller when the target-side
 * addresses change: the target PC must re-enumerate its ECM function before
 * the new DHCP scope takes effect. This briefly drops Target HID too.
 * The disconnect is held for a full second: hosts only tear the ECM netdev
 * down (and restart DHCP) once the port has actually been absent, and a
 * 150 ms dip was short enough that some hubs/hosts coalesced it into a port
 * reset without re-running DHCP. */
#define ECM_TARGET_REENUM_DELAY_MS 500u
#define ECM_TARGET_REENUM_LOW_MS   1000u
static uint8_t  g_target_reenum_state; /* 0 idle, 1 wait to detach, 2 detached */
static uint32_t g_target_reenum_at_ms;

/* Diagnostic variables moved to after #endif (always defined, see bottom of file) */

extern uint8_t USBD_Endp1_Busy;
extern uint8_t USBD_Endp2_Busy;
extern uint8_t USBD_Endp3_Busy;
extern uint8_t USBD_Endp6_Busy;

/* Host ECM endpoint abstraction: combined ACM+ECM puts ECM on EP2 (INT) and
 * EP6 (bulk, both directions); ECM-only / UAC+ECM use EP1 and EP3. */
static uint8_t ecm_usbd_int_endp(void)
{
    return ecm_host_combined_mode() ? ENDP2 : ENDP1;
}

static uint8_t ecm_usbd_bulk_in_endp(void)
{
    return ecm_host_combined_mode() ? ENDP6 : ENDP3;
}

static uint8_t ecm_usbd_int_busy(void)
{
    return ecm_host_combined_mode() ? USBD_Endp2_Busy : USBD_Endp1_Busy;
}

static uint8_t ecm_usbd_bulk_in_busy(void)
{
    return ecm_host_combined_mode() ? USBD_Endp6_Busy : USBD_Endp3_Busy;
}

/* Callback invoked when target frame data is pushed to BLE.
   Set by peripheral.c to trigger BLE TX event. */
static void (*g_ble_tx_event_cb)(void);

void ECM_Bridge_SetBleTxCallback(void (*cb)(void))
{
    g_ble_tx_event_cb = cb;
}

static uint16_t get_be16(const uint8_t *data)
{
    return (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
}

static void put_be16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8);
    data[1] = (uint8_t)(value & 0xFF);
}

static uint8_t ch9329_frame_valid(const uint8_t *data, uint16_t len, uint16_t *frame_len)
{
    uint16_t total_len;
    uint16_t index;
    uint8_t checksum = 0;

    if (data == 0 || len < ECM_CH9329_MIN_FRAME_LEN) {
        return 0;
    }
    if (data[0] != CH9329_FRAME_HEAD1 || data[1] != CH9329_FRAME_HEAD2) {
        return 0;
    }

    total_len = (uint16_t)(ECM_CH9329_MIN_FRAME_LEN + data[4]);
    if (len < total_len) {
        return 0;
    }

    for (index = 0; index < (uint16_t)(total_len - 1u); index++) {
        checksum = (uint8_t)(checksum + data[index]);
    }
    if (checksum != data[total_len - 1u]) {
        return 0;
    }

    if (frame_len != 0) {
        *frame_len = total_len;
    }
    return 1;
}

static uint8_t ch9329_payload_valid(const uint8_t *payload, uint16_t payload_len)
{
    uint16_t offset = 0;
    uint16_t frame_len;

    if (payload_len < ECM_CH9329_MIN_FRAME_LEN) {
        return 0;
    }

    while (offset < payload_len) {
        if (!ch9329_frame_valid(&payload[offset], (uint16_t)(payload_len - offset), &frame_len)) {
            return 0;
        }
        offset = (uint16_t)(offset + frame_len);
    }

    return 1;
}

static uint8_t queue_push(ECM_FrameQueue_t *queue, const uint8_t *data, uint16_t len);

/* ARP handler: respond to ARP requests for the device IP so the Mac
   can resolve our MAC address and route packets back to us. */
static uint8_t handle_arp_frame(const uint8_t *frame, uint16_t frame_len)
{
    if (frame_len < 28) {
        return 0;
    }

    uint16_t eth_type = (uint16_t)(frame[12] << 8) | frame[13];
    if (eth_type != 0x0806) {
        g_ecm_led_override = 5;  /* not ARP */
        return 0;
    }
    g_ecm_led_override = 2;  /* ARP detected */

    uint16_t arp_op = (uint16_t)(frame[20] << 8) | frame[21];

    /* Handle ARP requests for our device IPs (both host-side and target-side) */
    if (arp_op == 1) {  /* ARP request */
        uint8_t is_dev_ip = (frame[38] == ecm_dev_ip[0] && frame[39] == ecm_dev_ip[1] &&
                             frame[40] == ecm_dev_ip[2] && frame[41] == ecm_dev_ip[3]);
        uint8_t is_target_dev_ip = (frame[38] == ecm_target_dev_ip[0] && frame[39] == ecm_target_dev_ip[1] &&
                                    frame[40] == ecm_target_dev_ip[2] && frame[41] == ecm_target_dev_ip[3]);

        if (!is_dev_ip && !is_target_dev_ip) {
            g_ecm_led_override = 4;  /* wrong ip */
            USB_DEBUG("ARP req but wrong IP %d.%d.%d.%d\r\n",
                       frame[38], frame[39], frame[40], frame[41]);
            return 0;
        }

        g_ecm_led_override = 3;  /* ARP reply queued */
        USB_DEBUG("ARP req matched, queuing reply\r\n");

        /* Build ARP reply: sender=us, target=requestor */
        uint8_t reply[42];
        const uint8_t *sender_mac = is_target_dev_ip ? ECM_TARGET_DEV_MAC : ECM_DEV_MAC;
        const uint8_t *sender_ip = is_target_dev_ip ? ecm_target_dev_ip : ecm_dev_ip;

        memcpy(&reply[0], &frame[6], 6);   /* dst MAC = requestor MAC */
        memcpy(&reply[6], sender_mac, 6);  /* src MAC = our MAC */
        reply[12] = 0x08; reply[13] = 0x06; /* EtherType = ARP */
        reply[14] = 0x00; reply[15] = 0x01; /* hardware type = Ethernet */
        reply[16] = 0x08; reply[17] = 0x00; /* protocol type = IPv4 */
        reply[18] = 6;  reply[19] = 4;     /* MAC len=6, IP len=4 */
        reply[20] = 0x00; reply[21] = 0x02; /* op = ARP reply */
        memcpy(&reply[22], sender_mac, 6);  /* sender MAC */
        memcpy(&reply[28], sender_ip, 4);   /* sender IP */
        memcpy(&reply[32], &frame[22], 6);   /* target MAC (from request) */
        memcpy(&reply[38], &frame[28], 4);   /* target IP = requestor IP */

        queue_push(&g_target_to_host, reply, sizeof(reply));
        return 1;
    }

    /* Handle ARP replies - pass to BLE-Eth for connection resolution */
    if (arp_op == 2) {  /* ARP reply */
        uint8_t sender_ip[4], sender_mac[6];
        memcpy(sender_mac, &frame[22], 6);
        memcpy(sender_ip, &frame[28], 4);
        if (BLE_Eth_HandleArpReply(sender_ip, sender_mac)) {
            USB_DEBUG("ARP reply processed\r\n");
            /* Resolution can fail immediately (e.g. the ECM queue rejected the
             * first frame), in which case BLE_Eth has already queued a
             * CONNECT/NET_PING response. Nothing else would flush it. */
            if (g_ble_tx_event_cb) {
                g_ble_tx_event_cb();
            }
        }
        /* Don't consume the frame - let it also go to Mac's queue */
    }

    return 0;
}

/* Target-side ARP handler: respond to ARP requests using target-side MAC/IP */
static uint8_t handle_target_arp_frame(const uint8_t *frame, uint16_t frame_len)
{
    if (frame_len < 28) {
        return 0;
    }

    uint16_t eth_type = (uint16_t)(frame[12] << 8) | frame[13];
    if (eth_type != 0x0806) {
        return 0;
    }

    uint16_t arp_op = (uint16_t)(frame[20] << 8) | frame[21];

    /* Handle ARP requests for our target device IP */
    if (arp_op == 1) {  /* ARP request */
        if (!(frame[38] == ecm_target_dev_ip[0] && frame[39] == ecm_target_dev_ip[1] &&
              frame[40] == ecm_target_dev_ip[2] && frame[41] == ecm_target_dev_ip[3])) {
            USB_DEBUG("Target ARP req but wrong IP %d.%d.%d.%d\r\n",
                       frame[38], frame[39], frame[40], frame[41]);
            return 0;
        }

        USB_DEBUG("Target ARP req matched, queuing reply\r\n");

        /* Build ARP reply: sender=us, target=requestor */
        uint8_t reply[42];
        memcpy(&reply[0], &frame[6], 6);   /* dst MAC = requestor MAC */
        memcpy(&reply[6], ECM_TARGET_DEV_MAC, 6); /* src MAC = our target MAC */
        reply[12] = 0x08; reply[13] = 0x06; /* EtherType = ARP */
        reply[14] = 0x00; reply[15] = 0x01; /* hardware type = Ethernet */
        reply[16] = 0x08; reply[17] = 0x00; /* protocol type = IPv4 */
        reply[18] = 6;  reply[19] = 4;     /* MAC len=6, IP len=4 */
        reply[20] = 0x00; reply[21] = 0x02; /* op = ARP reply */
        memcpy(&reply[22], ECM_TARGET_DEV_MAC, 6);  /* sender MAC */
        memcpy(&reply[28], ecm_target_dev_ip, 4);   /* sender IP */
        memcpy(&reply[32], &frame[22], 6);   /* target MAC (from request) */
        memcpy(&reply[38], &frame[28], 4);   /* target IP = requestor IP */

        queue_push(&g_host_to_target, reply, sizeof(reply));
        return 1;
    }

    /* Handle ARP replies from target side - pass to BLE-Eth for connection resolution */
    if (arp_op == 2) {  /* ARP reply */
        uint8_t sender_ip[4], sender_mac[6];
        memcpy(sender_mac, &frame[22], 6);
        memcpy(sender_ip, &frame[28], 4);
        USB_DEBUG("ARP reply from %d.%d.%d.%d MAC=%02X:%02X:%02X:%02X:%02X:%02X\r\n",
                  sender_ip[0], sender_ip[1], sender_ip[2], sender_ip[3],
                  sender_mac[0], sender_mac[1], sender_mac[2],
                  sender_mac[3], sender_mac[4], sender_mac[5]);
        if (BLE_Eth_HandleArpReply(sender_ip, sender_mac)) {
            USB_DEBUG("ARP reply from target processed\r\n");
            /* Same as the host-side hook: an immediate resolution failure has
             * already queued a CONNECT/NET_PING response that nothing else
             * would flush. */
            if (g_ble_tx_event_cb) {
                g_ble_tx_event_cb();
            }
        }
    }

    return 0;
}

/* ICMP handler: respond to ICMP Echo Request (ping) from the Mac */
static uint8_t handle_icmp_packet(const uint8_t *frame, uint16_t frame_len)
{
    uint16_t eth_offset;
    uint16_t eth_type;
    const uint8_t *ip;
    uint16_t ip_header_len;
    uint16_t ip_total_len;
    const uint8_t *icmp;
    uint16_t icmp_len;
    uint8_t icmp_type;
    static RAM_LANE_ECM uint8_t reply[ECM_BRIDGE_MTU_FRAME_SIZE];
    uint16_t off;
    uint16_t ip_start;
    uint16_t icmp_start;
    uint32_t sum;
    uint16_t chk;

    if (frame == NULL || frame_len < ECM_ETH_HEADER_LEN) {
        return 0;
    }

    /* Parse Ethernet header */
    eth_offset = ECM_ETH_HEADER_LEN;
    eth_type = get_be16(&frame[12]);
    while ((eth_type == ECM_ETH_TYPE_VLAN || eth_type == ECM_ETH_TYPE_QINQ) &&
           frame_len >= (uint16_t)(eth_offset + 4u)) {
        eth_type = get_be16(&frame[eth_offset + 2u]);
        eth_offset = (uint16_t)(eth_offset + 4u);
    }

    if (eth_type != ECM_ETH_TYPE_IPV4 ||
        frame_len < (uint16_t)(eth_offset + ECM_IPV4_MIN_HEADER_LEN)) {
        return 0;
    }

    /* Parse IPv4 header */
    ip = &frame[eth_offset];
    if ((ip[0] >> 4) != 4u) {
        return 0;
    }

    ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < ECM_IPV4_MIN_HEADER_LEN) {
        return 0;
    }
    if (frame_len < (uint16_t)(eth_offset + ip_header_len)) {
        return 0;
    }

    ip_total_len = get_be16(&ip[2]);
    if (ip_total_len < (uint16_t)(ip_header_len + 8u) ||
        frame_len < (uint16_t)(eth_offset + ip_total_len)) {
        return 0;
    }

    /* Check if ICMP */
    if (ip[9] != ECM_IPV4_PROTO_ICMP) {
        return 0;
    }

    /* Check if destination IP is one of our configured IPs */
    const uint8_t *dst_ip = &ip[16];
    uint8_t is_our_ip = 0;

    /* Check against all configured IP addresses */
    /* Only terminate pings addressed to the device's own virtual IPs.
     * Echo requests for the host (.1) or the target PC (.2) are real
     * traffic: forward them so the bridge stays transparent. */
    if (memcmp(dst_ip, ecm_dev_ip, 4) == 0 ||
        memcmp(dst_ip, ecm_target_dev_ip, 4) == 0) {
        is_our_ip = 1;
    }

    if (!is_our_ip) {
        USB_DEBUG("ICMP: dst IP %d.%d.%d.%d not ours, ignoring\r\n",
                  dst_ip[0], dst_ip[1], dst_ip[2], dst_ip[3]);
        return 0;
    }

    /* Parse ICMP header */
    icmp = &ip[ip_header_len];
    icmp_len = (uint16_t)(ip_total_len - ip_header_len);
    icmp_type = icmp[0];

    /* Only handle Echo Request (type 8) */
    if (icmp_type != ECM_ICMP_ECHO_REQUEST) {
        return 0;
    }

    /* Build ICMP Echo Reply */
    memset(reply, 0, sizeof(reply));
    off = 0;

    /* Ethernet header - swap src/dst MAC */
    memcpy(&reply[off], &frame[6], 6);  /* dst = original src */
    off += 6;
    memcpy(&reply[off], &frame[0], 6);  /* src = original dst */
    off += 6;
    reply[off++] = 0x08;
    reply[off++] = 0x00;  /* EtherType = IPv4 */

    /* IPv4 header */
    ip_start = off;
    memcpy(&reply[off], ip, ip_header_len);  /* Copy IP header */
    /* Swap src/dst IP */
    memcpy(&reply[off + 12], &ip[16], 4);  /* src = original dst IP */
    memcpy(&reply[off + 16], &ip[12], 4);  /* dst = original src IP */
    reply[off + 9] = ECM_IPV4_PROTO_ICMP;  /* protocol = ICMP */
    reply[off + 10] = 0;  /* checksum placeholder */
    reply[off + 11] = 0;
    off += ip_header_len;

    /* ICMP header */
    icmp_start = off;
    memcpy(&reply[off], icmp, icmp_len);  /* Copy ICMP data */
    reply[off] = ECM_ICMP_ECHO_REPLY;  /* type = Echo Reply (0) */
    reply[off + 2] = 0;  /* checksum placeholder */
    reply[off + 3] = 0;
    off += icmp_len;

    /* Calculate ICMP checksum */
    sum = 0;
    for (uint16_t i = 0; i < icmp_len; i += 2) {
        if (i + 1 < icmp_len) {
            sum += (uint16_t)(reply[icmp_start + i] << 8) | reply[icmp_start + i + 1];
        } else {
            sum += (uint16_t)reply[icmp_start + i] << 8;
        }
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    put_be16(&reply[icmp_start + 2], chk);

    /* Update IP total length */
    uint16_t ip_total = (uint16_t)(off - ip_start);
    put_be16(&reply[ip_start + 2], ip_total);

    /* Calculate IPv4 checksum */
    sum = 0;
    for (uint16_t i = 0; i < ip_header_len; i += 2) {
        sum += (uint16_t)(reply[ip_start + i] << 8) | reply[ip_start + i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    put_be16(&reply[ip_start + 10], chk);

    USB_DEBUG("ICMP Echo Reply queued, len=%d\r\n", off);
    /* Never flush g_target_to_host here: it carries the opposite-direction
     * data stream, and clearing it aborts the in-flight frame. The
     * reserved slot in the queue makes room for this reply instead. */
    queue_push(&g_target_to_host, reply, off);
    return 1;
}

/* DHCP handler: respond to DHCP Discover/Request from the Mac so it
   auto-configures with IP 192.168.11.1 */
static uint8_t handle_dhcp_packet(const uint8_t *frame, uint16_t frame_len)
{
    uint16_t eth_offset;
    uint16_t eth_type;
    const uint8_t *ip;
    const uint8_t *udp;
    uint16_t ip_total_len;
    uint16_t ip_header_len;
    uint16_t udp_len;
    uint8_t dhcp_msg_type;
    uint8_t requested_ip[4];
    uint8_t has_requested_ip = 0;
    static RAM_LANE_ECM uint8_t reply[ECM_DHCP_REPLY_MAX];  /* 342 bytes used (14+20+8+300) */
    uint16_t off;
    uint16_t dhcp_off;
    uint16_t udp_payload_len;
    uint32_t sum;
    uint16_t chk;

    /* Immediate diagnostic: handle_dhcp_packet was called.
     * Only upgrade g_dhcp_led_mode, never downgrade, so the deepest
     * failure point seen during a time window is what the LED shows.
     * Main loop auto-resets to 0 periodically.
     *
     * Mode numbering: success modes (20-22) > failure modes (10-19) > entry (1-9)
     * so success naturally overrides failure in the upgrade logic.
     *
     * LED: solid ON (brightness 100) when this function is entered.
     * Main loop will show LED ON if DHCP processing is happening.
     */
    g_dhcp_led_mode = 55;  /* unique value: DHCP handler entered */

    if (frame == NULL || frame_len < ECM_ETH_HEADER_LEN) {
        if (g_dhcp_led_mode < 10) g_dhcp_led_mode = 10;  /* frame too short */
        USB_DEBUG("DHCP: frame too short\r\n");
        return 0;
    }

    /* Parse Ethernet header */
    eth_offset = ECM_ETH_HEADER_LEN;
    eth_type = get_be16(&frame[12]);
    while ((eth_type == ECM_ETH_TYPE_VLAN || eth_type == ECM_ETH_TYPE_QINQ) &&
           frame_len >= (uint16_t)(eth_offset + 4u)) {
        eth_type = get_be16(&frame[eth_offset + 2u]);
        eth_offset = (uint16_t)(eth_offset + 4u);
    }

    if (eth_type != ECM_ETH_TYPE_IPV4 ||
        frame_len < (uint16_t)(eth_offset + ECM_IPV4_MIN_HEADER_LEN)) {
        if (g_dhcp_led_mode < 11) g_dhcp_led_mode = 11;  /* not IPv4 */
        USB_DEBUG("DHCP: not IPv4, type=0x%04X\r\n", eth_type);
        return 0;
    }

    /* Parse IPv4 header */
    ip = &frame[eth_offset];
    if ((ip[0] >> 4) != 4u) {
        if (g_dhcp_led_mode < 12) g_dhcp_led_mode = 12;  /* not IPv4 version */
        USB_DEBUG("DHCP: not IPv4 (version=%d)\r\n", ip[0] >> 4);
        return 0;
    }

    ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < ECM_IPV4_MIN_HEADER_LEN) {
        if (g_dhcp_led_mode < 13) g_dhcp_led_mode = 13;  /* IHL < 5 (invalid) */
        USB_DEBUG("DHCP: IP header IHL too small, ihl=%d\r\n", ip_header_len);
        return 0;
    }
    if (frame_len < (uint16_t)(eth_offset + ip_header_len)) {
        if (g_dhcp_led_mode < 14) g_dhcp_led_mode = 14;  /* frame truncated */
        USB_DEBUG("DHCP: frame truncated for IP header, need=%d have=%d\r\n",
                  eth_offset + ip_header_len, frame_len);
        return 0;
    }

    ip_total_len = get_be16(&ip[2]);
    if (ip_total_len < (uint16_t)(ip_header_len + 8u) ||
        frame_len < (uint16_t)(eth_offset + ip_total_len)) {
        if (g_dhcp_led_mode < 14) g_dhcp_led_mode = 14;  /* IP total len */
        USB_DEBUG("DHCP: IP total len invalid\r\n");
        return 0;
    }

    /* Check if UDP */
    if (ip[9] != ECM_IPV4_PROTO_UDP) {
        if (g_dhcp_led_mode < 22) g_dhcp_led_mode = 22;  /* IPv4 but not UDP (4 flashes) */
        USB_DEBUG("DHCP: not UDP (proto=%d)\r\n", ip[9]);
        return 0;
    }

    /* Parse UDP header */
    udp = &ip[ip_header_len];
    udp_len = get_be16(&udp[4]);
    if (udp_len < 8u || udp_len > (uint16_t)(ip_total_len - ip_header_len)) {
        if (g_dhcp_led_mode < 16) g_dhcp_led_mode = 16;  /* UDP len issue */
        USB_DEBUG("DHCP: UDP len invalid\r\n");
        return 0;
    }

    /* Check if destination port is 67 (DHCP server) */
    if (get_be16(&udp[2]) != ECM_DHCP_SERVER_PORT) {
        /* Valid IPv4+UDP but not DHCP — mode 21 (3 flashes) */
        if (g_dhcp_led_mode < 21) g_dhcp_led_mode = 21;
        USB_DEBUG("DHCP: dst port=%d (not 67)\r\n", get_be16(&udp[2]));
        return 0;
    }

    /* SUCCESS: DHCP packet hit port 67 */
    if (g_dhcp_led_mode < 20) g_dhcp_led_mode = 20;

    /* Parse DHCP message */
    const uint8_t *dhcp = &udp[8];

    /* Only handle requests from the single remaining interface (en24, MAC 02:00:00:00:00:02) */
    const uint8_t *src_mac = &frame[6];
    if (!(src_mac[0] == 0x02 && src_mac[1] == 0x00 && src_mac[2] == 0x00 &&
          src_mac[3] == 0x00 && src_mac[4] == 0x00 && src_mac[5] == 0x02)) {
        g_dhcp_led_mode = 62;  /* unknown MAC */
        return 0;
    }
    g_dhcp_led_mode = 61;  /* Host interface (en24) */

    if (udp_len < 8u + 240u) {  /* min DHCP: 8 UDP + 240 DHCP */
        USB_DEBUG("DHCP: payload too short\r\n");
        return 0;
    }

    /* Check magic cookie */
    uint32_t cookie = ((uint32_t)dhcp[236] << 24) | ((uint32_t)dhcp[237] << 16) |
                      ((uint32_t)dhcp[238] << 8) | dhcp[239];
    if (cookie != ECM_DHCP_MAGIC_COOKIE) {
        USB_DEBUG("DHCP: bad cookie=0x%08X\r\n", cookie);
        return 0;
    }

    /* Verify chaddr (client MAC in DHCP payload) matches the source MAC */
    const uint8_t *chaddr = &dhcp[28];
    if (!(chaddr[0] == 0x02 && chaddr[1] == 0x00 && chaddr[2] == 0x00 &&
          chaddr[3] == 0x00 && chaddr[4] == 0x00 && chaddr[5] == 0x02)) {
        return 0;  /* chaddr mismatch */
    }

    /* Parse DHCP options to find message type and requested IP */
    uint16_t opt_off = 240;
    dhcp_msg_type = 0;
    while (opt_off < udp_len - 8u) {
        uint8_t opt_code = dhcp[opt_off];
        if (opt_code == ECM_DHCP_OPT_END) {
            break;
        }
        if (opt_off + 1 >= udp_len - 8u) {
            break;
        }
        uint8_t opt_len = dhcp[opt_off + 1];
        if (opt_off + 2 + opt_len > udp_len - 8u) {
            break;
        }

        if (opt_code == ECM_DHCP_OPT_MSG_TYPE && opt_len == 1) {
            dhcp_msg_type = dhcp[opt_off + 2];
        } else if (opt_code == ECM_DHCP_OPT_REQUESTED_IP && opt_len == 4) {
            memcpy(requested_ip, &dhcp[opt_off + 2], 4);
            has_requested_ip = 1;
        }

        opt_off = (uint16_t)(opt_off + 2 + opt_len);
    }

    if (dhcp_msg_type != ECM_DHCP_DISCOVER && dhcp_msg_type != ECM_DHCP_REQUEST) {
        USB_DEBUG("DHCP: unknown msg type=%d\r\n", dhcp_msg_type);
        return 0;
    }

    g_dhcp_led_mode = 11;  /* DHCP msg type parsed - pause 1s, on 3s */

    /* Log xid for debugging */
    uint32_t xid = ((uint32_t)dhcp[4] << 24) | ((uint32_t)dhcp[5] << 16) |
                   ((uint32_t)dhcp[6] << 8) | dhcp[7];
    USB_DEBUG("DHCP type=%d xid=0x%08lX\r\n", dhcp_msg_type, (unsigned long)xid);

    /* Build DHCP response (ACK) */
    memset(reply, 0, sizeof(reply));
    off = 0;

    /* RFC 2131 4.1 addressing: DISCOVER/OFFER is broadcast, and so is any
       REQUEST that sets the broadcast flag. Everything else is unicast to the
       client MAC. The IP destination follows ciaddr while the client is
       renewing, otherwise the newly offered address. Without the ciaddr case
       a host that bounces its link and re-requests its old lease would get an
       ACK addressed to an IP it does not have yet, so an IP change would not
       take effect until the lease expired. */
    uint8_t ciaddr[4];
    uint8_t broadcast_reply;
    memcpy(ciaddr, &dhcp[12], 4);
    broadcast_reply = (dhcp_msg_type == ECM_DHCP_DISCOVER) ||
                      ((get_be16(&dhcp[10]) & 0x8000u) != 0);

    if (broadcast_reply) {
        memset(&reply[off], 0xFF, 6);  /* dst = broadcast for OFFER */
    } else {
        memcpy(&reply[off], &frame[6], 6);  /* dst = original src for ACK */
    }
    off += 6;
    memcpy(&reply[off], ECM_DEV_MAC, 6); /* src = firmware device MAC */
    off += 6;
    reply[off++] = 0x08;
    reply[off++] = 0x00;  /* EtherType = IPv4 */

    /* IPv4 header (20 bytes) */
    uint16_t ip_start = off;
    memset(&reply[off], 0, 20);
    reply[off + 0] = 0x45;  /* version=4, IHL=5 */
    reply[off + 1] = 0x00;  /* DSCP */
    reply[off + 4] = 0x00;  /* identification */
    reply[off + 5] = 0x01;
    reply[off + 6] = 0x40;  /* DF */
    reply[off + 7] = 0x00;  /* fragment offset */
    reply[off + 8] = 64;    /* TTL */
    reply[off + 9] = ECM_IPV4_PROTO_UDP;  /* protocol = UDP */
    /* src IP = firmware device IP */
    memcpy(&reply[off + 12], ecm_dev_ip, 4);
    /* dst IP = ciaddr when renewing, offered IP when selecting, broadcast
       when the client asked for it. */
    if (broadcast_reply) {
        memset(&reply[off + 16], 0xFF, 4);  /* broadcast */
    } else if ((ciaddr[0] | ciaddr[1] | ciaddr[2] | ciaddr[3]) != 0) {
        memcpy(&reply[off + 16], ciaddr, 4);
    } else {
        memcpy(&reply[off + 16], ecm_host_ip, 4);
    }
    off += 20;

    /* UDP header (8 bytes) */
    uint16_t udp_start = off;
    put_be16(&reply[off + 0], ECM_DHCP_SERVER_PORT);  /* src port */
    put_be16(&reply[off + 2], ECM_DHCP_CLIENT_PORT);  /* dst port */
    /* UDP length and checksum filled later */
    off += 8;

    /* DHCP packet */
    dhcp_off = off;
    reply[off++] = 0x02;  /* op = BOOTREPLY */
    reply[off++] = 0x01;  /* htype = Ethernet */
    reply[off++] = 0x06;  /* hlen = 6 */
    reply[off++] = 0x00;  /* hops */
    /* xid (copy from request) */
    memcpy(&reply[off], &dhcp[4], 4);
    off += 4;
    /* secs (2 bytes) */
    memset(&reply[off], 0, 2);
    off += 2;
    /* flags (2 bytes) - copy from request (preserves broadcast flag) */
    memcpy(&reply[off], &dhcp[10], 2);
    off += 2;
    /* ciaddr (4 bytes) */
    memset(&reply[off], 0, 4);
    off += 4;
    /* yiaddr (4 bytes) - IP offered to client */
    memcpy(&reply[off], ecm_host_ip, 4);
    off += 4;
    /* siaddr (4 bytes) - server IP */
    memcpy(&reply[off], ecm_dev_ip, 4);
    off += 4;
    /* giaddr (4 bytes) */
    memset(&reply[off], 0, 4);
    off += 4;
    /* chaddr (copy from request) */
    memcpy(&reply[off], &dhcp[28], 16);
    off += 16;
    /* sname (64 bytes) */
    memset(&reply[off], 0, 64);
    off += 64;
    /* file (128 bytes) */
    memset(&reply[off], 0, 128);
    off += 128;
    /* magic cookie */
    reply[off++] = 0x63;
    reply[off++] = 0x82;
    reply[off++] = 0x53;
    reply[off++] = 0x63;

    /* DHCP options */
    /* Message type: OFFER for DISCOVER, ACK for REQUEST (RFC 2131) */
    {
        uint8_t reply_type = (dhcp_msg_type == ECM_DHCP_DISCOVER)
            ? ECM_DHCP_OFFER : ECM_DHCP_ACK;
        reply[off++] = ECM_DHCP_OPT_MSG_TYPE;  // Option 53: DHCP Message Type
        reply[off++] = 0x01;
        reply[off++] = reply_type;
    }

    /* Server identifier */
    reply[off++] = ECM_DHCP_OPT_SERVER_ID;
    reply[off++] = 0x04;
    memcpy(&reply[off], ecm_dev_ip, 4);
    off += 4;

    /* Lease time: 1 hour */
    reply[off++] = ECM_DHCP_OPT_LEASE_TIME;
    reply[off++] = 0x04;
    reply[off++] = 0x00;
    reply[off++] = 0x00;
    reply[off++] = 0x0E;
    reply[off++] = 0x10;  /* 3600 seconds */

    /* Subnet mask */
    reply[off++] = ECM_DHCP_OPT_SUBNET;
    reply[off++] = 0x04;
    memcpy(&reply[off], ecm_subnet_mask, 4);  /* Same subnet mask for both */
    off += 4;

    /* DNS server - use public DNS to avoid OS trying to use firmware as DNS */
    reply[off++] = ECM_DHCP_OPT_DNS;
    reply[off++] = 0x04;
    uint8_t public_dns[4] = { 8, 8, 8, 8 };  /* Google DNS */
    memcpy(&reply[off], public_dns, 4);
    off += 4;

    /* Router (default gateway) - intentionally omitted to avoid interfering
       with the host's other network interfaces (e.g., Wi-Fi). For a point-to-point
       USB Ethernet link, no default gateway is needed. */

    /* End option */
    reply[off++] = ECM_DHCP_OPT_END;

    /* Pad DHCP message to minimum 300 bytes (RFC 2131 requirement) */
    /* dhcp_off is the offset where DHCP message starts (after Ethernet+IP+UDP headers) */
    while ((off - dhcp_off) < 300) {
        reply[off++] = 0x00;
    }

    /* Fill UDP length */
    udp_payload_len = (uint16_t)(off - udp_start);
    put_be16(&reply[udp_start + 4], udp_payload_len);

    /* Calculate UDP checksum */
    sum = 0;
    /* Pseudo-header */
    sum += (uint16_t)(reply[ip_start + 12] << 8) | reply[ip_start + 13];
    sum += (uint16_t)(reply[ip_start + 14] << 8) | reply[ip_start + 15];
    sum += (uint16_t)(reply[ip_start + 16] << 8) | reply[ip_start + 17];
    sum += (uint16_t)(reply[ip_start + 18] << 8) | reply[ip_start + 19];
    sum += ECM_IPV4_PROTO_UDP;
    sum += udp_payload_len;
    /* UDP header + data */
    for (uint16_t i = 0; i < udp_payload_len; i += 2) {
        uint16_t idx = udp_start + i;
        if (idx >= sizeof(reply)) break;
        if (i + 1 < udp_payload_len && idx + 1 < sizeof(reply)) {
            sum += (uint16_t)(reply[idx] << 8) | reply[idx + 1];
        } else {
            sum += (uint16_t)reply[idx] << 8;
        }
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    if (chk == 0) chk = 0xFFFF;
    put_be16(&reply[udp_start + 6], chk);

    /* Fill IPv4 total length */
    uint16_t ip_total = (uint16_t)(off - ip_start);
    reply[ip_start + 2] = (ip_total >> 8) & 0xFF;
    reply[ip_start + 3] = ip_total & 0xFF;

    /* Calculate IPv4 checksum */
    sum = 0;
    for (int i = 0; i < 20; i += 2) {
        sum += (uint16_t)(reply[ip_start + i] << 8) | reply[ip_start + i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    reply[ip_start + 10] = (chk >> 8) & 0xFF;
    reply[ip_start + 11] = chk & 0xFF;

    USB_DEBUG("DHCP ACK queued, len=%d\r\n", off);
    g_dhcp_led_mode = 12;  /* DHCP ACK queued - pause 1s, on 5s */
    /* Flush any stale frames before queuing DHCP reply to ensure
       the reply is sent immediately without being blocked by old frames. */
    /* Never flush g_target_to_host here: it carries the opposite-direction
     * data stream, and clearing it aborts the in-flight frame. The
     * reserved slot in the queue makes room for this reply instead. */
    queue_push(&g_target_to_host, reply, off);
    return 1;
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
/* Target-side ICMP handler: respond to ICMP Echo Request (ping) from Target PC */
static uint8_t handle_target_icmp_packet(const uint8_t *frame, uint16_t frame_len)
{
    uint16_t eth_offset;
    uint16_t eth_type;
    const uint8_t *ip;
    uint16_t ip_header_len;
    uint16_t ip_total_len;
    const uint8_t *icmp;
    uint16_t icmp_len;
    uint8_t icmp_type;
    static RAM_LANE_ECM uint8_t reply[ECM_BRIDGE_MTU_FRAME_SIZE];
    uint16_t off;
    uint16_t ip_start;
    uint16_t icmp_start;
    uint32_t sum;
    uint16_t chk;

    if (frame == NULL || frame_len < ECM_ETH_HEADER_LEN) {
        return 0;
    }

    /* Parse Ethernet header */
    eth_offset = ECM_ETH_HEADER_LEN;
    eth_type = get_be16(&frame[12]);
    while ((eth_type == ECM_ETH_TYPE_VLAN || eth_type == ECM_ETH_TYPE_QINQ) &&
           frame_len >= (uint16_t)(eth_offset + 4u)) {
        eth_type = get_be16(&frame[eth_offset + 2u]);
        eth_offset = (uint16_t)(eth_offset + 4u);
    }

    if (eth_type != ECM_ETH_TYPE_IPV4 ||
        frame_len < (uint16_t)(eth_offset + ECM_IPV4_MIN_HEADER_LEN)) {
        return 0;
    }

    /* Parse IPv4 header */
    ip = &frame[eth_offset];
    if ((ip[0] >> 4) != 4u) {
        return 0;
    }

    ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < ECM_IPV4_MIN_HEADER_LEN) {
        return 0;
    }
    if (frame_len < (uint16_t)(eth_offset + ip_header_len)) {
        return 0;
    }

    ip_total_len = get_be16(&ip[2]);
    if (ip_total_len < (uint16_t)(ip_header_len + 8u) ||
        frame_len < (uint16_t)(eth_offset + ip_total_len)) {
        return 0;
    }

    /* Check if ICMP */
    if (ip[9] != ECM_IPV4_PROTO_ICMP) {
        return 0;
    }

    /* Check if destination IP is one of our configured IPs */
    const uint8_t *dst_ip = &ip[16];
    uint8_t is_our_ip = 0;

    /* Check against all configured IP addresses */
    /* Only terminate pings addressed to the device's own virtual IPs.
     * Echo requests for the host (.1) or the target PC (.2) are real
     * traffic: forward them so the bridge stays transparent. */
    if (memcmp(dst_ip, ecm_dev_ip, 4) == 0 ||
        memcmp(dst_ip, ecm_target_dev_ip, 4) == 0) {
        is_our_ip = 1;
    }

    if (!is_our_ip) {
        USB_DEBUG("ICMP: dst IP %d.%d.%d.%d not ours, ignoring\r\n",
                  dst_ip[0], dst_ip[1], dst_ip[2], dst_ip[3]);
        return 0;
    }

    /* Parse ICMP header */
    icmp = &ip[ip_header_len];
    icmp_len = (uint16_t)(ip_total_len - ip_header_len);
    icmp_type = icmp[0];

    /* Only handle Echo Request (type 8) */
    if (icmp_type != ECM_ICMP_ECHO_REQUEST) {
        return 0;
    }

    /* Build ICMP Echo Reply */
    memset(reply, 0, sizeof(reply));
    off = 0;

    /* Ethernet header - swap src/dst MAC */
    memcpy(&reply[off], &frame[6], 6);  /* dst = original src */
    off += 6;
    memcpy(&reply[off], &frame[0], 6);  /* src = original dst */
    off += 6;
    reply[off++] = 0x08;
    reply[off++] = 0x00;  /* EtherType = IPv4 */

    /* IPv4 header */
    ip_start = off;
    memcpy(&reply[off], ip, ip_header_len);  /* Copy IP header */
    /* Swap src/dst IP */
    memcpy(&reply[off + 12], &ip[16], 4);  /* src = original dst IP */
    memcpy(&reply[off + 16], &ip[12], 4);  /* dst = original src IP */
    reply[off + 9] = ECM_IPV4_PROTO_ICMP;  /* protocol = ICMP */
    reply[off + 10] = 0;  /* checksum placeholder */
    reply[off + 11] = 0;
    off += ip_header_len;

    /* ICMP header */
    icmp_start = off;
    memcpy(&reply[off], icmp, icmp_len);  /* Copy ICMP data */
    reply[off] = ECM_ICMP_ECHO_REPLY;  /* type = Echo Reply (0) */
    reply[off + 2] = 0;  /* checksum placeholder */
    reply[off + 3] = 0;
    off += icmp_len;

    /* Calculate ICMP checksum */
    sum = 0;
    for (uint16_t i = 0; i < icmp_len; i += 2) {
        if (i + 1 < icmp_len) {
            sum += (uint16_t)(reply[icmp_start + i] << 8) | reply[icmp_start + i + 1];
        } else {
            sum += (uint16_t)reply[icmp_start + i] << 8;
        }
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    put_be16(&reply[icmp_start + 2], chk);

    /* Update IP total length */
    uint16_t ip_total = (uint16_t)(off - ip_start);
    put_be16(&reply[ip_start + 2], ip_total);

    /* Calculate IPv4 checksum */
    sum = 0;
    for (uint16_t i = 0; i < ip_header_len; i += 2) {
        sum += (uint16_t)(reply[ip_start + i] << 8) | reply[ip_start + i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    put_be16(&reply[ip_start + 10], chk);

    USB_DEBUG("Target ICMP Echo Reply queued, len=%d\r\n", off);
    /* Never flush g_host_to_target here (see handle_icmp_packet). */
    queue_push(&g_host_to_target, reply, off);
    return 1;
}

/* Target-side DHCP handler: respond to DHCP Discover/Request from Target PC
   so it auto-configures with IP 192.168.11.2 */
static uint8_t handle_target_dhcp_packet(const uint8_t *frame, uint16_t frame_len)
{
    uint16_t eth_offset;
    uint16_t eth_type;
    const uint8_t *ip;
    const uint8_t *udp;
    uint16_t ip_total_len;
    uint16_t ip_header_len;
    uint16_t udp_len;
    uint8_t dhcp_msg_type;
    uint8_t requested_ip[4];
    uint8_t has_requested_ip = 0;
    static RAM_LANE_ECM uint8_t reply[ECM_DHCP_REPLY_MAX];  /* 342 bytes used (14+20+8+300) */
    uint16_t off;
    uint16_t ip_start;
    uint16_t udp_start;
    uint16_t dhcp_off;
    uint16_t udp_payload_len;
    uint32_t sum;
    uint16_t chk;

    /* Step 4: Verify DHCP request parsing */
    USB_DEBUG("Target DHCP handler entered, frame_len=%d\r\n", frame_len);

    if (frame == NULL || frame_len < ECM_ETH_HEADER_LEN) {
        USB_DEBUG("Target DHCP: frame too short\r\n");
        return 0;
    }

    /* Parse Ethernet header */
    eth_offset = ECM_ETH_HEADER_LEN;
    eth_type = get_be16(&frame[12]);
    while ((eth_type == ECM_ETH_TYPE_VLAN || eth_type == ECM_ETH_TYPE_QINQ) &&
           frame_len >= (uint16_t)(eth_offset + 4u)) {
        eth_type = get_be16(&frame[eth_offset + 2u]);
        eth_offset = (uint16_t)(eth_offset + 4u);
    }

    USB_DEBUG("  EthType: 0x%04X\r\n", eth_type);

    if (eth_type != ECM_ETH_TYPE_IPV4 ||
        frame_len < (uint16_t)(eth_offset + ECM_IPV4_MIN_HEADER_LEN)) {
        USB_DEBUG("Target DHCP: not IPv4, type=0x%04X\r\n", eth_type);
        return 0;
    }

    /* Parse IPv4 header */
    ip = &frame[eth_offset];
    if ((ip[0] >> 4) != 4u) {
        USB_DEBUG("Target DHCP: not IPv4 (version=%d)\r\n", ip[0] >> 4);
        return 0;
    }

    ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < ECM_IPV4_MIN_HEADER_LEN) {
        USB_DEBUG("Target DHCP: IP header IHL too small, ihl=%d\r\n", ip_header_len);
        return 0;
    }
    if (frame_len < (uint16_t)(eth_offset + ip_header_len)) {
        USB_DEBUG("Target DHCP: frame truncated for IP header\r\n");
        return 0;
    }

    ip_total_len = get_be16(&ip[2]);
    if (ip_total_len < (uint16_t)(ip_header_len + 8u) ||
        frame_len < (uint16_t)(eth_offset + ip_total_len)) {
        USB_DEBUG("Target DHCP: IP total len invalid\r\n");
        return 0;
    }

    /* Check if UDP */
    if (ip[9] != ECM_IPV4_PROTO_UDP) {
        USB_DEBUG("Target DHCP: not UDP (proto=%d)\r\n", ip[9]);
        return 0;
    }

    USB_DEBUG("  IP proto: %d (UDP)\r\n", ip[9]);

    /* Parse UDP header */
    udp = &ip[ip_header_len];
    udp_len = get_be16(&udp[4]);
    if (udp_len < 8u || udp_len > (uint16_t)(ip_total_len - ip_header_len)) {
        USB_DEBUG("Target DHCP: UDP len invalid\r\n");
        return 0;
    }

    /* Check if destination port is 67 (DHCP server) */
    uint16_t dst_port = get_be16(&udp[2]);
    USB_DEBUG("  UDP dst port: %d\r\n", dst_port);

    if (dst_port != ECM_DHCP_SERVER_PORT) {
        USB_DEBUG("Target DHCP: dst port=%d (not 67)\r\n", dst_port);
        return 0;
    }

    /* Parse DHCP message */
    const uint8_t *dhcp = &udp[8];

    /* No MAC filtering for target side - accept any client */

    if (udp_len < 8u + 240u) {  /* min DHCP: 8 UDP + 240 DHCP */
        USB_DEBUG("Target DHCP: payload too short\r\n");
        return 0;
    }

    /* Check magic cookie */
    uint32_t cookie = ((uint32_t)dhcp[236] << 24) | ((uint32_t)dhcp[237] << 16) |
                      ((uint32_t)dhcp[238] << 8) | dhcp[239];
    if (cookie != ECM_DHCP_MAGIC_COOKIE) {
        USB_DEBUG("Target DHCP: bad cookie=0x%08X\r\n", cookie);
        return 0;
    }

    /* Parse DHCP options to find message type and requested IP */
    uint16_t opt_off = 240;
    dhcp_msg_type = 0;
    while (opt_off < udp_len - 8u) {
        uint8_t opt_code = dhcp[opt_off];
        if (opt_code == ECM_DHCP_OPT_END) {
            break;
        }
        if (opt_off + 1 >= udp_len - 8u) {
            break;
        }
        uint8_t opt_len = dhcp[opt_off + 1];
        if (opt_off + 2 + opt_len > udp_len - 8u) {
            break;
        }

        if (opt_code == ECM_DHCP_OPT_MSG_TYPE && opt_len == 1) {
            dhcp_msg_type = dhcp[opt_off + 2];
        } else if (opt_code == ECM_DHCP_OPT_REQUESTED_IP && opt_len == 4) {
            memcpy(requested_ip, &dhcp[opt_off + 2], 4);
            has_requested_ip = 1;
        }

        opt_off = (uint16_t)(opt_off + 2 + opt_len);
    }

    if (dhcp_msg_type != ECM_DHCP_DISCOVER && dhcp_msg_type != ECM_DHCP_REQUEST) {
        USB_DEBUG("Target DHCP: unknown msg type=%d\r\n", dhcp_msg_type);
        return 0;
    }
    /* Counts DISCOVER/REQUEST actually received from the target PC: this is
     * the evidence that its ECM netdev came back and re-ran DHCP. */
    g_target_dhcp_count++;

    USB_DEBUG("  DHCP msg type: %d (%s)\r\n", dhcp_msg_type,
              dhcp_msg_type == ECM_DHCP_DISCOVER ? "Discover" : "Request");

    /* Log xid for debugging */
    uint32_t xid = ((uint32_t)dhcp[4] << 24) | ((uint32_t)dhcp[5] << 16) |
                   ((uint32_t)dhcp[6] << 8) | dhcp[7];
    USB_DEBUG("Target DHCP type=%d xid=0x%08lX\r\n", dhcp_msg_type, (unsigned long)xid);

    /* Step 5: Verify DHCP response construction */
    USB_DEBUG("Building DHCP response:\r\n");
    USB_DEBUG("  yiaddr: %d.%d.%d.%d\r\n",
              ecm_target_host_ip[0], ecm_target_host_ip[1],
              ecm_target_host_ip[2], ecm_target_host_ip[3]);
    USB_DEBUG("  dst IP: %s\r\n",
              dhcp_msg_type == ECM_DHCP_DISCOVER ? "255.255.255.255 (broadcast)" :
              "192.168.11.2 (unicast)");

    /* Build DHCP response (ACK) */
    memset(reply, 0, sizeof(reply));
    off = 0;

    /* RFC 2131 4.1 addressing, same rules as the host-side handler. */
    uint8_t ciaddr[4];
    uint8_t broadcast_reply;
    uint8_t nak = 0;
    memcpy(ciaddr, &dhcp[12], 4);

    /* A REQUEST that names an address outside the current target scope belongs
       to a lease from the previous IP configuration. NAK it so the client
       drops that lease and restarts DHCP in the new scope immediately. */
    if (dhcp_msg_type == ECM_DHCP_REQUEST) {
        const uint8_t *wanted = has_requested_ip ? requested_ip : ciaddr;
        if (memcmp(wanted, ecm_target_host_ip, 4) != 0) {
            nak = 1;
        }
    }

    broadcast_reply = (dhcp_msg_type == ECM_DHCP_DISCOVER) || nak ||
                      ((get_be16(&dhcp[10]) & 0x8000u) != 0);

    if (broadcast_reply) {
        memset(&reply[off], 0xFF, 6);  /* dst = broadcast for OFFER/NAK */
    } else {
        memcpy(&reply[off], &frame[6], 6);  /* dst = original src for ACK */
    }
    off += 6;
    memcpy(&reply[off], ECM_TARGET_DEV_MAC, 6); /* src = firmware target device MAC */
    off += 6;
    reply[off++] = 0x08;
    reply[off++] = 0x00;  /* EtherType = IPv4 */

    /* IPv4 header (20 bytes) */
    ip_start = off;
    memset(&reply[off], 0, 20);
    reply[off + 0] = 0x45;  /* version=4, IHL=5 */
    reply[off + 1] = 0x00;  /* DSCP */
    reply[off + 4] = 0x00;  /* identification */
    reply[off + 5] = 0x01;
    reply[off + 6] = 0x40;  /* DF */
    reply[off + 7] = 0x00;  /* fragment offset */
    reply[off + 8] = 64;    /* TTL */
    reply[off + 9] = ECM_IPV4_PROTO_UDP;  /* protocol = UDP */
    /* src IP = firmware target device IP */
    memcpy(&reply[off + 12], ecm_target_dev_ip, 4);
    /* dst IP = ciaddr when renewing, offered IP when selecting, broadcast
       when the client asked for it. */
    if (broadcast_reply) {
        memset(&reply[off + 16], 0xFF, 4);  /* broadcast */
    } else if ((ciaddr[0] | ciaddr[1] | ciaddr[2] | ciaddr[3]) != 0) {
        memcpy(&reply[off + 16], ciaddr, 4);
    } else {
        memcpy(&reply[off + 16], ecm_target_host_ip, 4);
    }
    off += 20;

    /* UDP header (8 bytes) */
    udp_start = off;
    put_be16(&reply[off + 0], ECM_DHCP_SERVER_PORT);  /* src port */
    put_be16(&reply[off + 2], ECM_DHCP_CLIENT_PORT);  /* dst port */
    /* UDP length and checksum filled later */
    off += 8;

    /* DHCP packet */
    dhcp_off = off;
    reply[off++] = 0x02;  /* op = BOOTREPLY */
    reply[off++] = 0x01;  /* htype = Ethernet */
    reply[off++] = 0x06;  /* hlen = 6 */
    reply[off++] = 0x00;  /* hops */
    /* xid (copy from request) */
    memcpy(&reply[off], &dhcp[4], 4);
    off += 4;
    /* secs (2 bytes) */
    memset(&reply[off], 0, 2);
    off += 2;
    /* flags (2 bytes) - copy from request (preserves broadcast flag) */
    memcpy(&reply[off], &dhcp[10], 2);
    off += 2;
    /* ciaddr (4 bytes) */
    memset(&reply[off], 0, 4);
    off += 4;
    /* yiaddr (4 bytes) - IP offered to client (zero in a NAK) */
    if (!nak) {
        memcpy(&reply[off], ecm_target_host_ip, 4);
    }
    off += 4;
    /* siaddr (4 bytes) - server IP */
    memcpy(&reply[off], ecm_target_dev_ip, 4);
    off += 4;
    /* giaddr (4 bytes) */
    memset(&reply[off], 0, 4);
    off += 4;
    /* chaddr (copy from request) */
    memcpy(&reply[off], &dhcp[28], 16);
    off += 16;
    /* sname (64 bytes) */
    memset(&reply[off], 0, 64);
    off += 64;
    /* file (128 bytes) */
    memset(&reply[off], 0, 128);
    off += 128;
    /* magic cookie */
    reply[off++] = 0x63;
    reply[off++] = 0x82;
    reply[off++] = 0x53;
    reply[off++] = 0x63;

    /* DHCP options */
    /* Message type: OFFER for DISCOVER, ACK for REQUEST, NAK when the client
       asked for an address from the previous configuration (RFC 2131 4.3.2) */
    {
        uint8_t reply_type = nak ? ECM_DHCP_NAK :
                             (dhcp_msg_type == ECM_DHCP_DISCOVER)
                                 ? ECM_DHCP_OFFER : ECM_DHCP_ACK;
        reply[off++] = ECM_DHCP_OPT_MSG_TYPE;  // Option 53: DHCP Message Type
        reply[off++] = 0x01;
        reply[off++] = reply_type;
    }

    /* Server identifier */
    reply[off++] = ECM_DHCP_OPT_SERVER_ID;
    reply[off++] = 0x04;
    memcpy(&reply[off], ecm_target_dev_ip, 4);
    off += 4;

    /* A NAK carries no lease parameters. */
    if (!nak) {
        /* Lease time: 1 hour */
        reply[off++] = ECM_DHCP_OPT_LEASE_TIME;
        reply[off++] = 0x04;
        reply[off++] = 0x00;
        reply[off++] = 0x00;
        reply[off++] = 0x0E;
        reply[off++] = 0x10;  /* 3600 seconds */

        /* Subnet mask */
        reply[off++] = ECM_DHCP_OPT_SUBNET;
        reply[off++] = 0x04;
        memcpy(&reply[off], ecm_subnet_mask, 4);
        off += 4;

        /* DNS server - use public DNS to avoid OS trying to use firmware as DNS */
        reply[off++] = ECM_DHCP_OPT_DNS;
        reply[off++] = 0x04;
        uint8_t public_dns[4] = { 8, 8, 8, 8 };  /* Google DNS */
        memcpy(&reply[off], public_dns, 4);
        off += 4;
    }

    /* Router (default gateway) - intentionally omitted to avoid interfering
       with the target's other network interfaces. For a point-to-point
       USB Ethernet link, no default gateway is needed. */

    /* End option */
    reply[off++] = ECM_DHCP_OPT_END;

    /* Pad DHCP message to minimum 300 bytes (RFC 2131 requirement) */
    /* dhcp_off is the offset where DHCP message starts (after Ethernet+IP+UDP headers) */
    while ((off - dhcp_off) < 300) {
        reply[off++] = 0x00;
    }

    /* Fill UDP length */
    udp_payload_len = (uint16_t)(off - udp_start);
    put_be16(&reply[udp_start + 4], udp_payload_len);

    /* Calculate UDP checksum */
    sum = 0;
    /* Pseudo-header */
    sum += (uint16_t)(reply[ip_start + 12] << 8) | reply[ip_start + 13];
    sum += (uint16_t)(reply[ip_start + 14] << 8) | reply[ip_start + 15];
    sum += (uint16_t)(reply[ip_start + 16] << 8) | reply[ip_start + 17];
    sum += (uint16_t)(reply[ip_start + 18] << 8) | reply[ip_start + 19];
    sum += ECM_IPV4_PROTO_UDP;
    sum += udp_payload_len;
    /* UDP header + data */
    for (uint16_t i = 0; i < udp_payload_len; i += 2) {
        uint16_t idx = udp_start + i;
        if (idx >= sizeof(reply)) break;
        if (i + 1 < udp_payload_len && idx + 1 < sizeof(reply)) {
            sum += (uint16_t)(reply[idx] << 8) | reply[idx + 1];
        } else {
            sum += (uint16_t)reply[idx] << 8;
        }
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    if (chk == 0) chk = 0xFFFF;
    put_be16(&reply[udp_start + 6], chk);

    /* Fill IPv4 total length */
    uint16_t ip_total = (uint16_t)(off - ip_start);
    reply[ip_start + 2] = (ip_total >> 8) & 0xFF;
    reply[ip_start + 3] = ip_total & 0xFF;

    /* Calculate IPv4 checksum */
    sum = 0;
    for (int i = 0; i < 20; i += 2) {
        sum += (uint16_t)(reply[ip_start + i] << 8) | reply[ip_start + i + 1];
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    chk = (~sum) & 0xFFFF;
    reply[ip_start + 10] = (chk >> 8) & 0xFF;
    reply[ip_start + 11] = chk & 0xFF;

    /* Step 6: Verify response sending */
    USB_DEBUG("DHCP response ready, len=%d\r\n", off);
    USB_DEBUG("  Response type: %s\r\n",
              nak ? "NAK" :
              (dhcp_msg_type == ECM_DHCP_DISCOVER) ? "OFFER" : "ACK");
    USB_DEBUG("  Server ID: %d.%d.%d.%d\r\n",
              ecm_target_dev_ip[0], ecm_target_dev_ip[1],
              ecm_target_dev_ip[2], ecm_target_dev_ip[3]);

    /* Never flush g_host_to_target here (see handle_icmp_packet). */
    uint8_t push_result = queue_push(&g_host_to_target, reply, off);
    USB_DEBUG("  Queue push: %s\r\n", push_result ? "OK" : "FAIL");
    if (nak) {
        g_target_dhcp_nak_count++;
    }

    return 1;
}
#endif


static uint8_t tcp_payload_from_ipv4_frame(const uint8_t *frame,
                                           uint16_t frame_len,
                                           const uint8_t **payload,
                                           uint16_t *payload_len)
{
    uint16_t eth_offset;
    uint16_t eth_type;
    const uint8_t *ip;
    const uint8_t *tcp;
    uint16_t ip_total_len;
    uint16_t ip_header_len;
    uint16_t tcp_segment_len;
    uint16_t tcp_header_len;
    uint16_t fragment;

    if (frame == 0 || payload == 0 || payload_len == 0 || frame_len < ECM_ETH_HEADER_LEN) {
        return 0;
    }

    eth_offset = ECM_ETH_HEADER_LEN;
    eth_type = get_be16(&frame[12]);
    while ((eth_type == ECM_ETH_TYPE_VLAN || eth_type == ECM_ETH_TYPE_QINQ) &&
           frame_len >= (uint16_t)(eth_offset + 4u)) {
        eth_type = get_be16(&frame[eth_offset + 2u]);
        eth_offset = (uint16_t)(eth_offset + 4u);
    }

    if (eth_type != ECM_ETH_TYPE_IPV4 ||
        frame_len < (uint16_t)(eth_offset + ECM_IPV4_MIN_HEADER_LEN)) {
        return 0;
    }

    ip = &frame[eth_offset];
    if ((ip[0] >> 4) != 4u) {
        return 0;
    }

    ip_header_len = (uint16_t)((ip[0] & 0x0Fu) * 4u);
    if (ip_header_len < ECM_IPV4_MIN_HEADER_LEN ||
        frame_len < (uint16_t)(eth_offset + ip_header_len)) {
        return 0;
    }

    ip_total_len = get_be16(&ip[2]);
    if (ip_total_len < (uint16_t)(ip_header_len + ECM_TCP_MIN_HEADER_LEN) ||
        frame_len < (uint16_t)(eth_offset + ip_total_len)) {
        return 0;
    }

    fragment = get_be16(&ip[6]);
    if ((fragment & 0x3FFFu) != 0u || ip[9] != ECM_IPV4_PROTO_TCP) {
        return 0;
    }

    tcp = &ip[ip_header_len];
    tcp_segment_len = (uint16_t)(ip_total_len - ip_header_len);
    tcp_header_len = (uint16_t)((tcp[12] >> 4) * 4u);
    if (tcp_header_len < ECM_TCP_MIN_HEADER_LEN || tcp_header_len > tcp_segment_len) {
        return 0;
    }

    *payload = &tcp[tcp_header_len];
    *payload_len = (uint16_t)(tcp_segment_len - tcp_header_len);
    return (*payload_len > 0u) ? 1u : 0u;
}

static uint8_t queue_push(ECM_FrameQueue_t *queue, const uint8_t *data, uint16_t len);

static uint8_t handle_host_control_frame(const uint8_t *frame, uint16_t frame_len)
{
    const uint8_t *payload;
    uint16_t payload_len;

    /* Log every frame's src MAC and ethertype for debugging */
    if (frame_len >= 14) {
        USB_DEBUG("HCF: src=%02x:%02x:%02x:%02x:%02x:%02x etype=0x%04X len=%d\r\n",
                  frame[6], frame[7], frame[8], frame[9], frame[10], frame[11],
                  get_be16(&frame[12]), frame_len);
    }

    /* Diagnostic: only set mode 9 if we haven't reached a deeper diagnostic yet */
    if (g_dhcp_led_mode == 0) {
        g_dhcp_led_mode = 9;  /* Fast blink = host control frame entered */
    }

    /* Check EtherType first to route to correct handler */
    if (frame_len < 14) {
        return 0;
    }
    uint16_t eth_type = get_be16(&frame[12]);

    /* Handle DHCP requests FIRST - before ARP, since DHCP is needed for IP config */
    if (eth_type == 0x0800) {  /* IPv4 */
        if (handle_dhcp_packet(frame, frame_len)) {
            return 1;  /* DHCP response queued, done */
        }
        /* Handle ICMP Echo Request (ping) */
        if (handle_icmp_packet(frame, frame_len)) {
            return 1;  /* ICMP reply queued, done */
        }
    }

    /* Handle ARP requests - the Mac needs to resolve our MAC address */
    if (handle_arp_frame(frame, frame_len)) {
        return 1;  /* ARP reply queued, done */
    }

    /* If ARP request is for target PC IP (target_host_ip), forward to target side */
    if (eth_type == 0x0806 && frame_len >= 42) {
        uint16_t arp_op = (uint16_t)(frame[20] << 8) | frame[21];
        if (arp_op == 1) {  /* ARP request */
            uint8_t target_ip[4];
            memcpy(target_ip, &frame[38], 4);

            /* Only forward ARP for target_host_ip (target PC), not target_dev_ip (device itself) */
            if (target_ip[0] == ecm_target_host_ip[0] && target_ip[1] == ecm_target_host_ip[1] &&
                target_ip[2] == ecm_target_host_ip[2] && target_ip[3] == ecm_target_host_ip[3]) {
                USB_DEBUG("ARP req for target PC IP %d.%d.%d.%d, forwarding\r\n",
                          target_ip[0], target_ip[1], target_ip[2], target_ip[3]);
                /* Forward to target side */
                queue_push(&g_host_to_target, frame, frame_len);
                return 1;
            }
        }
    }

    /* First, check if this frame is a TCP response for an active BLE-Eth tunnel.
       The Mac's TCP stack may respond (e.g. SYN+ACK) to frames injected by
       BLE-Eth, and these need to be routed back through the tunnel. */
    if (BLE_Eth_HandleTargetFrame(frame, frame_len) && g_ble_tx_event_cb) {
        g_ble_tx_event_cb();
        /* Don't drop the frame — let it also go to the Mac's queue below */
    }

    if (!tcp_payload_from_ipv4_frame(frame, frame_len, &payload, &payload_len)) {
        return 0;
    }
    if (!ch9329_payload_valid(payload, payload_len)) {
        return 0;
    }

    /* Set flag to indicate we're processing CH9329 commands via ECM bridge.
     * This prevents CH9329_RxBuffer_Add from pushing responses to the USB queue,
     * since we'll handle them here by wrapping in Ethernet frames. */
    USB_DEBUG("HCF: CH9329 frame valid, payload_len=%d\r\n", payload_len);
    USB_DEBUG("HCF: First 8 bytes: %02X %02X %02X %02X %02X %02X %02X %02X\r\n",
              payload[0], payload[1], payload[2], payload[3],
              payload[4], payload[5], payload[6], payload[7]);
    g_ecm_ch9329_resp_len = 0;
    g_ecm_bridge_processing_ch9329 = 1;
    CH9329_RxBuffer_Add((uint8_t *)payload, payload_len);
    g_ecm_bridge_processing_ch9329 = 0;

    /* Take the response captured synchronously by CH9329_SendResponse and
     * wrap it in Ethernet/IPv4/TCP so it comes back to the host through
     * the ECM bridge's bulk IN endpoint. Do not touch resp_queue here: in
     * ACM+ECM / ECM-only modes that queue can hold unrelated (boot-time or
     * USB-ACM-bound) responses and a FIFO pop would return a stale reply. */
    Resp_Report_t resp;
    uint8_t have_resp = 0;
    if (g_ecm_ch9329_resp_len > 0) {
        uint8_t rlen = g_ecm_ch9329_resp_len;
        if (rlen > sizeof(resp.data)) {
            rlen = sizeof(resp.data);
        }
        memcpy(resp.data, g_ecm_ch9329_resp_buf, rlen);
        resp.len = rlen;
        g_ecm_ch9329_resp_len = 0;
        have_resp = 1;
    }
    if (have_resp) {
        static RAM_LANE_ECM uint8_t out_frame[ECM_CH9329_TCP_REPLY_MAX];  /* static: avoid stack overflow; 54 B headers + up to 64 B response */
        uint16_t off = 0;

        /* Ethernet header: src←dst, dst←src (reverse direction) */
        memcpy(&out_frame[off], &frame[6], 6);  /* dst = original src */
        off += 6;
        memcpy(&out_frame[off], &frame[0], 6);  /* src = original dst */
        off += 6;
        out_frame[off++] = 0x08;
        out_frame[off++] = 0x00;  /* EtherType = IPv4 */

        /* IPv4 header (20 bytes) */
        uint16_t total_ip_len = 20 + 20 + resp.len;
        memset(&out_frame[off], 0, 20);
        out_frame[off + 0] = 0x45;  /* version=4, IHL=5 */
        out_frame[off + 1] = 0x00;  /* DSCP */
        out_frame[off + 2] = (total_ip_len >> 8) & 0xFF;
        out_frame[off + 3] = total_ip_len & 0xFF;
        out_frame[off + 4] = 0x00;  /* identification */
        out_frame[off + 5] = 0x01;
        out_frame[off + 6] = 0x40;  /* DF */
        out_frame[off + 7] = 0x00;  /* fragment offset */
        out_frame[off + 8] = 64;    /* TTL */
        out_frame[off + 9] = 6;     /* protocol = TCP */
        /* src IP = original dst IP */
        memcpy(&out_frame[off + 12], &frame[0x1A], 4);
        /* dst IP = original src IP */
        memcpy(&out_frame[off + 16], &frame[0x1E], 4);

        /* IPv4 checksum */
        uint32_t ip_sum = 0;
        for (int i = 0; i < 20; i += 2) {
            ip_sum += (uint16_t)(out_frame[off + i] << 8) | out_frame[off + i + 1];
        }
        while (ip_sum >> 16) ip_sum = (ip_sum & 0xFFFF) + (ip_sum >> 16);
        uint16_t ip_chk = (~ip_sum) & 0xFFFF;
        out_frame[off + 10] = (ip_chk >> 8) & 0xFF;
        out_frame[off + 11] = ip_chk & 0xFF;
        off += 20;

        /* TCP header (20 bytes) */
        memset(&out_frame[off], 0, 20);
        /* src port = original dst port, dst port = original src port */
        memcpy(&out_frame[off + 0], &frame[0x22], 2);
        memcpy(&out_frame[off + 2], &frame[0x20], 2);
        out_frame[off + 4] = 0x00;
        out_frame[off + 5] = 0x00;
        out_frame[off + 6] = 0x00;
        out_frame[off + 7] = 0x01;  /* seq */
        out_frame[off + 8] = 0x00;
        out_frame[off + 9] = 0x00;
        out_frame[off + 10] = 0x00;
        out_frame[off + 11] = 0x00;  /* ack */
        out_frame[off + 12] = 0x50;  /* data offset = 5 (20 bytes) */
        out_frame[off + 13] = 0x02;  /* flags = SYN */
        out_frame[off + 14] = 0xFF;
        out_frame[off + 15] = 0xFF;  /* window */
        off += 20;

        /* TCP payload (CH9329 response) */
        memcpy(&out_frame[off], resp.data, resp.len);
        off += resp.len;

        /* Push to target→host queue so it comes back to the host */
        queue_push(&g_target_to_host, out_frame, off);
    }

    return 1;
}

static uint8_t queue_push(ECM_FrameQueue_t *queue, const uint8_t *data, uint16_t len)
{
    uint32_t irq;

    if (len == 0) {
        return 1;
    }
    if (len > ECM_BRIDGE_MTU_FRAME_SIZE) {
        return 0;
    }

    irq = ecm_irq_save();
    if (queue->count >= queue->depth) {
        /* Never flush queued frames to make room: that used to drop two
         * frames and bump the generation (aborting the in-flight frame).
         * With RX backpressure the queue is only full when the consumer
         * cannot keep up; drop just the new frame and report it. */
        queue->overflow++;
        ecm_irq_restore(irq);
        return 0;
    }

    memcpy(queue->frames[queue->wr].data, data, len);
    queue->frames[queue->wr].len = len;
    queue->wr++;
    if (queue->wr >= queue->depth) {
        queue->wr = 0;
    }
    queue->count++;
    ecm_irq_restore(irq);

    if (queue == &g_target_to_host && len >= 14) {
        USB_DEBUG("Q(T2H): wr=%d len=%d cnt=%d etype=0x%04X\r\n",
                  queue->wr, len, queue->count, get_be16(&data[12]));
    } else {
        USB_DEBUG("Q: wr=%d len=%d cnt=%d\r\n", queue->wr, len, queue->count);
    }
    return 1;
}

static void queue_clear(ECM_FrameQueue_t *queue)
{
    uint32_t irq = ecm_irq_save();
    queue->rd = 0;
    queue->wr = 0;
    queue->count = 0;
    queue->in_flight = 0;
    queue->gen++;
    queue->overflow = 0;
    ecm_irq_restore(irq);
}

static void rx_frame_clear(ECM_RxFrame_t *frame)
{
    frame->len = 0;
    frame->expected_len = 0;
    frame->drop = 0;
    frame->overflow = 0;
}

static uint16_t queue_generation(ECM_FrameQueue_t *queue)
{
    uint32_t irq = ecm_irq_save();
    uint16_t gen = queue->gen;
    ecm_irq_restore(irq);
    return gen;
}

/* Copy the next transport chunk (or the ZLP marker) of the head frame into
 * chunk->data while holding the queue lock, and mark the head as in flight.
 * Returns 0 when the queue is empty. */
static uint8_t queue_tx_load(ECM_FrameQueue_t *queue, uint16_t offset,
                             uint8_t zlp_pending, uint16_t max_chunk,
                             ECM_TxChunk_t *chunk)
{
    uint32_t irq = ecm_irq_save();
    uint8_t ok = 0;

    chunk->len = 0;
    chunk->frame_len = 0;
    chunk->zlp = 0;
    chunk->head = 0;
    chunk->gen = queue->gen;

    if (queue->count > 0) {
        const ECM_Frame_t *frame = &queue->frames[queue->rd];

        if (zlp_pending) {
            chunk->zlp = 1;
            chunk->frame_len = frame->len;
            chunk->head = frame;
            queue->in_flight = 1;
            ok = 1;
        }
        else if (offset < frame->len) {
            uint16_t len = (uint16_t)(frame->len - offset);
            /* Never hand the controller a packet larger than the endpoint's
             * wMaxPacketSize: a 64-byte write on the Target ECM's 32-byte
             * EP7 is sent as one oversized packet, xHCI reports babble
             * (-EOVERFLOW) and disables the port ("disabled by hub (EMI?)").
             * Size the chunk to the transport that will carry it. */
            if (len > max_chunk) {
                len = max_chunk;
            }
            if (len > sizeof(chunk->data)) {
                len = sizeof(chunk->data);
            }
            memcpy(chunk->data, &frame->data[offset], len);
            chunk->len = len;
            chunk->frame_len = frame->len;
            chunk->head = frame;
            queue->in_flight = 1;
            ok = 1;
        }
    }

    ecm_irq_restore(irq);
    return ok;
}

/* Pop the head frame if it is still the one that was copied out. A queue_clear
 * in between (session reset) changes the generation and the frame is dropped
 * without touching the new queue contents. */
static uint8_t queue_tx_complete(ECM_FrameQueue_t *queue, const ECM_TxChunk_t *chunk)
{
    uint32_t irq = ecm_irq_save();
    uint8_t popped = 0;

    if (queue->count > 0 &&
        queue->gen == chunk->gen &&
        chunk->head == &queue->frames[queue->rd]) {
        queue->rd++;
        if (queue->rd >= queue->depth) {
            queue->rd = 0;
        }
        queue->count--;
        popped = 1;
    }
    queue->in_flight = 0;
    ecm_irq_restore(irq);
    return popped;
}

static uint16_t eth_frame_length(const uint8_t *data, uint16_t accumulated)
{
    /* Once we have at least 14 bytes (Ethernet header), extract the total
       frame length. */
    if (accumulated < 14) {
        return 0;
    }
    uint16_t ether = get_be16(&data[12]);
    if (ether == 0x0806) {
        /* ARP over Ethernet: fixed 28-byte payload + 14-byte header = 42 */
        return 42;
    }
    if (ether == 0x0800 && accumulated >= 18) {
        /* IPv4: Total Length is at offset 16 (2 bytes into IPv4 header,
           which is 16 bytes into the Ethernet frame).
           Total Ethernet frame = 14 + IPv4 total length. */
        uint16_t ipv4_total = get_be16(&data[16]);
        return (uint16_t)(14 + ipv4_total);
    }
    if (ether == 0x86DD && accumulated >= 20) {
        /* IPv6 payload length is at bytes 4..5 of the IPv6 header. */
        uint16_t ipv6_payload = get_be16(&data[18]);
        return (uint16_t)(14 + 40 + ipv6_payload);
    }
    if (ether < 0x0600) {
        /* IEEE 802.3 length field = payload length after 14-byte header */
        return (uint16_t)(14 + ether);
    }
    /* Unknown EtherType — can't determine length from header */
    return 0;
}

static void rx_frame_append(ECM_RxFrame_t *frame,
                            ECM_FrameQueue_t *queue,  /* NULL = drop if handler returns 0 */
                            const uint8_t *data,
                            uint16_t len,
                            uint16_t max_packet,
                            ECM_FrameHandler_t frame_handler)
{
    /* Append the chunk first (if not dropping) so we can parse headers. */
    if (!frame->drop && len > 0) {
        if ((uint32_t)frame->len + len <= ECM_BRIDGE_MTU_FRAME_SIZE) {
            memcpy(&frame->data[frame->len], data, len);
            frame->len = (uint16_t)(frame->len + len);
        }
        else {
            frame->drop = 1;
            frame->overflow++;
        }
    }

    /* Try to determine expected frame length from accumulated Ethernet data.
       This lets us handle fragmented USB transfers (e.g., 16+16+10 byte
       chunks for a 42-byte ARP frame) instead of incorrectly treating each
       short chunk as a complete frame. */
    if (frame->expected_len == 0 && !frame->drop && frame->len > 0) {
        uint16_t elen = eth_frame_length(frame->data, frame->len);
        if (elen > 0) {
            frame->expected_len = elen;
        }
    }

    uint8_t end_of_frame = 0;
    if (frame->expected_len > 0) {
        /* We know the exact frame length from Ethernet/protocol header */
        if (frame->len >= frame->expected_len) {
            end_of_frame = 1;
        }
    } else {
        /* Fallback: short-packet detection. Only fire if we either have
           enough data to have parsed headers (>= 18 bytes for IPv4) or the
           packet is too small to contain a valid Ethernet header (< 14).
           This prevents prematurely firing on fragmented EtherType frames
           where the first chunk is < max_packet but more data follows. */
        if (len < max_packet) {
            if (frame->len < 14) {
                /* Tiny fragment — treat as end of frame (likely an error) */
                end_of_frame = 1;
            } else {
                /* We have >= 14 bytes accumulated. Check if this is a known
                   EtherType where we should wait for more data. */
                uint16_t ether = get_be16(&frame->data[12]);
                if (ether == 0x0800 && frame->len < 18) {
                    /* IPv4 but not enough for Total Length field yet */
                    end_of_frame = 0;
                } else if (ether >= 0x0600 && ether != 0x0806) {
                    end_of_frame = 1;
                } else {
                    end_of_frame = 1;
                }
            }
        }
    }

    if (end_of_frame) {
        if (!frame->drop && frame->len > 0) {
            if (frame_handler == 0 || !frame_handler(frame->data, frame->len)) {
                if (queue != NULL) {
                    (void)queue_push(queue, frame->data, frame->len);
                }
            }
        }
        frame->len = 0;
        frame->drop = 0;
        frame->expected_len = 0;
    }
}

static void put_u16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    data[2] = (uint8_t)(value >> 16);
    data[3] = (uint8_t)(value >> 24);
}

static uint8_t make_notification(uint8_t state, uint8_t interface, uint8_t *packet)
{
    packet[0] = 0xA1;

    if (state == ECM_NOTIFY_DOWN) {
        /* Link down notification (NETWORK_CONNECTION = 0) */
        packet[1] = 0x00;
        put_u16(&packet[2], 0);  /* value = 0 (disconnected) */
        put_u16(&packet[4], interface);
        put_u16(&packet[6], 0);
        return 8;
    }

    if (state == ECM_NOTIFY_UP || state == ECM_NOTIFY_BEACON) {
        /* Link up notification (NETWORK_CONNECTION = 1) */
        packet[1] = 0x00;
        put_u16(&packet[2], 1);  /* value = 1 (connected) */
        put_u16(&packet[4], interface);
        put_u16(&packet[6], 0);
        return 8;
    }

    if (state == ECM_NOTIFY_SPEED) {
        /* Connection speed change notification */
        packet[1] = 0x2A;
        put_u16(&packet[2], 0);
        put_u16(&packet[4], interface);
        put_u16(&packet[6], 8);
        put_u32(&packet[8], ECM_BRIDGE_LINK_SPEED_BPS);
        put_u32(&packet[12], ECM_BRIDGE_LINK_SPEED_BPS);
        return 16;
    }

    return 0;
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
/* Mode 5 (Target UAC + Target ECM): UAC owns EP5 IN / EP6 OUT and IF4-IF6, so
 * the Target ECM notification moves to EP6 IN (idle IN direction of EP6) and
 * the control interface to IF7.  All other Target-ECM modes keep EP5 + IF4. */
static uint8_t ecm_target_notify_endp(void)
{
    return (uint8_t)((USB_ModeConfig_ActiveModeHasTargetUac() &&
                      USB_ModeConfig_ActiveModeHasTargetCdcEcm()) ? DEF_UEP6 : DEF_UEP5);
}

static uint8_t ecm_target_comm_if(void)
{
    uint8_t if_num = ECM_BRIDGE_TARGET_COMM_IF;
    if (USB_ModeConfig_ActiveModeHasTargetCdcAcm()) {
        if_num = (uint8_t)(if_num + 2u);
    }
    if (USB_ModeConfig_ActiveModeHasTargetUac()) {
        if_num = (uint8_t)(if_num + 3u);
    }
    return if_num;
}

static void poll_target_notification(void)
{
    uint8_t packet[16];
    uint8_t len;
    uint8_t notify_ep;
    uint32_t now = systick_ms;

    if (g_target_notify_state == 0) {
        return;
    }

    if ((int32_t)(now - g_target_notify_hold_until_ms) < 0) {
        return;
    }

    notify_ep = ecm_target_notify_endp();

    USB_DEBUG("ECM: notif state=%d busy=%d\r\n",
              g_target_notify_state, USBFS_Endp_Busy[notify_ep]);

    if (USBFS_Endp_Busy[notify_ep] != 0) {
        return;
    }

    len = make_notification(g_target_notify_state, ecm_target_comm_if(), packet);
    if (len > 0 && USBFS_Endp_DataUp(notify_ep, packet, len, DEF_UEP_CPY_LOAD) == READY) {
        USB_DEBUG("ECM: notif sent state=%d len=%d\r\n", g_target_notify_state, len);
        g_target_notify_tx_count++;
        if (g_target_notify_state == ECM_NOTIFY_DOWN) {
            /* Hold link down so the target PC notices the carrier loss. */
            g_target_notify_state = ECM_NOTIFY_UP;
            g_target_notify_hold_until_ms = now + ECM_LINK_DOWN_HOLD_MS;
        } else if (g_target_notify_state == ECM_NOTIFY_UP) {
            g_target_notify_state = ECM_NOTIFY_SPEED;
        } else {
            /* Speed change done, or already beaconing: hold link-up only. A host
             * that is not polling keeps exactly one packet latched in the
             * endpoint, and that packet has to be the one asserting carrier. */
            g_target_notify_state = ECM_NOTIFY_BEACON;
            g_target_notify_hold_until_ms = now + ECM_LINK_UP_BEACON_MS;
        }
    }
    else {
        USB_DEBUG("ECM: notif FAILED to send\r\n");
    }
}

/* The link-state sequence is armed once at target init, which races the host's
 * ECM driver: it only starts polling the notification endpoint after
 * SET_INTERFACE(alt=1), so it can miss the "connected" edge and park the link
 * down for good. Re-arming on data-interface activation guarantees the host
 * observes an up transition. */
void ECM_Bridge_Target_RearmLinkNotify(void)
{
    /* Arm on link-up, not link-down: the host has just opened the interface,
     * and if a "down" is latched in the endpoint buffer and nothing follows it
     * up, a Linux host keeps the interface at NO-CARRIER. */
    g_target_notify_state = ECM_NOTIFY_UP;
    g_target_notify_hold_until_ms = 0;
}
#endif

static void poll_host_notification(void)
{
    uint8_t packet[16];
    uint8_t len;

    if (g_host_notify_state == 0 || ecm_usbd_int_busy() != 0) {
        return;
    }

    uint32_t now = systick_ms;

    /* Keep NETWORK_CONNECTION=0 asserted long enough for the host to drop the
       interface and restart DHCP before the link-up notification is sent. */
    if ((int32_t)(now - g_host_notify_hold_until_ms) < 0) {
        return;
    }

    /* Enforce minimum 50ms delay between consecutive notifications so the
       host has time to process each one before the next arrives. */
    if (now - g_host_notify_last_send_ms < 50) {
        return;
    }

    len = make_notification(g_host_notify_state, ECM_BRIDGE_HOST_COMM_IF, packet);
    if (len > 0 && USBD_ENDPx_DataUp(ecm_usbd_int_endp(), packet, len) == USB_SUCCESS) {
        g_host_notify_last_send_ms = now;
        if (g_host_notify_state == 1) {
            g_host_notify_state = 2;
            g_host_notify_hold_until_ms = now + ECM_LINK_DOWN_HOLD_MS;
        } else if (g_host_notify_state >= 3) {
            g_host_notify_state = 0;
            /* Link is back up: refresh the host's neighbour entry for the new IP. */
            g_host_garp_sent = 0;
        } else {
            g_host_notify_state++;
        }
    }
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
static void poll_target_tx(void)
{
    ECM_TxChunk_t chunk;

    /* When the CDC ECM data interface first becomes active on Target side
       (Target PC sent SET_INTERFACE on USBFS side), queue a gratuitous ARP
       so the Target PC's ARP cache gets populated immediately. */
    if (g_target_ecm_data_if_active && !g_target_garp_sent) {
        USB_DEBUG("Target ECM: IF active, queuing GARP\r\n");
        uint8_t garp[42];
        memset(garp, 0xFF, 6);
        memcpy(&garp[6], ECM_TARGET_DEV_MAC, 6);
        garp[12] = 0x08; garp[13] = 0x06;
        garp[14] = 0x00; garp[15] = 0x01;
        garp[16] = 0x08; garp[17] = 0x00;
        garp[18] = 6;  garp[19] = 4;
        garp[20] = 0x00; garp[21] = 0x02;
        memcpy(&garp[22], ECM_TARGET_DEV_MAC, 6);
        memcpy(&garp[28], ecm_target_dev_ip, 4);
        memcpy(&garp[32], ECM_TARGET_DEV_MAC, 6);
        memcpy(&garp[38], ecm_target_dev_ip, 4);
        queue_push(&g_host_to_target, garp, sizeof(garp));
        g_target_garp_sent = 1;
    }

    /* Only attempt TX after the Target has activated the CDC ECM data interface
       via SET_INTERFACE(IF5, alt=1). Without this, USBD_ENDPx_DataUp returns
       SUCCESS but the endpoint never responds to host IN tokens. */
    if (!g_target_ecm_data_if_active) {
        return;
    }

    /* A partial frame offset belongs to the queue generation it was started
     * in. If the queue was cleared in between, restart at the new head. */
    if ((g_target_tx_offset != 0 || g_target_zlp_pending) &&
        queue_generation(g_target_tx_cur) != g_target_tx_gen) {
        g_target_tx_offset = 0;
        g_target_zlp_pending = 0;
    }

    /* Target ECM lives on the USBFS controller (EP7), regardless of which
     * controller compiled this file for. */
    if (USBFS_Endp_Busy[DEF_UEP7] != 0) {
        return;
    }

    /* Finish a frame already in flight on its own queue; at a frame boundary
     * serve the priority queue first. BLE-Eth tunnel frames must not wait
     * behind the bulk Host->Target stream, whose queue is kept nearly full
     * by host backpressure while an echo runs. */
    if (g_target_tx_offset == 0 && !g_target_zlp_pending) {
        if (g_prio_to_target.count > 0) {
            g_target_tx_cur = &g_prio_to_target;
        } else {
            g_target_tx_cur = &g_host_to_target;
        }
    }

    if (!queue_tx_load(g_target_tx_cur, g_target_tx_offset,
                       g_target_zlp_pending, ECM_BRIDGE_USBFS_MPS, &chunk)) {
        g_target_tx_offset = 0;
        g_target_zlp_pending = 0;
        return;
    }
    g_target_tx_gen = chunk.gen;

    if (chunk.zlp) {
        if (USBFS_Endp_DataUp(DEF_UEP7, chunk.data, 0, DEF_UEP_CPY_LOAD) == READY) {
            g_target_zlp_pending = 0;
            g_target_tx_offset = 0;
            queue_tx_complete(g_target_tx_cur, &chunk);
        }
        return;
    }

    if (USBFS_Endp_DataUp(DEF_UEP7, chunk.data, chunk.len, DEF_UEP_CPY_LOAD) == READY) {
        g_target_tx_offset = (uint16_t)(g_target_tx_offset + chunk.len);
        if (g_target_tx_offset >= chunk.frame_len) {
            if (chunk.len == ECM_BRIDGE_USBFS_MPS) {
                g_target_zlp_pending = 1;
            }
            else {
                g_target_tx_offset = 0;
                queue_tx_complete(g_target_tx_cur, &chunk);
            }
        }
    }
}
#endif

static void poll_host_tx(void)
{
    ECM_TxChunk_t chunk;

    /* When the CDC ECM data interface first becomes active (Mac sent
       SET_INTERFACE on USBD side), queue a gratuitous ARP so the Mac's
       ARP cache gets populated immediately. */
    if (g_host_ecm_data_if_active && !g_host_garp_sent) {
        USB_DEBUG("ECM: IF active, queuing GARP\r\n");
        uint8_t garp[42];
        memset(garp, 0xFF, 6);
        memcpy(&garp[6], ECM_DEV_MAC, 6);
        garp[12] = 0x08; garp[13] = 0x06;
        garp[14] = 0x00; garp[15] = 0x01;
        garp[16] = 0x08; garp[17] = 0x00;
        garp[18] = 6;  garp[19] = 4;
        garp[20] = 0x00; garp[21] = 0x02;
        memcpy(&garp[22], ECM_DEV_MAC, 6);
        memcpy(&garp[28], ecm_dev_ip, 4);
        memcpy(&garp[32], ECM_DEV_MAC, 6);
        memcpy(&garp[38], ecm_dev_ip, 4);
        queue_push(&g_target_to_host, garp, sizeof(garp));
        g_host_garp_sent = 1;
        g_ecm_tx_state = 1;
    }

    /* Only attempt TX after the Mac has activated the CDC ECM data interface
       via SET_INTERFACE(IF1, alt=1). Without this, USBD_ENDPx_DataUp returns
       SUCCESS but the endpoint never responds to host IN tokens. */
    if (!g_host_ecm_data_if_active) {
        return;
    }

    if ((g_host_tx_offset != 0 || g_host_zlp_pending) &&
        queue_generation(&g_target_to_host) != g_host_tx_gen) {
        g_host_tx_offset = 0;
        g_host_zlp_pending = 0;
    }

    if (ecm_usbd_bulk_in_busy() != 0) {
        g_ecm_tx_state = 3;
        return;
    }

    if (!queue_tx_load(&g_target_to_host, g_host_tx_offset,
                       g_host_zlp_pending, ecm_usbd_packet_size(), &chunk)) {
        g_host_tx_offset = 0;
        g_host_zlp_pending = 0;
        return;
    }
    g_host_tx_gen = chunk.gen;

    static uint8_t tx_count = 0;
    if ((++tx_count & 0x0F) == 0) {
        USB_DEBUG("ECM TX len=%d busy=%d if_active=%d\r\n", chunk.frame_len,
                   ecm_usbd_bulk_in_busy(), g_host_ecm_data_if_active);
    }

    if (chunk.zlp) {
        g_ecm_tx_state = 2;
        if (USBD_ENDPx_DataUp(ecm_usbd_bulk_in_endp(), chunk.data, 0) == USB_SUCCESS) {
            g_ecm_tx_count++;
            g_host_zlp_pending = 0;
            g_host_tx_offset = 0;
            queue_tx_complete(&g_target_to_host, &chunk);
        }
        else {
            g_ecm_tx_state = 4;  /* DataUp failed */
        }
        return;
    }

    if (USBD_ENDPx_DataUp(ecm_usbd_bulk_in_endp(), chunk.data, chunk.len) == USB_SUCCESS) {
        g_ecm_tx_count++;
        g_ecm_tx_state = 2;  /* success */
        g_host_tx_offset = (uint16_t)(g_host_tx_offset + chunk.len);
        if (g_host_tx_offset >= chunk.frame_len) {
            if (chunk.len == ecm_usbd_packet_size()) {
                g_host_zlp_pending = 1;
            }
            else {
                g_host_tx_offset = 0;
                queue_tx_complete(&g_target_to_host, &chunk);
            }
        }
    }
}

/* Queue a USBLIB detach/attach cycle so the host re-enumerates and rebuilds
 * its ECM interface state. No-op when the active mode has no host-side ECM. */
static void schedule_host_reenum(void)
{
    if (g_host_reenum_state != 0) {
        return;  /* already scheduled or in progress */
    }
    if (!USB_ModeConfig_ActiveModeHasHostCdcEcm()) {
        return;
    }
    g_host_reenum_state = 1;
    g_host_reenum_at_ms = systick_ms + ECM_HOST_REENUM_DELAY_MS;
    USB_DEBUG("Host ECM: re-enumeration scheduled\r\n");
}

static void poll_host_reenum(void)
{
    if (g_host_reenum_state == 0) {
        return;
    }
    if ((int32_t)(systick_ms - g_host_reenum_at_ms) < 0) {
        return;
    }

    if (g_host_reenum_state == 1) {
        /* Drop the D+ pull-up: the host sees a disconnect, like a replug. */
        USB_DEBUG("Host ECM: re-enumerating (detach)\r\n");
        USB_Port_Set(DISABLE, DISABLE);
        g_host_reenum_at_ms = systick_ms + ECM_HOST_REENUM_LOW_MS;
        g_host_reenum_state = 2;
    }
    else {
        USB_DEBUG("Host ECM: re-enumerating (attach)\r\n");
        USB_Port_Set(ENABLE, ENABLE);
        g_host_reenum_state = 0;
    }
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
/* Queue a USBFS detach/attach cycle so the target PC re-enumerates its ECM
 * function. No-op when the active mode has no target-side ECM. */
static void schedule_target_reenum(void)
{
    if (g_target_reenum_state != 0) {
        return;  /* already scheduled or in progress */
    }
    if (!USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        return;
    }
    /* Every BLE-Eth tunnel rides the target-side ECM link and sources from
     * ecm_dev_ip, so a target address change invalidates all of them. Close
     * now (the interface is still up, so the RSTs can drain) and tell the BLE
     * host to reconnect. */
    BLE_Eth_ResetAllTunnels(BLE_ETH_STATUS_NO_ROUTE);
    if (g_ble_tx_event_cb != 0) {
        g_ble_tx_event_cb();
    }
    g_target_reenum_state = 1;
    g_target_reenum_at_ms = systick_ms + ECM_TARGET_REENUM_DELAY_MS;
    USB_DEBUG("Target ECM: re-enumeration scheduled\r\n");
}

static void poll_target_reenum(void)
{
    if (g_target_reenum_state == 0) {
        return;
    }
    if ((int32_t)(systick_ms - g_target_reenum_at_ms) < 0) {
        return;
    }

    if (g_target_reenum_state == 1) {
        USB_DEBUG("Target ECM: re-enumerating (detach)\r\n");
        g_target_ecm_data_if_active = 0;
        /* DEV_PU_EN=0 removes the internal D+ pull-up. BASE_CTRL is cleared
         * again explicitly because the SIE is still held in reset by
         * USBFS_Device_Init(DISABLE) on some library versions. */
        USBFS_Device_Init(DISABLE);
        USBFSD->BASE_CTRL = 0;
        g_target_reenum_count++;
        g_target_reenum_at_ms = systick_ms + ECM_TARGET_REENUM_LOW_MS;
        g_target_reenum_state = 2;
    }
    else {
        USB_DEBUG("Target ECM: re-enumerating (attach)\r\n");
        /* Sample D+ at the end of the low window (PORT_EN is still set here,
         * so UD_DP_PIN reports the physical line). It must read 0: a high
         * level means the target host never saw a disconnect. */
        g_target_detach_dp_level = (USBFSD->UDEV_CTRL & USBFS_UD_DP_PIN) ? 1u : 0u;

        /* Frames queued for the old session carry stale addressing. */
        queue_clear(&g_host_to_target);
        queue_clear(&g_prio_to_target);
        g_target_tx_cur = &g_host_to_target;
        rx_frame_clear(&g_target_rx_frame);
        g_target_tx_offset = 0;
        g_target_zlp_pending = 0;
        g_target_garp_sent = 0;
        /* Play the link-state sequence even if the host skips the bus reset. */
        g_target_notify_state = 1;
        g_target_notify_hold_until_ms = 0;
        /* Fresh endpoints + D+ pull-up; blocks ~100 ms for power stability,
         * then the target host enumerates and runs DHCP again. */
        USBFS_Device_Init(ENABLE);
        g_target_reenum_state = 0;
    }
}
#endif

static void bridge_load_ip_config(void)
{
    /* Load network configuration from ECM_IPConfig module (populated by
       ECM_IPConfig_Init) into the bridge's local copies. */
    ECM_IPConfig_GetHostIP(ecm_host_ip);
    ECM_IPConfig_GetDevIP(ecm_dev_ip);
    ECM_IPConfig_GetSubnetMask(ecm_subnet_mask);
    ECM_IPConfig_GetTargetHostIP(ecm_target_host_ip);
    ECM_IPConfig_GetTargetDevIP(ecm_target_dev_ip);
}

void ECM_Bridge_HostLinkReset(void)
{
    /* Called from USBD SET_INTERFACE(IF3) when the host changes the Host ECM
     * data interface alt setting.  The endpoint status writes cancel any
     * armed-but-uncompleted EP6 transfer without a completion interrupt, so
     * drop the staging state and partial frame; resetting the GARP flag makes
     * the next alt=1 activation announce the link again. */
    g_host_tx_offset = 0;
    g_host_zlp_pending = 0;
    g_host_garp_sent = 0;
    rx_frame_clear(&g_host_rx_frame);
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    g_host_ep6_rx_held = 0;
#endif
}

void ECM_Bridge_Init(void)
{
    bridge_load_ip_config();

    /* Step 1: Verify compilation configuration */
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    USB_DEBUG("Target CDC ECM: ENABLED\r\n");
#else
    USB_DEBUG("Target CDC ECM: DISABLED\r\n");
#endif

    /* Called from USBD_Reset, i.e. the Mac-facing controller has just
       (re-)enumerated. Only host-side session state may be reset here: the
       target-facing USBFS controller keeps running across a host-only soft
       re-enumeration and would otherwise lose its interface activation. */
    queue_clear(&g_target_to_host);
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    /* BLE-Eth tunnel frames share this queue. While a tunnel is active the
     * Mac-facing re-enumeration does not touch the target path, so flushing
     * here would silently drop bytes whose TCP sequence was already advanced.
     * Without an active tunnel the contents are stale bridge frames. */
    if (!BLE_Eth_HasActiveTunnel() && !BLE_Eth_HasActiveOrPendingConnection()) {
        queue_clear(&g_host_to_target);
        queue_clear(&g_prio_to_target);
        g_target_tx_cur = &g_host_to_target;
        g_target_tx_offset = 0;
        g_target_zlp_pending = 0;
    }
#endif
    rx_frame_clear(&g_host_rx_frame);
    g_host_tx_offset = 0;
    g_host_zlp_pending = 0;
    g_host_notify_state = 1;
    g_host_garp_sent = 0;
    g_host_ecm_data_if_active = 0;
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
    g_host_ep6_rx_held = 0;
#endif

    USB_DEBUG("ECM init done\r\n");
    USB_DEBUG("Network config:\r\n");
    USB_DEBUG("  Host IP: %d.%d.%d.%d\r\n", ecm_host_ip[0], ecm_host_ip[1], ecm_host_ip[2], ecm_host_ip[3]);
    USB_DEBUG("  Dev IP: %d.%d.%d.%d\r\n", ecm_dev_ip[0], ecm_dev_ip[1], ecm_dev_ip[2], ecm_dev_ip[3]);
    USB_DEBUG("  Target Host IP: %d.%d.%d.%d\r\n", ecm_target_host_ip[0], ecm_target_host_ip[1], ecm_target_host_ip[2], ecm_target_host_ip[3]);
    USB_DEBUG("  Target Dev IP: %d.%d.%d.%d\r\n", ecm_target_dev_ip[0], ecm_target_dev_ip[1], ecm_target_dev_ip[2], ecm_target_dev_ip[3]);
    USB_DEBUG("Target device MAC: %02x:%02x:%02x:%02x:%02x:%02x\r\n",
              ECM_TARGET_DEV_MAC[0], ECM_TARGET_DEV_MAC[1], ECM_TARGET_DEV_MAC[2],
              ECM_TARGET_DEV_MAC[3], ECM_TARGET_DEV_MAC[4], ECM_TARGET_DEV_MAC[5]);
}

void ECM_Bridge_InitTarget(void)
{
    /* Called from the USBFS bus-reset ISR, i.e. the target-facing controller
       has just (re-)enumerated. Mirrors ECM_Bridge_Init but deliberately
       leaves host-side session state (interface activation, notifications)
       untouched — a target-only soft re-enumeration must not disturb the
       Mac-facing ECM link, whose host will never re-send SET_INTERFACE. */
    bridge_load_ip_config();

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    queue_clear(&g_host_to_target);
    queue_clear(&g_prio_to_target);
    g_target_tx_cur = &g_host_to_target;
    /* Frames for the Mac were produced by the old target session; reset the
       matching transport offsets along with the queue. */
    queue_clear(&g_target_to_host);
    g_host_tx_offset = 0;
    g_host_zlp_pending = 0;
    rx_frame_clear(&g_target_rx_frame);
    g_target_tx_offset = 0;
    g_target_zlp_pending = 0;
    g_target_notify_state = 1;
    g_target_notify_hold_until_ms = 0;
    g_target_garp_sent = 0;
    g_target_ecm_data_if_active = 0;
    /* Reaching this function means the target host reset the USBFS bus, i.e.
     * it really did re-enumerate after the last detach. */
    g_target_bus_reset_count++;

    /* Only configure USBFS EP7 if the active mode actually uses
       target-side CDC ECM. With runtime profiles, the compiled code
       exists but the descriptor may not advertise these endpoints. */
    if (USB_ModeConfig_ActiveModeHasTargetCdcEcm()) {
        /* Force enable EP7 TX and RX at the hardware level (bidirectional EP7) */
        USBFSD_UEP_MOD(3) |= USBFS_UEP7_TX_EN | USBFS_UEP7_RX_EN;

        /* Configure EP7 RX to ACK so we can receive data from Target PC
           without SET_INTERFACE. Without this, EP7 RX stays in NAK state and
           Target PC's bulk OUT (ARP requests etc.) is silently dropped. */
        USBFSD->UEP7_RX_CTRL = USBFS_UEP_R_RES_ACK;
#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_TARGET_UAC
        {
            extern volatile uint8_t g_target_ep7_rx_held;
            g_target_ep7_rx_held = 0;
        }
#endif
    }

    USB_DEBUG("ECM target init done: %d.%d.%d.%d / %d.%d.%d.%d\r\n",
              ecm_target_host_ip[0], ecm_target_host_ip[1],
              ecm_target_host_ip[2], ecm_target_host_ip[3],
              ecm_target_dev_ip[0], ecm_target_dev_ip[1],
              ecm_target_dev_ip[2], ecm_target_dev_ip[3]);
#endif
}

void ECM_Bridge_UpdateIPConfig(void)
{
    uint8_t old_host_ip[4];
    uint8_t old_dev_ip[4];
    uint8_t old_subnet[4];
    uint8_t host_side_changed;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    uint8_t old_target_host_ip[4];
    uint8_t old_target_dev_ip[4];
    uint8_t target_side_changed;
#endif

    /* Update bridge layer IP variables from ECM_IPConfig module's RAM cache.
       This function is called after IP configuration is modified to make
       the changes take effect immediately without requiring USB reconnection. */

    memcpy(old_host_ip, ecm_host_ip, 4);
    memcpy(old_dev_ip, ecm_dev_ip, 4);
    memcpy(old_subnet, ecm_subnet_mask, 4);
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    memcpy(old_target_host_ip, ecm_target_host_ip, 4);
    memcpy(old_target_dev_ip, ecm_target_dev_ip, 4);
#endif

    /* Load network configuration from ECM_IPConfig module */
    ECM_IPConfig_GetHostIP(ecm_host_ip);
    ECM_IPConfig_GetDevIP(ecm_dev_ip);
    ECM_IPConfig_GetSubnetMask(ecm_subnet_mask);
    ECM_IPConfig_GetTargetHostIP(ecm_target_host_ip);
    ECM_IPConfig_GetTargetDevIP(ecm_target_dev_ip);

    host_side_changed = (memcmp(old_host_ip, ecm_host_ip, 4) != 0) ||
                        (memcmp(old_dev_ip, ecm_dev_ip, 4) != 0) ||
                        (memcmp(old_subnet, ecm_subnet_mask, 4) != 0);

    USB_DEBUG("ECM IP config updated:\r\n");
    USB_DEBUG("  Host IP: %d.%d.%d.%d\r\n", ecm_host_ip[0], ecm_host_ip[1], ecm_host_ip[2], ecm_host_ip[3]);
    USB_DEBUG("  Dev IP: %d.%d.%d.%d\r\n", ecm_dev_ip[0], ecm_dev_ip[1], ecm_dev_ip[2], ecm_dev_ip[3]);

    /* Step 1: let poll_host_tx() emit the GARP for the new dev IP. It builds
       the frame on the host-facing queue (g_target_to_host); pushing it here
       by hand used to send it out toward the target PC instead of the Mac. */
    g_host_garp_sent = 0;

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    /* Step 2: On macOS/Windows a carrier bounce alone does not clear the cached
       interface state, so re-enumerate the target-facing USBFS controller when
       the target addresses changed. The target PC then re-runs DHCP against the
       new scope. This drops Target HID for the length of the disconnect. */
    target_side_changed = (memcmp(old_target_host_ip, ecm_target_host_ip, 4) != 0) ||
                          (memcmp(old_target_dev_ip, ecm_target_dev_ip, 4) != 0);
    if (target_side_changed) {
        schedule_target_reenum();
        if (g_target_reenum_state == 0) {
            /* Mode without target ECM to re-enumerate — bounce the link. */
            USB_DEBUG("Triggering target link state change (down → up)...\r\n");
            g_target_notify_hold_until_ms = 0;
            g_target_notify_state = 1;
        }
    }
#endif

    /* Step 3: On macOS a carrier bounce alone is not enough for the host side —
       the old interface/neighbour state survives it and the new address stays
       unreachable until the device is replugged. Re-enumerate the Mac-facing
       USB controller instead; when the mode has no host ECM, keep the plain
       carrier bounce as the fallback. */
    if (host_side_changed) {
        schedule_host_reenum();
        if (g_host_reenum_state == 0) {
            USB_DEBUG("Triggering host link state change (down → up)...\r\n");
            g_host_notify_hold_until_ms = 0;
            g_host_notify_state = 1;
        }
    }
}

uint8_t ECM_Bridge_SendRawFrame(const uint8_t *data, uint16_t len)
{
    /* Queue raw Ethernet frame for the target PC (bypassing the CH9329
       protocol handler). Used by BLE-Eth tunnel frame injection. Goes to the
       priority queue so ECM bulk traffic cannot delay or drop it. */
    USB_DEBUG("ECM send: len=%d\r\n", len);
    if (len > 0 && len <= 54) {
        USB_DEBUG("  First 16: ");
        for (int i = 0; i < 16 && i < len; i++) {
            USB_DEBUG("%02x ", data[i]);
        }
        USB_DEBUG("\r\n");
    }
    uint8_t ok = queue_push(&g_prio_to_target, data, len);
    USB_DEBUG("  q: %s\r\n", ok ? "OK" : "FAIL");
    return ok;
}

void ECM_Bridge_HostRxDone(const uint8_t *data, uint16_t len)
{
    /* Host is sending data - interface is active (bypasses missed SET_INTERFACE) */
    if (!g_host_ecm_data_if_active) {
        /* First activation after reconnect — flush stale frames from previous
           cycle (e.g. queued DHCP replies that were never consumed). */
        queue_clear(&g_target_to_host);
        g_host_garp_sent = 0;
    }
    g_host_ecm_data_if_active = 1;

    /* LED: blink ON briefly when data arrives via EP6 */
    if (len > 0) g_ecm_led_override = 1;
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    rx_frame_append(&g_host_rx_frame, &g_host_to_target, data, len,
                    ecm_usbd_packet_size(), handle_host_control_frame);
#else
    rx_frame_append(&g_host_rx_frame, NULL, data, len,
                    ecm_usbd_packet_size(), handle_host_control_frame);
#endif
}

#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
void ECM_Bridge_TargetRxDone(const uint8_t *data, uint16_t len)
{
    /* Step 2: Verify data reception */
    USB_DEBUG("Target RX: len=%d\r\n", len);
    if (len >= 14) {
        USB_DEBUG("  Dst MAC: %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                  data[0], data[1], data[2], data[3], data[4], data[5]);
        USB_DEBUG("  Src MAC: %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                  data[6], data[7], data[8], data[9], data[10], data[11]);
        USB_DEBUG("  EthType: 0x%02x%02x\r\n", data[12], data[13]);
    }

    /* Target is sending data - interface is active (bypasses missed SET_INTERFACE) */
    g_target_ecm_data_if_active = 1;

    rx_frame_append(&g_target_rx_frame, &g_target_to_host, data, len,
                    ECM_BRIDGE_USBFS_MPS, handle_target_frame);
}

static uint8_t handle_target_frame(const uint8_t *frame, uint16_t frame_len)
{
    /* Step 3: Verify DHCP processing function */
    USB_DEBUG("Target frame: len=%d\r\n", frame_len);

    /* Handle DHCP requests from Target PC first (DHCP before ARP) */
    if (handle_target_dhcp_packet(frame, frame_len)) {
        USB_DEBUG("DHCP response queued\r\n");
        return 1;  /* DHCP reply queued, don't queue original */
    }

    /* Handle ICMP Echo Request (ping) from Target PC */
    if (handle_target_icmp_packet(frame, frame_len)) {
        return 1;  /* ICMP reply queued, don't queue original */
    }

    /* Handle ARP requests from Target PC */
    if (handle_target_arp_frame(frame, frame_len)) {
        return 1;  /* ARP reply queued, don't queue original */
    }

    /* Handle ARP replies from Target PC - forward to host side */
    if (frame_len >= 28) {
        uint16_t eth_type = (uint16_t)(frame[12] << 8) | frame[13];
        if (eth_type == 0x0806) {  /* ARP */
            uint16_t arp_op = (uint16_t)(frame[20] << 8) | frame[21];
            if (arp_op == 2) {  /* ARP reply */
                USB_DEBUG("Target ARP reply, forwarding to host\r\n");
                queue_push(&g_target_to_host, frame, frame_len);
                return 1;
            }
        }
    }

    /* Try to match frame to a BLE-Eth tunnel and push TCP payload back via BLE */
    if (BLE_Eth_HandleTargetFrame(frame, frame_len) && g_ble_tx_event_cb) {
        g_ble_tx_event_cb();
    }
    /* Return 0 to forward the frame to host side (Mac) via g_target_to_host queue */
    return 0;
}
#endif

/* USB flow control -------------------------------------------------------
 * Each direction of the bridge has a single small frame queue drained at the
 * 32-byte bulk MPS.  Instead of dropping frames when the consumer cannot
 * keep up, the bulk RX endpoint is left NAKed so the host's USB stack backs
 * off (URBs wait, TCP throttles) until the queue drains.  One slot stays
 * reserved for firmware-generated frames so control replies / BLE-Eth frames
 * still get through under load. */
uint8_t ECM_Bridge_HostRxCanAccept(void)
{
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    return (g_host_to_target.count <= ECM_BRIDGE_RX_ARM_LIMIT) ? 1u : 0u;
#else
    return 1u;
#endif
}

uint8_t ECM_Bridge_TargetRxCanAccept(void)
{
    return (g_target_to_host.count <= ECM_BRIDGE_RX_ARM_LIMIT) ? 1u : 0u;
}

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
/* Called from EP6_OUT_Callback() (USBLIB ISR, host-facing bulk OUT) after the
 * received packet has been processed: re-arm EP6 OUT to accept more, or
 * leave it NAKed while the target-bound queue is full. */
void ECM_Bridge_HostRxArmOrHold(void)
{
    if (ECM_Bridge_HostRxCanAccept()) {
        g_host_ep6_rx_held = 0;
        SetEPRxCount(ENDP6, 32);
        SetEPRxValid(ENDP6);
    }
    else {
        /* The endpoint stays in ACK after an OUT completion unless the
         * firmware changes R_RES, so leaving it untouched does not hold
         * anything: the next packet would be ACKed into the same buffer.
         * Explicitly NAK until poll_host_rx_flow() re-arms it. */
        g_host_ep6_rx_held = 1;
        SetEPRxStatus(ENDP6, EP_RX_NAK);
    }
}

static void poll_host_rx_flow(void)
{
    uint32_t irq;

    if (!g_host_ep6_rx_held || !ECM_Bridge_HostRxCanAccept()) {
        return;
    }
    irq = ecm_irq_save();
    if (g_host_ep6_rx_held && ECM_Bridge_HostRxCanAccept()) {
        g_host_ep6_rx_held = 0;
        SetEPRxCount(ENDP6, 32);
        SetEPRxValid(ENDP6);
    }
    ecm_irq_restore(irq);
}
#else
#define poll_host_rx_flow() ((void)0)
#endif

void ECM_Bridge_Poll(void)
{
    poll_host_reenum();
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    poll_target_reenum();
    poll_target_notification();
#endif
    poll_host_notification();
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM
    poll_target_tx();
#endif
    poll_host_tx();
    poll_host_rx_flow();
#if USB_WORK_MODE_COMPILES_TARGET_CDC_ECM && (USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM || USB_WORK_MODE_COMPILES_TARGET_UAC)
    USBFS_ECM_RxFlowPoll();
#endif
}

#endif /* USB_WORK_MODE_COMPILES_BRIDGE_ECM */

#if USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM
extern uint8_t USBD_Endp6_Busy;

volatile uint32_t g_host_ep6_out_irq_count = 0;
volatile uint32_t g_host_ep6_rx_rearm_count = 0;
volatile uint32_t g_host_ep6_tx_recover_count = 0;

uint16_t ECM_Bridge_HostEp6RegSnapshot(void)
{
    return _GetENDPOINT(ENDP6);
}
#endif

/* Diagnostic/debug variables — always defined so other files can reference
 * them even when COMPILES_BRIDGE_ECM=0. When ECM is not compiled they stay
 * at their initial values (unused). */
volatile uint8_t g_host_ecm_data_if_active = 0;
volatile uint8_t g_target_ecm_data_if_active = 0;
volatile uint16_t g_ecm_tx_count = 0;
volatile uint8_t g_ecm_led_override = 0;
volatile uint8_t g_dhcp_led_mode = 0;
volatile uint8_t g_host_garp_sent = 0;
volatile uint8_t g_target_garp_sent = 0;
volatile uint8_t g_ecm_tx_state = 0;
volatile uint8_t g_target_detach_dp_level = 0xFF;
volatile uint8_t g_target_notify_state = 0;
volatile uint16_t g_target_notify_tx_count = 0;
volatile uint16_t g_target_reenum_count = 0;
volatile uint16_t g_target_bus_reset_count = 0;
volatile uint16_t g_target_dhcp_count = 0;
volatile uint16_t g_target_dhcp_nak_count = 0;
/* Flag indicating ECM bridge is currently processing a CH9329 command via TCP frame.
 * Set to 1 when about to call CH9329_RxBuffer_Add, cleared after response is handled.
 * Used to prevent race conditions with USB queue processing of CH9329 responses. */
volatile uint8_t g_ecm_bridge_processing_ch9329 = 0;
uint8_t g_ecm_ch9329_resp_buf[64];
uint8_t g_ecm_ch9329_resp_len = 0;