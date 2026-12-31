# Internal Memory Usage

This firmware targets the CH32V208 / CH32V20x D8W profile. Static single-mode builds link against `HAL/Link.ld`; every runtime-profile build (`USB_WORK_MODE_RUNTIME_PROFILES=1`, opt-in; the default is 0, matching CI) links against `HAL/Link_overlay.ld`, which places the mode-exclusive buffers in overlapping `NOLOAD` lanes. Both reserve one flash page for persistent USB work-mode configuration.

Measured 2026-12-29 on the merged tree (upstream mode 9 + local features) with xPack riscv-none-elf-gcc 15.2.0 (arm64), `PRODUCT=keymod-plus`, `USB_TRANSPORT=ncm` (base mode 8), `USB_WORK_MODE_RUNTIME_PROFILES=1`, BLE enabled, LTO on:

| Image | Flash (text + data) | RAM (data + overlay + bss) | Headroom to stack |
| --- | ---: | ---: | ---: |
| Runtime image (modes 1–8, capability `0x1FE`) | 269,236 B (59.22%) | 62,628 B / 63,488 B | 860 B |

Static single-mode images (`RUNTIME_PROFILES=0`, no overlay), measured 2026-12-28 with MRS GCC 8.2.0, for comparison (figures move ~1–2 % between compiler versions):

| Mode | Build name | Flash (text + data) | `size` RAM (data + bss incl. 2 KB stack) |
| --- | --- | ---: | ---: |
| 1 | `hid_acm` | 207,624 B | 28,196 B |
| 2 | `hid_uac_acm` | 212,832 B | 32,268 B |
| 3 | `hid_acm_bridge` | 209,092 B | 32,716 B |
| 4 | `hid_ecm_bridge` | 237,096 B | 57,852 B |
| 5 | `hid_uac_ecm` | 241,856 B | 61,716 B |
| 6 | `hid_acm_ecm` | 238,868 B | 57,860 B |
| 7 | `hid_acm_ecm_bridge` | 238,600 B | 57,860 B |
| 8 | `hid_ncm_bridge` | 242,256 B | 60,716 B |

The runtime image replaces eight separate images: the mode-exclusive buffers
(ECM, NCM, ACM bridge, UAC FIFOs) overlap in RAM lanes, so one image carrying
all eight modes fits in 62,628 B below the stack (860 B headroom) — comparable to the largest
static image (mode 5: 61,716 B including the 2 KB stack = 59,668 B below it,
3,820 B headroom), at the cost of ~31 KB more flash than static mode 8.

## Memory Map

| Region | Linker origin | Hardware alias | Size | Use |
| --- | --- | --- | --- | --- |
| `FLASH` | `0x00000000` | `0x08000000` | 444 KB | Firmware image: vectors, code, read-only data, and `.data` initializers |
| `USBMODECFG` | `0x0006F000` | `0x0806F000` | 4 KB | Persistent USB work-mode config page, kept out of the firmware image |
| `RAM` | `0x20000000` | same | 64 KB | `.data`, `.bss`, BLE heap, queues, USB buffers, free heap gap, and stack |

The physical flash span treated as application-owned by the firmware is 448 KB total: 444 KB image area plus one 4 KB configuration page. The config page is erased/programmed by `APP/usb_mode_config.c` at `0x0806F000`.

`SRC/Ld/Link.ld` is an older/generated linker script for smaller profiles and is not the active script for the current CH32V208 runtime builds. Static builds use `HAL/Link.ld`; runtime-profile builds (`USB_WORK_MODE_RUNTIME_PROFILES=1`) use `HAL/Link_overlay.ld`, which defines the same FLASH/RAM/USBMODECFG regions plus the `NOLOAD` overlay lanes declared in `APP/include/ram_lanes.h`. Use those two as the source of truth.

## Flash / ROM Usage

In build output, "FLASH" or "ROM" usually means bytes that must be present in nonvolatile code flash. For GNU `size`, this is normally:

```text
flash_used = text + data
```

`text` includes executable code and read-only constants. `data` is counted in flash because initialized RAM variables need an initial image stored in flash, then copied into SRAM during startup.

Example: the runtime image (2026-12-29, `PRODUCT=keymod-plus`,
`USB_TRANSPORT=ncm` (base mode 8), `USB_WORK_MODE_RUNTIME_PROFILES=1`), from
`obj/openterface-km-firmware.elf`:

| Region | Used | Capacity | Free / reserved | Used % | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| Firmware image flash | 269,236 bytes | 454,656 bytes / 444 KB | 185,420 bytes | 59.22% | Linker `FLASH` region, excludes the mode config page |
| Persistent config flash | 16 bytes stored | 4,096 bytes / 4 KB | 4,080 bytes reserved | 0.39% stored | Whole page reserved because erase is page-granular |
| Application-owned flash span | 273,332 bytes allocated | 458,752 bytes / 448 KB | 185,420 bytes | 59.57% | Firmware image plus reserved config page |

ELF section breakdown:

| Item | Bytes | Notes |
| --- | ---: | --- |
| `text` | 267,632 | Code and read-only data (all eight modes compiled in) |
| `data` | 1,604 | Initialized SRAM data, also stored in flash as load image |
| Flash image used | 269,236 | `text + data`, about 59.22% of the 444 KB image area |

(Older reference point: a Mode 4 static build used 215,192 bytes / 47.33 %. A
static mode 8 build, keymod-plus with GCC 15.2, is 239,800 bytes.)

The generated Intel HEX file is larger than flash usage because it is an encoded text format. Use the ELF size numbers, not the `.hex` file length, when judging MCU flash pressure.

## Persistent Flash Page

The last 4 KB flash page is reserved for USB mode selection:

| Field | Value |
| --- | --- |
| Linker region | `USBMODECFG` |
| Linked address | `0x0006F000` |
| Runtime flash address | `0x0806F000` |
| Page size | 4 KB |
| Record size | 16 bytes |
| Stored record | magic, record version, selected mode, flags, sequence, CRC |

Only one 16-byte record is currently stored, but the whole 4 KB page is reserved because flash erase is page-granular. Do not place code, constants, lookup tables, or other settings in this page unless they share the same erase/write policy.

## SRAM Usage

The linker scripts give SRAM from `0x20000000` through `0x2000FFFF` (64 KB) and
reserve a 2 KB stack at the top of RAM (`_heap_end = 0x2000F800`).

Runtime image (2026-12-29, `USB_WORK_MODE_RUNTIME_PROFILES=1`, base mode 8):

| Region | Used | Capacity | Free | Used % | Notes |
| --- | ---: | ---: | ---: | ---: | --- |
| SRAM below the stack | 62,628 bytes | 63,488 bytes | 860 bytes | 98.65% | Printed by the makefile as `RAM (data + overlay + bss)` from `_ebss` / `_heap_end` |
| Stack reservation | 2,048 bytes | 2,048 bytes | 0 bytes | 100% reserved | `0x2000F800`-`0x2000FFFF` |

The GNU `size` output for this image reports `text 267632 / data 1604 / bss
90808`. **Do not use that `bss` number for RAM accounting**: the overlay lanes
are separate `NOLOAD` sections at overlapping addresses, so `size` double
counts them. The makefile's `RAM (data + overlay + bss)` line (62,628 B) is the
authoritative figure, as is `_ebss` in the map file. `--print-memory-usage`
also double counts the overlay lanes and can report >100 %.

Static single-mode images (`HAL/Link.ld`, no overlay) report `size` RAM (data +
bss, including the 2 KB `.stack` section) from 28,196 B (mode 1) to 61,716 B
(mode 5); see the table at the top.

The old Mode 4 example: `.data` 1,024 B at `0x20000000`, `.bss` at
`0x20000400`, `_end` / `_ebss` 0x2000BEEC, free gap 14,612 B — kept only as a
reference point for how much of the gap the runtime lanes now consume.

## Major SRAM Consumers

These are the largest current static allocations in the runtime-capable image:

| Symbol / area | Size | Owner | Purpose |
| --- | ---: | --- | --- |
| `MEM_BUF` | 10,240 bytes | `APP/peripheral_main.c` | BLE protocol stack heap (`BLE_MEMHEAP_SIZE=10240`) |
| `kb_queue` | 4,104 bytes | `APP/km_ring.c` | Keyboard report queue (`KB_QUEUE_SIZE=512`) |
| ECM bridge queues + RX frames | 9,128 bytes | `APP/ecm_bridge.c` | `g_host_to_target` + `g_target_to_host` + `g_host_rx_frame` + `g_target_rx_frame` |
| BLE-Eth TX queue | 2,068 bytes | `APP/ble_eth_protocol.c` | `g_tx_queue` |
| BLE-Eth reassembly | 1,544 bytes | `APP/ble_eth_protocol.c` | `g_reassembly` |
| ACM bridge queues | 4,112 bytes | `APP/acm_bridge.c` | `g_host_to_target` + `g_target_to_host` |
| UAC jitter buffers | 3,072 bytes | `APP/uac_handler.c` | `g_h2t_buf` + `g_t2h_buf` |
| CH9329 parser buffer | 2,048 bytes | `APP/usbd_compostie_km.c` | `rx_buf` framed command assembly |
| `resp_queue` | 1,828 bytes | `APP/km_ring.c` | CH9329 response queue |
| `RingMemBLEBuf` + `RingMemUSBBuf` | 1,024 bytes | `APP/peripheral.c` | Raw BLE/USB ring buffers |
| USBFS endpoint buffers | 448 bytes visible as `USBFS_EP0_Buf`...`USBFS_EP6_Buf` | `APP/ch32v20x_usbfs_device.c` | Target USBFS software endpoint buffers |

In a runtime-profile image the mode-exclusive blocks above are no longer
simultaneously resident: the ECM queues + RX frames, NCM NTB/queue buffers, ACM
bridge queues and UAC FIFOs are placed into overlapping lanes via
`RAM_LANE_ECM` / `RAM_LANE_NCM` / `RAM_LANE_ACM` / `RAM_LANE_UAC`
(`APP/include/ram_lanes.h`, `HAL/Link_overlay.ld`). ECM is the lane base (it
co-runs with ACM in mode 7 and UAC in mode 5); ACM and UAC start after the ECM
lane; NCM shares the base (mode 8 runs alone). BLE, HID, CH9329 and the USBFS
endpoint buffers stay in ordinary `.bss` because they are live in every mode.

Since a runtime build (`USB_WORK_MODE_RUNTIME_PROFILES=1`, opt-in) compiles
modes 1–8 at once, code size and the always-resident buffers include UAC, ACM,
ECM, NCM, BLE, HID queues, and command routing even when the active stored mode
does not use every path.

## USB Packet Memory vs SRAM

There are two separate USB memory concepts in this project:

- Software buffers in SRAM, visible in the map file as `.bss` symbols such as `USBFS_EP5_Buf`, UAC FIFOs, ACM queues, and ECM queues.
- USB peripheral packet memory / PMA addresses configured through endpoint registers and helper calls such as `SetEPDblBuffAddr`, `UserToPMABufferCopy`, and `PMAToUserBufferCopy`.

PMA usage does not show up as normal `.bss` in the ELF size output. When changing endpoint packet sizes or double-buffering, check both the SRAM map and the USB endpoint/PMA layout.

## Build Config That Affects Memory

The remote build script sets key compile-time knobs in `tools/build_firmware.sh`:

```text
USB_WORK_MODE=hid_acm_ncm_bridge (mode 9, keymod-plus default; mode 8 = hid_ncm_bridge for keymod-mini)
USB_WORK_MODE_RUNTIME_PROFILES=0 (default, matches CI; 1 = runtime image modes 1–8, HAL/Link_overlay.ld)
version=3 (keymod-plus / keymod-plus-beta / keymod-mini)
ENABLE_BLE=1
BLE_MEMHEAP_SIZE=10240
BLE_BUFF_MAX_LEN=251
BLE_BUFF_NUM=12
BLE_TX_NUM_EVENT=4
CENTRAL_MAX_CONNECTION=0
USE_LTO=1
KB_QUEUE_SIZE=512 (APP/include/km_ring.h)
```

The same flags are used by `build.sh` and `tools/build_firmware.sh`; both pass
only `-DUSB_WORK_MODE=<n>` and `-DUSB_WORK_MODE_RUNTIME_PROFILES=0|1`, and the
headers derive mode capability macros from those.

Important memory levers:

- `USB_WORK_MODE_RUNTIME_PROFILES=1` compiles all eight modes and selects
  `HAL/Link_overlay.ld` (the big buffers are lane-tagged); `=0` produces a
  small single-mode image against `HAL/Link.ld`.
- `ENABLE_BLE=1` includes the BLE stack and `MEM_BUF` heap.
- `BLE_MEMHEAP_SIZE` directly sizes `MEM_BUF` in SRAM.
- UAC FIFO frame counts in `APP/uac_handler.c` directly scale audio SRAM use.
- ACM/ECM bridge queue depths and frame sizes directly scale bridge SRAM use.
- HID/response queue sizes in `APP/include/km_ring.h` are large static SRAM users.

## How To Check Usage

Build a runtime image (`USB_WORK_MODE_RUNTIME_PROFILES=1` is opt-in; the scripts
default it to `0`, so pass it explicitly with a base mode 1–8):

```bash
./build.sh --compiler "$MRS" --ncm --make-arg USB_WORK_MODE_RUNTIME_PROFILES=1 keymod-plus
# or: USB_WORK_MODE=hid_ncm_bridge USB_WORK_MODE_RUNTIME_PROFILES=1 bash tools/build_firmware.sh
```

Run the toolchain size command on the real build artifact:

```bash
riscv-none-embed-size --format=berkeley obj/openterface-km-firmware.elf
```

Expected output shape for the runtime image (the `bss` value includes
the overlay lanes and must not be read as RAM usage):

```text
   text    data     bss     dec     hex filename
 267632    1604   90808  360044   57e6c obj/openterface-km-firmware.elf
```

The makefile build prints the real footprint:

```text
RAM (data + overlay + bss): 62628 B / 63488 B, headroom to stack: 860 B
```

Use the map file for exact symbols and section placement:

```bash
grep -E "Memory Configuration|_ebss|_heap_end|_eusrstack" -n obj/openterface-km-firmware.map
grep -E "kb_queue|MEM_BUF|g_h2t_buf|g_host_to_target" -n obj/openterface-km-firmware.map
```

Treat `obj/openterface-km-firmware.elf` and `obj/openterface-km-firmware.map` as the authoritative artifacts for `tools/build_firmware.sh` builds.

## Rules Of Thumb

- Watch SRAM more closely than flash. BLE + ECM/ACM/UAC + HID queues can push SRAM hard; keep a healthy free gap between `_end` and `_heap_end`.
- Any new large static array should be checked against `obj/openterface-km-firmware.map` after a clean build.
- If BLE advertising disappears (device stops showing up in scans), treat it as a potential SRAM pressure / stack headroom issue first.
- If a feature only needs one active runtime mode, prefer sharing buffers across modes instead of adding per-mode static buffers. For `USB_WORK_MODE_RUNTIME_PROFILES=1` the big mode-exclusive buffers already use this: tag them with `RAM_LANE_ECM` / `RAM_LANE_NCM` / `RAM_LANE_ACM` / `RAM_LANE_UAC` from `APP/include/ram_lanes.h` and `HAL/Link_overlay.ld` (selected by `build/makefile`) overlaps the lanes. Never tag two buffers that can be live in the same mode into overlapping lanes; ECM+ACM (mode 7) and ECM+UAC (mode 5) co-run, so ACM/UAC start after the ECM lane while NCM shares the base.
- `--print-memory-usage` double counts overlay lanes (reports >100% RAM even when it fits); for overlay builds the makefile prints the real footprint from `_ebss`/`_heap_end` instead.
- Keep the last 4 KB flash page reserved for mode config unless the flash-write design is updated deliberately.
- Do not judge MCU usage from `.hex` file size; use ELF `size` and the map file.