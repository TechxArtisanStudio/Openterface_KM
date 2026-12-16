/******************************************************************************
 * File Name   : ble_uuids.h
 * Description : Shared BLE GATT UUID family for every Openterface KM BLE build.
 *
 * One 128-bit family is used by all BLE products (KVM-GO and the KeyMod
 * family). The fixed tail e3ec-4c1b-96b1-29195b8d5096 identifies "this class
 * of device"; the top 32 bits are a function slot:
 *
 *   00000001-...  primary service (replaces 0xFFF0)
 *   00000002-...  TX characteristic, notify  (replaces 0xFFF1)
 *   00000003-...  RX characteristic, write   (replaces 0xFFF2)
 *   00000004-...  DFU_CTRL  (reserved, OTA plan)
 *   00000005-...  DFU_DATA  (reserved, OTA plan)
 *
 * GATT carries UUIDs little-endian, so the byte arrays below are the reverse
 * of the textual form. Do not spell UUID literals anywhere else; the host side
 * source of truth is tools/ble_uuids.py. See
 * docs/ble-gatt-uuid-migration-plan.md.
 ******************************************************************************/

#ifndef _BLE_UUIDS_H
#define _BLE_UUIDS_H

/* Data-path 128-bit family (slot 00000001 / 00000002 / 00000003).
 * *_BYTES is the brace-less comma list: use it when embedding the UUID inside
 * another aggregate initializer (advertising data), where the braced form
 * would be parsed as a scalar initializer and silently drop 15 bytes. */
#define BLE_GATT_UUID_SERVICE_128_LE_BYTES \
    0x96, 0x50, 0x8d, 0x5b, 0x19, 0x29, 0xb1, 0x96, \
    0x1b, 0x4c, 0xec, 0xe3, 0x01, 0x00, 0x00, 0x00
#define BLE_GATT_UUID_TX_128_LE_BYTES \
    0x96, 0x50, 0x8d, 0x5b, 0x19, 0x29, 0xb1, 0x96, \
    0x1b, 0x4c, 0xec, 0xe3, 0x02, 0x00, 0x00, 0x00
#define BLE_GATT_UUID_RX_128_LE_BYTES \
    0x96, 0x50, 0x8d, 0x5b, 0x19, 0x29, 0xb1, 0x96, \
    0x1b, 0x4c, 0xec, 0xe3, 0x03, 0x00, 0x00, 0x00

#define BLE_GATT_UUID_SERVICE_128_LE { BLE_GATT_UUID_SERVICE_128_LE_BYTES }
#define BLE_GATT_UUID_TX_128_LE      { BLE_GATT_UUID_TX_128_LE_BYTES }
#define BLE_GATT_UUID_RX_128_LE      { BLE_GATT_UUID_RX_128_LE_BYTES }

/* Legacy WCH rawpass 16-bit UUIDs. Kept alongside the 128-bit service while
 * the transition window lasts (phase P1/P2 of the migration plan): existing
 * host apps and field tools keep working. Set to 0 for the final single-service
 * layout (phase P3) after every host app ships 128-bit support. */
#ifndef BLE_GATT_LEGACY_UUID_COMPAT
#define BLE_GATT_LEGACY_UUID_COMPAT   1
#endif

#define BLE_GATT_LEGACY_SERVICE_UUID  0xFFF0
#define BLE_GATT_LEGACY_TX_UUID       0xFFF1
#define BLE_GATT_LEGACY_RX_UUID       0xFFF2

#endif /* _BLE_UUIDS_H */
