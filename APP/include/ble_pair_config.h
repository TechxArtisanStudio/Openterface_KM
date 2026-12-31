/**
 * @file ble_pair_config.h
 * @brief BLE pairing configuration: PIN override, bond slot limit and
 *        post-pairing scan visibility
 *
 * All values live in one Flash page (0x0806A000) so a factory reset and a
 * PIN change touch a single record. Everything not stored in Flash falls back
 * to the factory defaults below, which is also what a corrupt or blank page
 * resolves to. The visibility byte occupies the record's former padding byte;
 * magic, version and CRC layout are unchanged so an older firmware can still
 * read a record written by this one (it simply ignores the extra byte).
 */

#ifndef BLE_PAIR_CONFIG_H
#define BLE_PAIR_CONFIG_H

#include <stdint.h>

/** Initial pairing code. Every unit leaves the factory with this PIN. */
#define BLE_PAIR_DEFAULT_PIN        666666u
#define BLE_PAIR_PIN_MAX            999999u

/** Bond slots: every sector the ROM can hold, by default. The unit ships with
 *  eight so that sharing never runs out of room; configurable 1..8.
 *
 *  The ceiling is the ROM's bond storage, not the connection limit:
 *  `BLE_SNV_NUM` (HAL/include/config.h) is the number of sectors the stack can
 *  hold, and the WCH header states one sector is one storable pairing. Slots
 *  beyond that count are advertised here but can never be filled. Connection
 *  slots are a separate, smaller number (`PERIPHERAL_MAX_CONNECTION`, 2): only
 *  two links exist at once, but every bonded device can come back later
 *  without pairing again, which is what makes a slot free for the next one.
 *
 *  M2: a bond created with a one-time invite code is never written to SNV, so
 *  it consumes no slot at all. Sharing therefore never eats into this budget,
 *  and eight slots mean eight permanent devices. */
#define BLE_PAIR_DEFAULT_BONDS      8u
#define BLE_PAIR_MIN_BONDS          1u
#define BLE_PAIR_MAX_BONDS          8u

/** Post-pairing scan visibility. Stored in the record's former padding byte:
 *  0 = always visible (factory default, current behaviour);
 *  1 = bonded devices only: advertising stays on so an already bonded phone
 *      reconnects, but the white list gates scan requests and connections and
 *      the device name is removed from advertising data. */
#define BLE_PAIR_VISIBILITY_ALWAYS  0u
#define BLE_PAIR_VISIBILITY_BONDED  1u

/** Dedicated 4 KB page, below the ECM IP / name / mode config pages. */
#define BLE_PAIR_FLASH_ADDR         0x0806A000u

typedef enum {
    BLE_PAIR_OK = 0,
    BLE_PAIR_ERR_PARAM,   /**< Value outside the accepted range */
    BLE_PAIR_ERR_FLASH,   /**< Erase / program / verify failed */
} BLE_PairStatus_t;

/** Load the record from Flash; falls back to defaults when invalid. */
void BLE_PairConfig_Init(void);

/** Configured bond slot limit (always 1..BLE_PAIR_MAX_BONDS). */
uint8_t BLE_PairConfig_GetMaxBonds(void);

/** PIN to hand to the bond manager: the override if set, else 666666. */
uint32_t BLE_PairConfig_GetEffectivePin(void);

/** 1 when a runtime PIN override is in effect. */
uint8_t BLE_PairConfig_HasPinOverride(void);

/** Persist a new PIN override (0..999999). */
BLE_PairStatus_t BLE_PairConfig_SetPin(uint32_t pin);

/** Persist a new bond slot limit (1..BLE_PAIR_MAX_BONDS). */
BLE_PairStatus_t BLE_PairConfig_SetMaxBonds(uint8_t max_bonds);

/** Post-pairing scan visibility: BLE_PAIR_VISIBILITY_ALWAYS or _BONDED. */
uint8_t BLE_PairConfig_GetVisibility(void);

/** Persist a new visibility mode (any other value is rejected). */
BLE_PairStatus_t BLE_PairConfig_SetVisibility(uint8_t visibility);

/** Factory reset: drop the PIN override, restore the default bond slots and
 *  make the device visible to every scanner again. */
BLE_PairStatus_t BLE_PairConfig_ResetAll(void);

#endif /* BLE_PAIR_CONFIG_H */
