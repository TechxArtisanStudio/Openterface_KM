#ifndef RAM_LANES_H
#define RAM_LANES_H

#include "usb_work_mode.h"

/* Shared RAM overlay for mode-exclusive buffers.
 *
 * A runtime-profile build (USB_WORK_MODE_RUNTIME_PROFILES=1) compiles every
 * USB work mode into one image, but only one mode is active per boot.  The
 * large frame buffers of each mode are therefore placed in overlay sections
 * by HAL/Link_overlay.ld instead of in .bss:
 *
 *   base                        .ram_lane_ecm
 *   base + sizeof(ecm lane)     .ram_lane_acm  \ never active together
 *   base + sizeof(ecm lane)     .ram_lane_uac  /
 *   base                        .ram_lane_ncm
 *
 * ECM coexists with the ACM bridge (mode 7) and with UAC (mode 5), so those
 * two lanes are placed after the ECM lane; the ACM bridge and UAC never run in
 * the same boot.  NCM (mode 8) never runs with any other mode's bridge, so
 * its lane starts at the base.  The region is zeroed at startup by the
 * normal _sbss.._ebss loop (Link_overlay.ld points _sbss at the lane base).
 *
 * Static per-mode builds keep the buffers in .bss unchanged; the attributes
 * expand to nothing there. */
#if USB_WORK_MODE_RUNTIME_PROFILES
#define RAM_LANE_ECM __attribute__((section(".ram_lane_ecm")))
#define RAM_LANE_ACM __attribute__((section(".ram_lane_acm")))
#define RAM_LANE_UAC __attribute__((section(".ram_lane_uac")))
#define RAM_LANE_NCM __attribute__((section(".ram_lane_ncm")))
#else
#define RAM_LANE_ECM
#define RAM_LANE_ACM
#define RAM_LANE_UAC
#define RAM_LANE_NCM
#endif

#endif /* RAM_LANES_H */
