# BLE Pairing, Visibility and Device Sharing Mechanism

This document describes the complete mechanism of BLE pairing, bond
management, advertising visibility, one-time invite codes and multi-phone
sharing (the handover window) in the Openterface KM firmware. It reflects the
code state as of 2026-12-03 and is kept in sync with the implementation.

## 1. Terms and Scope

| Term | Meaning |
| --- | --- |
| Central | The device that initiates a connection, usually a phone or PC |
| Peripheral | The BLE slave running this firmware, i.e. the KVM controller |
| bond | Long-term key record (LTK/IRK etc.) saved in NV/Flash after successful pairing |
| max_bonds | Maximum number of stored bonds, range 1..8, default 4 |
| White list | Link-layer filter table; only listed addresses may scan/connect, depending on the filter policy |
| Resolving list | Stores peer IRKs to recognise rotating random private addresses |
| advData | Advertising packet data, visible to passive scanners |
| scanRspData | Scan response data, only returned to active scan requests |
| Connection slots | Peripheral connections the stack can maintain at once; currently 2 (primary + shared-control link) |
| Handover window | A short advertising window (10..60 s) opened by `0x22 0x0D` for the second phone to join |
| Guest | A phone bonded with a one-time invite. Shares control, has no authority commands (section 7.6) |

Key code locations:

- `APP/ble_pair_config.c/.h`: pairing configuration persisted in Flash
- `APP/peripheral.c`: GAP role, advertising policy, pairing callbacks, CH9329 security commands
- `APP/include/peripheral.h`: TMOS event definitions
- `HAL/include/config.h`: compile-time `PERIPHERAL_MAX_CONNECTION`

## 2. Overall State Machine

```mermaid
flowchart TD
    A[Boot / advertising] --> B{Central connects}
    B -- refused --> A
    B -- accepted --> C[Link established, connHandle recorded]
    C --> D[Firmware requests encryption ~50 ms after link]
    D --> E{Link encrypted?}
    E -- no --> F[CH9329 / BLE security commands unavailable]
    E -- yes --> G{GAPBOND_BOND_COUNT < max_bonds?}
    G -- no --> H[pairMode = NO_PAIRING]
    G -- yes --> I[pairMode = WAIT_FOR_REQ]
    H --> J[Bonded device reconnects with stored LTK]
    I --> K[New device triggers pairing]
    K --> L[PasscodeCB returns PIN or invite code]
    L --> M[Pairing succeeds, bond saved]
    M --> N[Connected]
    N --> O[Disconnected]
    O --> P[Advertising rebuilt per visibility policy]
    P --> A
```

Key points:

1. The firmware requests encryption itself right after the link is up, so the
   phone never hits ATT 0x0F on its first CCCD write and silently gives up
   subscribing (iOS drops the pending write and does not retry).
2. BLE security commands are only accepted on an encrypted link; USB is the
   always-available management channel.
3. `NO_PAIRING` only blocks new pairing requests; already-bonded phones
   reconnect with their stored LTK unaffected.

## 3. Pairing Configuration and Flash Record

### 3.1 PIN and Slots

- Factory PIN: `666666`.
- An override PIN can be set via `0x22 0x04`, range 0..999999, must be 6 ASCII digits.
- `GetEffectivePin()` returns the override PIN (if set) or the factory PIN.
- `max_bonds` can be set via `0x22 0x05`, range 1..8, USB only; **default 4**.
  The real ceiling is the ROM's bond storage, not the connection limit: the WCH
  header defines `BLE_SNV_NUM` as "number of SNV information storage sectors
  equals the number of storable pairings", and `HAL/include/config.h` reserves 8
  sectors (`0x08077800`..`0x08077FFF`, one 256-byte fast page each). Slots beyond
  that would be advertised but never fillable, so `peripheral.c` refuses to
  compile when `BLE_PAIR_MAX_BONDS > BLE_SNV_NUM`. Concurrent links stay capped at
  `PERIPHERAL_MAX_CONNECTION = 2`; extra slots only mean more devices can return
  later without pairing again.
- **Moving the reservation costs the existing bonds.** `BLE_SNV_NUM` and
  `BLE_SNV_ADDR` are compile-time, and the stack reads only the address it was
  built with. A unit updated from an image with 3 sectors at `0x08077C00` finds
  an empty reservation at `0x08077800` and reports zero bonds, so every device
  has to pair once more after that update. Nothing else in the data area moves.
- **Sectors are necessary, not sufficient.** `libwchble.a` is prebuilt, so its own
  bond table size is not in the source. If pairing fails while `0x22 0x03` still
  reports `count < max_bonds`, the ceiling is inside the library rather than the
  SNV reservation: set `max_bonds` to the reported count with `0x22 0x05`, which
  keeps `NO_PAIRING` honest instead of letting pairings fail one at a time.
- `0x22 0x03` reads the current bond count and configured slot count.

### 3.2 Flash Record Layout

A single page at `0x0806A000` holds one record; writes are manual, no wear
levelling.

| Offset | Field | Description |
| --- | --- | --- |
| 0x00 | magic | `0x50454C42`, ASCII "BLEP" |
| 0x04 | record_version | Fixed at 1 |
| 0x05 | max_bonds | 1..8, default 4 |
| 0x06 | has_pin_override | 0 or 1 |
| 0x07 | visibility | 0 = always visible, 1 = bonded-only |
| 0x08 | pin_override | 0..999999, 0 when no override |
| 0x0C | sequence | Write counter, incremented on every write |
| 0x10 | crc | FNV-1a over all bytes except the crc itself |

Compatibility: `visibility` reuses what used to be a padding byte; magic,
version, field offsets and CRC coverage are unchanged. An all-zero legacy
record or an out-of-range value falls back to the default `0 = always
visible`, so no firmware migration step is needed.

### 3.3 Pairing Mode Refresh

`Peripheral_RefreshPairingMode()` runs at boot, after pairing success and on
factory reset:

```c
pairMode = (bondCount >= BLE_PairConfig_GetMaxBonds())
             ? GAPBOND_PAIRING_MODE_NO_PAIRING
             : GAPBOND_PAIRING_MODE_WAIT_FOR_REQ;
```

This is the key constraint of the sharing mechanism: with the default
`max_bonds=4`, the first four devices pair normally; from the fifth on,
the limit must be raised via `0x22 0x05` or an older device removed first.
There is no eviction: the ROM cannot enumerate or delete a single bond, so a
full table is a hard stop rather than a rolling window.

## 4. Advertising and Visibility

### 4.1 Advertising Data Structure

`Peripheral_RebuildAdvertData()` builds the advertising data in one place:

- The first 7 bytes are Flags + 16-bit Service UUID.
- With `visibility=0`, the device name is included in advData; with
  `visibility=1` and at least one bond, the name is removed from advData and
  kept only in scanRspData.
- scanRspData always carries the device name and the connection interval range.
- Legacy advertising / scan response is capped at 31 bytes. A 20-byte name
  takes 22, the connection-interval field 7, together 29; the optional TX
  Power Level AD structure needs 3 more and is dropped when it does not fit.
  The name cap stays at 20 bytes, never truncated.

### 4.2 Visibility Policy

`Peripheral_ApplyAdvVisibility()` is the single policy enforcement point and
must be called with no active connection. The sequence is fixed:

1. Stop advertising;
2. Read bond count and configuration;
3. Set `GAPROLE_ADV_FILTER_POLICY`;
4. Rebuild advData / scanRspData;
5. Start advertising.

| visibility | bondCount | Filter policy | Name in advData | Effect |
| --- | --- | --- | --- | --- |
| 0 (default) | any | `GAP_FILTER_POLICY_ALL` | yes | Any device can scan and connect |
| 1 | 0 | `GAP_FILTER_POLICY_ALL` | yes | Fully open until the first bond exists, so first pairing works |
| 1 | >0 | `GAP_FILTER_POLICY_WHITE` | no | Only white-listed devices may scan/connect; bonded phones still read the name from scanRsp |

`GAPBOND_AUTO_SYNC_WL` rebuilds the white list from the bond records on every
policy refresh; `GAPBOND_AUTO_SYNC_RL` keeps the resolving list in sync to
recognise rotating random private addresses from iOS/Android.

Filter policies supported by the WCH stack:

| Value | Name | Scan requests | Connection requests |
| --- | --- | --- | --- |
| 0x00 | `GAP_FILTER_POLICY_ALL` | any device | any device |
| 0x01 | `GAP_FILTER_POLICY_WHITE_SCAN` | white list only | any device |
| 0x02 | `GAP_FILTER_POLICY_WHITE_CON` | any device | white list only |
| 0x03 | `GAP_FILTER_POLICY_WHITE` | white list only | white list only |

The ROM may reject advData and filter-policy updates while connected, so
configuration changes made during a connection only set
`g_adv_visibility_pending` and are applied when the link drops. Boot, pairing
success, disconnect, factory reset, visibility change, rename, channel switch
and test-mode exit all funnel through this helper.

**Restarting advertising must be deferred**: stopping is asynchronous in the
role layer, and `GAP_END_DISCOVERABLE_DONE_EVENT` clears the enable flag on
its way out (with `AdvertOffTime == 0` the role forces
`gapRole_AdvEnabled = FALSE`). A synchronous stop-then-start in one call gets
its enable bit wiped by that event, leaving the device stuck in WAITING and
silent forever. Therefore `Peripheral_ApplyAdvVisibility()` only stops and
sets parameters; the restart runs ~200 ms later via `SBP_ADV_RESTART_EVT`. If
a new link is established in between, the restart is skipped and the policy is
re-applied from that link's disconnect path.

## 5. Connection Management

- `PERIPHERAL_MAX_CONNECTION=2` in `HAL/include/config.h`, with
  `BLE_MEMHEAP_SIZE=10240` (build/makefile).
- The application tracks two links: the primary (`peripheralConnList`, owning
  the BLE-Eth tunnel, param update, RSSI and MTU state) and the shared-control
  link (`g_second_conn_handle`, handle only).
- USB→BLE serial notifications (`SBP_PROCESS_USBDATA_EVT`) fan out to both
  links: the primary drives retries, the shared-control link is best-effort;
  the BLE-Eth tunnel uses the primary only.
- When the primary drops while the shared-control link is alive, the latter is
  promoted (MTU / connection-parameter caches reset,
  `BLE_Eth_OnLinkLost()` drops the stale tunnel state).
- A third phone (slots full) is disconnected immediately.
- **ROM hard constraint (verified against the TI/phy6222-derived role layer
  and on hardware):** with a link up, `START_ADVERTISING_EVT` forces the
  advertising type to `GAP_ADTYPE_ADV_NONCONN_IND` (non-connectable,
  undirected). The payload is visible to scanners but no central can connect
  through it, and iOS settings and most connectability-filtering apps do not
  show it at all. Therefore **"keep the old phone connected while the new one
  scans and connects" is not possible on this chip**; the second phone joins
  through the handover window (section 7), which advertises while the device
  is fully idle.

## 6. CH9329 Security Commands `0x22`

| Sub-command | Function | Request payload | Response | Permission |
| --- | --- | --- | --- | --- |
| `0x01` | Open pairing window (deprecated) | — | `E2` | — |
| `0x02` | Factory reset security | none | status, then reboot | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x03` | Read bond status | none | status, count, max_bonds | USB / BLE |
| `0x04` | Set pairing PIN | 6 ASCII bytes | status | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x05` | Set bond limit | 1 byte 1..8 | status | USB only |
| `0x06` | Read bond limit | none | status, max_bonds | USB / BLE |
| `0x07` | Read effective PIN | none | status + 6 ASCII bytes | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x08` | Set post-pairing visibility | 1 byte 0/1 | status | USB only |
| `0x09` | Read post-pairing visibility | none | status, visibility | USB / BLE |
| `0x0A` | Issue one-time invite and auto-open the handover window | 2-byte TTL (30..600 s) | status + 6 ASCII digits + TTL | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x0B` | Cancel invite / handover window | none | status | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x0C` | Query invite status | none | status, active, TTL remaining, window open (u8) | USB / BLE |
| `0x0D` | Open the handover window (start adding a device) | 1-byte window seconds (10..60, clamped) | status, effective seconds | USB, or an owner BLE link (paired with the long-term code — M2) |
| `0x0E` | Unlock management authority on this connection (compatibility only since M1 — validates the code, changes no permissions; under M2 it cannot upgrade a guest either) | 6 ASCII bytes (the PIN) | status | Any encrypted BLE link |

**M2 (2026-12-09):** every command above is accepted over USB and over an
**owner** BLE connection — one that paired with the long-term code. Pairing is
still the credential, so there is no unlock step and no bond-count test.
`0x0E` remains for compatibility and changes nothing.

A connection that paired with a **one-time invite** is a guest: it keeps the
control path (HID, BLE-ETH tunnel, ping/info, read-only queries) and is refused
`0xE7` on every management command — the six `0x22` sub-commands above plus
`0x23` (rename), `0x26` (ECM IP), `0x31` (reboot / name reset) and the BLE-Eth
`SET_ECM_IP` / `SET_DEFAULT` frames. The verdict is recorded once, when the bond
completes, and lives for that link only.

The guest's bond is never written to SNV. `GAPBOND_BOND_AUTO` is decided per
pairing, not per power cycle: `Peripheral_PasscodeCB` turns persistence off when
an invite is live and back on when the peer is proving the long-term PIN, so a
guest's record stays in RAM while an owner's always reaches Flash. Unplugging
the unit ends the share — the guest cannot reconnect after a power cycle and
needs a new invite code. See `docs/ble-owner-authority-plan-m2-guest-isolation.md`
for the full model, §2.1 for why the switch is not latched until reboot, and its
known limit (a guest that reconnects before the power cycle is indistinguishable
from an owner).

On the phone side the same verdict is mirrored: a link that ever answers `0xE7`
gets tombstoned in `ble_no_auto_connect_uuids`, the app stops auto-connecting to
it and drops its pairing history, and the device stays in the discovery list so
the next attempt pairs from scratch. A completed pairing clears the tombstone
again, so an owner who later hands that phone a permanent code is not locked out.

Disambiguation: `0x22` is also used for BLE-Eth ECM IP commands, whose
payloads are 1/9/13/21 bytes long. The sub-commands above use 1, 2 or 3
request bytes and do not collide with any known shape.

## 7. Multi-Phone Sharing (fixed PIN / one-time invite + handover window)

### 7.1 Design Constraint (why the old link must drop)

The sharing goal: **every phone can bond (fixed PIN or one-time invite),
several phones can be connected at once, and they share control**. One ROM
hard constraint dominates the implementation:

> The WCH role layer (TI/phy6222 lineage; verified against role-layer source
> and on hardware): whenever a link exists, `START_ADVERTISING_EVT` forces the
> advertising type to `GAP_ADTYPE_ADV_NONCONN_IND` — phones never see it
> (iOS filters on connectability) or see it but cannot connect.

Consequence: **while the device advertises for a new phone, it must be fully
idle (0 links)**. The second phone therefore always joins through
"drop the old link → advertise openly → new phone pairs → old phone
reconnects (second slot)".

### 7.2 Pairing Credentials: Fixed PIN or One-Time Invite

- **Fixed PIN**: always available. `PasscodeCB()` returns the preset PIN when
  no invite is live (factory `666666`, override via `0x22 0x04`).
- **One-time invite**: `0x22 0x0A` generates a 6-digit random code + TTL
  (30..600 s). **It is consumed by the first successful pairing only**
  (cleared on `BONDED`); wrong entries do not consume it and can be retried
  within the TTL. While an invite is live, advertising is forced open, the
  pairing mode is forced to `WAIT_FOR_REQ`, and the device name returns to
  advData. Issuing the code automatically opens the handover window (7.3).

Both credentials mix freely: pair with the invite when one was issued, or with
the fixed PIN otherwise. The only gate is bond slots: once
`bondCount >= max_bonds`, the pairing mode is `NO_PAIRING` (default 4 slots —
two phones share the device with zero configuration, and a Mac plus a phone
leaves two spare).

Invite-paired phones are **guests**: they can control (HID / tunnel / reads) but
cannot re-share, change or read the PIN, wipe the device, rename it, reconfigure
the network, or reboot it. Authority commands are refused over BLE as soon as
two or more bonds exist (section 7.6), and USB remains the management path.

### 7.3 The Handover Window

Issuing an invite (`0x22 0x0A`) **automatically opens the handover window**
(default 30 s); `0x22 0x0D` re-opens it within the invite TTL (seconds 10..60,
clamped and echoed) and also works on the fixed-PIN path alone. Firmware
behaviour:

1. The expiry time is recorded; **no bond is ever erased**.
2. With a link up: the response leaves first, then the old link is dropped
   ~400 ms later (`SBP_SHARE_DISCONNECT_EVT`; 400 ms is the transport bound
   for letting the answer escape, not a timing guess — the old phone sees a
   normal disconnect). **Keeping the old link while a second phone connects is
   not possible on this ROM**: legacy advertising during a connection is
   forced to non-connectable (phones do not show or connect to it), and the
   BLE 5.0 extended-connectable experiment also failed on hardware (Android
   could not connect either, same as iOS). The reference manual confirms the
   BLE 5.3 block is ROM-only (reserved memory region, no link-layer register
   documentation, no advertising-parameter API in the library export surface),
   so there is no way around the role layer.
3. With no link: advertising refreshes immediately — forced open (full name +
   `GAP_FILTER_POLICY_ALL` + connectable) and at the spec-minimum **20 ms**
   cadence (`HANDOVER_ADV_INTERVAL`; the normal policy runs at 50 ms) so
   phones find the device in one or two scan sweeps. A unified
   `Peripheral_CloseHandoverWindow()` restores the cadence and pairing mode.
4. **The last 3 seconds of the window fast-blink the LED**
   (`SBP_WINDOW_WARN_EVT`; blue flash on the RGB ring, rapid blink on KeyMod's
   PWM LED) so both people see the deadline approaching; the normal indicator
   returns automatically at expiry.
5. **The previous owner's reconnects are refused during the window:**
   `LinkEstablished()` recognises the peer from the cached owner address and
   disconnects it immediately — the only reliable rejection the ROM offers,
   with no timing dependency. Any other peer (the invited phone) is accepted.
6. **Window expiry** (checked by the periodic task, which stays armed while
   idle during the window): the window closes and the normal visibility policy
   resumes. The old phone's app auto-reconnects and everything is back to
   normal. The invite survives until its TTL, so the window can be opened
   again with `0x0D`.
7. **The invited phone pairs successfully** (`BONDED`): the invite is consumed
   and the window closes immediately — the owner's reconnect is no longer
   refused, and both phones now sit on the two slots in shared-control mode.
8. **Cancel** (`0x0B`): clears the invite, closes the window and revokes a
   scheduled disconnect. Note that once the window has dropped the old link,
   BLE can no longer deliver `0x0B` — cancellation then requires USB or
   simply waiting out the window.

Design principle: **no step guesses timing**. The only constant delay (400 ms)
is the transport bound for letting the response leave. Everything else is
event-driven (connect, pairing complete, window expiry); phone speed changes
*when* events happen, never *whether* the mechanism works. The owner can never
be locked out for long: the window is ≤60 s, user-triggered, and
self-restoring.

Time base: the TMOS system clock counts 0.625 ms ticks (1600/s). Window and
invite TTL conversions go through `TMOS_TICKS_PER_SEC` — an earlier `×1000`
unit bug made a 30 s window last only 18.75 s, fixed on 2026-12-03.

### 7.4 Sequence

```mermaid
sequenceDiagram
    participant Host as USB / host
    participant FW as Firmware
    participant Old as Previous phone
    participant New as New phone

    Host->>FW: 0x22 0x0A + TTL
    FW-->>Host: status + 6-digit invite + TTL
    FW->>FW: handover window opens automatically (default 30 s)
    FW->>FW: old link dropped ~400 ms later (connected advertising is not possible)
    Old->>FW: link disconnected
    FW->>FW: idle legacy advertising (full name, open policy, 20 ms cadence)
    New->>FW: scans, connects; pairing with invite or fixed PIN
    FW->>FW: BONDED → invite consumed, window closed
    Old->>FW: old phone reconnects (second slot)
    Note over Old,New: both phones online, shared control
```

Degraded path when the new phone never shows up: the window expires → normal
advertising policy resumes → the old phone reconnects → back to the initial
state, at the cost of the window duration only.

### 7.5 Two Links at Once

With both phones online: the primary owns the BLE-Eth tunnel and all
link-level state; USB→BLE notifications go to both (shared-control link
best-effort). When the primary drops, the shared-control link is promoted
automatically. Phones on the shared-control link also receive the
firmware-initiated encryption request (`SBP_SECURITY_REQ_EVT` covers both
links).

Identity note: the peer address cached at link establishment (`g_owner_addr`)
identifies the previous owner's reconnect while "window open + idle" and
rejects it; after the window closes the same reconnect is accepted. iOS
address rotation does not cause false rejections — a rotated address outside
the resolving list is treated as a new peer, and new peers are accepted once
the window is closed anyway.

### 7.6 Permission model (2026-12-09, revision 4 — "M2")

**Pairing is the credential — and the device remembers which one was used.**

```
authority  <=>  origin is USB
            or  this link paired with the long-term code
guest      <=>  this link paired with a one-time invite
```

```c
/* Peripheral_AuthorityAllowed() */
if (origin == USB)          return (link == guest) ? DENY : ALLOW;
if (!link_known)            return DENY;       /* deferred ring path */
return (link == guest)      ? DENY : ALLOW;
```

The verdict is taken at the only moment the device can know it — inside
`Peripheral_PairStateCB` when the bond completes:

```c
if (Peripheral_InviteActive()) {
    g_guest_link = connectionHandle;   /* this link is a guest */
    g_guest_bond_seen = 1;
}
```

It is a **link property**, not a proof repeated per connection: an owner link
never appears in `g_guest_link`, so it passes with no extra step. The handle is
cleared on disconnect so a reused handle cannot inherit the verdict.

`0x22 0x0E <6 ASCII digits>` still parses and still validates the code, but it
changes no permissions in either direction — it cannot upgrade a guest, because
the verdict is bound to the pairing, not to a later command.

**Why the earlier revisions are gone.** Revision 1 keyed off
`GAPBOND_BOND_COUNT <= 1`; one share pinned the count at 2, so the owner lost
rename and the PIN and the only escape (`0x22 0x02`) sat behind the same gate.
Revision 2 moved the test to "did *this link* prove the PIN", which turned
"already paired" into "not trusted": a phone that had just paired correctly
still got `0xE7` on every management command, and the app rendered that as
"firmware does not support invite codes". Revision 3 ("M1") went the other way
and gave every bonded link full authority, which left the guest gap open.

**Guest lifetime.** The invite turns off `GAPBOND_BOND_AUTO` **for the single
pairing that redeems it** — `Peripheral_PasscodeCB` sets persistence from the
credential it is about to hand out, and `Peripheral_SetBondPersistence()` is the
only place that touches the flag. The bond it produces is kept in RAM and never
reaches SNV: reconnecting works while the unit is powered, unplugging ends it.
Flash is never written, so there is no wear and nothing to clean up later. The
owner's next pairing simply turns persistence back on, so one guest session no
longer costs the owner its own bond (that was the 2026-12-10 regression, see
`docs/ble-owner-authority-plan-m2-guest-isolation.md` §2.1).

**Known limit.** A guest that disconnects and reconnects *before* the power
cycle comes back as an ordinary encrypted link. `g_guest_addr` (the address the
guest paired from) is consulted on reconnect as a best-effort re-attach, but it
is not a guarantee: peer RPAs rotate, the ROM exposes no `bond → connection`
mapping, and a guest that has never paired on this power cycle leaves nothing to
match against. Treat a same-power-cycle reconnect as **not reliably gated** — it
may still get full authority. The real boundary is the power cycle. Closing the
gap properly would require either forbidding reconnection entirely or tracking
resolvable private addresses through the controller; both are recorded in
`docs/ble-owner-authority-plan-m2-guest-isolation.md` §5.

**Still true from earlier revisions:** a frame whose origin link cannot be
attributed (the deferred `RingMemBLE` path, e.g. a command split over two GATT
writes) is refused rather than treated as USB — the ring now carries the link
that queued it, and returns `PERIPHERAL_NO_LINK` if that link is gone. Control
traffic (HID, BLE-ETH tunnel) was never gated.

## 8. Troubleshooting

| Symptom | Most likely cause | Check |
| --- | --- | --- |
| Phone cannot see the device at all | Advertising off; or `visibility=1` with a bond present hides the name from advData | `0x22 0x09` to read visibility; look for the FFF0 UUID with nRF Connect |
| Device visible but connection refused | `GAP_FILTER_POLICY_WHITE` and the phone is not white-listed | Disable the visibility restriction or issue an invite |
| Connected but pairing impossible | `pairMode=NO_PAIRING` (bond slots full) | `0x22 0x03` for the bond count; raise `max_bonds` temporarily |
| Wrong pairing code | Invite expired or already consumed; or the fixed PIN was changed | `0x22 0x0C` for the invite; `0x22 0x07` for the effective PIN |
| New phone cannot find the device while sharing | Window not open or expired: with the device still connected the ROM can only send non-connectable advertising (iOS does not show it) | `0x22 0x0A` opens the window automatically (the old phone drops first); `0x0C` for window state, `0x0D` to re-open |
| Old phone cannot reconnect during the handover window | Reconnects are refused by design while the window is open (so the old phone cannot take the window back) | Resolves automatically at expiry (≤60 s); or send `0x0B` to cancel early |
| Third phone cannot join after the handover | Bond or connection slots full (8 bonds / 2 links by default) | `0x22 0x03` for bonds, `0x22 0x05` to raise the limit; connection slots are fixed at 2 |
| "not permitted" (`0xE7` / `0xEA`) for PIN, invite, rename, network or reboot | **Expected and correct** when the link paired with a one-time invite (M2 guest). Otherwise the unit still runs revision 1/2 | `0x01` for firmware info; on a guest link this is the design, not a fault. Reflash if an owner link is refused |
| Owner's own phone gets "not permitted" after adding a second phone | Fixed in M1 (the bond-count test is gone) and unchanged in M2 — authority follows *how the link paired*, not how many bonds exist | Reflash to M2. Nothing to reset |
| No invite code although the phone is paired | `pairMode=NO_PAIRING` (`bondCount >= maxBonds`) on older firmware — pairing itself was off, so an invite could never be redeemed. M2 lets an active invite bypass the cap | `0x22 0x03` for count/limit; `0x22 0x02` restores the default limit of 8 |
| `0x22 0x02` answers `0x00` but the bonds survive the reboot | Fixed 2026-12-09. The ROM defers `GAPBOND_ERASE_ALLBONDS` while a link is up and the old firmware rebooted immediately, dropping the erase | Update firmware. The unit now drops the link first and reboots only after the erase lands |
| Device goes permanently silent after a disconnect | `GAP_END_DISCOVERABLE_DONE_EVENT` wiped the enable flag between stop and restart (fixed 2026-12-02: restart deferred to `SBP_ADV_RESTART_EVT`) | Update firmware; on reproduction watch whether the LED freezes on the disconnected colour |

LED state legend: 0 = uninitialised, 1 = advertising, 2 = connected,
3 = disconnected, 4 = error, 5 = pairing-success flash, 6 = pairing-failure
flash, 7 = handover window closing (fast blink).

## 9. Test Matrix

| # | Scenario | Expected |
| --- | --- | --- |
| T1 | Unpaired: any phone can scan and pair | Default PIN 666666 works |
| T2 | `visibility=1` with a bond, bonded phone reconnects | Auto-reconnect succeeds |
| T3 | `visibility=1` with a bond, unknown phone scans | No name in advData; white-list policy enforced |
| T4 | `0x22 0x05` raises the limit to 4 | New pairing refused only from the fifth phone on |
| T5 | `0x22 0x04` sets a PIN, then power cycle | New PIN effective |
| T6 | `0x22 0x08` sets visibility, then rename | Name policy still enforced, no leak into advData |
| T7 | `0x22 0x0A` with the old phone connected | Response returns first, window opens, old phone drops ~400 ms later |
| T8 | `0x22 0x0D` re-opens the window (within invite TTL) | The old phone (if reconnected) is dropped again; advertising re-opens |
| T9 | New phone pairs with the invite inside the window | Pairing succeeds, window closes, invite consumed |
| T10 | New phone pairs with the fixed PIN inside the window (no invite issued) | Also succeeds — credentials mix freely |
| T11 | Old phone reconnects inside the window | Disconnected immediately (refused by design) |
| T12 | Window expires with no new phone | Normal advertising resumes, old phone reconnects, state restored |
| T13 | Old phone reconnects after the new phone paired | Both phones online (one slot each), both receive notifications |
| T14 | Wrong code entry, then retry | Invite still valid within the TTL; wrong entries do not consume it |
| T15 | `0x0B` cancel (window open, old phone already dropped) | Advertising back to normal, old phone reconnects directly, bonds intact |
| T16 | `visibility=1`, new phone pairs then disconnects | White list + hidden name restored, unpaired devices refused |
| T17 | Primary link drops with both phones online | Shared-control link is promoted, device keeps working |
| T18 | Factory reset | Bonds, PIN override, slots, visibility, invite and window all reset to defaults |
| T19 | One bond (owner only), BLE `0x0A` | Succeeds — sharing flow unchanged |
| T20 | **Owner** bonded link sends `0x22 0x04` / `0x23` without unlocking | Both succeed — pairing with the long-term code is the credential, there is no unlock step |
| T21 | Owner bonded link sends `0x0A` while the PIN is still `666666` | Succeeds and returns a 6-digit code. Issuing the invite does **not** touch persistence — only the pairing that redeems it does, so the owner's existing bond and the owner's next pairing behave normally |
| T22 | Unlock with `0x0E` on link A, then send `0x23` on link B | Both succeed on owner links; the unlock changes nothing. A guest link stays refused either way — `0x0E` cannot upgrade it |
| T23 | Guest (invite-paired) sends `0x23` / `0x0A` | Refused with `0xE7` — the verdict is bound to the pairing | 
| T24 | Five wrong `0x0E` codes, then a management command on an owner link | All succeed; `0x0E` is validation only, so its failure budget gates nothing | 
| T25 | `0x23` split across two GATT writes | Both parts inherit the link that queued them (`Peripheral_GetRingLink()`), so the frame is attributed: **owner succeeds, guest gets `0xE7`**. Only when that link has since dropped is the frame refused as unattributable — it is never mistaken for USB | 
| T26 | `bondCount >= maxBonds`, then issue an invite | Pairing succeeds — an active invite bypasses the slot cap (`pairMode` stays `WAIT_FOR_REQ`), and the RAM-only guest bond does not consume a slot. Before M2 this returned a code nobody could redeem |
| T27 | Guest bonded and sends `0x23`; owner's own phone sends `0x23` | Guest gets `0xE7`; the owner succeeds without any unlock — the two links are judged independently |
| T28 | Two bonds, a phone connected, `0x22 0x02` | Answer `0x00`, disconnect ~0.5 s later, reboot; `0x22 0x03` afterwards reads count 0 — the erase really landed |
| T29 | Five-second BOOT hold with a phone connected | Same as T28: the link drops first, then the unit reboots with an empty bond table |
| T30 | Guest pairs with an invite, then **the owner's own phone** pairs with the long-term PIN and renames | Rename succeeds — persistence was turned back on by the owner's pairing. Regression fixed 2026-12-10 (`88b6032`); M2-14 |
| T31 | Owner renames (`0x23` → reboot), then reconnects and reads `0x22 0x03` | The reboot does not cost the bond: count is unchanged. Verified over USB 2026-12-10 (2 → 2); M2-15 |
| T32 | Guest pairs, then the owner pairs with the long-term PIN, then power cycle | Owner still reconnects. The guest's RAM-only bond is gone, and the owner's bond must have reached SNV — this is the test that proves §2.1's per-pairing decision is sound. **Not yet run**; M2-16 |

## 10. References

- `docs/ble-pairing-design.md`: design decisions and the original test matrix
- `docs/ch9329-communication-protocol.md`: command protocol and byte formats
- `docs/pairing_code_guide.md`: pairing-code usage guide
- `docs/ble-pairing-security-user-guide.md`: end-user operation guide
