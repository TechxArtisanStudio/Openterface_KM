# CH9329-Compatible Communication Protocol Summary

## Scope

This firmware implements a CH9329-compatible command protocol for backward compatibility with the original Openterface MiniKVM software stack.

If you meant WCH CH3929 specifically, that is a different part family. This repository does not contain CH3929-specific protocol code; the implementation here is the CH9329-style framing and command set used to drive keyboard and mouse emulation.

## Transport In This Firmware

The protocol framing is independent from the physical transport.

- Incoming frames are fed into the parser from either BLE or the UART2 / CDC ACM path.
- Parsed commands are translated into USB HID reports and queued for the target-facing USB device stack.
- Protocol responses use the same CH9329 frame format and are queued back to the upstream side.

In other words, the protocol is the control layer, while BLE or CDC ACM is just the carrier.

## Frame Format

Each request frame uses this layout:

| Byte | Meaning |
| --- | --- |
| 0 | Header 1 = `0x57` |
| 1 | Header 2 = `0xAB` |
| 2 | Address |
| 3 | Command |
| 4 | Payload length `N` |
| 5..(4+N) | Payload |
| 5+N | Checksum |

Checksum is the 8-bit additive sum of every byte before the checksum field.

Example request:

```text
57 AB 00 02 08 <8 bytes keyboard payload> CS
```

### Parser Behavior

- If the header is wrong, the parser drops one byte and keeps scanning.
- If the full frame has not arrived yet, the parser waits for more data.
- If checksum validation fails, the parser skips the entire frame length.
- Valid frames are dispatched immediately.

## Response Encoding

Responses reuse the same frame structure, but the command byte is modified:

- Positive response or data reply: `cmd | 0x80`
- Negative response or error status: `cmd | 0xC0`

The response payload is usually a 1-byte status for write-like commands, or a structured data block for read/status commands.

## Status Codes

| Code | Meaning |
| --- | --- |
| `0x00` | Success |
| `0xE1` | Timeout |
| `0xE2` | Header error |
| `0xE3` | Unsupported command |
| `0xE4` | Checksum error |
| `0xE5` | Parameter error |
| `0xE6` | Frame / execution error |
| `0xE7` | Command not permitted on this link — the link paired with a **one-time invite code** (M2 guest). Owner links and USB are never refused. See the permission model under `0x22` |
| `0xE9` | Flash page erase failed (hardware fault) |
| `0xEA` | Flash word program failed (hardware fault) |
| `0xEB` | Flash write-back verification failed (data mismatch) |

## Implemented Commands

| Cmd | Name | Payload | Response | Notes |
| --- | --- | --- | --- | --- |
| `0x01` | Get info | none | 8-byte status block | CH9329 compatibility readback; also pushed unsolicited as `0x81` on target presence change |
| `0x02` | Keyboard report | 8 bytes | 1-byte status | Standard keyboard input |
| `0x03` | Media / ACPI report | 2 or 4 bytes | 1-byte status | Media keys and ACPI power keys |
| `0x04` | Absolute mouse | at least 7 bytes | 1-byte status | Absolute HID mouse or stylus mapping |
| `0x05` | Relative mouse | at least 5 bytes | 1-byte status | Relative HID mouse mapping |
| `0x08` | Get parameter config | none | 44-byte fixed blob | Compatibility response only |
| `0x17` | SD switch | board-specific | board-specific | Openterface extension |
| `0x18` | Temperature | board-specific | board-specific | DS18B20 extension |
| `0x22` | BLE security | 1-byte sub-command | status + sub-command data | Openterface extension for BLE pairing/bond management |
| `0x23` | BLE set name | 1-20 bytes name or `0x00` | 1-byte status | Openterface extension for BLE device name configuration |
| `0x26` | Set ECM IP config | sub-command + data | 1-byte status | Openterface extension for ECM network IP configuration |
| `0x27` | Get ECM IP config | none | 21-byte config block | Openterface extension for reading ECM network configuration |
| `0x30` | USB work mode | optional control payload | 12-byte status block | Openterface extension for runtime USB personality selection |
| `0x31` | System reset | none | 1-byte status | Openterface extension for system reboot |
| `0x32` | Enter ISP mode | none | 1-byte status | Openterface extension for ISP mode preparation |
| `0x33` | ISP debug | 1-byte sub-command | 1-byte status | Phase 1 ISP bootloader entry investigation |

## Command Details

### `0x01` Get Info

Returns a fixed 8-byte payload:

| Byte | Meaning |
| --- | --- |
| 0 | Hardware selector (board version): `0x01` = KVM-GO, `0x02` = MiniKVM, `0x03` = KeyMod |
| 1 | Target USB enumeration state: `0x01` connected, `0x00` not connected |
| 2 | Keyboard LED bits (`CapsLock`, `NumLock`, `ScrollLock`) |
| 3 | Firmware version number (e.g., `0x06` = version 6) |
| 4 | Capability bitmap: bit0 (`CH9329_CAP_MOUSE_EXT`, `0x01`) = mouse extension supported (Button 4/5 via payload buttons bit3/4, AC Pan via payload `data[0]`); same value in the pushed `0x81` frame below; `0x00` on legacy firmware / stock CH9329 |
| 5..7 | Reserved / placeholder bytes |

This is used as a compact device-status query, not just a static version read.

**USB Connection Detection:** Byte 1 reports target presence: `0x01` once the target has configured the device (`SET_CONFIGURATION`) and the bus is alive, `0x00` on bus reset, or when the bus has stayed suspended for more than about 300 ms (target unplugged, powered off, or asleep). The 300 ms debounce suppresses the transient seen while the target is re-enumerating, so a replug produces a single `0` → `1` transition instead of a flicker. The previous transfer-activity timeout (false disconnects on an idle HID target) is compiled out by default (`USBFS_TARGET_SOF_LIVENESS = 0`).

**Unsolicited connection-status push (`0x81`):** Whenever the debounced target
presence changes, the main loop emits a positive `0x01` response frame without
waiting for a request:

```text
57 AB 00 81 08 <byte0> <byte1> <byte2> <byte3> <byte4> <byte5> <byte6> <byte7> CS
```

The 8-byte status block uses the same layout as the `GET_INFO` reply above,
including the `data[4]` capability bitmap. Pushes happen on both transitions
(`0x00 -> 0x01` and `0x01 -> 0x00`) after the debounce settles; see
`USBFS_PushConnectionStatusUpdate()` in `APP/ch32v20x_usbfs_device.c`. Host
software must accept `0x81` frames interleaved with replies to its own
requests. An address-zero push can be byte-for-byte identical to an
address-zero `GET_INFO` reply. A push alone cannot confirm a fresh query.
On this firmware the wired dispatcher echoes the request address, so a
client that has verified this behaviour can reserve zero for events and
match a nonzero query address. Check the address semantics separately on
other devices, including stock CH9329 chips.

The protocol-level behaviour of the mouse extension (Button 4/5 + AC Pan) is
specified separately in
[ch9329-mouse-extension.md](ch9329-mouse-extension.md).

### `0x02` Keyboard Report

Expected payload length is exactly 8 bytes.

Current mapping in firmware:

- `data[0]`: modifier bitmap
- `data[1]`: ignored / reserved
- `data[2]..data[7]`: up to 6 keycodes
- Any keycode in the `0xE0..0xE7` range is folded into the modifier bitmap

The resulting HID report is:

```text
[modifier][reserved=0][key1][key2][key3][key4][key5][key6]
```

Important behavior note: the current implementation only releases keys when the sender explicitly sends an all-zero keyboard report.

### `0x03` Media / ACPI Report

Three subformats are accepted, selected by the leading HID report ID:

- ACPI: `data[0] = 0x01`, `data[1] = acpi_code`
- Media: `data[0] = 0x02`, `data[1..3] = 24-bit bitmap`
- Apple function row: `data[0] = 0x03`, `data[1] = 8-bit bitmap`

Apple function row bitmap (`data[1]`, sent on EP4 as a 2-byte report):

| bit | HID usage (Consumer page `0x0C`) | macOS function |
| --- | --- | --- |
| 0 | `0x0070` Display Brightness Decrement | F1, screen dimmer |
| 1 | `0x006F` Display Brightness Increment | F2, screen brighter |
| 2 | `0x029F` AC Desktop Show All Windows | F3, Mission Control |
| 3 | `0x02A2` AC Desktop Show All Applications | F4, Launchpad |
| 4-7 | reserved, send `0` | — |

Release the key by sending the same report ID with `data[1] = 0`.

Duplicate media frames are suppressed if they match the last report.

### `0x04` Absolute Mouse

Expected payload is at least 7 bytes:

```text
[data[0]=hpan][buttons][x_lo][x_hi][y_lo][y_hi][wheel]
```

Behavior:

- `data[0]` is signed horizontal pan (AC Pan). Use `0x00` for no pan. A legacy absolute mode byte of `0x02` requests two steps right on the extended mouse path.
- `buttons`: bit0 = Left, bit1 = Right, bit2 = Middle, bit3 = Button 4 (Back), bit4 = Button 5 (Forward); bits 5-7 ignored.
- Coordinates are read as little-endian 16-bit values and remapped into the HID absolute range used by the firmware.
- Output format depends on the build:
  - default absolute mouse report: 7 bytes `[buttons | X_L | X_H | Y_L | Y_H | wheel | hpan]`
  - stylus build with `EP3_USE_STYLUS`: 5 bytes (the pen collection cannot carry buttons 4/5, wheel or pan)

See [ch9329-mouse-extension.md](ch9329-mouse-extension.md) for the capability
bit, HID report descriptors and compatibility matrix.

### `0x05` Relative Mouse

Expected payload is at least 5 bytes:

```text
[data[0]=hpan][buttons][dx][dy][wheel]
```

Behavior:

- `data[0]` is signed horizontal pan (AC Pan). Use `0x00` for no pan. A legacy relative mode byte of `0x01` requests one step right on the extended mouse path.
- `buttons`: bit0 = Left, bit1 = Right, bit2 = Middle, bit3 = Button 4 (Back), bit4 = Button 5 (Forward); bits 5-7 ignored.
- The firmware forwards a 5-byte relative HID mouse report `[buttons | dx | dy | wheel | hpan]`. Frames from legacy senders (`data[0] = 0x00`, button bits 3/4 clear) behave exactly as before.

See [ch9329-mouse-extension.md](ch9329-mouse-extension.md) for the capability
bit, HID report descriptors and compatibility matrix.

### `0x08` Get Parameter Configuration

This command returns a fixed 44-byte compatibility blob. The current firmware does not decode or build this dynamically; it is present to match CH9329-compatible software expectations.

### `0x17` SD Switch

This is an Openterface-specific extension and is not part of the minimal keyboard/mouse CH9329 compatibility set. It is delegated to the SD card switching logic.

### `0x18` Temperature

This is an Openterface-specific extension for the DS18B20 temperature sensor path.

### `0x22` BLE Security

Openterface extension managing BLE pairing and bonds (see
`docs/ble-pairing-and-sharing-mechanism.md`).
The payload is a single sub-command byte; responses follow the standard
`cmd | 0x80` (success) / `cmd | 0xC0` (error) encoding.

| Sub-cmd | Name | Allowed origin | Response payload |
| --- | --- | --- | --- |
| `0x01` | Open pairing window — **deprecated** | — | `E2` parameter error; this model has no pairing window |
| `0x02` | Factory-reset security (erase bonds, clear PIN override, slot limit and visibility) | USB, or an owner BLE link (paired with the long-term code — M2) | status; the reboot is deferred until the bond erase has actually landed (see note 2) |
| `0x03` | Bond status | USB, BLE | status, bond count (u8), configured max bonds (u8) |
| `0x04` | Set pairing PIN | USB, or an owner BLE link (paired with the long-term code — M2) | status; payload is exactly six ASCII digits, never echoed |
| `0x05` | Set max bonds (1..8, clamped; default 8) | USB only | status |
| `0x06` | Read max bonds | USB, BLE | status, max bonds (u8) |
| `0x07` | Read effective PIN | USB, or an owner BLE link (paired with the long-term code — M2) | status + six ASCII digits |
| `0x08` | Set post-pairing visibility: `0x00` always visible (default), `0x01` bonded devices only | USB only | status |
| `0x09` | Read post-pairing visibility | USB, BLE | status, visibility (u8) |
| `0x0A` | Issue one-time invite passkey AND open the handover window | USB, or an owner BLE link (paired with the long-term code — M2) | TTL, 2 bytes little-endian, clamped 30..600 s | status, 6 ASCII digits, TTL echo (u16 LE). **Side effect (M2, corrected 2026-12-10):** the invite no longer changes pairing state when it is *issued*. `Peripheral_PasscodeCB` decides persistence from the credential it is about to hand out, so `GAPBOND_BOND_AUTO` is turned off only for the single pairing that redeems this code — that bond lives in RAM and never reaches SNV, and it ends with the power rail. The owner's own bond and the owner's next pairing are unaffected. (Before the fix the flag stayed off until a reboot, which silently denied the owner its own bond — see `docs/ble-owner-authority-plan-m2-guest-isolation.md` §2.1.) On a live link the handover window opens automatically with the default 30 s duration: the current link is dropped ~400 ms after the response leaves and the device advertises openly and connectably (a peripheral advertising while connected can only be non-connectable, so phones can never join through it). On an idle device the invite alone forces open advertising. The code is consumed by the first successful pairing that uses it |
| `0x0B` | Cancel the outstanding invite / handover window | USB, or an owner BLE link (paired with the long-term code — M2) | status. Also closes an open handover window and revokes a scheduled old-link drop; the normal visibility policy resumes |
| `0x0C` | Invite status | USB, BLE | status, invite active (u8), remaining seconds (u16 LE), handover window open (u8) |
| `0x0D` | Open the handover window ("start adding a device") — request payload: window seconds (u8, clamped 10..60) | USB, or an owner BLE link (paired with the long-term code — M2) | status, effective window seconds (u8). With a link up, the current link is dropped ~400 ms after the response leaves and the device advertises openly and connectably for the window duration; an idle device starts advertising immediately. While the window is open the previous owner's reconnect is refused; when it lapses the normal visibility policy resumes and the owner simply reconnects. Bonds are never erased |
| `0x0E` | Unlock management authority on this link — payload: exactly six ASCII digits (the pairing code) | Any encrypted BLE link | status. **Compatibility only since M1 (2026-12-09), still true in M2:** unlocking does not change what a link may do. An owner link already has full authority from pairing, and a guest link stays refused — the guest verdict is a property recorded at pairing time, not something a later command can upgrade. The command still validates the code, still retires the link after five consecutive failures and still never persists across a disconnect, so revision-2 apps keep working |

**Permission model (2026-12-09, revision 4 — "M2").** Pairing is still the
credential, but the device now remembers **which** credential was used. A peer
that paired with the long-term code is the owner and needs no further proof. A
peer that paired with a one-time invite code is a guest: it keeps the control
path (HID, BLE-ETH tunnel, ping/info, read-only status) and loses every
management command — `0x23`, `0x26`, `0x22 0x04`, `0x22 0x07`, `0x22 0x0A`,
`0x22 0x0B`, `0x22 0x0D`, `0x22 0x02` and `0x31` all answer `0xE7`.

The verdict is recorded once, at the moment a bond is actually created
(`Peripheral_PairStateCB` + `Peripheral_IsNewBond`), and lives for the lifetime
of that link. It is a property of the link, not a proof repeated per connection.
Note that the ROM reports `PAIRING_STATE_BONDED` for an already-bonded peer
reconnecting as well, so the guest test keys off `PAIRING_STATE_STARTED`; a
reconnect never runs SMP and therefore never turns the owner into a guest.
Persistence is decided at the same moment, from the same credential
(`Peripheral_SetBondPersistence()` called from `Peripheral_PasscodeCB`): an
invite-paired bond is RAM-only and never written to SNV, an owner bond always is,
and one guest session therefore cannot cost the owner its bond. USB is always
full authority — it is the recovery path.

Three earlier revisions are retired and must not be reimplemented:

- *revision 1* derived authority from `GAPBOND_BOND_COUNT <= 1`. One share made
  the count 2 forever, so the owner lost rename and the PIN, and the only
  escape (`0x02`, erase all bonds) sat behind the same gate.
- *revision 2* required `0x22 0x0E` on each connection. It turned "already
  paired" into "not trusted", so a correctly paired phone got `0xE7` on every
  management command and the app reported it as "firmware does not support
  invites".
- *revision 3* ("M1") gave every bonded link full authority and could not tell
  a guest from the owner at all.

Known limit of revision 4: a guest that disconnects and reconnects **before**
the power cycle comes back as an encrypted link that is hard to tell apart. The
link is matched against `g_guest_addr` (the address the guest paired from) on
reconnect, but that is best-effort, not a guarantee — peer RPAs rotate and the
WCH ROM exposes neither bond enumeration nor `bond → connection` mapping.
Assume a same-power-cycle reconnect is **not reliably gated**; the real boundary
is the power cycle. Details and the alternatives considered are in
`docs/ble-owner-authority-plan-m2-guest-isolation.md` §5. Control traffic (HID,
BLE-ETH tunnel) is unaffected in every revision.

**`0x22 0x02` and the deferred erase (2026-12-09).** The ROM postpones
`GAPBOND_ERASE_ALLBONDS` while any link is active, so erasing and rebooting in
the same breath used to lose the erase: the command answered `0x00`, the unit
rebooted, and the old bonds were still there (observed on KeyMod-T — a share
looked permanent and the slot cap stayed reached). The firmware now records the
debt, terminates the active links, and only reboots once the erase has actually
been issued with no connection up. Expect the disconnect ~0.5 s after the
response, then 0.5–1 s before the unit advertises again.

Visibility `0x01` keeps advertising running so an already bonded phone reconnects,
but applies the BLE white list to scan requests and connections and removes the
device name from advertising data (it remains in the scan response). See
`docs/ble-pairing-design.md` §16. Status values follow the status code table above.

### `0x23` BLE Set Name

This is an Openterface extension for dynamic BLE device name configuration. The name is persisted to flash and survives power cycles.

**Payload format:**

- 1-20 bytes: set new BLE device name (ASCII string, no null terminator required)
- Empty payload or `0x00` byte: returns `0xE5` parameter error (use `0x31` with `0x00` to reset to default)

**Response:**

- Single byte status (`0x00` = success, `0xE5` = parameter error, `0xE9` = flash erase failed, `0xEA` = flash program failed, `0xEB` = flash verification failed)
- Response command byte uses `cmd | 0x80` for success, `cmd | 0xC0` for error (matches protocol convention)

**Authority:** accepted over USB and over an owner (long-term-code) BLE link; a guest link is refused with `0xE7` (M2).

**Examples:**

Set name to `"kvmgo-test"`:

```text
Request : 57 AB <addr> 23 0A 6B 76 6D 67 6F 2D 74 65 73 74 <sum>
Response: 57 AB <addr> A3 01 00 <sum>
```

Empty payload (error):

```text
Request : 57 AB <addr> 23 00 <sum>
Response: 57 AB <addr> E3 01 E5 <sum>
```

**Important limitations:**

1. **Automatic reboot after name change**: After a successful name change, the device will automatically reboot to fully apply the new name. The response is sent before reboot, so the host will receive confirmation before the device disconnects.
   
2. **Compile-time dependency**: This command is only available when the firmware is built with `ENABLE_BLE` defined. If BLE is disabled at compile time, the command returns `0xE3` (unsupported command).

3. **Name length limit**: Maximum 20 characters. Longer names are silently truncated.

4. **Flash wear**: Each name change writes to flash. Avoid frequent name changes in automated scripts.

5. **No reset functionality**: This command only sets new names. To reset to factory default without reboot, use `0x31` with `0x00` payload.

**Usage notes:**

After sending a successful `0x23` command, the device will reboot automatically. The host should expect a disconnection followed by reconnection as the device re-advertises with the new name.

**Recommended workflow:**

```text
1. Send 0x23 with new name
2. Wait for success response
3. Device will automatically reboot
4. After reboot, scan for the device with the new name
```

### `0x26` Set ECM IP Configuration

This is an Openterface extension for configuring the ECM network IP addresses. Host-side changes take effect without a physical replug or reboot: the firmware briefly re-enumerates the host-facing USB controller on its own (see note 1 below). The configuration is persisted to flash and survives power cycles.

**Availability:** Only available when the firmware is built with ECM bridge support (modes 4, 5, 6, 7 — all default runtime-profile builds since 2026-12-28 compile it). If ECM is not compiled in, the command returns `0xE3` (unsupported command).

**Authority:** accepted over USB and over an owner (long-term-code) BLE link; a
guest link is refused with `0xE7` (M2). `0x27` reads stay available to everyone.

**Authority:** accepted over USB and over an owner (long-term-code) BLE link; a
guest link is refused with `0xE7` (M2). `0x27` reads stay available to everyone.

**Payload format:**

The payload starts with a sub-command byte followed by data depending on the sub-command:

| Sub-cmd | Name | Payload length | Description |
| --- | --- | --- | --- |
| `0x00` | Set All | 21 bytes | Set all IP addresses at once |
| `0x01` | Set Host Side | 13 bytes | Set host-side IPs (host IP, dev IP, subnet) |
| `0x02` | Set Target Side | 9 bytes | Set target-side IPs (target host IP, target dev IP) |
| `0x03` | Reset to Default | 1 byte | Reset all IPs to factory defaults |

**Sub-command `0x00` - Set All:**

```text
Payload: [0x00][host_ip(4)][dev_ip(4)][subnet(4)][target_host_ip(4)][target_dev_ip(4)]
Total: 21 bytes
```

**Sub-command `0x01` - Set Host Side:**

```text
Payload: [0x01][host_ip(4)][dev_ip(4)][subnet(4)]
Total: 13 bytes
```

**Sub-command `0x02` - Set Target Side:**

```text
Payload: [0x02][target_host_ip(4)][target_dev_ip(4)]
Total: 9 bytes
```

**Sub-command `0x03` - Reset to Default:**

```text
Payload: [0x03]
Total: 1 byte
```

**Response:**

- Single byte status (`0x00` = success, `0xE5` = parameter error, `0xE9` = flash erase failed, `0xEA` = flash program failed, `0xEB` = flash verification failed)
- Response command byte uses `cmd | 0x80` for success, `cmd | 0xC0` for error

**Default IP Configuration:**

| Parameter | Default Value |
| --- | --- |
| Host IP | 192.168.20.1 |
| Dev IP (firmware) | 192.168.20.3 |
| Subnet Mask | 255.255.255.0 |
| Target Host IP | 192.168.20.2 |
| Target Dev IP | 192.168.20.5 |

**Examples:**

Set all IPs to 192.168.50.x subnet:

```text
Request : 57 AB <addr> 26 15 00 C0 A8 32 01 C0 A8 32 03 FF FF FF 00 C0 A8 32 02 C0 A8 32 05 <sum>
Response: 57 AB <addr> A6 01 00 <sum>
```

Set host side only (192.168.30.x):

```text
Request : 57 AB <addr> 26 0D 01 C0 A8 1E 01 C0 A8 1E 03 FF FF FF 00 <sum>
Response: 57 AB <addr> A6 01 00 <sum>
```

Reset to defaults:

```text
Request : 57 AB <addr> 26 01 03 <sum>
Response: 57 AB <addr> A6 01 00 <sum>
```

**Important notes:**

1. **Re-enumeration on change**: When a sub-command changes the host IP, dev IP or subnet, the firmware replies first and then, about 500 ms later, detaches and re-attaches the host-facing USB controller (the port connected to the Mac/PC running the control app). This reproduces a physical replug, because macOS keeps the old ECM interface and neighbour state across a carrier bounce alone. The host sees the CDC ACM and ECM functions disconnect and come back within ~1 s.

2. **Target-side changes re-enumerate the target port**: When the target host IP or target dev IP changes, the same detach/attach cycle is applied to the target-facing USB controller (USBFS) after a 500 ms delay, so the target PC re-enumerates its ECM function and re-runs DHCP against the new scope. Target HID (keyboard/mouse) is unavailable for ~1 s during that cycle and reappears automatically after re-enumeration. No physical replug is required on either side.

3. **DHCP renewal**: After re-enumeration the host runs DHCP again and picks up the new addresses. If the host cached the old lease, release it (`sudo dhclient -r <iface>` on Linux, `networksetup -setdhcp "Openterface Host"` on macOS).

4. **Flash wear**: Each configuration change writes to flash. Avoid frequent changes in automated scripts.

5. **Validation**: The firmware validates IP addresses before writing. Invalid addresses return `0xE5` parameter error.

### `0x27` Get ECM IP Configuration

This is an Openterface extension for reading the current ECM network IP configuration. Returns the configuration from RAM cache without accessing flash.

**Availability:** Only available when the firmware is built with ECM bridge support (modes 4, 5, 6, 7 — all default runtime-profile builds since 2026-12-28 compile it). If ECM is not compiled in, the command returns `0xE3` (unsupported command).

**Payload format:**

Optional single `sub_cmd` byte:

| Sub-cmd | Name | Response |
| --- | --- | --- |
| omitted / `0x00` | Get All | 21-byte configuration block (below) |
| `0x01` | Get Host Side | `[status][host_ip(4)][dev_ip(4)][subnet(4)]` = 13 bytes |
| `0x02` | Get Target Side | `[status][target_host_ip(4)][target_dev_ip(4)]` = 9 bytes |
| `0x03` | Bridge Status | `[status][USBFS_Connect][host_ecm_active][target_ecm_active]` = 4 bytes |

**Response:**

For `0x00` (or no payload), the response is a 21-byte configuration block:

```text
[status(1)][host_ip(4)][dev_ip(4)][subnet(4)][target_host_ip(4)][target_dev_ip(4)]
```

| Byte | Meaning |
| --- | --- |
| 0 | Status (`0x00` = success) |
| 1-4 | Host IP address |
| 5-8 | Dev IP address (firmware) |
| 9-12 | Subnet mask |
| 13-16 | Target host IP |
| 17-20 | Target dev IP |

**Example:**

```text
Request : 57 AB <addr> 27 00 <sum>
Response: 57 AB <addr> A7 15 00 C0 A8 32 01 C0 A8 32 03 FF FF FF 00 C0 A8 32 02 C0 A8 32 05 <sum>
          (192.168.50.1, 192.168.50.3, 255.255.255.0, 192.168.50.2, 192.168.50.5)
```

### `0x30` USB Work Mode

This is a newer Openterface extension for persistent USB mode selection and status reporting.

It is the command to use when host software needs to discover which USB personality the firmware was built for, which one is currently selected, and which ones the running image is capable of supporting.

Unlike the simpler keyboard and mouse commands, `0x30` returns a structured status payload even when the requested subcommand fails. The caller should inspect the first payload byte for operation status instead of relying only on the response command byte.

#### Working Mode Values

The `0x30` command uses numeric mode values defined by the firmware build:

| Mode | Symbol in code | Meaning |
| --- | --- | --- |
| `1` | `USB_WORK_MODE_HID_ACM` | HID on target side, CDC ACM on host side, no bridge |
| `2` | `USB_WORK_MODE_HID_UAC_ACM` | HID plus target/host UAC, with the UAC audio bridge (static builds also carry host MIDI on EP6) |
| `3` | `USB_WORK_MODE_HID_ACM_BRIDGE` | HID plus target CDC ACM, bridged to host CDC ACM |
| `4` | `USB_WORK_MODE_HID_ECM_BRIDGE` | HID plus target CDC ECM, bridged to host CDC ECM |
| `5` | `USB_WORK_MODE_HID_UAC_ECM` | HID + target/host UAC audio, with target/host CDC-ECM frame bridge |
| `6` | `USB_WORK_MODE_HID_ACM_ECM` | Host CDC-ACM + Host CDC-ECM combined, no ACM bridge |
| `7` | `USB_WORK_MODE_HID_ACM_ECM_BRIDGE` | Host CDC-ACM + Host CDC-ECM + Target CDC-ECM, ACM and ECM bridges |
| `8` | `USB_WORK_MODE_HID_NCM_BRIDGE` | Host CDC-NCM + Target CDC-NCM bridge, no host CDC-ACM COM port (Windows in-box `UsbNcm.sys`; `keymod-mini` default) |
| `9` | `USB_WORK_MODE_HID_ACM_NCM_BRIDGE` | HID plus host CDC-ACM + host CDC-NCM, bridged to target CDC-NCM (default for `kvmgo`, `keymod-plus`, `keymod-plus-beta`) |

Runtime-profile images (`USB_WORK_MODE_RUNTIME_PROFILES=1`, off by default)
compile modes 1–8 into one image, report capability mask `0x1FE`, and can
boot any stored mode 1–8; the `USB_WORK_MODE` the image was built with is
only the *compiled mode* used when no valid stored record exists, and
`HAL/Link_overlay.ld` overlays the mode-exclusive buffers so everything fits
in RAM. Mode 9 (ACM+NCM) is static-only. The default (`0`, matching CI) is a
static single-mode image whose capability mask has only its own bit set.

Practical interpretation of each mode:

#### Mode `1` - HID + Host CDC ACM

This is the lightest non-audio profile.

- Target-facing USB exposes the HID control functions only: keyboard, relative mouse, absolute mouse or stylus, and media keys.
- Host-facing USB exposes a CDC ACM interface.
- There is no active host-to-target bridge path other than the CH9329 command/control channel itself.

Use this when you want keyboard and mouse control without target-side audio or serial bridging.

#### Mode `2` - HID + UAC Bridge + Host CDC ACM

This is the audio-capable profile.

- Target-facing USB exposes HID plus UAC audio interfaces.
- Host-facing USB exposes CDC ACM plus UAC audio.
- The firmware enables the existing UAC audio bridge between the two USB sides.

Use this when the device should carry both keyboard/mouse control and target audio.

#### Mode `3` - HID + Target CDC ACM + Host CDC ACM

This is the serial bridge profile.

- Target-facing USB exposes HID plus CDC ACM.
- Host-facing USB exposes CDC ACM.
- The bridge path is raw ACM byte transport.

Use this when you want a COM-port style data path between upstream host and target, alongside HID control.

#### Mode `4` - HID + Target CDC ECM + Host CDC ECM

This is the Ethernet bridge profile (ECM variant).

- Target-facing USB exposes HID plus CDC ECM.
- Host-facing USB exposes CDC ECM.
- The bridge path is Ethernet frame transport.

Historically this was the compile-time base of the first runtime-capable image
(stored modes 1–4). Since 2026-12-28 runtime profiles are the default for every
build and cover modes 1–8, so mode 4 is simply the ECM bridge mode again.

#### Mode `5` - HID + UAC + CDC ECM

- Target-facing USB exposes HID, UAC audio and CDC ECM (HID IF0–3, UAC IF4–6,
  ECM IF7/IF8).
- Host-facing USB exposes UAC audio plus CDC ECM.
- UAC audio bridge and ECM frame bridge run together; verified on hardware for
  both static and runtime builds.

#### Mode `6` - HID + Host ACM + CDC ECM

- Target-facing USB exposes HID plus CDC ECM.
- Host-facing USB exposes CDC ACM and CDC ECM together (EP2 interrupt, EP6
  bidirectional 32 B bulk).
- ECM frames are bridged; raw ACM bytes are available on the host COM port for
  CH9329 commands but there is no ACM byte bridge.

#### Mode `7` - HID + Host ACM + Host ECM + Target ECM bridge

- Host-facing USB exposes CDC ACM plus CDC ECM; target-facing USB exposes HID
  plus CDC ECM (IF4/IF5, EP5 IN notification + EP7 bidirectional 32 B bulk).
- ACM bytes are bridged between host and target ACM ports; ECM frames are
  bridged between host and target ECM ports.
- See `docs/usb-endpoint-map-mode7.md`.

#### Mode `8` - HID + Host NCM + Target NCM bridge

- Host-facing USB exposes CDC-NCM (2 interfaces, EP5 IN notification, EP3 OUT /
  EP4 IN bulk 64 B); target-facing USB exposes HID plus CDC-NCM (IF4/IF5, EP6 IN
  notification, EP5 OUT / EP7 IN bulk 64 B).
- Ethernet frames are carried in single-datagram NTB-16 containers; note the
  target bulk OUT uses EP5 in mode 8, while EP5 is the notification endpoint on
  the host port.
- Windows 11 binds `UsbNcm.sys` in-box on the target port (MS OS descriptor
  `WINNCM` on IF4); macOS and Linux bind `cdc_ncm` on both ports. No CDC-ACM is
  present, so CH9329 commands are not available on a host COM port in this
  mode — use HID feature report `0x30` or BLE.
- See `docs/usb-endpoint-map-mode8.md` and `docs/cdc-ecm-vs-cdc-ncm.md`.

Use this when the firmware should expose ECM networking and when you want runtime-switchable USB profiles.

#### Mode `8` - HID + Host CDC-NCM + Target CDC-NCM Bridge

This is the native Windows NCM profile without a host COM port.

- Target-facing USB exposes HID plus CDC-NCM.
- Host-facing USB exposes CDC-NCM only (no CDC-ACM interface).
- The bridge path is Ethernet over NCM.
- Endpoint map: [usb-endpoint-map-mode8.md](usb-endpoint-map-mode8.md).

#### Mode `9` - HID + Host CDC-ACM + Host CDC-NCM + Target CDC-NCM Bridge

This is the combined ACM+NCM profile.

- Target-facing USB exposes HID plus CDC-NCM (same as mode 8).
- Host-facing USB exposes a CDC-NCM NIC and a CDC-ACM COM port at the same time.
- The bridge path is Ethernet over NCM; the host ACM port is available alongside it.
- Default build mode for `kvmgo`, `keymod-plus` and `keymod-plus-beta`.
- Endpoint map: [usb-endpoint-map-mode9.md](usb-endpoint-map-mode9.md); plan: [acm-ncm-combo-plan.md](acm-ncm-combo-plan.md).

Accepted subcommands:

- no payload or `00`: read current status
- `01 <mode> [flags_lo flags_hi]`: write a persistent mode record into flash
- `02`: clear the stored mode record from flash
- `03`: send status and then reboot immediately

Canonical request payloads are:

```text
[]                     -> read status
[00]                   -> read status
[01, mode]             -> write mode with flags = 0
[01, mode, fl, fh]     -> write mode with explicit 16-bit flags
[02]                   -> clear stored mode record
[03]                   -> acknowledge and reboot
```

### `0x30` Request / Apply Model

The intended host workflow is:

1. Send a read request and inspect supported modes.
2. If needed, send `01 <mode>` to store a new mode selection.
3. Send `03` to reboot and let USB re-enumerate in the new profile.

The write step persists configuration in flash, but the USB-visible descriptor set only becomes authoritative after reset and re-enumeration.

### `0x30` Response Layout

The response is a 12-byte status block:

| Byte | Meaning |
| --- | --- |
| 0 | Status |
| 1 | Compiled mode |
| 2 | Active mode |
| 3 | Stored mode |
| 4 | Config status |
| 5 | Flags low |
| 6 | Flags high |
| 7..10 | Capability mask, little-endian |
| 11 | Reserved |

### `0x30` Field Meanings

#### Byte 0: operation status

This uses the same status codes listed earlier in this document.

- `0x00`: request accepted
- `0xE5`: invalid parameter, unsupported mode, or malformed write request
- `0xE6`: clear operation failed

In practice, a read request should usually return `0x00`.

#### Byte 1: compiled mode

This is the mode baked into the firmware image at build time.

Examples:

- A static Mode `2` build reports compiled mode `2`.
- The default runtime image built from mode 8 (`USB_WORK_MODE=hid_ncm_bridge`)
  reports compiled mode `8`, even when it boots into stored Mode `1`–`7`.

This field answers the question: what binary am I talking to?

#### Byte 2: active mode

This is the mode selected by the firmware configuration layer for current operation.

At boot, it is normally:

- the stored mode, if the running image supports it
- otherwise the compiled mode

This field answers the question: which mode is the firmware currently trying to operate as?

#### Byte 3: stored mode

This is the mode value read from the persistent flash record.

If there is no valid flash record, the implementation falls back to the compiled mode as the stored value reported through this API.

This field answers the question: what mode selection was last saved?

#### Byte 4: config status bitmask

This byte is a bitmask, not an enum.

| Bit | Name | Meaning |
| --- | --- | --- |
| bit 0 | `USB_MODE_CONFIG_STATUS_VALID` | A valid flash record was found and passed CRC / version checks |
| bit 1 | `USB_MODE_CONFIG_STATUS_MISMATCH` | The stored mode exists but the running image did not activate it |

Observed combinations:

| Value | Meaning |
| --- | --- |
| `0x00` | No valid stored record; firmware is using compiled defaults |
| `0x01` | Valid stored record exists and was applied successfully |
| `0x03` | Valid stored record exists, but the running image fell back instead of activating it |

That last case matters when a mode record was written by a runtime-capable image and later the device boots a narrower static image that cannot support the stored selection.

#### Bytes 5-6: flags

This is a 16-bit little-endian flags field stored alongside the selected mode.

Important note: in the current codebase, these flag bits are preserved and reported back, but no documented flag meanings are implemented yet. Host software should currently treat them as reserved unless a separate extension defines them.

#### Bytes 7-10: capability mask

This is a 32-bit little-endian bitmask where bit `n` indicates support for mode `n` in the currently running image.

Examples:

- `0x00000004` means only Mode `2` is supported, because bit 2 is set.
- `0x0000001E` means Modes `1`, `2`, `3`, and `4` are all supported, because bits 1 through 4 are set.
- `0x000001FE` means Modes `1`–`8` are all supported, which is what a
  runtime-profile image (`USB_WORK_MODE_RUNTIME_PROFILES=1`, opt-in; off by default)
  reports.

This field is the safest way for host software to decide which mode values it may request.

### `0x30` Examples

Read status:

```text
Request : 57 AB <addr> 30 00 <sum>
Response: 57 AB <addr> B0 0C <status block...> <sum>
```

Write Mode `3` with zero flags:

```text
Request : 57 AB <addr> 30 02 01 03 <sum>
Response: 57 AB <addr> B0 0C <status block...> <sum>
```

Request reboot after writing:

```text
Request : 57 AB <addr> 30 01 03 <sum>
Response: 57 AB <addr> B0 01 00 <sum>
```

The same state model is also mirrored through the vendor HID Feature report with report ID `0x30`, so desktop tools can manage USB mode selection even when CDC ACM or ECM binding is inconvenient.

### `0x31` System Reset

This is an Openterface extension for triggering a full system reboot. It is primarily used after BLE configuration changes (such as `0x23` BLE Set Name) to ensure all protocol stack state is fully reinitialized.

**Payload format:**

- No payload (empty): normal system reset
- Single `0x00` byte: reset BLE name to factory default (`"KVM-GO"` for KVM-GO, `"Mini-KVM"` for MiniKVM, `"KeyMod"` for KeyMod) before rebooting

**Response:**

- Single byte status (`0x00` = success, `0xE9` = flash erase failed when resetting BLE name)
- Response command byte uses `cmd | 0x80` for success, `cmd | 0xC0` for error
- Device reboots immediately after sending response

**Authority:** accepted over USB and over an owner (long-term-code) BLE link; a guest link is refused with `0xE7` (M2).

**Examples:**

Normal system reset:

```text
Request : 57 AB <addr> 31 00 <sum>
Response: 57 AB <addr> B1 01 00 <sum>
[Device reboots]
```

Reset BLE name to factory default and reboot:

```text
Request : 57 AB <addr> 31 01 00 <sum>
Response: 57 AB <addr> B1 01 00 <sum>
[BLE name reset to factory default (board-specific), device reboots]
```

**Important limitations:**

1. **Immediate reboot**: The device reboots within milliseconds after sending the response. Any pending operations will be aborted.

2. **Connection loss**: If issued over BLE, the connection will be dropped immediately after the response. Host software should expect a disconnection event.

3. **No confirmation**: The command does not wait for acknowledgment from the host. Once sent, the reboot is unconditional.

4. **Use case**: This command is intended for configuration workflows where a full reinitialization is required. For normal operation, the device manages its own state without requiring manual resets.

**When to use:**

- After changing BLE device name with `0x23`
- To reset BLE name to factory default (with `0x00` payload)
- After other configuration changes that require full stack reinitialization
- As a recovery mechanism when the device is in an inconsistent state

### `0x32` Enter ISP Mode

This is an Openterface extension for preparing the device for ISP (In-System Programming) mode entry. The command itself does not enter ISP mode directly (CH32V208 does not support software-triggered ROM bootloader entry); instead, it signals that the host should use the control board to physically enter ISP mode.

**Payload format:**

- No payload required

**Response:**

- Single byte status (`0x00` = success)
- Response command byte uses `cmd | 0x80` for success

**Example:**

```text
Request : 57 AB <addr> 32 00 <sum>
Response: 57 AB <addr> B2 01 00 <sum>
```

**Usage workflow:**

1. Host sends `0x32` to target device (optional preparation step)
2. Host uses control board to enter ISP mode:
   - Control board sets BOOT pin HIGH
   - Control board power cycles target
   - Target boots into ISP bootloader (USB VID:PID `1A86:55E0` or `4348:55E0`)
3. Host flashes firmware using `wchisp`
4. Host uses control board to exit ISP mode:
   - Control board sets BOOT pin LOW
   - Control board power cycles target
   - Target boots normally with new firmware

**Control board commands (via serial at 115200 baud):**

- Enter ISP: `57 AB 00 19 01 01 1D` (BOOT HIGH) + `57 AB 00 1A 01 01 1E` (Power ON)
- Exit ISP: `57 AB 00 19 01 00 1C` (BOOT LOW) + `57 AB 00 1A 01 00 1D` (Power OFF) + `57 AB 00 1A 01 01 1E` (Power ON)

**Tools:**

```bash
# Linux: Use ctrl_board.py tool (auto-detects control board port)
python3 tools/ctrl_board.py flash firmware.bin

# Or step-by-step
python3 tools/ctrl_board.py isp on      # Enter ISP mode
python3 tools/ctrl_board.py isp off     # Exit ISP mode
```

**Important notes:**

1. **Not a direct ISP entry**: The command does not trigger ISP mode directly. CH32V208 does not support the undocumented CH32V003 bootloader entry mechanism.

2. **Requires control board**: This command is part of an automated workflow that uses the dev kit's control board to physically control the BOOT pin during power cycle.

3. **Optional step**: The command is optional — the host can directly use the control board without sending this command first.

4. **Verification**: After flashing, use `0x01` Get Info or `tools/verify_firmware.py` to confirm the new firmware is running.

### `0x33` ISP Debug

This is an Openterface extension for Phase 1 ISP bootloader entry investigation. It provides diagnostic functions to verify hardware capabilities and test bootloader entry mechanisms.

**Payload format:**

- Single byte sub-command:
  - `0x00`: Run Phase 1 diagnostics (safe, no reset)
  - `0x01`: Attempt to enter bootloader (DANGEROUS — will reset if successful)
  - `0x02`: Dump FLASH registers only
  - `0x03`: Test STATR MODE bit only
  - `0x04`: Scan for BOOT_MODEKEYR register

**Response:**

- Single byte status (`0x00` = success, `0xE6` = frame error if bootloader entry fails)
- Response command byte uses `cmd | 0x80` for success, `cmd | 0xC0` for error

**Example:**

Run diagnostics:

```text
Request : 57 AB <addr> 33 01 00 <sum>
Response: 57 AB <addr> B3 01 00 <sum>
```

**Important notes:**

1. **Diagnostic only**: These commands are for investigating CH32V208 bootloader capabilities. They do not provide a production ISP entry mechanism.

2. **Sub-command 0x01 is dangerous**: Attempting to enter bootloader may cause the device to reset. If the mechanism doesn't work (as discovered on CH32V208), the device reboots normally.

3. **Debug output**: Diagnostic functions output detailed information via printf to the debug UART, not back through USB. The response only confirms the command executed.

4. **CH32V208 limitation**: Phase 1 investigation confirmed that CH32V208 does NOT support the CH32V003-style bootloader entry (STATR bit 14 MODE mechanism). The device will reboot normally instead of entering ISP mode.

## Practical Interpretation

For host software, the safest mental model is:

1. Build a CH9329 frame.
2. Send it over BLE or CDC ACM.
3. Wait for a framed response with the same address and command class.
4. Treat keyboard and mouse commands as control-plane messages that are translated into local HID reports by firmware.

This means the protocol is not a raw HID tunnel. It is a small command protocol whose output side happens to be USB HID.

## Limitations And Compatibility Notes

- The implementation is compatibility-oriented, not a bit-for-bit clone of every possible CH9329 feature.
- `0x17`, `0x18`, `0x23`, `0x26`, `0x27`, `0x30`, `0x31`, `0x32`, and `0x33` are project-specific extensions.
- Outbound response payloads are capped at 58 bytes by the response packet buffer.
- The current keyboard path assumes explicit key-release reports from the sender.
- BLE-related commands (`0x22`, `0x23`) require `ENABLE_BLE` compile-time option. If BLE is disabled, these commands return `0xE3` (unsupported command).
- After changing BLE device name with `0x23`, the device automatically reboots to fully apply the change. The response is sent before reboot, so the host will receive confirmation before the device disconnects.
- The mouse extension (Button 4/5 + AC Pan) requires the host to check the `GET_INFO`/`0x81` capability bit. It is available on the relative mouse path on all builds; in stylus builds (`ENABLE_STYLUS=1`) the absolute EP3 pen collection cannot carry it. See [ch9329-mouse-extension.md](ch9329-mouse-extension.md).

## Code Anchors

The authoritative implementation is in these files:

- `APP/include/usbd_composite_km.h`
- `APP/usbd_compostie_km.c`
- `APP/keyboard_handler.c`
- `APP/mouse_handler.c`
- `APP/include/mouse_handler.h`
- `APP/usbd_desc.c`
- `APP/ch32v20x_usbfs_device.c` (`USBFS_PushConnectionStatusUpdate`)
- `APP/include/ecm_ip_config.h`
- `APP/ecm_ip_config.c`
- `APP/ecm_bridge.c`
