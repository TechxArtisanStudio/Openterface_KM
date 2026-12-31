# Guest (Temporary Share) Authority Gating Plan

> **Superseded (2026-12-09, updated 2026-12-10):** the §2/§3 gate `bondCount <= 1` is wrong as an
> identity test — an owner with a Mac and an iPhone always has two bonds and is
> then locked out with no BLE-side way back. The current model is revision 4
> ("M2"): the verdict comes from **which credential the link paired with**, and
> an invite-paired link is a RAM-only guest. Read
> [ble-owner-authority-plan-m2-guest-isolation.md](ble-owner-authority-plan-m2-guest-isolation.md)
> for the model and
> [ble-guest-authority-closure-plan.md](ble-guest-authority-closure-plan.md) for
> what is still open. This document is kept for the requirement list and the
> command inventory, which every later revision reuses unchanged.

- Date: 2026-12-09
- Status: **Superseded** — the §4.1 core scope shipped in the firmware, but the
  judgement it shipped with has been replaced twice (`bondCount <= 1` → per-link
  `0x22 0x0E` unlock → per-pairing credential). The command inventory is still
  the reference: note that `0x30`, `0x33` and `0x19` are listed here but were
  never actually gated — that is the P0 item in the closure plan. §6 bench
  matrix partly run (see M2-1..M2-16); §8 optional items not done.
- Related: [ble-pairing-and-sharing-mechanism.md](ble-pairing-and-sharing-mechanism.md),
  [ble-pairing-design.md](ble-pairing-design.md)
- Suggested branch: `feature/ble-guest-authority-gating`
- Applies to: KeyMod (`BOARD_VERSION=3`) and other `ENABLE_BLE` builds

---

## 1. Background and Goals

A phone that bonds with the one-time invite code (`0x22 0x0A`) is a **guest**.
A guest may share control (HID, BLE-ETH data, read-only queries) but must have
**no management authority**:

| # | Requirement | Commands |
|---|---|---|
| R1 | A guest must not re-share the device | `0x22 0x0A` (issue invite), `0x22 0x0B` (cancel invite/window), `0x22 0x0D` (open handover window, drops the live link) |
| R2 | A guest must not change, reset or read the pairing PIN | `0x22 0x02` (factory reset: clears PIN override, erases all bonds, reboots), `0x22 0x04` (set PIN), `0x22 0x07` (read PIN) |
| R3 | A guest must not rename the device | `0x23` (rename, reboots 500 ms later), `0x31` payload `0x00` (resets the name, reboots) |
| R4 | A guest must not change the network IP configuration | `0x26` (ECM IP, USB/CH9329 path), BLE-ETH `SET_ECM_IP` (sub-commands `0x00/0x01/0x02/0x04`), BLE-ETH `SET_DEFAULT` (default target IP/port) |

**Non-goal:** the guest's control capability itself (keyboard/mouse injection,
BLE-ETH tunnel, `0x03/0x06/0x09/0x0C/0x27` reads) is unchanged — sharing exists
so the other person can operate the KVM.

---

## 2. Root Cause: the ROM Cannot Identify a Bond

Tagging guest bonds by identity hits two hard constraints:

1. **No bond enumeration or identity resolution.** BondMgr exports only
   `SetParameter / GetParameter / PasscodeRsp / PeriSecurityReq` and related
   calls (see `LIB/wchble_rom.h`), and `linkDB` exposes only
   `State / Register / PerformFunc`. There is no `ResolveAddr`, no bond-record
   read.
2. **Peer addresses rotate.** Addresses in pairing and link events are the
   peer's RPA for that moment; iOS/Android rotate them. The existing handover
   window's `g_owner_addr` match only works within tens of seconds (see
   `APP/peripheral.c`); using it for a persistent security decision is
   bypassable.

**Conclusion: do not identify the sender; gate on a state that is always
knowable — whether the device is currently shared.**

---

## 3. Criterion: Fail-closed Bond Count

Single criterion: `GAPBOND_BOND_COUNT` (already used by the pairing-mode
refresh in `APP/peripheral.c`).

- BLE commands reach the business layer only on an encrypted link (GATT
  encrypt-write permissions plus the application backstop).
- `bondCount == 1`: the only bond is the owner, so the encrypted sender must
  be the owner → allow.
- `bondCount >= 2`: at least one guest bond exists and the ROM cannot say
  which link is which → **deny** (fail closed).
- USB is always allowed (plugging in is proof of possession and the recovery
  path).

```mermaid
flowchart TD
    A[Authority command arrives] --> B{Origin}
    B -- USB --> ALLOW[Execute]
    B -- BLE --> C{bondCount}
    C -- "== 1 (owner only)" --> ALLOW
    C -- ">= 2 (guest present)" --> DENY[Return DENIED<br/>no flash write / reboot / invite]
```

**The main flow is unaffected:** issuing an invite (`0x0A`) happens before the
guest bonds, when `bondCount` is still 1 (or 0), so the owner can share from
the phone as before. The device enters the "shared" state only after the guest
pairs.

---

## 4. Permission Matrix

### 4.1 Core scope (this plan)

| Command | Purpose | Before | New rule | Refusal |
|---|---|---|---|---|
| `0x22 0x02` | Factory-reset security | USB/encrypted BLE | USB; BLE only if `bondCount==1` | `0xE7` |
| `0x22 0x04` | Set PIN | USB/encrypted BLE | same | `0xE7` |
| `0x22 0x07` | Read effective PIN | USB/encrypted BLE | same (prevents a guest learning the PIN and re-pairing as owner) | `0xE7` |
| `0x22 0x0A` | Issue one-time invite | USB/encrypted BLE | same | `0xE7` |
| `0x22 0x0B` | Cancel invite/window | USB/encrypted BLE | same | `0xE7` |
| `0x22 0x0D` | Open handover window | USB/encrypted BLE | same | `0xE7` |
| `0x23` | Set BLE name | USB/encrypted BLE | same | `0xE7` |
| `0x26` | Set ECM IP (`0x00/0x01/0x02/0x03`) | USB/encrypted BLE | same | `0xE7` |
| `0x31` | Reboot; payload `0x00` also resets the name | USB/encrypted BLE | same | `0xE7` |
| BLE-ETH `SET_ECM_IP` | Set ECM IP (frame shapes 1/9/13/21) | BLE only | BLE only if `bondCount==1` | `0xEA` |
| BLE-ETH `SET_DEFAULT` | Set default target IP/port | BLE only | same | `0xEA` |

### 4.2 Unchanged

| Command | Reason |
|---|---|
| `0x22 0x03/0x06/0x09/0x0C` | Read-only; the app needs the status |
| `0x22 0x05/0x08` | Already USB-only |
| `0x27`, BLE-ETH `GET_ECM_IP/GET_DEFAULT` | Read-only |
| HID (`0x02-0x05`), BLE-ETH `CONNECT/DATA/PING/NET_PING` | The guest's core control capability |
| `0x19`, `0x30`, `0x17` | Out of scope here; see §8 |

### 4.3 New status codes

| Constant | Value | File |
|---|---|---|
| `STATUS_ERR_DENIED` | `0xE7` (E1-E6/E9-EB taken; E7 free on CH9329) | `APP/include/usbd_composite_km.h` |
| `BLE_ETH_STATUS_DENIED` | `0xEA` (E7 is `CONN_FULL` on BLE-ETH) | `APP/include/ble_eth_protocol.h` |

The two protocol families already share overlapping values (e.g. `0xE9`); the
app parses each protocol separately.

---

## 5. Implementation Steps

> No new source files; `build/APP/subdir.mk` unchanged.

- [x] **5.1 Status codes**: `STATUS_ERR_DENIED 0xE7` (both blocks in
  `usbd_composite_km.h`); `BLE_ETH_STATUS_DENIED 0xEA` in
  `ble_eth_protocol.h`.
- [x] **5.2 Shared predicate** (`APP/peripheral.c`, declared in
  `peripheral.h`):

  ```c
  /* Authority = credential / identity / configuration commands. USB is always
   * trusted. Over BLE the sender can only be the owner while exactly one bond
   * exists: with >=2 bonds a guest bond is present and the ROM offers no way
   * to tell owner from guest link (no bond enumeration, no identity
   * resolution; peer RPAs rotate), so fail closed. */
  uint8_t Peripheral_AuthorityAllowed(void)
  {
      uint8_t cnt = 0;
      if (g_ble_ch9329_response == BLE_CH9329_RESP_USB)   return 1u;
      if (g_ble_ch9329_response != BLE_CH9329_RESP_BLE)   return 0u;
      (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &cnt);
      return (cnt <= 1u) ? 1u : 0u;
  }
  ```

- [x] **5.3 BLE-ETH frames carry the origin tag**: both `BLE_Eth_Parse()`
  call sites in `ble_usb_ServiceEvt` wrap the call with
  `Peripheral_SetBleCh9329Response(BLE_CH9329_RESP_BLE)` and restore
  `BLE_CH9329_RESP_USB`, matching the CH9329 branch. The tag is only used for
  the authority check; those replies go through `tx_queue`.
- [x] **5.4 `0x22` sub-commands**: guard added at the top of each authority
  case in `Peripheral_SecurityCommand()` (`0x02/0x04/0x07/0x0A/0x0B/0x0D`),
  before any flash write, factory reset, window open or scheduled reboot.
- [x] **5.5 `0x23` / `0x26` / `0x31`**: same guard in `usbd_compostie_km.c`,
  wrapped in `#ifdef ENABLE_BLE` so non-BLE builds are unaffected. For `0x26`
  the guard runs before the "reply success, then write flash" sequence.
- [x] **5.6 BLE-ETH commands**: guard in `dispatch_frame()` for `SET_ECM_IP`
  and `SET_DEFAULT`; refusal pushes a `*_RESP` frame with
  `BLE_ETH_STATUS_DENIED` and writes nothing.
- [ ] **5.7 Companion apps** (KeyCmd iOS / Android, keymod-test):
  **not done (separate repositories)** — parse `0xE7`/`0xEA`, show "device is
  shared, use USB", disable rename/network pages while `bondCount>=2`.
- [x] **5.8 Documentation**: mechanism document (`§6`, `§7.2`, new `§7.6`,
  troubleshooting, T19-T24), `pairing_code_guide.md`,
  `ble-pairing-security-user-guide.md`, `ch9329-communication-protocol.md`,
  `ble-eth-protocol.md`, this plan.
- [x] **5.9 Build**: `./build.sh all` passes; bench part per §6 is user-run.

---

## 6. Test Matrix

Setup: phone A (owner, fixed PIN) and phone B (guest, invite code);
`max_bonds >= 2`. Observe BLE with the app plus keymod-test.

| # | Scenario | Expected |
|---|---|---|
| A1 | `bondCount=1` (A only), BLE `0x0A` | Succeeds; invite + window normal (sharing flow regression) |
| A2 | A+B bonded, B sends `0x22 0x0A` | `0xE7`; no invite, no window, A stays connected |
| A3 | B sends `0x22 0x02` | `0xE7`; bond count and PIN override unchanged, no reboot |
| A4 | B sends `0x22 0x04` / `0x22 0x07` | `0xE7`; PIN unchanged; new pairings still validate the old PIN |
| A5 | B sends `0x22 0x0B` / `0x22 0x0D` | `0xE7`; A's link not dropped, window state unchanged |
| A6 | B sends `0x22 0x03/0x06/0x09/0x0C` | Normal replies (reads kept) |
| N1 | `bondCount=1`, BLE `0x23` rename | Succeeds (regression) |
| N2 | A+B bonded, B sends `0x23` | `0xE7`; name unchanged, no reboot |
| N3 | B sends `0x31` (including payload `0x00`) | `0xE7`; name not reset, no reboot |
| I1 | `bondCount=1`, BLE `0x26` set IP | Succeeds (regression) |
| I2 | B sends `0x26` (`0x00/0x01/0x02/0x03` each) | `0xE7`; flash untouched, `0x27` reads old values |
| I3 | B sends BLE-ETH `SET_ECM_IP` (all four frame shapes) | `0xEA`; `GET_ECM_IP` reads old values |
| I4 | B sends BLE-ETH `SET_DEFAULT` | `0xEA`; `GET_DEFAULT` reads old values |
| I5 | B sends BLE-ETH `GET_ECM_IP` / `GET_DEFAULT` / `PING` / tunnel data | Normal |
| U1 | USB `0x22 0x02` while A+B online | Succeeds, full reset (recovery path) |
| U2 | After U1, BLE sends `0x0A` / `0x23` / `0x26` | Succeeds (authority restored) |
| V1 | `max_bonds=1` | Gate never blocks (no guest possible) |
| V2 | Guest disconnects and reconnects (bond kept, RPA rotated) | Still refused — the gate uses bond count, not addresses |
| V3 | Factory reset / 5 s BOOT hold | `bondCount=0/1`, full-name advertising, gate open |
| R1 | Guest drags the mouse, types, runs an SSH tunnel | No new latency/failures (regression) |

---

## 7. Risks and Trade-offs

| Item | Description | Handling |
|---|---|---|
| Owner also loses BLE authority while sharing | With a guest bond, `bondCount>=2` blocks the owner too (rename, network, unbind, further invites) | Use USB or the 5 s BOOT reset (local possession); app copy states this |
| Handover/unbind flow changes | `0x22 0x02` was the phone-side unbind path; it is blocked while shared | Use USB while shared, or the §8 `0x0F` targeted revoke |
| Factory PIN is public | If the PIN is still `666666` and a slot is free, a guest who knows it could pair as an owner | Document "change the PIN before sharing"; the invite window already substitutes the invite for the fixed PIN in `PasscodeCB` |
| Guest still has low-frequency management actions | `0x19/0x30/0x17` are out of scope | See §8 |
| New status codes | Older apps may treat `0xE7/0xEA` as unknown errors | Ship firmware and app together; unknown codes are handled as failures, not unsafe actions |
| Flash/RAM | Core scope adds no flash record and no source files | Two constants and a small guard |

---

## 8. Optional Enhancements (not blocking)

1. **`0x0F` targeted guest revoke (recommended next)**
   - Record the peer address at invite pairing in `PasscodeCB`, persist it at
     `BONDED` (extend the `BLE_PairConfig` record with
     `guest_count` + `guest[3]{addrType,addr}`, version 2; legacy records fall
     back to defaults);
   - `0x0F` erases only the recorded guest addresses with
     `GAPBOND_ERASE_SINGLEBOND`, never the owner;
   - Safe even for a guest to call (it can only remove guests). After revoke,
     `bondCount` returns to 1 and BLE authority is restored — the handover /
     unbind flow no longer requires USB.
2. **Local management window**: a short BOOT press (e.g. 2 s, distinct from the
   5 s factory reset) opens a 60 s window that relaxes the gate. Cost: any
   online link during the window can act (a guest could race the owner). Off by
   default.
3. **Related hardening**: include `0x19` (advertising params set), `0x30` (USB
   work mode, changes the ECM/bridge shape) and `0x17` (SD routing) in the same
   gate; gate only the set actions, keep the get/query forms.

---

## 9. Acceptance Criteria

- [ ] A2/A3/A4/A5, N2/N3, I2/I3/I4 all return DENIED with **no side effects**
      (flash, bonds, PIN, name, links and reboot all unchanged)
- [ ] A1, N1, I1, U1, U2, V1, R1 regressions pass (owner flow and guest control
      unaffected)
- [ ] V2 stays blocked across guest reconnects and RPA rotation
- [ ] The three user-facing docs and the wiki state the same policy

---

## 10. Decision Log

| Date | Decision | Rationale |
|---|---|---|
| 2026-12-09 | Guest gating uses fail-closed `bondCount`, not identity tags | The ROM has no bond enumeration or identity resolution; RPA rotation makes address matching unreliable |
| 2026-12-09 | Scope includes BLE name (`0x23`, `0x31 0x00`) and network IP (`0x26`, BLE-ETH `SET_ECM_IP`/`SET_DEFAULT`) | User requirement: a temporary user must not change the name or the network |
| 2026-12-09 | USB is always allowed | Plugging in is proof of possession and the recovery path if BLE locks you out |
| 2026-12-09 | Core scope leaves the flash layout and file list unchanged | Lower release risk; `0x0F` targeted revoke is Phase 2 |

---

## 11. Implementation Record (2026-12-09)

Firmware changes (all in existing files, no new sources):

| File | Change |
|---|---|
| `APP/include/usbd_composite_km.h` | Added `STATUS_ERR_DENIED 0xE7` (both status-code blocks) |
| `APP/include/ble_eth_protocol.h` | Added `BLE_ETH_STATUS_DENIED 0xEA` |
| `APP/include/peripheral.h` | Exported `Peripheral_AuthorityAllowed()` |
| `APP/peripheral.c` | Shared predicate; origin tag at both BLE-ETH parse sites; guard on `0x02/0x04/0x07/0x0A/0x0B/0x0D` |
| `APP/usbd_compostie_km.c` | Guard on `0x23` / `0x26` / `0x31` (`ENABLE_BLE`-protected) |
| `APP/ble_eth_protocol.c` | Guard on `SET_ECM_IP` / `SET_DEFAULT`, reply `BLE_ETH_STATUS_DENIED` |

Build verification (`./build.sh all`, exit 0):

| Target | Result |
|---|---|
| kvmgo | ✓ |
| minikvm | ✓ |
| keymod-plus | ✓ (FLASH 229776 B / 440 KB = 51.00%, RAM 55256 B / 64 KB = 84.31%) |
| keymod-mini | ✓ |

Image check: `Peripheral_AuthorityAllowed` appears in the `.text` section of
`build/openterface-km-firmware.map` with 35 references in the listing, so the
gate was not garbage-collected.

Remaining: §5.7 companion apps and the §6 bench matrix (user-run); §8 optional
items.
