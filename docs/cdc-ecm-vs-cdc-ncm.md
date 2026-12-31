# CDC-ECM vs CDC-NCM: compatibility, throughput, and runtime switching

Status: **Design** — runtime switching implemented and verified 2026-12-28
Applies to: mode 7 (`USB_WORK_MODE=hid_acm_ecm_bridge`) and mode 8
(`USB_WORK_MODE=hid_ncm_bridge`), `PRODUCT=keymod-plus`
Source tree: `5e5779e` + 2026-12-28 working tree (runtime modes 1–8)

This note answers three questions that keep coming back:

1. Which operating systems can use each class without installing a driver?
2. Which one is faster **in this firmware**?
3. Can the dongle switch between the two ECM and NCM bridges at runtime, over
   the existing command channel?

The endpoint-level detail lives in
[usb-endpoint-map-mode7.md](usb-endpoint-map-mode7.md) and
[usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md); this document compares
them and does not repeat the per-field descriptions.

---

## 1. Summary

* **NCM is the only class that satisfies the zero-install requirement on
  Windows.** Windows has never shipped a CDC-ECM class driver; NCM has had one
  (`UsbNcm.sys`) since Windows 11 / Server 2022. On Windows, ECM means an INF.
* **ECM is still the safer bet on macOS and Linux**, where both classes are
  native. ECM's frame format is one Ethernet frame per bulk transfer, with no
  container to parse.
* **Mode 7 is slower than mode 8, not faster.** Its ECM data endpoints are 32-byte
  packets on both ports, while mode 8's NCM endpoints are 64-byte. At full speed
  that halves the bus ceiling (~0.6 MB/s vs ~1.2 MB/s) before any protocol
  overhead. NCM's aggregation advantage is *not* used: this firmware emits one
  datagram per NTB.
* **Runtime 7↔8 switching now works (2026-12-28).** A single `keymod-plus`
  image built with `USB_WORK_MODE_RUNTIME_PROFILES=1` (opt-in: `build/makefile`,
  `build.sh` and `tools/build_firmware.sh` default to `0`, a static single-mode
  image) carries all eight
  modes (`capability = 0x1FE`), honours a stored mode, and re-enumerates into
  it after a `0x30` write + reboot. On the bench the runtime image was cycled
  through modes 1–8 with the expected descriptors and data paths (ACM bridge,
  ECM/NCM ping + echo, UAC 440 Hz / 880 Hz both directions, MIDI). RAM fits via
  the overlay linker script: 62,628 B of 63,488 B, 860 B headroom to stack.
  See §6 for what used to block it and how each item was fixed.

---

## 2. The two classes in one paragraph each

**CDC-ECM** (subclass `06h`) presents a control interface plus a data interface
with an alternate setting. In the active alt setting every bulk transfer carries
exactly one Ethernet frame; there is no header, no length field and no
aggregation. Link state arrives as `NETWORK_CONNECTION` /
`CONNECTION_SPEED_CHANGE` notifications on the control interface's interrupt IN
endpoint, and the only class requests are `SET_ETHERNET_PACKET_FILTER` (`0x43`)
and `GET_ETHERNET_STATISTIC` (`0x44`).

**CDC-NCM** (subclass `0Dh`) keeps the same interface shape but wraps frames in
an **NTB** — a container with an NTH16 header, a datagram pointer table (NDP16)
and 1..N Ethernet frames, all 4-byte aligned. The host negotiates limits through
class requests (`GET_NTB_PARAMETERS` `0x80` … `GET_CRC_MODE` `0x89`), and the
data interface must move to alt 1 before traffic flows. Aggregation is NCM's
whole point: many frames per transfer, fewer USB transactions, lower CPU cost at
high speed.

In this tree: mode 7 runs ECM on both ports, mode 8 runs NCM on both ports.
"Both ports" means the host-facing controller (USBLIB, 512 B PMA) and the
target-facing controller (USBFS, SRAM DMA).

---

## 3. Compatibility matrix

| Platform | CDC-ECM | CDC-NCM | Notes |
|---|---|---|---|
| Windows 11 (21H2+), Server 2022 | ✗ no class driver | ✓ in-box `UsbNcm.sys` | needs MS OS 1.0 descriptors (`MSFT100` + `WINNCM`) or an INF; verified on this project's target port |
| Windows 10 | ✗ no class driver | ⚠ undocumented | `UsbNcm.sys` may be present on late builds, but NCM is not in Microsoft's supported-class table; treat as untested |
| macOS | ✓ native | ✓ native | both bind without user action; NCM arrived later than ECM in the OS's lifetime |
| Linux | ✓ `cdc_ether` | ✓ `cdc_ncm` (2.6.35+) | both mainline; `cdc_ncm` may name the NIC `wwan0` depending on quirks |
| Android / ChromeOS | ✓ kernel | ✓ kernel | untested here |

Three consequences worth spelling out:

* **The Windows gap is structural, not historical.** Windows' network stack binds
  NICs through NDIS miniports, so Microsoft implemented its own NCM miniport
  instead of a generic CDC-ECM one. There is no ECM INF in any Windows SKU.
* **"In-box NCM" is not "bind automatically".** Without the MS OS descriptor the
  target port sits at Code 56 (`CM_PROB_NEED_CLASS_CONFIG`); with a 14-byte NCM
  functional descriptor it sits at Code 10. Both were hit and fixed on this
  project — see [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) §4.
* **The host port now binds on macOS and Linux.** Since `0bafa81` it declares
  `bInterfaceProtocol = 0x01` and a 6-byte NCM functional descriptor, so both
  class drivers attach. It still serves no MS OS descriptor, so a Windows *host*
  remains an open item rather than a supported configuration.

---

## 4. Endpoint comparison

Both modes use the same two controllers. What changes is which endpoints each
controller owns, how big they are, and what kind of container crosses them.

### 4.1 Host port — USBLIB controller (512 B PMA)

| Role | Mode 7 (ECM) | Mode 8 (NCM) |
|---|---|---|
| Control | EP0, 64 B, PMA `0x040`/`0x080` | EP0, 64 B, PMA `0x040`/`0x080` |
| Serial (CH9329) | EP1 IN 16 B `0x0C0`, EP5 OUT 64 B `0x0D0`, EP3 IN 64 B `0x110` | — no ACM in this mode |
| Link notification | EP2 IN 16 B, PMA `0x150`, IF2 | EP5 IN 16 B, PMA `0x0C0`, IF0 |
| Data OUT (host → device) | EP6 OUT 32 B, PMA `0x180`, IF3 alt 1 | EP3 OUT 64 B, PMA `0x110`, IF1 alt 1 |
| Data IN (device → host) | EP6 IN 32 B, PMA `0x1A0`, IF3 alt 1 | EP4 IN 64 B, PMA `0x150`, IF1 alt 1 |
| PMA used | `0x1C0` = 448 B | `0x190` = 400 B |
| Interfaces / descriptor | 4 IF, 154 B | 2 IF, 94 B |
| MS OS descriptors | none | none (Linux/macOS peer assumed) |

Mode 7's host port is the busier of the two: three ACM endpoints coexist with the
ECM pair, so ECM data was squeezed into 32-byte slots to stay inside the 512-byte
PMA. Mode 8 has no ACM on this controller, which is exactly why its NCM data
endpoints can be 64 bytes.

> **Note (updated 2026-12-29)**: the numbers above are the runtime descriptor,
> selected by runtime-profile builds (`USB_WORK_MODE_RUNTIME_PROFILES=1`,
> opt-in; static builds compile a single mode). The static `USBD_ConfigDescriptor` block for ACM+ECM used to
> advertise `EP6 OUT 64 B` + `EP4 IN 64 B` while `usb_prop.c` ran EP6
> bidirectionally at 32 B; that is fixed — the static block (`#if
> USB_WORK_MODE_STATIC_HOST_ACM_ECM`, i.e. `RUNTIME_PROFILES=0` mode 6/7) now
> declares EP6 OUT `0x06` / EP6 IN `0x86` at 32 B. Both static and runtime
> descriptors therefore agree with the hardware.
>
> The runtime image adds a second host PMA layout for modes with host UAC
> (2, 5): `USBD_PMA_HOST_UAC()` in `APP/USBLIB/CONFIG/usb_conf.h` selects a
> compact map (EP0 `0x30`/`0x50`, EP1 `0x70`, EP5 RX `0x80`, EP3 `0xC0`, EP4
> ISO `0x100`/`0x140`, EP2 ISO `0x180`/`0x1C0`) and `USBD_HOST_UEP0_SIZE` is
> 32 B for the whole runtime image (it is a compile-time descriptor field), so
> the runtime host port enumerates with `bMaxPacketSize0 = 32` in every mode;
> a static mode 7 build still uses 64 B. Modes 7 and 8 keep the endpoint map in
> §4.1.

### 4.2 Target port — USBFS controller (SRAM DMA, no PMA limit)

| Role | Mode 7 (ECM) | Mode 8 (NCM) |
|---|---|---|
| HID keyboard | EP1 IN, 8 B MPS, 64 B buffer, IF0 | EP1 IN, 8 B MPS, 64 B buffer, IF0 |
| HID relative mouse | EP2 IN, 8 B, IF1 | EP2 IN, 8 B, IF1 |
| HID absolute mouse | EP3 IN, 8 B, IF2 | EP3 IN, 8 B, IF2 |
| HID multimedia | EP4 IN, 8 B, IF3 | EP4 IN, 8 B, IF3 |
| Link notification | EP5 IN 16 B, `EP5_DatabufHD[128]`, IF4 | EP6 IN 16 B, `EP6_DatabufHD[64+64]`, IF4 |
| Data OUT (target → device) | EP7 OUT 32 B, buffer `+0`, IF5 alt 1 | EP5 OUT 64 B, `EP5_DatabufHD[2048]`, IF5 alt 1 |
| Data IN (device → target) | EP7 IN 32 B, buffer `+64`, IF5 alt 1 | EP7 IN 64 B, `EP7_DatabufHD[64+2048]`, IF5 alt 1 |
| Interfaces / descriptor | 6 IF, 188 B | 6 IF, 202 B |
| MS OS descriptors | none (macOS/Linux peer) | **required** for Windows (`WINNCM`, `bFirstInterface = 4`) |

Two asymmetries are easy to miss:

* **The target side is not PMA-limited in either mode**, yet mode 7 still runs
  32-byte packets. That size is inherited from the ECM bridge's host-side PMA
  budget and its 32-byte fragmentation/ZLP boundaries, and applies to the USBFS
  direction as well. Raising it to 64 B on the target side alone would be a
  cheap throughput win for mode 7 — but it is not what the code does today.
* **Mode 8 needs 2 KB windows; mode 7 needs 128 B.** ECM's buffer is sized for one
  32-byte packet pair. NCM must be able to hold a whole NTB (`NCM_NTB_MAX_SIZE` =
  2048), and EP7's TX half sits at `+64` because the endpoint is left
  bidirectional, hence `64 + 2048`.

### 4.3 Class requests and containers

| | Mode 7 (ECM) | Mode 8 (NCM) |
|---|---|---|
| Class requests | `0x43` set packet filter, `0x44` get statistic | `0x80`–`0x8A`, two different numberings per port |
| Wire format | raw Ethernet frame, 14 B header included | NTH16 12 B + NDP16 16 B + datagram(s), 4 B aligned |
| Max transfer | 1514 B frame, split across MPS-sized packets | 2048 B NTB (single datagram today) |
| ZLP | none required | required when the NTB length is a multiple of 64 |
| Alt setting | data IF alt 0 idle / alt 1 active | same, plus NTB parameter negotiation |

### 4.4 What that does to throughput

Full-speed bulk allows at most 19 packets per 1 ms frame:

| | Mode 7 | Mode 8 |
|---|---|---|
| Bulk MPS | 32 B | 64 B |
| Bus ceiling (one direction) | 19 × 32 B/ms ≈ **0.61 MB/s** | 19 × 64 B/ms ≈ **1.22 MB/s** |
| Header per frame | 0 B | 28 B (+ padding), ≈1.9 % on a 1514 B frame |
| Aggregation | none | none in practice (one datagram per NTB) |

These are bus ceilings, not measurements: no `iperf` run has been recorded for
either mode. For the traffic this bridge actually carries — DHCP, DNS, ARP,
small HTTP probes — latency dominates and neither mode is bandwidth-bound. The
32-vs-64 difference matters only for file transfer through the portal, where
mode 8 is roughly twice as fast for the same USB configuration.

---

## 5. What the firmware already has for switching

The mode-switch machinery is complete on the control plane:

| Item | Detail |
|---|---|
| Command | `CMD_USB_WORK_MODE = 0x30` |
| Sub-commands | `0x00` query, `0x01` write `(mode, flags)`, `0x02` clear record, `0x03` save-and-reboot |
| Reply | 12 bytes: `status`, `compiled`, `active`, `stored`, `status_flags`, `flags` L/H, `capability` ×4, reserved |
| Transports | CH9329 frame over host ACM or BLE; **target HID feature report `0x30`** (readable and writable) |
| Persistence | one flash page, magic + version + CRC; discarded when corrupt |
| Activation | reboot; USB descriptors are cached at enumeration and cannot change in place |

The target-side HID path is what makes a bad switch recoverable at all: if the
network disappears, the operator can still write mode 8 back through the HID
report. A network-only recovery path would brick the link.

---

## 6. What blocked 7↔8 switching — and how it was fixed

Six firmware decisions used to be compile-time. All six are resolved (2026-12-28);
the RAM limit was solved separately by the overlay lanes (see Resource math).

| # | Where | What used to block the switch | Now |
|---|---|---|---|
| 1 | `APP/usb_mode_config.c`, `mode_is_runtime_supported()` | with `USB_WORK_MODE_RUNTIME_PROFILES=0` only the compiled mode was accepted, so `USB_ModeConfig_Write(7, …)` returned `STATUS_ERR_PARAM` | with `RUNTIME_PROFILES=1` every mode 1–8 is accepted and the capability mask reports `0x1FE` |
| 2 | `APP/usb_mode_config.c`, `USB_ModeConfig_Init()` | *compiled-mode priority*: a stored mode different from `USB_WORK_MODE` was treated as stale, the record was erased and the device silently booted the compiled mode | in a runtime build the stored mode is honoured when `mode_is_runtime_supported()`; fallback to compiled mode only for invalid/unsupported records |
| 3 | `APP/USBLIB/CONFIG/usb_desc.c`, `USBD_GetActiveConfigDescriptorData()` | the `RUNTIME_PROFILES` branch had cases for ACM, ACM+ECM, ECM+UAC, ECM and UAC — but no NCM case | `USBD_RuntimeNcmConfigDescriptor` (94 B, 2 IF) is selected when `USB_ModeConfig_ActiveModeBridgeNcm()`; the static NCM block remains for `RUNTIME_PROFILES=0` |
| 4 | `APP/USBLIB/CONFIG/usb_prop.c` | ECM and NCM endpoint setup were `#if`/`#else` alternatives on the same endpoint numbers with overlapping PMA addresses | `USBD_Reset` / `SET_INTERFACE` dispatch on `USB_ModeConfig_ActiveMode*()` predicates; `usb_conf.h` gives the host UAC modes a separate compact PMA map via `USBD_PMA_HOST_UAC()` |
| 5 | `APP/USBLIB/CONFIG/usb_endp.c` | the NCM branches were guarded by `USB_WORK_MODE_COMPILES_BRIDGE_NCM`, the ECM ones by `..._BRIDGE_ECM`; with runtime profiles both compile and the callbacks did not dispatch on the active mode | callbacks and the main-loop poll dispatch check the active mode at run time (`ActiveModeBridgeNcm()` / `ActiveModeBridgeEcm()` / `BridgeNcm`) |
| 6 | `tools/build_firmware.sh`, `build.sh`, `build/makefile` | `build_firmware.sh` hardcoded `-DUSB_WORK_MODE_RUNTIME_PROFILES=0` and `build.sh` forced 0 for `*_bridge` | `USB_WORK_MODE_RUNTIME_PROFILES` defaults to 0 everywhere (`build/makefile` and both scripts, matching CI); the scripts also know modes 7/8/9 and pick `HAL/Link_overlay.ld` when 1; pass `USB_WORK_MODE_RUNTIME_PROFILES=1` for a runtime image (modes 1–8; mode 9 is static-only) |

Two additional fixes landed while validating static mode 5 and are worth noting:

* `USBD_Get_Interface_Setting()` in `APP/USBLIB/CONFIG/usb_prop.c` had no branch
  for static mode 5 (host ECM + UAC, `RUNTIME_PROFILES=0`), so
  `SET_INTERFACE(IF3/IF4, alt 1)` returned `USB_UNSUPPORT` and the UAC alt flags
  never armed; the `#elif USB_WORK_MODE_HAS_HOST_CDC_ECM && USB_WORK_MODE_HAS_HOST_UAC`
  branch accepts IF0/IF2 alt 0 and IF1/IF3/IF4 alt 0/1.
* `UAC_USBFS_EP6_RxDone()` takes the ISO OUT frame from `EP6_DatabufHD` when the
  active mode has both Target UAC and Target ECM (mode 5), not from the plain
  `USBFS_EP6_Buf`. Target ECM in mode 5 uses the runtime layout: HID IF0–3 +
  UAC IF4–6 + ECM IF7 (comm, EP6 IN 16 B) / IF8 (data, EP7 OUT/IN bulk 32 B),
  353 B, 9 interfaces.
* `ECM_BRIDGE_USBFS_MPS` is 32 B for the runtime image and for static mode 5
  (matching EP7's `wMaxPacketSize = 32`); 64 B otherwise. Without it a 64 B
  chunk on a 32 B pipe caused xHCI babble (`EOVERFLOW`) and port drops on the
  former mode 7 bench.

### Resource math

| Resource | Value |
|---|---|
| Flash | 444 KB image area; a single runtime image is **269,236 B** (59.22%) — no second image is needed because one build carries all modes |
| RAM | 64 KB total, 2 KB stack reserved: the runtime image uses **62,628 B** of the 63,488 B below the stack → **860 B headroom** |
| Runtime image layout | `HAL/Link_overlay.ld` + `APP/include/ram_lanes.h`: ECM lane at the shared lane base (co-runs with ACM in mode 7 and UAC in mode 5), ACM and UAC lanes start after the ECM lane, NCM shares the base (mode 8 runs alone) |

The union is no longer optional: compiling both bridges side by side without the
overlay overshoots RAM by roughly 6 KB before any descriptor table is added.

---

## 7. Recommendation

**The shipping default is a static single-mode image (mode 9,
`hid_acm_ncm_bridge`, for `keymod-plus`/`keymod-plus-beta`); the runtime image
(modes 1–8) is an opt-in build, and within it mode 7 is one stored-mode
selection away from mode 8.**

1. **Default: static mode 9.** `./build.sh keymod-plus` produces the static
   HID + CDC-ACM + CDC-NCM image (`USB_WORK_MODE_RUNTIME_PROFILES=0`, matching
   CI). Mode 8 is one flag away: `./build.sh --ncm keymod-plus`. Mode 8 is the
   only configuration that works on a Windows target with zero installation and
   it is twice as fast on the same hardware.
2. **Runtime image is opt-in: `--make-arg USB_WORK_MODE_RUNTIME_PROFILES=1`
   with a base mode 1–8**, e.g. `--ncm` (compiled mode 8). The image then
   reports capability mask `0x1FE`, boots the compiled mode unless a stored
   record says otherwise, and a `0x30` write `(7, flags)` + reboot selects
   mode 7; `--ecm` produces a runtime image *compiled* as mode 7
   (`USB_TRANSPORT=ecm`, output `...-keymod-plus-ecm.bin`). Mode 9 is
   static-only (`#error` with `RUNTIME_PROFILES=1`). For a small single-mode
   image keep `USB_WORK_MODE_RUNTIME_PROFILES=0` (~205–242 KB static builds).
3. **Verified matrix (2026-12-28):** the runtime image was cycled through modes
   1–8 on hardware: descriptors report `capability 0x1FE`, M1/M2 UAC 440 Hz
   (host→target) and 880 Hz (target→host), M3 ACM bridge 64/1024 B both
   directions, M4–M7 ping + 128–256 KiB echo byte-exact both directions, M8
   NCM ping + 256 KiB echo 0.36 MB/s, M5 ECM + UAC simultaneously. Static
   single-mode builds for modes 1–8 were also rebuilt and M2 (MIDI both
   directions), M3 (`test_serial_hid.py` 5 passed), M5 (ECM + CH9329 + UAC
   both directions) re-verified. The regression matrix should still be rerun
   on Windows 11, macOS and Linux, including 8→7 with the network already down.
4. **If a Windows host must be supported**, the remaining gap is the Microsoft
   OS descriptor: the host port still serves no `MSFT100`/`WINNCM` pair. The
   6-byte functional descriptor and the `bInterfaceProtocol = 0x01` matching key
   landed in `0bafa81` (macOS and Linux bind); mirroring the target port's MS OS
   block is the rest of the job, and needs a Windows host to verify.

---

## 8. References

* [usb-endpoint-map-mode7.md](usb-endpoint-map-mode7.md) — mode 7 endpoints, PMA
  map, target ECM buffer layout
* [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md) — mode 8 endpoints,
  descriptors, NTB format, notification state machines
* [ncm-bridge.md](ncm-bridge.md) — canonical NCM behaviour (DHCP, DNS greeting,
  forwarding rules)
* [controllable-usb-endpoint-modes.md](controllable-usb-endpoint-modes.md) — mode
  model and the `0x30` command history
* Microsoft, *Supported USB classes* — CDC NCM is listed for Windows 11 /
  Server 2022; CDC ECM has no row
* Microsoft, `NCM-Driver-for-Windows` — the in-box NCM miniport's source
* Linux kernel `drivers/net/usb/cdc_ncm.c` (since 2.6.35) and `cdc_ether.c`
