# BLE Pairing Code Security: User Guide

**Applies to:** KeyMod and any other Openterface KVM model whose current release
includes Bluetooth LE. KVM-GO builds currently ship without Bluetooth, so this
guide does not apply to them.

This guide explains what the Bluetooth pairing code is, how to change it, how to
reset it, and what it does and does not protect. It is written for end users.
No special tools are required for normal use.

## At a glance

| Item | Default | Notes |
| --- | --- | --- |
| Pairing code (PIN) | `666666` | Exactly six digits, `000000` to `999999` |
| Phones that can be paired | 8 | A USB-only setting can lower it; the limit governs new pairings only |
| Manage the device from a phone | Any phone paired with the code, or USB | No separate unlock step (2026-12-09). A **guest** that paired with a one-time code is refused management commands with `E7` |
| Read the current code back | Any phone paired with the code, or USB | Explicit query only, on an encrypted link; guests are refused (`E7`) |
| Change the code | Any phone paired with the code, or USB | The current code is not required; guests are refused (`E7`) |
| Factory reset | BOOT button or command | Removes all phones and restores `666666` |

## 1. What the pairing code is

The pairing code is a six-digit Bluetooth PIN. Your phone asks for it only when
it pairs with the KVM for the first time. After that, the phone and the KVM
remember each other, and reconnecting does not ask for the code again.

The device has no screen or keypad. The code is entered on the phone, and the
KVM checks it during pairing.

## 2. Why it matters

Everything the KVM does over Bluetooth is protected by pairing:

- keyboard and mouse input sent to the target computer;
- control commands sent to the KVM;
- the optional network tunnel between the phone and the target.

A device that has not completed pairing cannot send any of these. The pairing
code is therefore the main credential that decides who may control the KVM over
Bluetooth.

Every unit ships with the same initial code, `666666`. That value is public and
is not a secret. Change it after the first pairing.

## 3. Pairing a phone for the first time

The pairing code is requested **once per phone**, during the very first pairing.
Reconnects use the key stored at that moment and never ask again.

### 3.1 Before you start

- The KVM is powered and advertising: the LED blinks slowly (section 9).
- Room for one more phone. The KVM keeps up to eight pairings by default; if the
  list is full, remove the old phone first (section 5) or reset the KVM
  (section 6).
- Bluetooth is on and the phone is within a few meters of the KVM.
- You know the code currently in effect: `666666` from the factory, or the
  custom code you set later.

### 3.2 Pairing on iPhone or iPad

1. Open **Settings → Bluetooth**.
2. Find the KVM in the list (default name `KeyMod`; a custom name may have been
   set) and tap it.
3. When the **Bluetooth Pairing Request** dialog appears, type the six-digit
   code and tap **Pair**.
4. The phone shows the device as connected. On the KVM the LED gives the
   pairing-success signal (section 9).

The system dialog is the only place the code is entered; the companion app
cannot fill it in for you. iOS remembers the pairing, so later reconnects do
not show the dialog again.

### 3.3 Pairing on Android

1. Open **Settings → Bluetooth** (labels such as *Connected devices* vary by
   manufacturer).
2. Tap the KVM (default name `KeyMod`) and choose **Pair**.
3. Enter the six-digit code in the dialog and confirm (**Pair** / **OK**).
4. The phone lists the KVM as connected and the KVM LED confirms success
   (section 9).

Some Android versions show the request as a notification instead of a dialog;
open the notification to enter the code.

### 3.4 Using an invite code instead of the fixed PIN

If the owner of the KVM issued a one-time invite code, type it in the same
pairing dialog. While it is valid the invite replaces the fixed PIN and works
for exactly one successful pairing; the fixed PIN works again afterwards.

A phone that pairs this way is a **guest**: it can control the KVM and use the
network tunnel, but it cannot rename the device, change the code, change the
network settings or re-share it (section 5.1). Its pairing is kept in RAM, so it
stops working when the KVM is unplugged.

See [Sharing & Invite Codes](https://github.com/TechxArtisanStudio/Openterface_KM/wiki/One-Time-Invite-Code).

### 3.5 If the code is rejected

- Check that you typed six digits and the code currently in effect — a custom
  code may differ from `666666`.
- If pairing fails, the phone disconnects. Tap the KVM again to retry; the PIN
  dialog reappears.
- If it keeps failing on iOS, remove ("Forget This Device") the KVM in the
  phone's Bluetooth settings, make sure the KVM pairing slot is free, and try
  again.
- If the KVM still holds a pairing for this phone from before a reset, the
  phone may try to reconnect with a stale key and fail: forget the KVM on the
  phone, then pair again.

### 3.6 After pairing

- Open the companion app; the link is already encrypted, no extra step is
  needed.
- Subsequent reconnects use the stored key and do not ask for the code.
- Changing the code later does not affect phones that are already paired; it
  applies to the next phone that pairs.

**Pair in a private place and change the code immediately.** Anyone nearby who
knows `666666` can pair while a slot is free, and the default allows eight
phones. If you lower the limit with the USB command in Appendix A, new pairing
requests are rejected once it is reached until a phone is removed on the KVM
side or the KVM is reset.

## 4. Changing the pairing code

You can change the code in either of these ways:

- **From a phone that is already paired and connected**, using the Openterface
  companion app's security or pairing settings. The Bluetooth link must be
  encrypted, which it is for a paired phone. This works only while the device
  is not shared with a temporary phone; once a guest is paired, the app reports
  "not permitted" and you must use USB. If your app version does not offer this
  option, use the USB command instead.
- **From a computer connected by USB**, using the command in Appendix A. This is
  an advanced option intended for integrators and recovery, and it works
  independently of the app version. It requires a model or USB mode that
  exposes the USB serial port.

Rules for the new code:

- It must be exactly six digits, `000000` to `999999`.
- The current code is not required. Access to a paired phone or to USB is the
  authorization.
- The change takes effect at the next pairing. Phones that are already paired
  keep working and do not need to re-enter anything.
- The KVM does not echo the new code when you set it. Reading it back is a
  separate, explicit action (see below).

Because a paired phone or a USB host can change the code without knowing the old
one, treat both as trusted: keep your paired phone locked, and do not leave the
KVM connected to an untrusted computer.

**Reading the current code back.** The KVM never sends the code on its own, but
it answers an explicit request from a paired phone on an encrypted Bluetooth
link, or from a computer connected by USB (Appendix A). An unpaired device, or
any unencrypted link, gets nothing. This is the same trust boundary as changing
the code: whoever holds the paired phone, or has USB access, can read it.
Firmware older than this release does not support the read command.

## 5. Adding or replacing a phone

The KVM keeps up to eight paired phones by default, so a new phone can usually
just pair alongside the old one. To replace an old phone entirely:

1. On the old phone, use the companion app to remove or unpair the KVM. This
   erases the pairing record on the KVM. If the app does not offer this, perform
   a factory reset instead (section 6).
2. In the old phone's Bluetooth settings, forget or unpair the KVM. This step is
   important on iOS; skipping it can make the next pairing fail.
3. On the new phone, pair using the current code.

If the old phone is lost, perform a factory reset (section 6).

If the pairing limit is lowered later, phones that are already paired keep
working. The limit only governs new pairings. Use the remove/reset function to
clear existing phones.

**Sharing with a temporary phone.** You can share the device by issuing a
one-time pairing code from a paired phone (or over USB). The phone that pairs
with that code is a guest: it can control the KVM, but it cannot re-share the
device, read or change the pairing code, erase the device, rename it, change
the network settings, or reboot it. Change the code away from `666666` before
sharing — anyone who knows the factory code could otherwise pair as a full
owner, and the device refuses to issue a sharing code while the factory code is
still in place.

Being a guest is about the **connection**, not about the phone. The KVM cannot
tell your phone from a guest one, because Bluetooth devices are not identifiable
that way; instead, a connection earns management rights when someone types the
pairing code into it. Your own phone therefore uses the code once per session,
and a guest cannot, because a guest never learns it.

### 5.1 Managing the device while it is shared

A phone that has paired has full management rights: rename, change the pairing
code, issue a sharing code, change the network settings. **There is no separate
unlock step**, even after several phones are paired (this changed on
2026-12-09; earlier firmware asked for the code again on every connection,
which made a correctly paired phone look broken).

Earlier firmware also refused to issue a sharing code while the pairing code
was still the factory default `666666`. That restriction is gone. A private
code is still a good idea — it is the only thing standing between your device
and someone who knows the default — so change it on first use.

A phone that paired with a **one-time sharing code** is a guest. It can drive the
keyboard and mouse, use the network tunnel, and read status, but it cannot rename
the device, change the pairing code, change the network settings, issue another
sharing code, or reboot it — those commands are refused with `0xE7`. The verdict
is decided once, when the phone pairs, and the guest's pairing record is kept in
RAM only: unplug the device and that phone can no longer connect. Issuing a
sharing code does **not** affect your own pairing — your phone stays paired
normally, and your next pairing is written to flash as usual. See
`ble-owner-authority-plan-m2-guest-isolation.md` for the full model.

When the guest's link ends, the app deletes the device from its own list rather
than trying to reconnect to a pairing that no longer exists. The device stays
discoverable, so the next thing the guest does is pair again — with a new code
from you. That is the intended flow: lending is one session, not one device.

One limit is worth knowing: a guest that disconnects and reconnects **without a
power cycle** can come back as an ordinary link and regain full authority. The
firmware tries to match the reconnecting address against the address the guest
paired from, but that is best-effort and must not be relied on. Unplug and replug
the device after lending it if that matters. The 5-second BOOT reset (section 6)
still erases every pairing if a device is ever lent out by mistake.

## 6. Factory reset

A factory reset removes every paired phone, clears any custom code, and restores
the default code `666666` and the default limit of 8 paired phones.

**Models with a BOOT button (KeyMod):**

1. With the device already running, hold the BOOT button for about 5 seconds.
2. The LED starts fast-blinking. Release the button.
3. The device reboots. All phones must be forgotten and paired again.

Releasing the button before 5 seconds cancels the reset. Do not hold BOOT while
powering on; that enters firmware-update mode instead of normal operation.

**App or USB:** the companion app and the USB command in Appendix A can also
erase all pairings and reset the security settings. The device replies first,
then reboots.

After a reset, remember to forget the KVM in each old phone's Bluetooth
settings before pairing a new phone.

## 7. What the pairing code protects

| Protected by pairing | Not protected by pairing |
| --- | --- |
| Bluetooth keyboard and mouse input | USB access: plugging in a cable is full control |
| Bluetooth control commands | The device name and Bluetooth address, which are public |
| The optional Bluetooth network tunnel | A paired phone itself: whoever holds it can control the KVM |
| New phones trying to pair while the bond list is full | Someone who knows the current code before the first pairing |
| Re-sharing, renaming, network changes and PIN changes from a guest phone | A guest that reconnects without a power cycle (it is treated as an owner) |

The USB port is intentionally not restricted. It is the recovery path if
Bluetooth access is lost, and physical access to the KVM is already equivalent
to control of the target.

## 8. Security recommendations

- Change `666666` immediately after pairing your phone for the first time.
- Use a six-digit code that is not easy to guess.
- Pair in a private place, especially after a factory reset.
- Lock your paired phone. Anyone who can use it can control the KVM, read the
  code, and change it.
- Forget the KVM on phones you no longer use.
- If you think the code is known by someone else, change it from your paired
  phone or over USB. If you no longer trust the paired phone, perform a factory
  reset.
- Keep the KVM firmware and the companion app up to date.

## 9. LED feedback

The KeyMod LED shows the Bluetooth state.

| Event | LED behavior |
| --- | --- |
| Ready to pair / advertising | Slow blink |
| Phone connected | Solid |
| Phone disconnected | Fast blink |
| Pairing succeeded | Solid for about 1 second |
| Pairing failed or wrong code | Blinking for about 1 second |
| BOOT hold reached 5 seconds | Fast blink until release |

## 10. Troubleshooting

**A new phone cannot pair.**
Another phone is probably still paired. Remove it in the app, forget it in the
old phone's Bluetooth settings, and try again. If the old phone is lost, perform
a factory reset.

**I changed the code, but my phone still connects without asking.**
That is expected. The phone uses the key stored during its original pairing. The
code is only requested when a phone pairs for the first time.

**I forgot the current code.**
Read it back from the paired phone, or over USB with the command in Appendix A.
If neither is available to you, set a new code over USB — knowing the old one is
not required — or perform a factory reset, which restores `666666` and removes
all paired phones.

**How can I tell whether the code is still the default?**
Read it back from the paired phone or over USB (Appendix A) and compare it with
`666666`. On older firmware that cannot answer the read command, the only test
is to try pairing with `666666` while no phone is paired: success means the code
is still the default, failure means it was changed.

**The phone says pairing failed, or the old phone keeps interfering.**
Forget the KVM in the phone's Bluetooth settings, then pair again. On iOS this
step is required after removing a pairing on the KVM side.

**Can I pair more than one phone?**
Yes — up to eight phones by default, and each one you pair with the current code
has full management rights with no unlock step. A guest that joins through a
one-time sharing code is the exception: it can control the KVM but cannot change
the pairing code, rename the device, change the network settings, re-share it, or
erase it. Guests are also temporary — their pairing lives in RAM, so it is gone
after a power cycle (section 5.1).

**My own phone says "not permitted" for rename or the code.**
Current firmware accepts those commands from any phone you paired with the code.
If *your* phone is refused, the unit is running firmware older than 2026-12-09 —
reflash it, there is nothing to reset. If the refusal is on a phone you shared
with using a one-time code, it is working as intended.

---

## Appendix A: Advanced USB command reference

This section is for integrators and advanced users. Normal users should change
the code from the companion app.

Commands use the standard CH9329 frame on the KVM's USB serial (CDC ACM) port.
This requires a model or USB mode that exposes the serial port.

```text
57 AB 00 <command> <length> <payload...> <checksum>
```

The checksum is the 8-bit sum of every byte before it. Responses use
`command | 0x80` for success or data, and `command | 0xC0` for an error.

| Action | Request frame | Response |
| --- | --- | --- |
| Set the code to `123456` | `57 AB 00 22 07 04 31 32 33 34 35 36 64` | status |
| Read the current code | `57 AB 00 22 01 07 2C` | `status` + six ASCII digits |
| Read pairing status | `57 AB 00 22 01 03 28` | `status, phone count, limit` |
| Read the phone limit | `57 AB 00 22 01 06 2B` | `status, limit` |
| Set the phone limit to 4 | `57 AB 00 22 02 05 04 2F` | status |
| Hide the device from strangers after pairing | `57 AB 00 22 02 08 01 2F` | status |
| Make the device always visible again | `57 AB 00 22 02 08 00 2E` | status |
| Read the visibility setting | `57 AB 00 22 01 09 2E` | `status, visibility` |
| Erase all phones and reset | `57 AB 00 22 01 02 27` | status, then reboot |
| Unlock management access on the current Bluetooth link (code `123456`) | `57 AB 00 22 07 0E 31 32 33 34 35 36 6E` | status |

Notes:

- The code payload is always the sub-command `04` followed by six ASCII digits.
  For example, `123456` is `31 32 33 34 35 36`.
- `0E` takes the same six ASCII digits. **Since M1 (2026-12-09) it changes no
  permissions** — a phone paired with the code already has full rights, and a
  guest cannot be upgraded by it — but it still
  validates the code and still answers `E7` for a wrong code, after five
  consecutive wrong codes on one connection, and on any path where the frame
  cannot be attributed to a single connection (for example a command split
  across two GATT writes). It is kept so older apps keep working.
- Setting the phone limit **and the visibility setting** are accepted only over
  USB, because both change who can reach the device. Other security commands are
  accepted from any paired phone over an encrypted Bluetooth link.
- Hiding after pairing (`08 01`) keeps advertising on so your paired phone still
  reconnects automatically; other phones can no longer see the name or connect.
  Before the first phone pairs, the device stays visible so pairing still works.
- Erasing all phones also clears a custom code, restores the limit to one and
  makes the device visible to every scanner again.
- Setting the code does not echo it; the reply only confirms that the new code
  was stored. Use the read command to retrieve it. The read command answers with
  the code currently in effect — your custom code, or `666666` if none was set.

Status values:

| Value | Meaning |
| --- | --- |
| `00` | Success |
| `E3` | Unsupported command |
| `E5` | Invalid parameter |
| `E7` | Not permitted. Returned on a **guest** link (paired with a one-time code) for management commands, for a wrong `0E` code, and for a frame whose connection cannot be identified |
| `E9` | Flash erase failed |
| `EA` | Flash program failed |
| `EB` | Flash verification failed |
