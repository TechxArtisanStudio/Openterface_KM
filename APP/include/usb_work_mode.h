#ifndef USB_WORK_MODE_H
#define USB_WORK_MODE_H

#define USB_WORK_MODE_HID_ACM         1
#define USB_WORK_MODE_HID_UAC_ACM     2
#define USB_WORK_MODE_HID_ACM_BRIDGE  3
#define USB_WORK_MODE_HID_ECM_BRIDGE  4
#define USB_WORK_MODE_HID_UAC_ECM     5
#define USB_WORK_MODE_HID_ACM_ECM     6   /* Host CDC-ACM + Host CDC-ECM combined */
#define USB_WORK_MODE_HID_ACM_ECM_BRIDGE 7 /* Host CDC-ACM + Host CDC-ECM + Target CDC-ECM */
#define USB_WORK_MODE_HID_NCM_BRIDGE    8  /* Host CDC-NCM bridge (Windows native) */
#define USB_WORK_MODE_HID_ACM_NCM_BRIDGE 9 /* Host CDC-ACM + Host CDC-NCM + Target CDC-NCM */

#ifndef USB_WORK_MODE
#define USB_WORK_MODE USB_WORK_MODE_HID_ECM_BRIDGE
#endif

#if (USB_WORK_MODE != USB_WORK_MODE_HID_ACM) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_UAC_ACM) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_ACM_BRIDGE) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_ECM_BRIDGE) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_UAC_ECM) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_ACM_ECM) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_ACM_ECM_BRIDGE) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_NCM_BRIDGE) && \
    (USB_WORK_MODE != USB_WORK_MODE_HID_ACM_NCM_BRIDGE)
#error Unsupported USB_WORK_MODE.
#endif

#ifndef USB_WORK_MODE_RUNTIME_PROFILES
#define USB_WORK_MODE_RUNTIME_PROFILES 1
#endif

#define USB_WORK_MODE_HAS_TARGET_HID       1
#define USB_WORK_MODE_HAS_TARGET_UAC       ((USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ACM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ECM))
#define USB_WORK_MODE_HAS_HOST_UAC         ((USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ACM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ECM))

/* Host-side embedded USB-MIDI (Audio MIDI-Streaming on USBLIB EP6).
 * Static mode 2 only (HID+UAC+ACM): one predicate gates the Host PMA layout,
 * EP0 packet size, EP6 init and the MIDI descriptor block, so every other
 * mode's Host stack stays byte-for-byte unchanged. */
#define USB_WORK_MODE_HOST_UAC_MIDI        ((USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ACM) && \
                                            !USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_HAS_TARGET_CDC_ACM   (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_BRIDGE)
#define USB_WORK_MODE_HAS_HOST_CDC_ACM     ((USB_WORK_MODE == USB_WORK_MODE_HID_ACM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ACM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_NCM_BRIDGE))
#define USB_WORK_MODE_HAS_TARGET_CDC_ECM   ((USB_WORK_MODE == USB_WORK_MODE_HID_ECM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE))
#define USB_WORK_MODE_HAS_HOST_CDC_ECM     ((USB_WORK_MODE == USB_WORK_MODE_HID_ECM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE))
#define USB_WORK_MODE_HAS_HOST_CDC_NCM     ((USB_WORK_MODE == USB_WORK_MODE_HID_NCM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_NCM_BRIDGE))

#define USB_WORK_MODE_BRIDGE_NONE          (USB_WORK_MODE == USB_WORK_MODE_HID_ACM)
#define USB_WORK_MODE_BRIDGE_UAC           (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ACM)
#define USB_WORK_MODE_BRIDGE_ACM           (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_BRIDGE)
#define USB_WORK_MODE_BRIDGE_ECM           ((USB_WORK_MODE == USB_WORK_MODE_HID_ECM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_UAC_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_ECM_BRIDGE))
#define USB_WORK_MODE_BRIDGE_NCM           ((USB_WORK_MODE == USB_WORK_MODE_HID_NCM_BRIDGE) || \
                                            (USB_WORK_MODE == USB_WORK_MODE_HID_ACM_NCM_BRIDGE))
/* Mode 8 only: NCM bridge with no host CDC-ACM alongside it.  It is the one
 * mode whose USBLIB endpoint layout is EP5 interrupt / EP3 OUT / EP4 IN;
 * mode 9 shares mode 7's ACM endpoint numbers and puts NCM on EP2/EP6. */
#define USB_WORK_MODE_NCM_ONLY             (USB_WORK_MODE_BRIDGE_NCM && !USB_WORK_MODE_HAS_HOST_ACM_AND_NCM)
/* BLE-Eth tunneling needs an Ethernet-capable bridge on the target link; both
 * the ECM and NCM target paths provide one. */
#define USB_WORK_MODE_BRIDGE_TUNNEL        (USB_WORK_MODE_BRIDGE_ECM || USB_WORK_MODE_BRIDGE_NCM)

#define USB_WORK_MODE_COMPILES_TARGET_UAC      (USB_WORK_MODE_HAS_TARGET_UAC || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_HOST_UAC        (USB_WORK_MODE_HAS_HOST_UAC || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_TARGET_CDC_ACM  (USB_WORK_MODE_HAS_TARGET_CDC_ACM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_HOST_CDC_ACM    (USB_WORK_MODE_HAS_HOST_CDC_ACM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_TARGET_CDC_ECM  (USB_WORK_MODE_HAS_TARGET_CDC_ECM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_HOST_CDC_ECM    (USB_WORK_MODE_HAS_HOST_CDC_ECM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_BRIDGE_UAC      (USB_WORK_MODE_BRIDGE_UAC || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_BRIDGE_ACM      (USB_WORK_MODE_BRIDGE_ACM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_BRIDGE_ECM      (USB_WORK_MODE_BRIDGE_ECM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_BRIDGE_NCM      (USB_WORK_MODE_BRIDGE_NCM || USB_WORK_MODE_RUNTIME_PROFILES)
#define USB_WORK_MODE_COMPILES_HOST_CDC_NCM    (USB_WORK_MODE_HAS_HOST_CDC_NCM || USB_WORK_MODE_RUNTIME_PROFILES)

/* Convenience: host-side has both CDC ACM and CDC ECM simultaneously */
#define USB_WORK_MODE_HAS_HOST_ACM_AND_ECM     (USB_WORK_MODE_HAS_HOST_CDC_ACM && USB_WORK_MODE_HAS_HOST_CDC_ECM)
/* Convenience: host-side has both CDC ACM and CDC NCM simultaneously (mode 9) */
#define USB_WORK_MODE_HAS_HOST_ACM_AND_NCM     (USB_WORK_MODE_HAS_HOST_CDC_ACM && USB_WORK_MODE_HAS_HOST_CDC_NCM)

/* The combined ACM+ECM endpoint/callback code must also be present in
 * runtime-profile builds, whatever single mode was used to compile them. */
#define USB_WORK_MODE_COMPILES_HOST_ACM_AND_ECM (USB_WORK_MODE_HAS_HOST_ACM_AND_ECM || USB_WORK_MODE_RUNTIME_PROFILES)

/* Static (non-runtime-profile) combined host ACM+ECM build (mode 7): the
 * USBLIB host-facing descriptor must describe exactly what the firmware
 * configures there -- ACM IF0-1 + Host ECM IF2-3 with the EP6 32-byte
 * bidirectional data pair.  Target ECM lives on the separate USBFS controller
 * and must not be advertised here. */
#define USB_WORK_MODE_STATIC_HOST_ACM_ECM      (USB_WORK_MODE_HAS_HOST_ACM_AND_ECM && !USB_WORK_MODE_RUNTIME_PROFILES)

/* Mode 9 (ACM+NCM) is static-only: its descriptors and endpoint paths are
 * compiled per mode (HAS_HOST_ACM_AND_NCM), not generated by the runtime
 * profile tables.  Runtime-profile images compile modes 1..8; build mode 9
 * with USB_WORK_MODE_RUNTIME_PROFILES=0. */
#if USB_WORK_MODE_RUNTIME_PROFILES && USB_WORK_MODE_HAS_HOST_ACM_AND_NCM
#error "USB_WORK_MODE_HID_ACM_NCM_BRIDGE (mode 9) requires USB_WORK_MODE_RUNTIME_PROFILES=0"
#endif

#endif /* USB_WORK_MODE_H */