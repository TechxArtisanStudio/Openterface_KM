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
| Phones that can be paired | 1 | One phone, exclusive; an advanced USB-only setting raises it |
| Manage the device from a phone | Unlocked phone link, or USB | While shared (two or more phones), a phone link must be unlocked with the pairing code first — see section 5.1 |
| Read the current code back | Paired phone (unlocked or not shared) or USB | Explicit query only, on an encrypted link |
| Change the code | Paired phone (unlocked or not shared) or USB | The current code is not required |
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
- No other phone is paired. The default limit is one phone; if a slot is
  occupied, remove the old phone first (section 5) or reset the KVM (section 6).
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

**Pair in a private place and change the code immediately.** Until a phone is
paired, anyone nearby who knows `666666` can take the single pairing slot. Once
a phone is paired, new pairing requests are rejected until the pairing is
removed on the KVM side or the KVM is reset.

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

By default the KVM accepts one phone at a time. To replace it:

1. On the old phone, use the companion app to remove or unpair the KVM. This
   erases the pairing record on the KVM. If the app does not offer this, perform
   a factory reset instead (section 6).
2. In the old phone's Bluetooth settings, forget or unpair the KVM. This step is
   important on iOS; skipping it can make the next pairing fail.
3. On the new phone, pair using the current code.

If the old phone is lost, perform a factory reset (section 6).

If the pairing limit has been raised above one (an advanced USB-only option),
lowering it again does not remove phones that are already paired. It only
prevents new pairings. Use the remove/reset function to clear existing phones.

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

### 5.1 Getting management access back while the device is shared

As soon as a second phone is paired, management commands sent over Bluetooth
answer "not permitted" — including from your own phone. That is the sharing
state, and it is not a fault. Two ways back:

1. **Enter the pairing code in the app (recommended).** The app offers an
   unlock prompt when a command is refused, or you can open the security page
   and choose *Unlock management access*. Enter the current pairing code; it
   unlocks this Bluetooth connection only, until it disconnects. Five wrong
   entries lock that connection until you reconnect. The code is never stored
   on the device as a result of unlocking and nothing is written to flash.
2. **Plug in USB.** USB is always trusted and needs no unlock. It is also the
   recovery path if the code has been lost.

A one-time sharing code is **not** a management unlock: a guest holding it
gains control of the KVM but no ability to manage the device. The 5-second
BOOT reset (section 6) is the last resort — it erases every pairing.

## 6. Factory reset

A factory reset removes every paired phone, clears any custom code, and restores
the default code `666666` and the single-phone limit.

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
| New phones trying to pair while the slot is occupied | Someone who knows the current code before the first pairing |
| Re-sharing, renaming, network changes and PIN changes from a guest phone | |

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
By default, no: one phone, exclusive. An advanced USB-only setting can raise the
limit to up to eight phones. A higher limit reduces exclusivity, so use it only
if you really need it. Additional phones normally join through a one-time
sharing code and are guests: they can control the KVM but cannot change the
pairing code, rename the device, change the network settings, re-share it, or
erase it. Once a second phone is paired, even the owner's own phone has to
unlock with the pairing code (section 5.1) before making those changes; USB
needs no unlock.

**My own phone suddenly says "not permitted".**
A second phone has been paired, so the device is in the sharing state. Enter the
pairing code in the app to unlock this connection (section 5.1), or use USB.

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
- `0E` takes the same six ASCII digits and unlocks the link the frame arrived
  on, so it is only useful over Bluetooth; it is deliberately not gated, since
  it is what grants access. It answers `E7` for a wrong code, after five
  consecutive wrong codes on one connection, and on any path where the frame
  cannot be attributed to a single connection (for example a command split
  across two GATT writes). The unlock lasts until the link drops.
- Setting the phone limit **and the visibility setting** are accepted only over
  USB, because both change who can reach the device. Other security commands are
  also accepted from a paired phone over an encrypted Bluetooth link, provided
  that link is unlocked (above) or the device has never been shared (one
  paired phone).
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
| `E7` | Not permitted on this link (device is shared and this link is locked; send `0E` with the code, or use USB) |
| `E9` | Flash erase failed |
| `EA` | Flash program failed |
| `EB` | Flash verification failed |
