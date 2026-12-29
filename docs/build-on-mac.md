# macOS / Linux Build Notes

## Current Validated Workflow (2026-11-17)

Firmware can now be **built and flashed entirely on Linux** using the MounRiver Studio (MRS) Linux toolchain. No Windows machine is required.

### Quick Start

```bash
# 1. Install the MRS Linux toolchain
mkdir -p ~/tools
tar -xf ~/Downloads/MRS_Toolchain_Linux_X64_V300.tar.xz -C ~/tools

# 2. Add the toolchain to PATH
export PATH="$HOME/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/Toolchain/RISC-V Embedded GCC/bin:$PATH"

# 3. Verify
riscv-none-embed-gcc --version
# riscv-none-embed-gcc (xPack GNU RISC-V Embedded GCC, 64-bit) 8.2.0

# 4. Build (keymod-plus-beta: the bench dev kit; CDC-NCM is the default
#    transport for the KeyMod family, pass USB_TRANSPORT=ecm for the ECM build)
cd build
make clean
make PRODUCT=keymod-plus-beta

# 5. Generate binary
riscv-none-embed-objcopy -O binary openterface-km-firmware.elf openterface-km-firmware.bin

# 6. Flash (see build-flash-cycle.md for ISP mode entry)
~/.cargo/bin/wchisp flash openterface-km-firmware.bin
```

### Toolchain Details

| Property | Value |
|----------|-------|
| Package | `MRS_Toolchain_Linux_X64_V300.tar.xz` |
| Install path | `~/tools/MRS-linux-x64/` |
| GCC path | `~/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/Toolchain/RISC-V Embedded GCC/bin/` |
| Compiler | `riscv-none-embed-gcc` (xPack GNU RISC-V Embedded GCC, 64-bit) 8.2.0 |
| Supported arch | `rv32imacxw` (WCH custom `xw` extension) |

### Build Products

```bash
make PRODUCT=kvmgo          # KVMGo (board v1)
make PRODUCT=minikvm        # Mini-KVM v1.2 (board v2)
make PRODUCT=keymod-plus    # KeyMod Plus — external 32KHz oscillator (board v3)
make PRODUCT=keymod-plus-beta  # KeyMod Plus Beta — internal RC oscillator, same USB features as Plus (board v3)
make PRODUCT=keymod-mini    # KeyMod Mini — internal RC oscillator, no CDC-ACM (board v3)
```

## Toolchain Notes

- The MRS Linux toolchain is the **same xPack GCC 8.2.0** bundled with MounRiver Studio on Windows. It supports the WCH custom `xw` RISC-V extension required by the CH32V208.
- The CI uses `openwch/risc-none-embed-gcc` 8.2.0-3.1.1 (same GCC 8.2.0 base).
- GCC 12 and newer can build an image that **links, flashes, verifies and is completely dead**. Read the next section before using one.

### Building with GCC 12+ (Apple Silicon, Homebrew, plain xPack)

Two things break, and neither is reported as an error.

**1. `interrupt("WCH-Interrupt-fast")` is silently downgraded.** Upstream GCC does not know the
WCH string. It prints

```
warning: argument to 'interrupt' attribute is not '"user"', '"supervisor"', or '"machine"' [-Wattributes]
```

and then compiles the handler as an ordinary function: no register save, and it returns with
`ret` instead of `mret`. The first interrupt (SysTick, about 1 ms after reset) therefore jumps
into garbage. The device never enumerates — no NIC, no CDC — and the symptom looks like a
descriptor bug or a power problem, which is exactly how it was misdiagnosed.

`APP/include/wch_irq.h` fixes this: it expands to the WCH fast form under GCC < 12 and to the
standard `interrupt` form otherwise. Use `WCH_IRQ_FAST` for any new handler; do not write the
attribute literal.

**2. `.bss` grows by roughly 20 KB.** GCC 15 gives each inlined copy of a block-scope `static`
array its own storage, so a `mode 8` (NCM) + BLE image used to overflow the 64 KB RAM. The
endpoint-buffer fix in
[`usb-endpoint-map-mode8.md`](usb-endpoint-map-mode8.md#23-buffer-layout) reclaimed 3968 B,
which is what the 20 KB inflation was eating, and the bench image now links:

```bash
# links locally on 2026-11-28 (GCC 15.2 via the ~/tools/wch-wrappers shim, Apple Silicon):
# CDC-NCM (default): 233 684 B flash, 60 156 B of .data+.bss, plus the 2 048 B stack
./build.sh keymod-plus-beta

# CDC-ECM, same tree: 230 144 B flash, 51 336 B of .data+.bss, plus the stack
./build.sh --ecm keymod-plus-beta
```

The ECM image is the smaller of the two on RAM (51 336 B of `.data`+`.bss` against 60 156 B):
the NCM path owns the frame queues, the ECM path does not. Both fit; only NCM was ever
measured on the bench.

That is `keymod-plus-beta` because the bench board is a beta dev kit: `BOARD_VERSION=3` with the
internal RC oscillator, which is what `ENABLE_OSCILLATOR=0` selects (`CLK_OSC32K=1`, LSI).
`keymod-plus` is the same board revision with the external 32 kHz crystal fitted (`CLK_OSC32K=0`,
LSE); flashing one where the other belongs leaves the 32 kHz source unconfigured. 1 340 B
`.data` plus 58 816 B `.bss` leave 3 328 B of malloc arena between the end of `.bss`
(`0x2000EB00`) and the stack at `0x2000F800`, and the 2 048 B stack brings RAM to 62 204 B
(94.9 %). The 0x16/0x17 timing counters and the 0x19 window counter documented in
[`ble-tx-timing-stats.md`](ble-tx-timing-stats.md) cost 1 784 B of that flash and 168 B of that
`.bss`; without them the same tree links at 231 324 B with `.bss` ending at `0x2000EA58`
(3 496 B arena).

**Measure the `build/` artifact, not `obj/`.** `obj/` still holds an MRS-produced ELF from an
earlier configuration; reading its sections reports `.bss` ending at `0x2000C110` and a 14 064 B
arena, i.e. 10.5 KB more headroom than the image `build.sh` actually produces. `build.sh` writes
`build/openterface-km-firmware.elf` and copies the `.bin`/`.hex` to `output/`; check those, or
`riscv-none-embed-size build/openterface-km-firmware.elf`.


One flag still matters:

| Flag | Why |
|---|---|
| `--no-ble` | drops ~14 KB and leaves a lot more slack; use it when you only need to test the USB function, not the radio |
| `--ncm` | builds the NCM-only composition (mode 8) instead of the default and writes `<product>-ncm.bin`; `keymod-mini` still defaults to this transport |
| `--ecm` | builds the CDC-ECM composition instead of the default and writes `<product>-ecm.bin` |

The default is mode 9 (`hid_acm_ncm_bridge`, CDC-NCM + CDC-ACM) for `keymod-plus` and
`keymod-plus-beta`, and mode 8 (`hid_ncm_bridge`, NCM only) for `keymod-mini` — its bare
image name is that default.

`USB_WORK_MODE_RUNTIME_PROFILES=0` used to be a third: with `1` (the makefile default until 2026-12-28; now `0`) a stale
mode record in flash wins over the compiled mode, so the image enumerates but exposes the wrong
function, e.g. no NIC. `build.sh` now passes `0` on its own for any bridge mode — NCM and ECM
alike, the same value `build.yml` uses; spelling it out is harmless but no longer needed. The
old RAM overflow with `1` (mode 7 `.bss` ran to `0x200139cf` against the stack at `0x2000F800`)
is handled since 2026-12-28: with `USB_WORK_MODE_RUNTIME_PROFILES=1` the build uses
`HAL/Link_overlay.ld`, which overlaps the mode-exclusive buffers. Verified on the merged tree
(2026-12-29, xPack GCC 15.2, base mode 8, keymod-plus): 62,628 B RAM used, 860 B
headroom — re-measure with MRS GCC 8.2 before quoting MRS figures.

Images built this way are for the bench only. Ship builds must still come from the 8.2 toolchain:
it is the only one that produces the fast-interrupt code the firmware was written for, and the
only one whose RAM figures are meaningful.

## Flash Tool

Install `wchisp` for flashing:

```bash
cargo install wchisp --git https://github.com/ch32-rs/wchisp
```

On Linux, install udev rules so `wchisp` can access the ISP USB device without root:

```bash
sudo tee /etc/udev/rules.d/50-wchisp.rules << ‘EOF’
SUBSYSTEM=="usb", ATTR{idVendor}=="1a86", ATTR{idProduct}=="55e0", MODE="0666"
SUBSYSTEM=="usb", ATTR{idVendor}=="4348", ATTR{idProduct}=="55e0", MODE="0666"
EOF
sudo udevadm control --reload-rules && sudo udevadm trigger
```

### Flashing with the Dev Kit control board

The control board is a small USB CDC device (`1a86:fe0c`, product
"Openterface control") wired to the target's BOOT pin and power rail, so the
BOOT+replug dance can be scripted. `tools/ctrl_board.py` runs on macOS and
Linux: it finds the port by USB product string, confirms ISP/run state through
`ioreg` on macOS and `lsusb` on Linux, and **verifies the ACK** for every frame.

```sh
python3 tools/ctrl_board.py status          # devices + which port it picked
python3 tools/ctrl_board.py isp on          # power OFF → BOOT HIGH → power ON
python3 tools/ctrl_board.py isp off         # BOOT LOW → power cycle → wait for run
python3 tools/ctrl_board.py flash output/openterface-km-firmware-keymod-plus-beta.bin
```

`flash` is the whole cycle: enter ISP, `wchisp flash`, exit ISP, wait for
"Openterface Host". Measured on the bench board with pyserial installed:
6/6 cycles entered ISP on the first attempt, ~3 s for an enter/inspect/exit
cycle, and the one-command flash ran end to end (229 sectors, Verify OK, target
back in run mode).

Every frame is answered, so failures are detectable instead of silent:
`57 AB 00 <cmd|0x80> 01 <state> <sum>`, e.g. BOOT LOW answers
`57 AB 00 99 01 00 9C`. One detail that used to produce false confidence — the
board listens at **460800** baud; at 115200 it ignores frames without any
error, which is why the old script printed its step labels and changed nothing.

The frames, if you ever need to drive it by hand (7 bytes, 460800 baud):

| Step | Frame | Meaning |
|---|---|---|
| power off | `57 AB 00 1A 01 00 1D` | PWR low |
| BOOT high | `57 AB 00 19 01 01 1D` | BOOT pin high (ISP) |
| power on | `57 AB 00 1A 01 01 1E` | PWR high |
| BOOT low | `57 AB 00 19 01 00 1C` | release BOOT (run mode) |

In ISP mode the CH32V208 enumerates as `55e0` (`1a86:55e0` or `4348:55e0` — the
bootloader shows both depending on how it was entered), and after the final
power-on the running image appears as USB product "Openterface Host". Flashing
erases the BLE bond — see
[ble-eth-ssh-usage.md](ble-eth-ssh-usage.md#common-failures) before reconnecting
over BLE.

## Troubleshooting

- `riscv-none-embed-gcc` not found: ensure the MRS toolchain `bin/` directory is on your `PATH`.
- `wchisp` timeout: check that the device is in ISP mode (VID 0x1A86 or 0x4348, PID 0x55E0) and udev rules are installed.
- Firmware doesn’t boot after flash: verify you released the BOOT pin and power-cycled the target after flashing. See [build-flash-cycle.md](build-flash-cycle.md).
- `RAM: 64 KB / 64 KB 100.00%` in the build report: this is a reporting artifact, not an overflow. `.stack` is placed at `ORIGIN + LENGTH - 2048`, so the linker counts the whole end of the region as used. Read the gap instead — with mode 8 + BLE on GCC 15, `.bss` ends at `0x2000DE50` and `.stack` starts at `0x2000F800`, i.e. 6576 B free. A real overflow fails the link.
- Local size figures do not line up with CI: the same `PRODUCT=kvmgo USB_WORK_MODE=hid_ncm_bridge` configuration is 58 956 B (89.96%) under GCC 15 and 58 440 B (89.17%) under the CI 8.2 toolchain. Compare against the same toolchain only.
- `wchisp` reports a size larger than the `.bin` (e.g. 232 448 for a 231 568 B image): it pads the image to the flash block size before writing. Not an error.
