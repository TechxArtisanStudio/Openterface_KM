# Openterface KM Build & Flash Scripts

This directory contains build and flash scripts for compiling and programming the Openterface KM firmware.

## Available Scripts

### Build Scripts

| Script | Environment | Description |
|--------|-------------|-------------|
| `build.ps1` | Windows PowerShell | **Recommended for Windows** |
| `build-win.sh` | Git Bash / MSYS2 / WSL | For command-line users |
| `build.sh` | Linux / macOS | Original script |

### Flash Scripts

| Script | Environment | Description |
|--------|-------------|-------------|
| `tools/flash.ps1` | Windows PowerShell | **Recommended for Windows** |
| `tools/flash-win.sh` | Git Bash / MSYS2 / WSL | For command-line users |
| `tools/flash.sh` | Linux / macOS | Original script |

### Combined Scripts

| Script | Environment | Description |
|--------|-------------|-------------|
| `build-and-flash.ps1` | Windows PowerShell | Build + Flash in one command |

## Prerequisites

### 1. Mount River Studio (Recommended)
If you have Mount River Studio installed, the scripts will automatically detect the toolchain at:
```
D:\MounRiver_Studio2\resources\app\resources\win32\components\WCH\Toolchain\RISC-V Embedded GCC\bin
```

### 2. Flash Tool (choose one)

#### Option A: wchisp (Recommended)
Rust-based WCH ISP tool, auto-detects chip type.

```powershell
# Install via cargo
cargo install wchisp --git https://github.com/ch32-rs/wchisp
```

#### Option B: WCHISPTool_CMD (Official)
Official WCH command-line ISP tool. Download from [WCH official site](http://www.wch.cn/downloads/WCHISPTool_download.html).

## Quick Start

### Build Firmware

**PowerShell:**
```powershell
.\build.ps1 kvmgo          # Build KVMGo
.\build.ps1 all            # Build all versions
.\build.ps1 -NoBle kvmgo   # Build without Bluetooth
```

**Git Bash:**
```bash
./build-win.sh kvmgo
./build-win.sh all
./build-win.sh --no-ble kvmgo
```

### Flash Firmware

**PowerShell:**
```powershell
.\tools\flash.ps1 kvmgo              # Flash KVMGo
.\tools\flash.ps1 -Firmware custom.bin  # Flash custom firmware
```

**Git Bash:**
```bash
./tools/flash-win.sh kvmgo
./tools/flash-win.sh --firmware custom.bin
```

### Build + Flash (One Command)

```powershell
.\build-and-flash.ps1 kvmgo          # Build and flash KVMGo
.\build-and-flash.ps1 -NoBle minikvm # Build without BLE and flash
```

## Build Targets

| Target | Description | BOARD_VERSION | BLE | USB transport |
|--------|-------------|---------------|-----|---------------|
| `kvmgo` | KVMGo | 1 | Enabled | CDC-ACM + CDC-NCM (HID + ACM + NCM, mode 9; fixed) |
| `minikvm` | Mini-KVM v1.2 | 2 | Disabled | CDC-ACM (HID + ACM only) |
| `keymod-plus` | KeyMod Plus | 3 | Enabled | CDC-NCM (default), `--ecm` |
| `keymod-mini` | KeyMod Mini | 3 | Enabled | CDC-NCM (default), `--ecm` |
| `keymod-plus-beta` | KeyMod Plus Beta | 3 | Enabled | CDC-NCM (default), `--ecm` |
| `all` | Build all versions | - | - | as above |

### KeyMod USB transport: NCM by default, ECM on request

The KeyMod family builds the same firmware with either CDC-NCM (mode 8) or CDC-ECM (mode 7/4)
toward the host. `build.sh` defaults to NCM:

```bash
./build.sh keymod-plus-beta        # CDC-NCM  -> output/...-keymod-plus-beta.bin
./build.sh --ecm keymod-plus-beta  # CDC-ECM  -> output/...-keymod-plus-beta-ecm.bin
```

- **NCM** binds with the in-box `UsbNcm.sys` on Windows, needs no driver, and moves 64 B per USB
  packet (≈1.22 MB/s bus ceiling). Mode 8 has no CDC-ACM interface, so a KeyMod Plus or Plus Beta
  image built for NCM has **no host COM port**.
- **ECM** keeps that COM port and 32 B packets (≈0.61 MB/s ceiling), but Windows needs a driver.
- `kvmgo` (mode 9, HID + CDC-ACM + CDC-NCM) and `minikvm` (mode 1, HID + CDC-ACM) have a
  single shipping composition each and reject `--ecm/--ncm`; build the KVMGo bench mode-8
  image explicitly with `--make-arg USB_WORK_MODE=hid_ncm_bridge kvmgo`, or the serial-only
  mode-1 image with `--make-arg USB_WORK_MODE=hid_acm kvmgo`.

The default transport keeps the bare `<product>.bin` name so the flash scripts
(`tools/flash.sh <product>`) keep resolving; the ECM image gets a `-ecm` suffix, so both can sit in
`output/` at once and be flashed by path.

`build.ps1` and `build-win.sh` are older entry points: they still pass `BOARD_VERSION` to make
instead of `PRODUCT`, so they build the PRODUCT-less fallback composition in `build/makefile` and
do not see this default. On Windows, call make directly
(`make PRODUCT=keymod-plus USB_TRANSPORT=ncm|ecm`) until those two are ported to the table.

## Flash Procedure

### Enter BOOT Mode

Before flashing, the device must be in BOOT/ISP mode:

1. **Method 1**: Hold BOOT button while plugging in USB
2. **Method 2**: Pull BOOT pin high during reset

**Verify BOOT mode in Windows:**
```powershell
Get-PnpDevice -Class USB | Where-Object { $_.InstanceId -match '55E0' }
```

You should see:
- **Vendor ID**: 0x4348 (or 0x1A86)
- **Product ID**: 0x55E0

### Flash

```powershell
# Auto-detect flash tool
.\tools\flash.ps1 kvmgo

# Force use wchisp
.\tools\flash.ps1 --tool wchisp kvmgo

# Flash custom firmware
.\tools\flash.ps1 --firmware C:\path\to\firmware.bin
```

## Output Files

Built firmware files are placed in the `output/` directory:

```
output/
├── openterface-km-firmware-kvmgo.bin    # Raw binary (for wchisp)
├── openterface-km-firmware-kvmgo.hex    # Intel HEX (for WCHISPTool_CMD)
├── openterface-km-firmware-kvmgo.elf    # ELF with debug symbols
└── openterface-km-firmware-kvmgo.map    # Memory map
```

## Troubleshooting

### Build Issues

**Compiler not found:**
```powershell
# Specify compiler path manually
.\build.ps1 -CompilerPath "D:\MounRiver_Studio2\...\bin" kvmgo
```

**Bash not found:**
The script automatically searches for Git Bash at common locations. If not found:
```powershell
# Install Git for Windows
winget install Git.Git
```

### Flash Issues

**Device not detected:**
1. Check USB connection
2. Ensure device is in BOOT mode (hold BOOT button while plugging in)
3. Try different USB port or cable

**No flash tool found:**
```powershell
# Install wchisp via cargo
cargo install wchisp --git https://github.com/ch32-rs/wchisp

# Or set environment variable to point to WCHISPTool_CMD
$env:WCHISPTOOL_CMD = "C:\path\to\WCHISPTool_CMD.exe"
```

## Advanced Usage

### Custom Build Flags

```bash
cd build

# Build with custom BLE name
make all BOARD_VERSION=1 BLE_NAME="My-KVM" ENABLE_BLE=1

# Build without BLE
make all ENABLE_BLE=0

# Build with external oscillator
make all ENABLE_OSCILLATOR=1

# Build with USB work mode
make all USB_WORK_MODE=hid_ecm_bridge

# Build the KeyMod family with the CDC-ECM transport instead of the NCM default
make all PRODUCT=keymod-plus USB_TRANSPORT=ecm
```

### Flash Options

```powershell
# Don't reset device after flash
.\tools\flash.ps1 --no-reset kvmgo

# Dry run (print commands without executing)
.\tools\flash.ps1 --dry-run kvmgo
```

## Environment Variables

| Variable | Description |
|----------|-------------|
| `RISC_COMPILER_PATH` | RISC-V compiler path |
| `WCHISP_BIN` | wchisp executable path |
| `WCHISPTOOL_CMD` | WCHISPTool_CMD executable path |

## Dev Kit: Control Board Tool

The Openterface Dev Kit includes a control board that manages the target's BOOT and power pins, so `tools/ctrl_board.py` provides fully automated flashing on Linux **and** macOS (it locates the port, checks ISP/run state, and verifies the board's ACK for every frame):

```bash
# From project root
cd /path/to/Openterface_KM

# Full flash cycle (enters ISP, flashes, exits ISP, verifies)
python3 tools/ctrl_board.py flash build/openterface-km-firmware-keymod-plus-beta.bin

# Or step-by-step
python3 tools/ctrl_board.py isp on      # Enter ISP mode (BOOT HIGH + power cycle)
~/.cargo/bin/wchisp flash firmware.bin  # Flash
python3 tools/ctrl_board.py isp off     # Exit ISP mode (BOOT LOW + power cycle)
python3 tools/ctrl_board.py verify      # Verify via USB device check
python3 tools/verify_firmware.py        # Verify via CMD_GET_INFO (detailed)

# Other commands
python3 tools/ctrl_board.py power on    # Power on target
python3 tools/ctrl_board.py power off   # Power off target
python3 tools/ctrl_board.py boot high   # Set BOOT pin HIGH
python3 tools/ctrl_board.py boot low    # Set BOOT pin LOW
python3 tools/ctrl_board.py status      # Show USB devices and serial ports
```

The control board tool auto-detects the correct serial port (`/dev/ttyACM*`) and handles all timing automatically.

For more details, see [docs/build-flash-cycle.md](docs/build-flash-cycle.md) and [docs/software-isp-entry-design.md](docs/software-isp-entry-design.md).