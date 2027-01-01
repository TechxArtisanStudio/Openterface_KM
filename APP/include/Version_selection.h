#ifndef VERSION_SELECTION_H
#define VERSION_SELECTION_H

#include <stdint.h>
#include "usb_work_mode.h"

/* Values:
 * 1 = kvm go
 * 2 = mini kvm (version 1.2)
 * 3 = keymod v1.0
 */
#ifndef version
#define version 3
#endif

/* Legacy 1-byte firmware info version, reported in CH9329 GET_INFO data[3]
 * and the BLE firmware-info characteristic. This is NOT the Route I OTA
 * fw_version (that one is uint32 and derived from the release tag by
 * tools/ota_pack.py). Keep it in step with the release line: CI overrides it
 * with -DFIRMWARE_VERSION=0xNN derived from the tag (v0.0.7 -> 0x07). It is
 * one byte, so the usable range is 1..0xFE (up to v0.2.54). */
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION 0x07
#endif
/* EP3_USE_STYLUS is now controlled by the build system.
 * Use:  make ENABLE_STYLUS=1   (stylus / touchscreen mode)
 *       make                   (absolute mouse mode, default)
 * Legacy: uncommenting #define EP3_USE_STYLUS here still works for IDE builds. */
/* USB Audio Class (UAC) support is derived from USB_WORK_MODE. */
#if defined(ENABLE_UAC) && !USB_WORK_MODE_COMPILES_TARGET_UAC
#error ENABLE_UAC conflicts with the selected USB_WORK_MODE.
#endif
#if USB_WORK_MODE_COMPILES_TARGET_UAC
#define ENABLE_UAC
#endif


/* BLE support — controlled by the build system via CFLAGS -DENABLE_BLE.
 * To build without BLE (frees ~14 KB RAM: 10 KB heap + 4 KB ring buffers):
 *   make ENABLE_BLE=0
 * In MounRiver Studio: add -DENABLE_BLE to project compiler flags.
 * NOTE: Do NOT define ENABLE_BLE unconditionally here — it must be
 * controlled by the Makefile so firmware can fit in 128KB flash. */

/* BLE Name Config — enabled for all boards with BLE hardware.
 * All current products (KVM-GO, MiniKVM, KeyMod) have BLE support. */
#ifdef ENABLE_BLE
    #define ENABLE_BLE_NAME_CONFIG  1
#else
    #define ENABLE_BLE_NAME_CONFIG  0
#endif

#endif /* VERSION_SELECTION_H */
