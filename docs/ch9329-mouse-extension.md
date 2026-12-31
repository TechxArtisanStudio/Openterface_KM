# CH9329 Mouse Extension — Button 4/5 and Horizontal Pan (AC Pan)

Status: **Reference**
Describes: firmware commits `6328bf0` (mouse extension) and `9e1cb12`
(capability bit added to the connection-status push)
Protocol reference: [ch9329-communication-protocol.md](ch9329-communication-protocol.md)

This document is the reference for the mouse extension carried inside the
standard CH9329 `0x04` (absolute) and `0x05` (relative) frames: **Button 4
(Back)**, **Button 5 (Forward)** and **horizontal scrolling (AC Pan)**.

The extension reuses existing payload fields. Frame length, checksum
calculation, ACK payload and parser behaviour are unchanged.

## 1. Wire format

### 1.1 Relative mouse `0x05`

Payload length stays **5 bytes** (`LEN = 0x05`):

| Byte | Field | Type | Meaning |
| --- | --- | --- | --- |
| `data[0]` | `hpan` | int8 | Horizontal pan (HID AC Pan). `0x00` = none. Positive = right (see §6). Stock CH9329 keeps this byte reserved at `0x00`. |
| `data[1]` | `buttons` | bitmask | bit0 = Left, bit1 = Right, bit2 = Middle, bit3 = Button 4 (Back), bit4 = Button 5 (Forward), bits 5-7 ignored |
| `data[2]` | `dx` | int8 | Relative X movement |
| `data[3]` | `dy` | int8 | Relative Y movement |
| `data[4]` | `wheel` | int8 | Vertical wheel |

### 1.2 Absolute mouse `0x04`

Payload length stays **7 bytes** (`LEN = 0x07`):

| Byte | Field | Type | Meaning |
| --- | --- | --- | --- |
| `data[0]` | `hpan` | int8 | Horizontal pan (HID AC Pan). `0x00` = none. |
| `data[1]` | `buttons` | bitmask | Same bit map as `0x05` |
| `data[2..3]` | `x` | uint16 LE | Absolute X |
| `data[4..5]` | `y` | uint16 LE | Absolute Y |
| `data[6]` | `wheel` | int8 | Vertical wheel |

Senders must keep the payload at these lengths. Do not append trailing bytes:
the firmware handlers only read the documented leading bytes, and legacy
receivers may reject or misparse a non-standard frame length.

## 2. Capability discovery

The host app must not assume the extension exists on every device:

* `GET_INFO (0x01)` reply, `data[4]` is a capability bitmap.
  `bit0 = CH9329_CAP_MOUSE_EXT (0x01)` means this firmware supports Button 4/5
  and AC Pan in the `0x04`/`0x05` frames.
* The same byte is present in the unsolicited connection-status push
  (`57 AB 00 81 08 <8-byte status block> CS`), sent when the debounced target
  presence changes. See the `0x01` section of
  [ch9329-communication-protocol.md](ch9329-communication-protocol.md).
* Legacy firmware and stock CH9329 return `0x00` in `data[4]`.

Recommended host flow:

1. Query `GET_INFO` (or observe a pushed `0x81` frame with the status block).
2. If `data[4] & 0x01`, enable side-button and horizontal-scroll events and
   populate `buttons` bits 3/4 and `data[0]`.
3. Otherwise keep sending legacy frames (`data[0] = 0x00`, bits 3/4 clear) and
   do not expose the extension in the UI.

## 3. USB HID side (what the firmware exposes to the target)

The extension is decoded into additional HID report fields on the
target-facing USB device stack:

### 3.1 Relative mouse (EP2, `MouseRepDesc`)

* Report: **5 bytes** `[buttons | dx | dy | wheel | hpan]`
* Report descriptor: **63 bytes (`0x3F`)**, previously 52 bytes (`0x34`)
* Buttons: Usage Minimum 1, Usage Maximum **5**; 5 report bits (bit0-4) plus
  3 padding bits, replacing the old 3 buttons + 5 padding bits.
* Horizontal pan: Consumer page (`0x05 0x0C`), Usage `AC Pan` (`0x0A 0x38 0x02`),
  Report Size 8, Report Count 1, Input (`0x81 0x06`, Data/Variable/Relative),
  appended after the vertical wheel field.
* Report descriptor length in `MyCfgDescr` and in the runtime HID config base
  is built from `DEF_USBD_REPORT_DESC_LEN_REL_MS`.

### 3.2 Absolute mouse (EP3, `AbsMouseRepDesc`, non-stylus build)

* Report: **7 bytes** `[buttons | X_L | X_H | Y_L | Y_H | wheel | hpan]`
* Report descriptor: **74 bytes (`0x4A`)**, previously 63 bytes (`0x3F`)
* Same 5-button map and the same `AC Pan` input item after the wheel field.
* Length macro: `DEF_USBD_REPORT_DESC_LEN_ABS_MS`.

### 3.3 Stylus build (`ENABLE_STYLUS=1`)

The EP3 pen collection cannot carry mouse buttons 4/5, wheel or pan, so it is
left unchanged: 54-byte descriptor (`0x36`), 5-byte report. The relative mouse
path on EP2 still has the extension. Hosts should still check the capability
bit; on a stylus build only EP2 carries Button 4/5 and AC Pan.

### 3.4 Endpoint packet size

All HID endpoints still use 8-byte max packet size (`wMaxPacketSize = 8`), so
the 5-byte and 7-byte reports fit without changing endpoint descriptors or the
queue/frame structure. Compile-time size asserts
(`MouseRepDesc_SizeCheck`, `AbsMouseRepDesc_SizeCheck`) fail the build if a
descriptor and its length macro drift apart.

## 4. Compatibility matrix

| Sender | New firmware (`CAP` bit0 = 1) | Legacy firmware (`CAP` bit0 = 0) | Stock CH9329 |
| --- | --- | --- | --- |
| New app (sends bits 3/4, `data[0]` hpan) | Full Button 4/5 + AC Pan | Frame accepted with ACK; extra bits ignored (relative descriptor has no Button 4/5; old absolute path masks buttons with `& 0x07`; `data[0]` was unused) | Frame accepted with ACK; extension bits are not exposed as Button 4/5 or AC Pan |
| Legacy app (`data[0] = 0`, bits 3/4 clear) | Identical to legacy firmware | Identical to legacy firmware | Normal behaviour |

Some older builders put a mode byte in `data[0]`. With bit 0 set, the mouse
handlers interpret `0x02` (absolute) and `0x01` (relative) as pan +2 and +1.
Use the extended builder for every report, including moves, clicks, drags,
vertical wheel events and releases. Set pan to zero unless horizontal
movement is intended.

The following payloads release all buttons on the selected interface without scrolling.

| Command | Payload (hex) | Pointer effect |
| --- | --- | --- |
| `0x04` absolute mouse | `00 00 23 01 56 04 00` | Sets X to `0x123` and Y to `0x456`. Reuse your last position to avoid a jump to the origin. |
| `0x05` relative mouse | `00 00 00 00 00` | Zero X and Y movement. |

## 5. Host app checklist

* Keep `0x05` payloads at 5 bytes and `0x04` payloads at 7 bytes; do not use
  longer payloads to carry the extension.
* `buttons` is a full state bitmap. Clear the released button's bit in the
  next report on the same interface. Keep any other held buttons set.
* `hpan` is a per-report signed delta: send `0x00` when there is no horizontal
  movement; do not leave a stale non-zero value in `data[0]`.
* Send `dx`/position fields exactly as before. The extension does not change
  coordinate mapping.
* Gate the feature on `data[4] & 0x01` from `GET_INFO` or from the pushed `0x81`
  status frame; remember a stock CH9329 ACKs extended frames even though it
  does not provide the feature.
* Parse incoming `0x81` frames even when no request is outstanding; they can
  arrive at any time the target goes online/offline and carry the same
  capability byte.

## 6. Direction and target OS behaviour

The HID `AC Pan` usage is a relative signed field. The firmware forwards the
sign of `data[0]` unchanged (`int8`), so positive values are intended to scroll
right. Some target OS/driver stacks invert horizontal scroll direction from
their own preference settings; confirm on the target OS before hardcoding a
sign assumption in the host app.

On the target side, Button 4/5 are ordinary HID mouse buttons 4 and 5; whether
they act as Back/Forward depends on the target OS and application. Likewise,
`AC Pan` is standard horizontal-scroll input that applications supporting
horizontal scrolling consume. Behaviour on Windows, macOS and Linux has not
been verified end-to-end for this firmware yet; see §7.

## 7. Verification status

* **Firmware build**: default `kvmgo`, `minikvm`, and
  `ENABLE_STYLUS=1 kvmgo` build cleanly with the size asserts.
* **Descriptor bytes**: ELF inspection of the default `kvmgo` image shows
  `MouseRepDesc` = 63 bytes (`0x3F`) with `0x29 0x05`/`0x95 0x05` and the
  `AC Pan` input item, `AbsMouseRepDesc` = 74 bytes (`0x4A`) with the same
  fields; `minikvm` `MyCfgDescr` reports `wDescriptorLength = 0x3F` for the
  relative mouse interface and `0x4A` for the absolute mouse interface.
* **Protocol compatibility on stock CH9329 hardware** (9600 bps, chip version
  `0x38`): `GET_INFO` returns `data[4] = 0x00`; `0x04`/`0x05` frames with
  `data[0] = +5/+127/-1`, `buttons` bit3/bit4/`0x1F`, and even 6/8-byte
  payloads all return ACK success; an 80-frame continuous circle stream
  (radius 40 px, 20 ms interval, one frame per ACK) completed with 80/80 ACKs;
  a 30-frame burst without waiting for ACKs completed with 30/30 ACKs. This
  verifies framing/ACK compatibility, not the target HID behaviour.
* **Not yet verified on hardware**: end-to-end HID behaviour on target
  Windows/Linux/macOS (Button 4/5 Back/Forward mapping, AC Pan horizontal
  scrolling and its sign, host app gating). Add target OS details here when
  the bench run is done.

## 8. Implementation map

| File | Change |
| --- | --- |
| `APP/usbd_desc.c`, `APP/include/usbd_desc.h` | 5-button + AC Pan descriptors, length macros, compile-time size asserts, config descriptor `wDescriptorLength` |
| `APP/include/km_ring.h` | `MS_Rel_Report_t` 4 → 5 bytes, `MS_ABS_DATA_LEN` 6 → 7 bytes (stylus stays 5) |
| `APP/include/mouse_handler.h`, `APP/mouse_handler.c` | 5-byte relative / 7-byte absolute report construction, `buttons & 0x1F`, `hpan` from `data[0]` |
| `APP/include/usbd_composite_km.h`, `APP/usbd_compostie_km.c` | `CH9329_CAP_MOUSE_EXT`, capability bit in `GET_INFO` reply |
| `APP/ch32v20x_usbfs_device.c` | capability bit in the pushed `0x81` connection-status frame |
| `docs/ch9329-communication-protocol.md` | `0x01`/`0x04`/`0x05` protocol tables and push note |
