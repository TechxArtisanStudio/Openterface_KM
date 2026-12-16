# BLE GATT UUID migration plan

- Date: 2026-12-16
- Status: **In progress** — P0 host tooling centralised, P1 dual-service firmware
  and P2 host lookup (in-repo tools/tests + macOS / Android / iOS / iPadOS apps)
  implemented; P3 (retire legacy service) pending host app releases
- Baseline: `64558ba` (main)
- Scope: BLE builds only — `kvmgo` (`BOARD_VERSION=1`) and the KeyMod family
  `keymod-plus`, `keymod-plus-beta`, `keymod-mini` (`BOARD_VERSION=3`).
  `minikvm` (`BOARD_VERSION=2`) builds with `ENABLE_BLE=0` and is unaffected.
- Decision: replace the WCH rawpass 16-bit UUIDs (`FFF0/FFF1/FFF2`) with **one
  shared 128-bit UUID family for every BLE product**. Product-line identity is
  not encoded in the UUID; the service UUID only says "this device belongs to
  the Openterface KM family and speaks the KVM rawpass protocol".

---

## 1. Summary

| Role | Today | After (slot + shared base) |
|---|---|---|
| Primary service | `0xFFF0` | `00000001-e3ec-4c1b-96b1-29195b8d5096` |
| TX notify (dev → host) | `0xFFF1` | `00000002-e3ec-4c1b-96b1-29195b8d5096` |
| RX write (host → dev) | `0xFFF2` | `00000003-e3ec-4c1b-96b1-29195b8d5096` |
| DFU_CTRL (planned OTA) | `0xFFF3` (planned) | `00000004-e3ec-4c1b-96b1-29195b8d5096` (reserved) |
| DFU_DATA (planned OTA) | `0xFFF4` (planned) | `00000005-e3ec-4c1b-96b1-29195b8d5096` (reserved) |

What changes:

- Firmware GATT attribute table, write-callback gate, advertising payload.
- Host-side UUID constants: 12 Python files + 4 test files + 11 docs in this
  repo (centralised into one module first), and the four sibling host apps
  (KeyCmd macOS / Android / iOS, Openterface iPadOS) that scan for `FFF0`.
- Device Information strings filled per product (optional, recommended).

What does **not** change: CH9329 frames, BLE-Eth tunnel frames, pairing
commands (`0x22 ...`), encryption permissions, bond storage, OTA command
words, MTU/connection policy. No protocol branch in `APP/` or `Profile/` reads
the UUID value (verified by grep: the only hits are the UUID arrays in
[ble_usb_service.c:44-53](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L44-L53)
and the advertisement in [peripheral.c:179-193](file:///Users/txa/project/Openterface_KM/APP/peripheral.c#L179-L193)).

The base value above is a one-time random v4 UUID (version nibble `4`, variant
nibble `9`). **Freeze it once confirmed** and never regenerate per product.

---

## 2. Current state (verified)

| Item | Fact | Evidence |
|---|---|---|
| Service / TX / RX | `0xFFF0` / `0xFFF1` / `0xFFF2`, 2-byte arrays | [ble_usb_service.c:44-53](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L44-L53) |
| UUID space | `0xFFF0–0xFFFF` is the SIG-reserved block, not an assignable vendor range; also the WCH rawpass demo default, shared by many WCH designs | — |
| Advertisement | 7-byte static prefix: Flags + `GAP_ADTYPE_16BIT_MORE` + `0xFFF0` taken from the dead SimpleProfile macro | [peripheral.c:179-193](file:///Users/txa/project/Openterface_KM/APP/peripheral.c#L179-L193), [gattprofile.h:36](file:///Users/txa/project/Openterface_KM/Profile/include/gattprofile.h#L36) |
| Advert rebuild | `advertDataLen = 7u` hardcoded, name appended after it | [peripheral.c:779-788](file:///Users/txa/project/Openterface_KM/APP/peripheral.c#L779-L788) |
| Attribute table | 7 entries, all types 2-byte; service value is `{ATT_BT_UUID_SIZE, ble_usb_ServiceUUID}` | [ble_usb_service.c:74-142](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L74-L142) |
| Write callback gate | CCCD handling **and** RX data dispatch both sit inside `if (pAttr->type.len == ATT_BT_UUID_SIZE)` | [ble_usb_service.c:260-287](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L260-L287) |
| RX handle check | `pAttr->handle == ble_usb_ProfileAttrTbl[RAWPASS_RX_VALUE_HANDLE].handle` | [ble_usb_service.c:279](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L279) |
| Notify path | Single fixed TX handle and single `ble_usb_TxCCCD` | [ble_usb_service.c:334-360](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L334-L360) |
| Security posture | TX CCCD: read/write/encrypt-write; RX value: write + encrypt-write | [ble_usb_service.c:120-138](file:///Users/txa/project/Openterface_KM/Profile/ble_usb_service.c#L120-L138) |
| DIS strings | Model / Serial / Firmware / Hardware / Software / Manufacturer are all placeholder literals (`"Model Number"` …) | [devinfoservice.c:97-118](file:///Users/txa/project/Openterface_KM/Profile/devinfoservice.c#L97-L118) |
| Product table | BLE on: `kvmgo`, `keymod-plus`, `keymod-plus-beta`, `keymod-mini`; BLE off: `minikvm` | [build/makefile:46-73](file:///Users/txa/project/Openterface_KM/build/makefile#L46-L73) |
| Default BLE names | `KVM-GO` (v1), `KeyMod` (all three v3 SKUs) | [build/makefile:157-163](file:///Users/txa/project/Openterface_KM/build/makefile#L157-L163) |
| Stack support | `ATT_UUID_SIZE 16`, `GAP_ADTYPE_128BIT_MORE 0x06`, `GAP_ADTYPE_128BIT_COMPLETE 0x07`, `GAP_ADTYPE_SERVICE_DATA_128BIT 0x21` | [wchble.h:590-592, 973-997](file:///Users/txa/project/Openterface_KM/LIB/wchble.h#L590-L592) |
| Host duplication | 12 files hardcode `0000fff0/1/2-0000-1000-8000-00805f9b34fb`: `kvmgo_tool.py`, `tools/ble_eth_tunnel.py`, `tools/ble_tx_timing.py`, `tools/ble_diag_probe.py`, `tools/debug_ble_eth.py`, `tools/debug_ecm_path.py`, `tools/debug_ports.py`, `tests/regression/conftest.py`, `tests/test_ble_connection.py`, `tests/test_guest_authority_gate.py`, `tests/test_tunnel_full.py`, `tests/test_usb_mode_ble_windows.py` | grep |
| Docs to update | 11 files mention `FFF0/1/2`, notably [ble-eth-protocol.md](ble-eth-protocol.md), [pairing_code_guide.md](pairing_code_guide.md), [keymod-network-configuration.md](keymod-network-configuration.md), [ble-ota-design.md](ble-ota-design.md), [ble-pairing-design.md](ble-pairing-design.md) | grep |

---

## 3. UUID family rule

128-bit vendor UUIDs are the correct space for an unassigned vendor service:
no SIG membership or 16-bit base UUID is required, and collision with the many
`0xFFF0` WCH clones disappears.

Structure:

```
<slot: 8 hex> - e3ec - 4c1b - 96b1 - 29195b8d5096
```

- The **tail** (`e3ec-4c1b-96b1-29195b8d5096`) is the family identifier. Every
  BLE SKU shares it; host software filters on it to recognise "this class of
  device".
- The **slot** allocates a function inside the family. Slots are never reused.
  `0001..0003` are the data path; `0004..0005` are reserved for the OTA design
  so it does not need a second namespace.

Wire byte order: ATT/GATT carries UUIDs little-endian. For
`00000001-e3ec-4c1b-96b1-29195b8d5096` the C array is:

```c
{0x96, 0x50, 0x8d, 0x5b, 0x19, 0x29, 0xb1, 0x96,
 0x1b, 0x4c, 0xec, 0xe3, 0x01, 0x00, 0x00, 0x00}
```

(Slot `0002`/`0003` differ only in byte 12: `0x02`/`0x03`.)

Do **not** create a SIG-base alias such as `0000XXXX-0000-1000-8000-00805f9b34fb`
with a self-chosen 16-bit value: that form is only valid for SIG-assigned
16-bit UUIDs.

---

## 4. Firmware changes

### 4.1 Single source header — `APP/include/ble_uuids.h` (new)

```c
/* Shared family tail: e3ec-4c1b-96b1-29195b8d5096; slot in the top 32 bits */
#define BLE_UUID_SERVICE_128  { 0x96,0x50,0x8d,0x5b,0x19,0x29,0xb1,0x96, \
                                0x1b,0x4c,0xec,0xe3,0x01,0x00,0x00,0x00 }
#define BLE_UUID_TX_128       { 0x96,0x50,0x8d,0x5b,0x19,0x29,0xb1,0x96, \
                                0x1b,0x4c,0xec,0xe3,0x02,0x00,0x00,0x00 }
#define BLE_UUID_RX_128       { 0x96,0x50,0x8d,0x5b,0x19,0x29,0xb1,0x96, \
                                0x1b,0x4c,0xec,0xe3,0x03,0x00,0x00,0x00 }
```

Both firmware and the host constant module derive from this table; no other C
file may spell a UUID literal. Keep the legacy `0xFFF0/1/2` values here too
while the transition window lasts.

### 4.2 `Profile/ble_usb_service.c`

1. UUID arrays: `const uint8_t ble_usb_ServiceUUID[ATT_UUID_SIZE] = BLE_UUID_SERVICE_128;`
   same for `RxCharUUID` / `TxCharUUID`; `ble_usb_Service = {ATT_UUID_SIZE, ble_usb_ServiceUUID}`.
   Declaration attributes (`primaryServiceUUID`, `characterUUID`,
   `clientCharCfgUUID`) stay 2-byte — only the service value and the two
   characteristic value types become 16-byte.
2. `ble_usb_WriteAttrCB`: move the RX dispatch **out** of the 16-bit branch so
   it no longer depends on the type length:

```c
if (pAttr->type.len == ATT_BT_UUID_SIZE) {
    uint16_t uuid = BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]);
    if (uuid == GATT_CLIENT_CHAR_CFG_UUID) { /* CCCD unchanged */ }
}
if (pAttr->handle == ble_usb_ProfileAttrTbl[RAWPASS_RX_VALUE_HANDLE].handle) {
    /* existing BLE_USB_EVT_BLE_DATA_RECIEVED dispatch */
}
```

   `ble_usb_ReadAttrCB` only serves the CCCD and can stay as is.
3. Permissions are copied unchanged onto the new characteristics:
   TX value notify-only; TX CCCD `READ|WRITE|ENCRYPT_WRITE`; RX value
   `WRITE|ENCRYPT_WRITE`. Pairing/authority behaviour is untouched.
4. **Dual-service window only** (see §7): register a second, legacy attribute
   table with its own RX value buffer, TX dummy value and its own
   `gattCharCfg_t legacy_TxCCCD[4]`. Then:
   - RX dispatch must accept the RX handle of *either* table;
   - `ble_usb_notify_is_ready()` returns true if *either* CCCD has notify on;
   - `ble_usb_notify()` picks the TX handle of the table whose CCCD is
     subscribed (new table preferred). Sending to an unsubscribed handle
     silently fails, so this selection is mandatory, not cosmetic.
   Do not share one CCCD between the two tables.

### 4.3 `APP/peripheral.c` — advertising

Replace the static 7-byte prefix with the 128-bit service UUID and use
`GAP_ADTYPE_128BIT_COMPLETE` (`0x07`).

**Final mode (single service)** — 31-byte legacy advertisement:

| Bytes | Field |
|---|---|
| `02 01 06` | Flags: LE General Discoverable, BR/EDR not supported |
| `11 07` + 16-byte UUID (LE) | Complete 128-bit service UUID list (18 bytes) |
| `len+1 09` + name (optional) | Complete local name, only if `21 + 2 + len <= 31` |

- Fixed prefix length `21`; name fits in the advertisement for `len <= 8`
  (`KVM-GO`, `KeyMod` = 6 → 29 bytes). Custom names up to 20 chars live in the
  scan response only, exactly as today.
- `Peripheral_RebuildAdvertData()` must reset `advertDataLen` to `21`, not `7`
  ([peripheral.c:779](file:///Users/txa/project/Openterface_KM/APP/peripheral.c#L779)).

**Dual-service transition mode**:

| Bytes | Field |
|---|---|
| `02 01 06` | Flags (3) |
| `03 02 F0 FF` | Legacy 16-bit service UUID, more list (4) |
| `11 07` + 16-byte UUID (LE) | 128-bit service UUID, complete list (18) |

Total 25 bytes → no room for a 6-char name in the advertisement; the name stays
in the scan response (`name + connection interval [+ TX power]`, already
built by `Peripheral_RebuildAdvertData`). Active scanners (bleak default,
iOS/Android) merge scan response, so discovery by name still works. Prefix
length becomes `25`.

**Budget rule** (do not exceed 31 bytes):

| Layout | Adv bytes | Name in adv? |
|---|---|---|
| Flags + 128-bit + name | 21 + 2 + len | len ≤ 8 |
| Flags + 16-bit + 128-bit | 25 | no (len ≤ 4 only) |
| Flags + 128-bit + 16-bit + name (any real name) | > 31 | impossible |

Also drop `SIMPLEPROFILE_SERV_UUID` from the advertisement: it was the dead
SimpleProfile macro that happened to equal the service UUID. The
`SimpleProfile_*` calls in `peripheral.c` are no-ops (registration commented
out in `gattprofile.c`) and stay untouched or are deleted separately.

### 4.4 `Profile/devinfoservice.c` — product identity (recommended, not required)

Fill the placeholder strings per `PRODUCT`/`BOARD_VERSION` so a host app can
tell `KVM-GO` from `KeyMod Plus` / `KeyMod Plus Beta` / `KeyMod Mini` after
connecting, without giving each SKU its own UUID:

| Characteristic | Value |
|---|---|
| Model Number (`0x2A24`) | `KVM-GO` / `KeyMod Plus` / `KeyMod Plus Beta` / `KeyMod Mini` |
| Firmware Revision | build version string |
| Manufacturer Name | `Openterface` |

Same `#if` style as `BLE_DEVICE_NAME` (`-DBLE_DEVICE_NAME="\"$(BLE_NAME)\""`,
[build/makefile:335](file:///Users/txa/project/Openterface_KM/build/makefile#L335)).

### 4.5 Cost

- +42 bytes of `.rodata` (3 UUIDs × 14 extra bytes) in single mode; the legacy
  table in dual mode adds one 7-entry attribute table and a 4-slot CCCD array.
- No protocol buffers duplicated, no new task, no RAM-layout change. BLE
  builds sit at 80–94% RAM; this change is noise against that.

---

## 5. Host / tooling changes

### 5.1 This repo (tools, tests, docs)

1. **`tools/ble_uuids.py` (new)** — single source:

```python
SERVICE_UUID = "00000001-e3ec-4c1b-96b1-29195b8d5096"
TX_CHAR_UUID = "00000002-e3ec-4c1b-96b1-29195b8d5096"   # notify, dev -> host
RX_CHAR_UUID = "00000003-e3ec-4c1b-96b1-29195b8d5096"   # write,  host -> dev
LEGACY_SERVICE_UUID = "0000fff0-0000-1000-8000-00805f9b34fb"
LEGACY_TX_CHAR_UUID = "0000fff1-0000-1000-8000-00805f9b34fb"
LEGACY_RX_CHAR_UUID = "0000fff2-0000-1000-8000-00805f9b34fb"
```

2. Replace the hardcoded constants in the 12 files listed in §2 with imports
   (tools under `tools/` add the repo root to `sys.path`; `kvmgo_tool.py` sits
   at the root). `kvmgo_tool.py` also prints `FFF2` in error strings.
3. Discovery (`tools/ble_eth_tunnel.py:_device_matches`,
   `tests/test_usb_mode_ble_windows.py`, `tests/test_guest_authority_gate.py`):
   match the new 128-bit UUID first, then legacy while in transition; name
   aliases stay as a fallback.
4. Update the 11 docs in §2 where they describe the transport table or the
   scan filter; [ble-ota-design.md](ble-ota-design.md) moves its planned
   `FFF3/FFF4` to slots `0004/0005`.
5. **GATT cache after OTA**: iOS/Android/macOS cache the service table per
   peripheral. After flashing the new firmware on an already-paired phone or
   Mac, the app must clear its GATT cache (or unpair/re-pair); otherwise it
   may still see only `FFF0`. Not a firmware bug, but it will be reported as
   one — document it in the pairing/user guide.

### 5.2 Sibling host apps (separate repos, must ship before P3)

The real host apps live outside this repo and hardcode the legacy UUIDs today:

| Repo | File | What to change |
|---|---|---|
| `Openterface_KeyCmd_MacOS` | `Sources/KeyCmdCore/Transport/BLETransport.swift:23-25` | `GATT.service/notify/write` (`CBUUID(string: "FFF0"/"FFF1"/"FFF2")`) → full 128-bit UUIDs; keep legacy set for fallback |
| | `Sources/KeyCmdCore/Transport/BLEScanFilter.swift:19,40-46` | scan-filter `service` and `matches(serviceUUIDs:)` — match new UUID first, then legacy |
| | `Tests/KeyCmdCoreTests/TransportTests.swift`, `scripts/ble_units.swift`, `scripts/ble_port_pair.swift`, `scripts/ble_rename.swift` | test fixtures and bench scripts |
| `Openterface_KeyCmd_Android` | `app/src/main/java/com/openterface/keymod/BluetoothService.java:42-43` | `WRITE_CHARACTERISTIC_UUID` / `NOTIFY_CHARACTERISTIC_UUID`; note line 41 `SERVICE_UUID = 0000ffe0-…` is unused today — replace with the new service UUID and use it for filtering |
| `Openterface_KeyCmd_iOS` | `KeyCmd/Managers/BLEManager.swift:376` (+ `KeyCmdTests/BLEManagerTests.swift`) | `serviceUUID = CBUUID(string: "FFF0")` and characteristic lookup |
| `Openterface_iPadOS` | `Openterface_iOS/Features/Bluetooth/BluetoothConnectionManager.swift:59` | `fff2CharacteristicUUID = CBUUID(string: "FFF2")` and the service/notify lookups nearby |

`CBUUID(string: "FFF0")` equals the full `0000fff0-…` value; for 128-bit UUIDs
the full string must be used in both the scan filter (`scanForPeripherals`) and
characteristic lookup. User-facing error strings that name `FFF1`/`FFF2` should
be updated at the same time so diagnostics match the new names.

---

## 6. Verification plan

| Gate | Check |
|---|---|
| Build | `./build.sh all` — all 5 targets green, zero warnings; sizes within the recorded envelope. Restore `build/.build-config.stamp` afterwards (tracked generated file). |
| GATT table | nRF Connect / bleak: primary service is the 128-bit UUID with TX (notify) + CCCD and RX (write) characteristics; in dual mode `FFF0` is still listed with the same two characteristics. |
| Security | Unbonded write to the new RX → ATT `0x0F`; unbonded CCCD write → `0x0F`; after PIN pairing both succeed. |
| Data path | `GET_INFO 0x01` over RX/TX returns the expected frame; HID mouse/keyboard works; BLE-Eth tunnel ping + SSH smoke. |
| Dual-service isolation | Subscribe on the legacy TX, send on legacy RX → works; subscribe on new TX → works; mixed (write new RX, listen legacy TX) behaves as designed by the CCCD selection rule. |
| Host tools | `kvmgo_tool.py info`, `tools/ble_eth_tunnel.py` scan/connect, `tools/ble_tx_timing.py` sample run. |
| Tests | `pytest -m formula`; unit tests. On macOS terminals the BLE scan tests abort inside CoreBluetooth (exit 137) — run with `--ignore=tests/test_ble_connection.py --ignore=tests/test_ble_eth_ssh.py --ignore=tests/test_eth_bridge.py` and `OPENTERFACE_BLE_NAME` set. Bench tests need hardware. |

Acceptance: a stock phone/desktop scanner recognises the device by the 128-bit
service UUID alone, and all data-path checks above pass in both legacy and new
service.

---

## 7. Rollout phases

| Phase | Firmware | Host tools / apps | Exit criterion |
|---|---|---|---|
| **P0 — centralise** | no wire change | add `ble_uuids.py`, switch in-repo files to import it, keep values `FFF0/1/2` | tools/tests unchanged on the wire; diff is mechanical |
| **P1 — dual service** | new 128-bit table + legacy table; adv = Flags + 16-bit + 128-bit; both permission sets copied | unchanged | old tools and shipping apps still pass; new UUID visible and usable on bench |
| **P2 — host switch** | unchanged | in-repo tools/tests/docs prefer 128-bit with legacy fallback; host apps (§5.2) add 128-bit lookup with legacy fallback and ship | tools work against P1 and P3 firmware; apps on store speak both |
| **P3 — retire legacy** | drop legacy table; adv = Flags + 128-bit + name (21-byte prefix) | drop fallback | every host app in §5.2 has shipped 128-bit support, or field units are out of support |

- **Rollback**: every phase is a normal firmware image; flashing the previous
  image restores the old UUIDs. Bond storage (SNV) is keyed by peer identity,
  not by UUID, so bonds survive both directions.
- **P3 gate is external**: any third-party host app that scans for `FFF0`
  must release first. If that is not visible, stay on P1/P2 indefinitely — the
  dual-service state is a valid end state.

---

## 8. Risks and open questions

| # | Question | Default if unanswered |
|---|---|---|
| 1 | Confirm the base tail `e3ec-4c1b-96b1-29195b8d5096` (or supply another). | Use the value above; freeze before P1. |
| 2 | Keep the legacy `FFF0` service in the field? | Yes — dual service through P2; P3 only after the host apps ship 128-bit support. |
| 3 | Dual-mode advertisement has no name (25 bytes). Acceptable for passive-only scanners? | Accept: name stays in scan response; active scanners see it. |
| 4 | Fill DIS Model strings per SKU? | Yes, in P1; no UUID impact. |
| 5 | Distinguish `KeyMod Plus / Plus Beta / Mini` before connecting (all default name `KeyMod`)? | Use DIS Model Number after connect; optionally override `BLE_NAME` per PRODUCT. |

## 9. Work breakdown

- [x] P0: `tools/ble_uuids.py`; refactor in-repo tools/tests + `kvmgo_tool.py` to import it.
- [x] P1: `APP/include/ble_uuids.h`; `ble_usb_service.c` 128-bit table + write
      callback fix; second legacy table + CCCD/handle selection in
      `ble_usb_notify*`; `peripheral.c` dual adv layout.
- [x] P1 build: `./build.sh all` — all 5 targets succeed (keymod-mini `text 238596 data 1252 bss 60628`).
- [ ] P1 bench: hardware GATT/security/data-path/dual-service checks on a real unit.
- [ ] P1 optional: DIS Model Number strings per SKU (`Profile/devinfoservice.c`).
- [x] P2 in-repo: `tools/ble_eth_tunnel.py`, `kvmgo_tool.py`, `tools/ble_*`, `tests/*` prefer 128-bit with
      legacy fallback; docs updated (`ble-eth-protocol.md`, `pairing_code_guide.md`,
      `keymod-network-configuration.md`). `pytest -m formula`: 24 passed.
- [x] P2 host apps (§5.2) source: macOS `BLEUuids.swift` + `BLETransport`/`BLEScanFilter` (+ scripts,
      `swift test`: 834 passed); Android `BluetoothService.java` (discover/notify/write fallback);
      iOS `BLEManager.swift` (`BLEUuids`, discovery/notify/write fallback); iPadOS
      `BluetoothConnectionManager.swift` (service-UUID discovery + write fallback).
- [ ] P2 host apps: build, bench-test and ship macOS / Android / iOS / iPadOS releases.
- [ ] P3 (gated): remove legacy table; single 128-bit adv layout; drop fallback.
- [ ] Update `docs/README.md` index and the pairing user guide GATT-cache note.
