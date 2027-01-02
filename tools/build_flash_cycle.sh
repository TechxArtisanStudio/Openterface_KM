#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)"

REMOTE_USER="admin"
REMOTE_HOST="192.168.100.63"
REMOTE_SSH="${REMOTE_USER}@${REMOTE_HOST}"

LOCAL_ZIP="/tmp/openterface-km-build.zip"
REMOTE_ZIP="/tmp/openterface-km-build.zip"
REMOTE_PROJECT_UNIX="/c/tmp/openterface-km-build"
REMOTE_BIN="/tmp/openterface-km-build/obj/openterface-km-firmware.bin"
LOCAL_BIN=""

WINDOWS_BUILD_DIR='C:\tmp\openterface-km-build'
WINDOWS_ZIP='C:\tmp\openterface-km-build.zip'
MSYS_BASH='C:\msys64\usr\bin\bash.exe'

CONTROL_PORT="/dev/ttyACM0"   # Linux: control board (460800 baud, 0x1A GPIO)
WCHISP_BIN="${HOME}/.cargo/bin/wchisp"

# Firmware build variables (exported and forwarded through SSH)
BOARD_VERSION="${BOARD_VERSION:-1}"
ENABLE_BLE="${ENABLE_BLE:-1}"
ENABLE_UAC="${ENABLE_UAC:-0}"
ENABLE_OSCILLATOR="${ENABLE_OSCILLATOR:-0}"
# Empty by default: resolved after argument parsing by BOARD_VERSION
# (1 = KVM-GO mode 9 hid_acm_ncm_bridge, 2 = Mini-KVM mode 1 hid_acm).
USB_WORK_MODE="${USB_WORK_MODE:-}"
# BLE_NAME is resolved after argument parsing (see finalize_ble_name)
# so that --board-version is honoured.
BLE_NAME="${BLE_NAME:-}"

DO_BUILD=1
DO_FLASH=1
DO_VERIFY=1
DO_SKIP_ISP=0
DRY_RUN=0

usage() {
    cat <<'EOF'
Build the application remotely or use an explicitly supplied full image locally.

Usage:
  tools/build_flash_cycle.sh [options]

Options:
  --remote-user <user>         Default: admin
  --remote-host <host>         Default: 192.168.100.63
  --control-port <port>        Default: /dev/cu.usbmodem212101
  --local-bin <path>           Build output or, with --no-build, a verified full image
  --wchisp <path>              Default: ~/.cargo/bin/wchisp
  --board-version <1-3>        Default: 1 (1=kvm go, 2=mini kvm, 3=keymod)
  --ble-name <name>            Default: auto from board-version (KVM-GO/Mini-KVM/KeyMod)
  --enable-ble <0|1>           Default: 1
  --enable-uac <0|1>           Default: 0
  --enable-oscillator <0|1>    Default: 0 (0=internal RC, 1=external 32K crystal)
  --usb-work-mode <mode>       Default: auto by board-version (1 = hid_acm_ncm_bridge mode 9,
                               2 = hid_acm mode 1; explicit: 1=hid_acm 4=hid_ecm_bridge 8=hid_ncm_bridge 9=hid_acm_ncm_bridge ...)
  --no-build                   Skip zip/upload/remote build/download
  --no-flash                   Skip flash/power-cycle steps
  --no-verify                  Skip post-flash ioreg verification
  --skip-isp                   Skip ISP mode entry (device already in ISP mode)
  --dry-run                    Print commands without executing
  -h, --help                   Show this help

Examples:
  tools/build_flash_cycle.sh --no-flash --no-verify
EOF
}

log() {
    printf '[build-flash] %s\n' "$*"
}

run() {
    if [[ "$DRY_RUN" -eq 1 ]]; then
        printf '+ %q ' "$@"
        printf '\n'
        return 0
    fi
    "$@"
}

run_in_root() {
    if [[ "$DRY_RUN" -eq 1 ]]; then
        printf '+ (cd %q && ' "$ROOT_DIR"
        printf '%q ' "$@"
        printf ')\n'
        return 0
    fi
    (
        cd "$ROOT_DIR"
        "$@"
    )
}

require_cmd() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "ERROR: required command not found: $1" >&2
        exit 1
    fi
}

send_control_frame() {
    local hex="$1"
    if [[ "$DRY_RUN" -eq 1 ]]; then
        printf '+ python3 -c "import serial; s=serial.Serial(\"%s\", 460800, timeout=1); s.write(bytes.fromhex(\"%s\"))"\n' "$CONTROL_PORT" "$hex"
        return 0
    fi
    python3 -c "
import serial, sys, time

def find_ack(buf, cmd):
    i = 0
    while i + 6 <= len(buf):
        if buf[i] != 0x57 or buf[i + 1] != 0xAB:
            i += 1
            continue
        n = 5 + buf[i + 4] + 1
        if i + n > len(buf):
            break
        f = buf[i:i + n]
        if (sum(f[:-1]) & 0xFF) == f[-1] and f[3] in (cmd[3] | 0x80, cmd[3] | 0xC0):
            return f
        i += n
    return None

cmd = bytes.fromhex('$hex')
with serial.Serial('$CONTROL_PORT', 460800, timeout=0.2) as ser:
    ser.reset_input_buffer()
    ser.write(cmd)
    deadline = time.monotonic() + 1.5
    resp = b''
    while time.monotonic() < deadline:
        resp += ser.read(512)
        ack = find_ack(resp, cmd)
        if ack is not None:
            if ack[3] == (cmd[3] | 0x80) and ack[5] == 0x00:
                sys.exit(0)
            sys.stderr.write('control board error ack: %s\n' % ack.hex().upper())
            sys.exit(1)
    sys.stderr.write('no ack from control board for %s (got %s)\n' % (cmd.hex().upper(), resp.hex().upper()))
    sys.exit(1)
"
}

parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --remote-user)
                REMOTE_USER="$2"
                shift 2
                ;;
            --remote-host)
                REMOTE_HOST="$2"
                shift 2
                ;;
            --control-port)
                CONTROL_PORT="$2"
                shift 2
                ;;
            --local-bin)
                LOCAL_BIN="$2"
                shift 2
                ;;
            --wchisp)
                WCHISP_BIN="$2"
                shift 2
                ;;
            --board-version)
                BOARD_VERSION="$2"
                shift 2
                ;;
            --ble-name)
                BLE_NAME="$2"
                shift 2
                ;;
            --enable-ble)
                ENABLE_BLE="$2"
                shift 2
                ;;
            --enable-uac)
                ENABLE_UAC="$2"
                shift 2
                ;;
            --enable-oscillator)
                ENABLE_OSCILLATOR="$2"
                shift 2
                ;;
            --usb-work-mode)
                USB_WORK_MODE="$2"
                shift 2
                ;;
            --no-build)
                DO_BUILD=0
                shift
                ;;
            --no-flash)
                DO_FLASH=0
                shift
                ;;
            --no-verify)
                DO_VERIFY=0
                shift
                ;;
            --skip-isp)
                DO_SKIP_ISP=1
                shift
                ;;
            --dry-run)
                DRY_RUN=1
                shift
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                echo "ERROR: unknown option: $1" >&2
                usage
                exit 1
                ;;
        esac
    done

    REMOTE_SSH="${REMOTE_USER}@${REMOTE_HOST}"

    # Resolve BLE_NAME and USB_WORK_MODE after parsing so --board-version takes effect.
    if [[ -z "$BLE_NAME" ]]; then
      case "$BOARD_VERSION" in
        1) BLE_NAME="KVM-GO" ;;
        2) BLE_NAME="Mini-KVM" ;;
        3) BLE_NAME="KeyMod" ;;
        *) BLE_NAME="KeyMod" ;;
      esac
    fi
    if [[ -z "$USB_WORK_MODE" ]]; then
      case "$BOARD_VERSION" in
        1) USB_WORK_MODE="hid_acm_ncm_bridge" ;;
        2) USB_WORK_MODE="hid_acm" ;;
        *) USB_WORK_MODE="hid_acm_ecm" ;;
      esac
    fi
    log "Build config: BOARD_VERSION=${BOARD_VERSION} BLE_NAME=${BLE_NAME} ENABLE_BLE=${ENABLE_BLE} ENABLE_UAC=${ENABLE_UAC} ENABLE_OSCILLATOR=${ENABLE_OSCILLATOR} USB_WORK_MODE=${USB_WORK_MODE}"
}

build_remote() {
    log "Cleaning local stale object files"
    run_in_root rm -f obj/APP/pwm_led.o obj/peripheral_main.o obj/RGB.o

    log "Creating project zip"
    run_in_root zip -r "$LOCAL_ZIP" \
        SRC/ Profile/ HAL/ LIB/ APP/ \
        tools/build_firmware.sh \
        tools/wchisp_c.c \
        HAL/Link.ld \
        -x "*/.DS_Store" -x "__MACOSX/*"

    log "Uploading zip to remote Windows host"
    run scp "$LOCAL_ZIP" "${REMOTE_SSH}:${REMOTE_ZIP}"

    log "Extracting remote build tree"
    run ssh "$REMOTE_SSH" "powershell -NoProfile -Command \"Remove-Item -Recurse -Force ${WINDOWS_BUILD_DIR} -ErrorAction SilentlyContinue; Expand-Archive -Path ${WINDOWS_ZIP} -DestinationPath ${WINDOWS_BUILD_DIR} -Force\""

    log "Building firmware on remote MSYS2"
    run ssh "$REMOTE_SSH" "${MSYS_BASH} -l -c \"cd ${REMOTE_PROJECT_UNIX} && rm -rf obj && BOARD_VERSION=${BOARD_VERSION} BLE_NAME=${BLE_NAME} ENABLE_BLE=${ENABLE_BLE} ENABLE_UAC=${ENABLE_UAC} ENABLE_OSCILLATOR=${ENABLE_OSCILLATOR} USB_WORK_MODE=${USB_WORK_MODE} bash tools/build_firmware.sh\""

    log "Downloading built firmware binary"
    run scp "${REMOTE_SSH}:${REMOTE_BIN}" "${LOCAL_BIN:-/tmp/openterface-km-firmware.bin}"
}

flash_local() {
    if [[ ! -f "$LOCAL_BIN" ]]; then
        echo "ERROR: firmware binary not found: $LOCAL_BIN" >&2
        exit 1
    fi

    if [[ "$DO_SKIP_ISP" -eq 0 ]]; then
        log "Entering ISP mode via control port ${CONTROL_PORT}"
        send_control_frame "57AB001A0201001F" # PA13 power off
        run sleep 0.5
        send_control_frame "57AB001A0200011F" # PC6 BOOT high
        run sleep 0.5
        send_control_frame "57AB001A02010120" # PA13 power on
        run sleep 3
    else
        log "Skipping ISP mode entry (device already in ISP mode)"
    fi

    log "Flashing binary with wchisp"
    run "$WCHISP_BIN" flash "$LOCAL_BIN"

    if [[ "$DO_SKIP_ISP" -eq 0 ]]; then
        log "Releasing BOOT and power-cycling target"
        send_control_frame "57AB001A0200001E" # PC6 BOOT low
        run sleep 0.5
        send_control_frame "57AB001A0201001F" # PA13 power off
        run sleep 1
        send_control_frame "57AB001A02010120" # PA13 power on
        run sleep 5
    else
        log "Skipping power-cycle (device already running)"
    fi
}

verify_local() {
    log "Verifying target USB identity"
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "+ ioreg -p IOUSB -l | grep 'Openterface Target'"
        return 0
    fi

    if ioreg -p IOUSB -l 2>/dev/null | grep -q "Openterface Target"; then
        log "Verification passed: Openterface Target detected"
    else
        echo "WARNING: Openterface Target not detected in ioreg output" >&2
        return 1
    fi
}

main() {
    parse_args "$@"

    # The remote build emits only the app. Never reuse a previous download.
    if [[ "$DO_FLASH" -eq 1 && ( "$DO_BUILD" -eq 1 || -z "$LOCAL_BIN" ) ]]; then
        echo "Use --no-flash for a build, or --no-build --local-bin with a verified -full.bin." >&2
        exit 1
    fi

    require_cmd zip
    require_cmd scp
    require_cmd ssh
    # Note: no xxd requirement -- hex/serial work is done via python3, and
    # xxd is not shipped by every distro's base install (e.g. Fedora).
    if [[ "$DO_VERIFY" -eq 1 ]]; then
        require_cmd ioreg
    fi
    if [[ "$DO_FLASH" -eq 1 && "$DRY_RUN" -eq 0 && ! -x "$WCHISP_BIN" ]]; then
        echo "ERROR: wchisp binary not found or not executable: $WCHISP_BIN" >&2
        exit 1
    fi

    if [[ "$DO_BUILD" -eq 1 ]]; then
        build_remote
    else
        log "Skipping remote build"
    fi

    if [[ "$DO_FLASH" -eq 1 ]]; then
        flash_local
    else
        log "Skipping flash"
    fi

    if [[ "$DO_VERIFY" -eq 1 ]]; then
        verify_local
    else
        log "Skipping verification"
    fi

    log "Done"
}

main "$@"
