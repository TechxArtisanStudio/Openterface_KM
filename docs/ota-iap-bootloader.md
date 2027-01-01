# Route I — IAP bootloader and signed OTA updates

Status: implemented and validated on the KeyMod bench (hw_id 3), 2026-12-31 / 2027-01-01.
Supersedes the fallback plan in `product-isp-entry-design.md` §5; the partition numbers below are
the ones actually built.

Operator's guide (how to run the update): [`docs/ota-update-guide.md`](ota-update-guide.md).

## 1. Overview

```
 power-on ─► BOOT (0x0000, 24K) ── reads META ──► installed APP ok? ─► jump APP (0x7000)
                  │
                  └─ PENDING / FAIL(APP_ERASED) ─► verify STAGING (signature, hashes, CRC,
                                                   anti-rollback) ─► inflate DEFLATE into APP
                                                   ─► append OK ─► jump APP
```

- **BOOT** runs on every reset, is never written at runtime, and is the only code that erases or
  writes APP. BOOT is product-specific: `BOOT_HW_ID` (= `BOARD_VERSION`) is compiled in.
- **APP** is linked at `0x7000` (`HAL/Link.ld`, `HAL/Link_overlay.ld`). It contains the DFU
  receiver (`APP/ota.c`) that writes a downloaded package into STAGING and appends a PENDING
  record to META, then resets.
- **STAGING** holds the package verbatim: `[64B header][comp_size payload][64B signature]`.
- **META** is a 4K append-only log of 32-byte records (16 pages x 8 records = 128 slots). One
  256-byte page is read-modify-written per append with the fast-program API.
- The update is **restartable at any point**: as long as the newest META record is PENDING or
  FAIL(APP_ERASED), every boot re-verifies STAGING from scratch before touching APP. A power loss
  during verify, inflate or flash programming leaves that state and the next boot simply repeats
  it.

## 2. Flash partition (CH32V208, 448K code region)

| Region | Range | Size | Notes |
|---|---|---|---|
| BOOT | `0x00000 - 0x05FFF` | 24K | Ed25519 (monocypher) + raw-DEFLATE inflate + flash + CRC32; currently 19,112 B |
| META | `0x06000 - 0x06FFF` | 4K | 16 x 256 B pages, 32 B records, 8 per page |
| APP | `0x07000 - 0x42FFF` | 240K | linked at `OTA_APP_BASE`; ~225 KB used |
| STAGING | `0x43000 - 0x69FFF` | 156K | max package payload 159,616 B (`OTA_MAX_COMP_SIZE`) |
| BLE pair config | `0x6A000` | 4K | `ble_pair_config.c` (reserved, never touched by OTA) |
| ECM IP config | `0x6B000`, `0x6C000` | 8K | `ecm_ip_config.c` dual pages A/B (reserved) |
| config pages | `0x6D000`, `0x6E000`, `0x6F000` | 12K | BLENAMECFG / DEFTCFG / USBMODECFG (unchanged) |
| data region | `0x70000 - 0x77FFF` | 32K | SNV bond record at `0x77C00` (unchanged) |

`ota_pack.py combine` builds the image written from address 0:
`[BOOT][META erased 0xFF][APP at 0x7000]` up to `0x43000` (274,432 B for the current build).
Erasing META is what makes a ROM-ISP flash of a new APP safe: an old META OK record would not
match the new APP's CRC32 and the bootloader would refuse to start it.

### Flash programming notes (CH32V208, learned the hard way)

- `FLASH_ErasePage_Fast` / `FLASH_ProgramPage_Fast` (256-byte pages) are the only fast path.
- **Pass the `0x08000000`-based physical address** (`OTA_FLASH_PHYS(addr)`). Erase goes through
  `FLASH->ADDR` so the `0x00000000` fetch alias happens to work, but page programming writes
  through the CPU bus: a write to the alias never reaches the controller and `WR_BSY` stays set
  forever. The standard 4K/half-word API through the alias faults (HardFault -> reset).
- Read-back verification (MEMCMP, CRC32) works through either mapping and keeps using the alias
  pointers.

## 3. Package format

Header, 64 bytes, little-endian (`ota_header_t` in `APP/include/ota.h`):

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | magic `0x544F4D4B` ("KMOT") |
| 4 | 1 | hdr_ver = 1 |
| 5 | 1 | hw_id (BOARD_VERSION: 1 KVM-GO, 2 Mini-KVM, 3 KeyMod) |
| 6 | 2 | flags, bit0 = signed (mandatory) |
| 8 | 4 | fw_version (monotonic, >= rollback floor) |
| 12 | 4 | raw_size (decompressed APP size) |
| 16 | 4 | comp_size |
| 20 | 4 | raw_crc32 (CRC32 of the APP image) |
| 24 | 4 | comp_crc32 (CRC32 of the compressed payload) |
| 28 | 4 | hdr_crc32 (CRC32 of bytes 0..27) |
| 32 | 32 | SHA-512(compressed payload)[0..31] |

Then `comp` (raw DEFLATE, RFC 1951, no zlib/gzip wrapper; zlib `wbits=-15`), then the 64-byte
Ed25519 signature **over the 64-byte header**. The header carries every hash and size, so one
signature binds version, hw_id, sizes and payload digests.

Current KeyMod APP: 225,176 B raw -> ~150,371 B compressed (66.8%). Throughput over CH9329 DATA
frames (128 B payload): ~4.16 KB/s, ~36 s per upload.

## 4. Boot flow (`boot/main.c`)

1. Load newest valid META record (`latest`) and newest valid OK record (`latest_ok`).
   `floor = latest_ok.fw_version` if there is an OK record.
2. If `latest` is PENDING, or FAIL with `OTA_META_FLAG_APP_ERASED` (0x01):
   - `staging_verify`: header valid -> `hw_id == BOOT_HW_ID` -> Ed25519 signature over the header
     -> SHA-512(comp) == payload_hash -> CRC32(comp) == comp_crc32. Then `fw_version >= floor`
     (anti-rollback).
   - If OK: `boot_apply`: inflate `comp` into APP in 256-byte pages (each page: erase, program,
     MEMCPY check; streaming CRC32 over real output bytes; final APP size must equal `raw_size`;
     read-back CRC32 over the whole APP must equal `raw_crc32`). On success append
     `OK(hdr)` and jump to APP.
   - If apply fails: append `FAIL | APP_ERASED` and halt (`wfi` loop; recover with ROM ISP or
     power cycle - the next boot retries as long as STAGING verifies).
   - If verify fails: PENDING -> append `FAIL` (flags 0; APP untouched) and continue with the
     installed image; FAIL(APP_ERASED) -> halt.
3. No pending update: if there is an OK record, the installed APP must match `raw_size` /
   `raw_crc32` of that record, else halt.
4. Factory state (META has no valid record, e.g. after ROM ISP flashing a full image): trust APP
   if its reset entry at `0x7000` looks like a JAL.

`boot_jump_app`: `csrci mstatus, 8`, `fence.i`, jump to `0x7000`.

## 5. META log (`ota_shared.c`)

32-byte record: `magic "KMET" (4) | seq (4) | state (1) | flags (1) | hw_id (2) | fw_version (4) |
comp_size (4) | raw_size (4) | raw_crc32 (4) | rec_crc32 (4)`. Valid = magic + seq != 0 +
state <= 3 + CRC32(bytes 0..27).

States: 1 PENDING, 2 OK, 3 FAIL. `ota_meta_append` finds the first erased slot, copies the
256-byte page into RAM, patches the slot, erases the page, programs it back, verifies by MEMCMP.
When all 128 slots are used, slot 0 (page 0) is recycled.

Limitations: because each append re-programs a whole page, a power loss inside that window loses
the other records of that page (up to 8), which can also drop the newest OK record and therefore
the remembered rollback floor. The installed APP is unaffected (the bootloader falls back to the
factory "entry looks sane" rule if no record survives, or to an older OK record whose APP CRC32
no longer matches and halts). Anti-rollback is best-effort against power loss, not a hardware
counter.

## 6. App DFU protocol (CH9329 commands 0x40..0x44, USB or encrypted BLE link)

All commands are ordinary CH9329 frames (57 AB addr cmd len payload sum) on the host CDC-ACM
port, or on BLE (128-bit service RX characteristic, or the legacy FFF0 RX characteristic, on an
encrypted bonded link). `OTA_SourceAllowed()` accepts USB unconditionally and BLE only on an
encrypted, non-guest link (same `Peripheral_AuthorityAllowed()` gate as the other privileged
commands); frames tunnelled through the target-side network bridge are rejected. Reply payload byte 0 is the status (0 = OK), see `OTA_STATUS_*`
in `ota.h` (0xE3 command rejected, 0xE7 denied).

| Cmd | Name | Request payload | Reply payload |
|---|---|---|---|
| 0x40 | OTA_INFO | none | 32 B (below) |
| 0x41 | OTA_START | 64 B header | status |
| 0x42 | OTA_DATA | `offset:4` + 1..128 data bytes | `status:1` + `received:4` |
| 0x43 | OTA_APPLY | none | status (then device resets; reply may be lost) |
| 0x44 | OTA_ABORT | none | status |

OTA_INFO reply: `[status][proto=1][hw_id][flags bit0=upload_active][installed_version:4]
[rollback_floor:4][max_comp:4][max_raw:4][received:4][meta_state][meta_flags][ok_state][rsvd]
[meta_seq:4]`.

- START validates the header, `hw_id == version` (compiled `BOARD_VERSION`), `fw_version > 0` and
  `fw_version >= floor`; it does not check the signature (the app has no crypto).
- DATA streams the whole package verbatim from offset 0; offsets must be contiguous. A 256-byte
  page is flushed to STAGING (fast erase + program + MEMCMP) as soon as `page_fill` reaches 256;
  the final partial page is flushed (0xFF-padded) at APPLY. A running CRC32 over the compressed
  payload slice is compared with `hdr.comp_crc32` at APPLY (ERR_CRC drops the session, nothing
  is recorded in META).
- APPLY appends `PENDING(hdr)` with the fast flash path and schedules a reset (`Peripheral_
  ScheduleSystemReset(500)` on BLE builds so the reply can drain, `NVIC_SystemReset()` otherwise).
  If the META append fails the session stays active and APPLY can be retried.
- ABORT drops the upload session (`active=0`).

Status codes: 0 OK, 1 ERR_STATE, 2 ERR_PARAM, 3 ERR_HDR, 4 ERR_HW, 5 ERR_ROLLBACK, 6 ERR_SIZE,
7 ERR_OFFSET, 8 ERR_FLASH, 9 ERR_CRC, 0x0A ERR_SIG, 0x0B ERR_STATE_META, 0x0C ERR_HASH (boot
verify only).

## 7. Host tools

### `tools/ota_pack.py` (pure Python, stdlib + own Ed25519)

```
ota_pack.py keygen   [--seed-out tools/ota_devkey.seed] [--header-out boot/ota_pubkey.h]
ota_pack.py pack     --app build/openterface-km-firmware.bin --hw-id 3 --version N -o fw.ota
ota_pack.py info     fw.ota [--pubkey HEX]
ota_pack.py combine  --boot boot/boot.bin --app build/openterface-km-firmware.bin -o full.bin
ota_pack.py keycheck --seed release.seed --header boot/ota_pubkey.h
ota_pack.py selftest
```

`pack` prints raw/compressed sizes and ratio and self-verifies signature and hashes. The default
signing seed is `tools/ota_devkey.seed` (the public development key). `boot/ota_pubkey.h` holds
the **production** public key `8b07c56fbc3d037b30ebb6050a374c452239a6645f74c5c6a1888a0372cb66c0`;
its seed lives in the `OTA_SIGNING_SEED` repository secret and offline copies at
`~/.config/openterface/ota_release.seed` (never in the repository). `keycheck` derives the
public key from a seed and compares it with `boot/ota_pubkey.h`; CI runs it before signing so a
mismatched or malformed secret fails the build instead of shipping rejected packages.

### `tools/ota_upload.py` (stdlib raw-tty CH9329 client)

```
ota_upload.py info    [--port /dev/ttyACMx]
ota_upload.py abort
ota_upload.py upload  fw.ota [--chunk 128] [--timeout 3.0] [--reboot-timeout 60]
                      [--pubkey HEX] [--xhci-rebind 0000:00:15.0]
```

`tools/ota_update.sh` wraps build + `ota_upload.py upload` + post-reboot verification into one
command (see "Upgrading a running device to v2" in §8).

Flow: OTA_INFO -> OTA_START -> OTA_DATA* (retries an ambiguous frame at the same offset; accepts
ERR_OFFSET with `received == offset+n` as already-applied) -> OTA_APPLY (reply loss tolerated) ->
polls every `/dev/ttyACM*` until `installed_version == fw_version`. `--xhci-rebind` is a bench
workaround for xHCI controllers that stall when the device resets mid-transfer.

## 8. Build and flashing

`./build.sh <product>` now builds, in order:

1. the app -> `build/openterface-km-firmware.bin` (linked at `0x7000`, **not** flashable at 0),
2. the bootloader for this product: `make -C boot HW_ID=<BOARD_VERSION> clean all` ->
   `boot/boot.bin` (enforces the 24K BOOT limit at link time and in the Makefile),
3. the full image -> `build/openterface-km-firmware-full.bin` and
   `output/openterface-km-firmware-<product>[-transport]-full.bin`; this is what
   `tools/flash.sh <product>` / wchisp writes from address 0.

Optional OTA package: `./build.sh --ota-version N [--ota-seed FILE] <product>` also writes
`output/...-vN.ota` (signed; warns when the repository dev key is used).

HW_ID mapping: kvmgo 1, minikvm 2, keymod-plus / keymod-plus-beta / keymod-mini 3.

### GitHub Actions (`.github/workflows/build.yml`, `release.yml`)

The CI build (Windows runner) runs the same steps after the four app builds:

- `make -C boot HW_ID=<n> clean all` per product (boot.bin 19,112 B),
- `ota_pack.py combine` -> `output/openterface-km-firmware-<product>-full.bin`
  (the only image to write from 0x0; the app-only `.bin` stays in the artifact for
  symbol/debug use only),
- when `ota_version` is given: `ota_pack.py pack` -> `output/...-v<ota_version>.ota`
  and `ota_pack.py info`.

Products and artifact names: `kvmgo` (hw 1), `mini-kvm` (hw 2), `keymod-plus` (hw 3),
`keymod-mini` (hw 3).  Every artifact contains `.hex .bin -full.bin .elf .map` and, when a
version was supplied, `-v<N>.ota`.

- **Triggering a package build:** Actions -> Build ... -> Run workflow -> set
  `ota_version` (e.g. `10203`); push/PR builds leave it empty and produce only
  `-full.bin`.
- **Releases:** `release.yml` bumps the tag `vX.Y.Z`, passes
  `ota_version = X*10000 + Y*100 + Z` (v1.2.3 -> 10203; minor/patch must stay < 100,
  the job fails otherwise) and attaches the `.ota` files to the GitHub Release.
- **Signing:** the repository secret `OTA_SIGNING_SEED` holds the production 32-byte hex
  Ed25519 seed (configured; its public key is `boot/ota_pubkey.h`).  The workflow checks the
  format and that the derived public key matches `boot/ota_pubkey.h` before packing; without
  the secret it warns and signs with the development key (`tools/ota_devkey.seed`), which a
  production bootloader rejects.  `release.yml` forwards the secret with `secrets: inherit`.
- **Size:** because the Route I APP partition is 240K, the BLE-capable products are built
  with `BLE_SLIM=1` (KVMGo 227,512 B; without it ld overflows the 240K partition by 824 B).
  Compressed sizes leave ~7.4K of the 156K STAGING headroom on the BLE products
  (KVMGo 151,969 B, keymod-plus 151,644 B, keymod-mini 151,242 B; mini-kvm 30,996 B).
- **STAGING boundary:** STAGING is 0x43000-0x69FFF (156K, max payload 159,616 B).
  `0x6A000` is the BLE pair config page and `0x6B000/0x6C000` are the ECM IP config
  pages; an earlier 168K map reached into them.

### Upgrading a running device to v2 (no power cycle)

Requires a device already running the Route I firmware (BOOT + DFU-capable app, e.g. v1).
Nothing is unplugged, no BOOT button, no wchisp: the device resets itself after APPLY.

**One-shot helper:** `./tools/ota_update.sh` does steps 1-4 below in one go. With no
arguments it reads the device's `installed_version` / `rollback_floor` and uses the next
version; `--version 2` pins it, `--no-build` reuses the existing package, `--pkg FILE`
uploads a package as-is, `--dry-run` only prints the commands. It auto-selects the MRS GCC
on bbot / `~/tools/wch-wrappers` on the Mac and auto-detects the bench xHCI controller
(`0000:00:15.0`) for the post-reset rebind. Validated on the bench for v1 -> v2:

```
cd ~/projects/Openterface/Openterface_KM
./tools/ota_update.sh
# installed_version=2 rollback_floor=2 meta=OK seq=4 ok_state=2
```

Manual steps (what the helper runs):

1. Build the app, bootloader, full image and the signed v2 package on the bench host:

   ```
   cd ~/projects/Openterface/Openterface_KM
   export MRS=$HOME/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/Toolchain/RISC-V\ Embedded\ GCC/bin
   ./build.sh --compiler "$MRS" --ota-version 2 keymod-plus
   ```

   On the Mac: `./build.sh --compiler ~/tools/wch-wrappers --ota-version 2 keymod-plus`.
   Outputs: `output/openterface-km-firmware-keymod-plus-v2.ota` (signed, ~150 KB) and
   `output/openterface-km-firmware-keymod-plus-full.bin` (factory/ROM-ISP image, 274,432 B).
   `make -C boot` must see the MRS compiler in `PATH`; `build.sh` exports it from `--compiler`.

2. Sanity-check the package and the device state:

   ```
   python3 tools/ota_pack.py info output/openterface-km-firmware-keymod-plus-v2.ota
   python3 tools/ota_upload.py info      # expect installed_version=1 rollback_floor=1
   ```

   `info` scans `/dev/ttyACM*` and picks the port that answers `OTA_INFO`, so no `--port` is
   required; `--port` is only tried first, the scan still covers the other ACM nodes.

3. Upload over the host ACM port:

   ```
   python3 tools/ota_upload.py upload output/openterface-km-firmware-keymod-plus-v2.ota \
       --xhci-rebind 0000:00:15.0
   ```

   `--xhci-rebind` is only for the bbot bench (its xHCI controller wedges when the device reset
   re-enumerates); drop it on a normal host. Expected sequence: START -> DATA x ~1176 ->
   APPLY (~36 s upload at 4.16 KB/s) -> app appends PENDING and resets -> BOOT verifies, inflates
   into APP (~21 s on the bench incl. rebind) -> app re-enumerates -> tool reports
   `installed_version=2`.

4. Verify after the reboot:

   ```
   python3 tools/ota_upload.py info
   # installed_version=2 rollback_floor=2, meta state=OK
   ```

   Optional: full regression on the new build (`tests/run_regression.py --layer all ...`).

Notes:
- `fw_version` must be strictly above the current rollback floor; a package with `<= floor`
  is rejected at START with `ERR_ROLLBACK` and the device keeps running v1.
- The dev key in `tools/ota_devkey.seed` signs these test packages. A package signed with a
  different key passes upload (the app cannot verify Ed25519) and is rejected by BOOT, which
  appends FAIL and boots the old v1 app.
- If the upload is interrupted, re-run step 3 (the staged copy is ignored until APPLY, and a
  partial one is overwritten by the next START). Recovery when in doubt: ROM ISP reflash of
  the `-full.bin` via `tools/flash.sh`.

## 9. Security properties and open items

- Signature is **mandatory and checked in BOOT before any APP erase** (a tampered package can
  upload and reach APPLY, but the bootloader refuses it and records FAIL). Tested.
- Anti-rollback: app rejects `fw_version < floor` at START, boot re-checks against the newest OK
  record. Tested at app level; boot check is the same comparison.
- BOOT and META are out of reach of the app's DFU writer: the app only erases/programs pages in
  STAGING (and its own META append). There is no runtime path that writes BOOT.
- The app cannot verify Ed25519 (RAM); it checks header/CRC32 only. This is by design - the
  bootloader is the authority.
- BOOT itself is not updatable over the air; ROM ISP (BOOT button / control board) remains the
  factory recovery path. `boot_jump_app` passes no parameters; BOOT banner/version is not exposed
  over CH9329 yet.
- **Signing keys**: `boot/ota_pubkey.h` is the production public key.  Its seed is stored in
  the GitHub secret `OTA_SIGNING_SEED` and offline copies at
  `~/.config/openterface/ota_release.seed` (0600) on the release workstation and bench host;
  it is not in the repository.  `tools/ota_devkey.seed` is a public development key and only
  works with a BOOT built from the dev public key - production BOOT rejects dev-signed
  packages.  Key rotation: generate a new pair (`ota_pack.py keygen`), update the secret and
  `boot/ota_pubkey.h`, rebuild BOOT and reflash field devices via ROM ISP (old BOOT only
  trusts the old key).
- Flash read protection / debug lock for production (audit item) is not part of this change.

## 10. Bench validation (KeyMod Plus, hw_id 3, bbot + ctrl board)

Environment: Fedora bench host, ROM ISP via `tools/ctrl_board.py flash`, power-cut via control
board PA13 (with an xHCI rebind between power-off and power-on because the control board wedges
when the KeyMod USB devices disappear).

| Test | Result |
|---|---|
| v1 upload -> boot verify+inflate -> APP v1, META OK, NCM echo | PASS |
| v2, v3, v4 uploads; floor follows installed version (2, 3, 4) | PASS |
| START: v1 after v2 (rollback) | ERR_ROLLBACK, device unchanged |
| START: hw_id 2 package on hw 3 | ERR_HW |
| START: bad magic | ERR_HDR |
| START: signed flag cleared (CRC fixed) | ERR_SIG |
| START: comp_size 200000 > max | ERR_SIZE |
| DATA offset out of order; DATA after ABORT | ERR_OFFSET; ERR_STATE; ABORT OK |
| payload byte flipped -> APPLY | ERR_CRC, no META record appended, session dropped |
| signature byte flipped -> upload+APPLY accepted by app -> BOOT | boot rejects, FAIL(0) appended, old APP boots |
| header fw_version 3->9 with recomputed hdr CRC, old signature | boot rejects at Ed25519 check, FAIL(0), old APP boots |
| power loss mid-upload (40 KB) | ignored, old APP boots, META untouched |
| power loss after full staging without APPLY | ignored, old APP boots |
| power cut at +0.05 s / +0.7 s / +2.5 s / +6.0 s after APPLY | all recover: next boot re-verifies STAGING, applies, appends OK, boots new version (v5, v6, v7, v8) |
| full regression `tests/run_regression.py --layer all` on OTA-installed v8 | see log (baseline: formula 24 + ncm 10 pass / 5 skip, ble 23 skip without an adapter) |
| ROM ISP reflash of the full image | clean factory state (META 0xFF), APP trusted by entry check |

Timing observed: upload 150,499 B in 36.2 s (4.16 KB/s); APPLY reply to `installed_version=N`
21.5-21.8 s including the bench xHCI rebind (~6 s) and USB re-enumeration.

## 11. Known limitations / next steps

- `OTA_DATA` throughput (~4.2 KB/s) is limited by per-frame CH9329 round trips and a full
  256-byte page erase+program per 128 B; a larger DATA frame (up to 255 B per CH9329 frame) would
  cut the frame count roughly in half.
- META is a page-RMW log (see §5 for the power-loss tradeoff).
- OPQT (host app) integration of 0x40..0x44 is not done yet; only the reference CLI
  (`tools/ota_upload.py`) exists.
- BOOT version reporting and a `GET_BOOT_INFO` command would help field diagnostics.
