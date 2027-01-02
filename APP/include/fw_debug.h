#ifndef __FW_DEBUG_H
#define __FW_DEBUG_H

/*
 * Firmware diagnostic output switch.
 *
 *   0 = shipping image (default): UART printf diagnostics, verbose NCM
 *       bridge logs, the Phase-1 ISP flash diagnostics and the matching
 *       CMD_ISP_DEBUG sub-commands are compiled out. This keeps newlib's
 *       printf engine and the debug strings out of the image.
 *   1 = development image: all diagnostics enabled (same behaviour as
 *       before this switch existed).
 *
 * Override per build:  ./build.sh --make-arg FIRMWARE_DEBUG=1 keymod-plus
 * or                   make PRODUCT=keymod-plus FIRMWARE_DEBUG=1
 */
#ifndef FIRMWARE_DEBUG
#define FIRMWARE_DEBUG 0
#endif

#endif /* __FW_DEBUG_H */
