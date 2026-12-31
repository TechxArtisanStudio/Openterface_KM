# Mode 9 endpoint map — HID + CDC-ACM + CDC-NCM

Status: **Reference** (M1 implemented, hardware validation pending)
Applies to: `USB_WORK_MODE=hid_acm_ncm_bridge` (mode 9), `PRODUCT=kvmgo` (BOARD_VERSION=1) / `PRODUCT=keymod-plus` / `keymod-plus-beta`
Built with: `./build.sh kvmgo` or `./build.sh keymod-plus` (mode 9 is the default for kvmgo and keymod-plus/-beta) → `output/openterface-km-firmware-kvmgo.bin` / `output/openterface-km-firmware-keymod-plus.bin`; explicit `./build.sh --acm-ncm keymod-plus` writes
`output/openterface-km-firmware-keymod-plus-acm-ncm.bin`

This is the endpoint-level map of mode 9: host CDC-NCM NIC **and** host
CDC-ACM COM port at the same time, with the target side unchanged from mode 8.
The README for the NCM plane is [ncm-architecture.md](ncm-architecture.md);
mode 8's map is [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md); the
plan is [acm-ncm-combo-plan.md](acm-ncm-combo-plan.md).

Descriptor length is asserted at compile time (`USBD_AcmNcmConfigDescriptor_SizeCheck`,
`sizeof == 160`) and the PMA end is asserted too (`USB_CONF_Mode9PmaEnd_SizeCheck`,
`ENDP6_NCM_TXADDR + 64 <= 0x200`).

---

## 1. What mode 9 is

| Controller | Stack | Port | USB class presented |
|---|---|---|---|
| USBLIB (PMA, 512 B) | `APP/USBLIB` | host port — operator's machine | CDC-NCM + CDC-ACM |
| USBFS (SRAM DMA) | `APP/ch32v20x_usbfs_device.c` | target port — controlled machine | 4 × HID + CDC-NCM (same as mode 8) |

```
 macOS/Linux ──USB──► [USBLIB, PMA 512 B]   IF0 NCM comm   EP2 IN (interrupt)
  host port                                 IF1 NCM data   EP1/EP5/EP3 (ACM) + EP6 OUT/IN 64 B
                        CH32V208, mode 9
 Windows ──USB──► [USBFS, SRAM DMA]         IF0..IF3 HID   EP1..EP4 IN (interrupt)
  target port                               IF4/IF5 NCM    EP6 IN, EP5 OUT / EP7 IN
```

* The ACM port carries CH9329 control commands, the same as modes 1–7.
* The NCM port carries Ethernet / SSH, the same as mode 8.
* Host endpoint numbers match mode 7 (`ACM+ECM bridge`) one for one, so the
  ACM path (EP1 IN / EP5 OUT / EP3 IN) is unchanged from modes 1–7. Only the
  NCM bulk endpoint uses 64-byte PMA slots instead of ECM's 32-byte ones.

`USB_WORK_MODE_RUNTIME_PROFILES=0`: mode 9 is a separate compiled image, not a
runtime profile.

---

## 2. Host port — USBLIB controller

### 2.1 Endpoint assignment and PMA

| EP | Dir | Type | MPS | PMA | Bound interface | Purpose |
|---|---|---|---|---|---|---|
| EP0 | IN/OUT | Control | 64 | RX `0x040`, TX `0x080` | all | control transfers |
| EP1 | IN | Interrupt | 16 | `0x0C0` (16 B) | IF2 ACM comm | serial notifications |
| EP5 | OUT | Bulk | 16 | `0x0D0` (64 B slot) | IF3 ACM data | host → device serial data |
| EP3 | IN | Bulk | 64 | `0x110` (64 B) | IF3 ACM data | device → host serial responses (CH9329) |
| EP2 | IN | Interrupt | 16 | `0x150` (16 B) | IF0 NCM comm | link notifications |
| EP6 | OUT | Bulk | 64 | `0x160` (64 B) | IF1 NCM data | host → device NTBs |
| EP6 | IN | Bulk | 64 | `0x1A0` (64 B) | IF1 NCM data | device → host NTBs |

PMA total: BTABLE + payload = `0x1E0` = 480 of 512 bytes, 32 bytes left.
EP4 and EP7 are unused. EP6 is bidirectional with one `EP_TYPE` (bulk), same as
mode 7's ECM endpoint; the RX/TX addresses and DTOGs are separate registers.

### 2.2 Callbacks

| Callback | Mode 9 handling |
|---|---|
| `EP1_IN_Callback` | always real; ACM notification done |
| `EP3_IN_Callback` | always real; clears `USBD_Endp3_Busy`, ACM response done |
| `EP5_OUT_Callback` | always real; ACM OUT ring buffer, re-arms EP5 or sets `Uart.USB_Down_StopFlag` |
| `EP2_IN_Callback` | real for `HAS_HOST_ACM_AND_ECM \|\| HAS_HOST_ACM_AND_NCM`; clears `USBD_Endp2_Busy` |
| `EP6_OUT_Callback` | real; mode 9 branch reads 64 B → `NCM_Bridge_HostRxPacket(buf, len)` → `SetEPRxCount(ENDP6, 64); SetEPRxValid(ENDP6)` |
| `EP6_IN_Callback` | real; clears `USBD_Endp6_Busy` → `NCM_Bridge_Poll()` |
| `EP3_OUT_Callback` | NOP in mode 9 (`BRIDGE_NCM && NCM_ONLY` is false) |
| `EP4_IN_Callback` | UAC only; the mode 8 NCM block is `NCM_ONLY` |
| `EP5_IN_Callback` | NOP in mode 9 (`NCM_ONLY` false) |
| `EP4_OUT_Callback` | no NCM action in mode 9 |

`NCM_USBD_*` aliases in `usb_conf.h` map the host NCM path to EP2/EP6 in mode 9
and keep EP5/EP3/EP4 for mode 8. `NCM_Bridge_Poll()` runs from the main loop
(`peripheral_main.c`, `ActiveModeBridgeNcm()` true in mode 9) and from the EP6 IN
completion callback; `s_poll_busy` guards the two contexts.

### 2.3 Packetization and notifications

* NTB streaming is the same as mode 8: 2048-byte NTBs, 64-byte chunks from
  `host_tx_feed()`, ZLP after an exact multiple of 64, reassembly in
  `NCM_Bridge_HostRxPacket()`.
* Host NCM link notifications use EP2 (8-byte `NETWORK_CONNECTION` with
  `wIndex = 0`, 16-byte `CONNECTION_SPEED_CHANGE`, sequence DOWN → 800 ms → UP
  → 50 ms → SPEED → stop).
* ACM data flow is the same as mode 7: `EP5_OUT_Callback` queues to
  `UART2_Tx_Buf`, `USB_DataRx_To_KMHandle()` routes CH9329 frames, responses go
  out through `km_ring.c` on EP3 IN (64-byte max), and `USB_Down_StopFlag` is
  re-armed by `usbd_compostie_km.c` (`SetEPRxValid(ENDP5)`).

---

## 3. Descriptors the host sees

`USBD_AcmNcmConfigDescriptor` — **160 bytes**, 4 interfaces, 2 IADs:

| Bytes | Interface | Contents |
|---|---|---|
| 9 | configuration | `bNumInterfaces=4`, `bmAttributes=0x80`, `MaxPower=0x32` |
| 8 | IAD (NCM) | first IF0, count 2, class `02` / subclass `0D` / protocol `00` |
| 9 + 5 + 5 + 13 + 6 + 7 = 45 | IF0 NCM comm | Header, Union(0,1), Ethernet Networking (iMAC=4, wMaxSegmentSize=1514, no filters), 6-byte NCM Functional (`bcdNCMVersion=1.00`, `bmNetworkCapabilities=0x01`), EP2 IN `0x82` interrupt 16 B / 16 ms |
| 9 | IF1 NCM data alt 0 | 0 endpoints, class `0A`, subclass `00`, protocol `01` |
| 9 + 7 + 7 = 23 | IF1 NCM data alt 1 | EP6 OUT `0x06` bulk 64 B, EP6 IN `0x86` bulk 64 B |
| 8 | IAD (ACM) | first IF2, count 2, class `02` / subclass `02` / protocol `01` |
| 9 + 5 + 5 + 4 + 5 + 7 = 35 | IF2 ACM comm | Header, Call Management, ACM (`bmCapabilities=0x02`), Union(2,3), EP1 IN `0x81` interrupt 16 B / 1 ms |
| 9 + 7 + 7 = 23 | IF3 ACM data | EP5 OUT `0x05` bulk 16 B, EP3 IN `0x83` bulk 64 B |

Total: `9 + 85 + 66 = 160`. The device descriptor uses the IAD triple
(`0xEF / 0x02 / 0x01`) because mode 9 has two IAD functions.

`GET/SET_LINE_CODING` are served because `ActiveModeHasHostCdcAcm()` is true;
NCM class requests (0x80–0x8A, plus 0x43) are served because
`ActiveModeHasHostCdcNcm()` is true. Request codes do not overlap, and each
handler checks the corresponding capability.

No MS OS descriptors are served on the USBLIB controller (same as mode 8 host
port): Windows binds the NIC with the class driver / INF, the COM port with
`usbser.sys`.

---

## 4. Target port — USBFS controller

Unchanged from mode 8 (`APP/usbd_desc.c`, `APP/ch32v20x_usbfs_device.c`):
4 × HID (EP1..EP4 IN) + target CDC-NCM (IF4 comm EP6 IN, IF5 data EP5 OUT /
EP7 IN), NCM bridge in `ncm_bridge.c`, and the BLE-Eth tunnel callbacks
(`USB_WORK_MODE_BRIDGE_NCM` true → `BRIDGE_TUNNEL` true).

---

## 5. Build and verification

```bash
cd /Users/txa/project/Openterface_KM
./build.sh --acm-ncm keymod-plus
# → output/openterface-km-firmware-keymod-plus-acm-ncm.bin
```

Equivalent raw make:

```bash
cd build
make clean && make -j8 PRODUCT=keymod-plus USB_TRANSPORT=acm-ncm USB_WORK_MODE_RUNTIME_PROFILES=0
```

Observed sizes (mode 9 / mode 8 / mode 7, keymod-plus, LTO on, BLE on):

| Mode | Flash used | RAM used |
|---|---|---|
| 9 `hid_acm_ncm_bridge` | 240588 B (53.40%) | 61880 B (94.42%) |
| 8 `hid_ncm_bridge` | 240020 B (53.27%) | 61880 B (94.42%) |
| 7 `hid_acm_ecm_bridge` | 236096 B (52.40%) | 53064 B (80.97%) |

Mode 9 has the same RAM footprint as mode 8 (ACM reuses the existing UART
buffers; NCM bridge buffers dominate).

After flashing, on macOS:

1. `system_profiler SPUSBDataType` / `ioreg -p IOUSB` shows the composite device
   with 4 interfaces; `ls /dev/cu.usbmodem*` lists the ACM port.
2. A new `enXX` (USB NCM, `Openterface Host`) appears beside it.
3. KeyCmd scans a USB row and connects; `0x30` reports active mode 9.
4. NCM address / SSH works while the serial control port stays open.

---

## 6. Gotchas

1. **`NCM_ONLY` is not `BRIDGE_NCM`.** Mode 8 and mode 9 both have
   `USB_WORK_MODE_BRIDGE_NCM=1`. Code that is specific to mode 8's endpoint
   layout (EP5 interrupt / EP3 OUT / EP4 IN) must use
   `USB_WORK_MODE_NCM_ONLY` (mode 8 only); shared mode 9 behaviour uses
   `USB_WORK_MODE_HAS_HOST_ACM_AND_NCM`.
2. **`EP_TYPE` is shared per endpoint number** on CH32V20x USBLIB. Do not put a
   different type on EP5 (bulk OUT here, interrupt IN in mode 8) or on EP2/EP6.
3. **Mode 9's EP6 slots are 64 B, not ECM's 32 B.** `usb_endp.c` chooses
   `max_pack` in `USBD_ENDPx_DataUp` from `ActiveModeHasHostCdcNcm()`, and
   `SetEPRxCount(ENDP6, 64)` in `SetInterface`/`Reset`/`EP6_OUT_Callback`.
4. **`Uart.USB_Down_StopFlag` re-arm guard** in `usbd_compostie_km.c` includes
   mode 9, otherwise EP5 OUT stays NAKed after the ring fills.
5. **PMA budget is 480/512 B.** The static assertion only guards the mode 9
   branch; adding a buffer there needs a new assertion.
6. **`keymod-mini` has no ACM**: `USB_TRANSPORT=acm-ncm` is rejected for it.
