#!/usr/bin/env bash
# =============================================================================
# Openterface KM OTA update helper (Route I IAP bootloader)
#
# One command does the whole flow for a running device:
#   build app + bootloader + full image + signed package
#   -> upload over host ACM into STAGING (CH9329 0x41..0x43)
#   -> APPLY: the device appends PENDING and resets itself
#   -> BOOT verifies/inflates, the app re-enumerates (no power cycle, no BOOT button)
#   -> re-read OTA_INFO and confirm installed_version == requested version
#
# Usage:
#   ./tools/ota_update.sh                        # next version from device
#   ./tools/ota_update.sh --version 2
#   ./tools/ota_update.sh --no-build --version 2 # reuse output/...-v2.ota
#   ./tools/ota_update.sh --pkg path/to/fw.ota   # upload an existing package
#
# Requires the device to run Route I firmware: OTA_INFO (0x40) must answer on
# the host ACM port. A device that still runs pre-Route-I firmware has to be
# flashed once with tools/flash.sh (ROM ISP, power cycle).
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
OUTPUT_DIR="$ROOT_DIR/output"
PY="${PYTHON:-python3}"

# --- Defaults ---
PRODUCT="keymod-plus"
VERSION=""
COMPILER=""
SEED=""
PKG=""
NO_BUILD=0
PORT=""
CHUNK=""
XHCI_REBIND="auto"   # auto | none | PCI address
REBOOT_TIMEOUT="60"
SKIP_VERIFY=0
DRY_RUN=0

# --- Colors ---
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

usage() {
    echo -e "${BLUE}Openterface KM OTA update tool${NC}"
    echo ""
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  -v, --version N        fw_version to build and upload (default: next version
                         read from the device, max(installed, floor) + 1)
  -p, --product NAME     Product to build (default: keymod-plus)
                         kvmgo | minikvm | keymod-plus | keymod-plus-beta | keymod-mini
  -c, --compiler PATH    RISC-V toolchain bin dir (default: auto - \$RISC_COMPILER_PATH,
                         bbot MRS GCC 8.2, ~/tools/wch-wrappers)
  -s, --seed FILE        Ed25519 signing seed (default: \$OTA_SEED, else
                         ~/.config/openterface/ota_release.seed when present
                         (release key), else build.sh's development key)
      --pkg FILE         Skip the build and upload this package as-is
      --no-build         Do not rebuild; reuse output/...-vN.ota
      --port DEV         Preferred host ACM port (default: auto-scan /dev/ttyACM*)
      --chunk N          DATA payload bytes per frame, 1..128 (default: 128)
      --xhci-rebind P    Rebind this xHCI controller if the port does not come
                         back after the reset ("auto" = 0000:00:15.0 when that
                         device exists on this host, "none" = disable)
      --reboot-timeout S Seconds to wait for the new firmware (default: 60)
      --skip-verify      Do not re-read OTA_INFO after the uploader reports OK
      --dry-run          Print the commands without running them
  -h, --help             Show this help

Examples:
  $(basename "$0")                                  # build+upload next version
  $(basename "$0") --version 2                      # v2
  $(basename "$0") --no-build --version 2           # re-upload existing v2 package
  $(basename "$0") --pkg output/...-v2.ota          # upload a package as-is
EOF
}

log()  { echo -e "${BLUE}==>${NC} $*"; }
ok()   { echo -e "${GREEN}✓${NC} $*"; }
warn() { echo -e "${YELLOW}!${NC} $*"; }
die()  { echo -e "${RED}✗ $*${NC}" >&2; exit 1; }

# --- Argument parsing ---
while [[ $# -gt 0 ]]; do
    case "$1" in
        -v|--version)      VERSION="$2"; shift 2 ;;
        -p|--product)      PRODUCT="$2"; shift 2 ;;
        -c|--compiler)     COMPILER="$2"; shift 2 ;;
        -s|--seed)         SEED="$2"; shift 2 ;;
        --pkg)             PKG="$2"; shift 2 ;;
        --no-build)        NO_BUILD=1; shift ;;
        --port)            PORT="$2"; shift 2 ;;
        --chunk)           CHUNK="$2"; shift 2 ;;
        --xhci-rebind)     XHCI_REBIND="$2"; shift 2 ;;
        --reboot-timeout)  REBOOT_TIMEOUT="$2"; shift 2 ;;
        --skip-verify)     SKIP_VERIFY=1; shift ;;
        --dry-run)         DRY_RUN=1; shift ;;
        -h|--help)         usage; exit 0 ;;
        *) die "Unknown option: $1 (try --help)" ;;
    esac
done

# Signing seed resolution: explicit --seed > $OTA_SEED > the release seed
# installed on this host > build.sh's development key (only accepted by a boot
# that was itself built with the dev public key).
if [[ -z "$SEED" ]]; then
    if [[ -n "${OTA_SEED:-}" ]]; then
        SEED="$OTA_SEED"
    elif [[ -f "$HOME/.config/openterface/ota_release.seed" ]]; then
        SEED="$HOME/.config/openterface/ota_release.seed"
    fi
fi

# --- Helpers ---
detect_compiler() {
    local mrs="$HOME/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/Toolchain/RISC-V Embedded GCC/bin"
    if [[ -n "${RISC_COMPILER_PATH:-}" && -x "${RISC_COMPILER_PATH}/riscv-none-embed-gcc" ]]; then
        echo "${RISC_COMPILER_PATH}"; return
    fi
    if [[ -x "${mrs}/riscv-none-embed-gcc" ]]; then echo "${mrs}"; return; fi
    if [[ -x "$HOME/tools/wch-wrappers/riscv-none-embed-gcc" ]]; then
        echo "$HOME/tools/wch-wrappers"; return
    fi
    if command -v riscv-none-embed-gcc >/dev/null 2>&1; then
        dirname "$(command -v riscv-none-embed-gcc)"; return
    fi
    echo ""
}

json_field() {
    "$PY" -c 'import json,sys; print(json.load(sys.stdin)[sys.argv[1]])' "$1"
}

pkg_version() {
    "$PY" -c 'import sys; sys.path.insert(0, sys.argv[1]); import ota_pack
d = ota_pack.parse_package(open(sys.argv[2], "rb").read())
print(d["fw_version"])' "$SCRIPT_DIR" "$1"
}

# Read OTA_INFO from whichever ttyACM answers; empty on failure.
query_info() {
    "$PY" "$SCRIPT_DIR/ota_upload.py" info --json 2>/dev/null || true
}

# --- 1. Resolve device state / version / package -----------------------------
DETECTED=""
if [[ -z "$PKG" ]]; then
    log "Reading device state (OTA_INFO)..."
    DETECTED="$(query_info)"
    if [[ -n "$DETECTED" ]]; then
        inst="$(printf '%s' "$DETECTED" | json_field installed_version)"
        floor="$(printf '%s' "$DETECTED" | json_field rollback_floor)"
        hw="$(printf '%s' "$DETECTED" | json_field hw_id)"
        ok "device: hw_id=${hw} installed_version=${inst} rollback_floor=${floor}"
    else
        warn "no OTA-capable device answered (host ACM port / Route I firmware?)"
    fi
fi

if [[ -n "$PKG" ]]; then
    [[ -f "$PKG" ]] || die "package not found: $PKG"
    VERSION="$(pkg_version "$PKG")" || die "cannot parse package: $PKG"
    log "Package: $PKG (fw_version=${VERSION})"
elif [[ -z "$VERSION" ]]; then
    [[ -n "$DETECTED" ]] || die "No device found and no --version given. Pass --version N to build only."
    if [[ "$floor" -gt "$inst" ]]; then base="$floor"; else base="$inst"; fi
    VERSION=$((base + 1))
fi

# --- 2. Build -----------------------------------------------------------------
if [[ -z "$PKG" && "$NO_BUILD" -eq 0 ]]; then
    [[ -x "$ROOT_DIR/build.sh" ]] || die "missing $ROOT_DIR/build.sh"
    if [[ -z "$COMPILER" ]]; then COMPILER="$(detect_compiler)"; fi
    if [[ -z "$COMPILER" ]]; then
        warn "no riscv-none-embed-gcc found; build.sh will fall back to PATH"
    fi
    build_cmd=("$ROOT_DIR/build.sh")
    [[ -n "$COMPILER" ]] && build_cmd+=(--compiler "$COMPILER")
    build_cmd+=(--ota-version "$VERSION")
    [[ -n "$SEED" ]] && build_cmd+=(--ota-seed "$SEED")
    build_cmd+=("$PRODUCT")
    eff_seed="${SEED:-$ROOT_DIR/tools/ota_devkey.seed}"
    if [[ -f "$ROOT_DIR/boot/ota_pubkey.h" ]] && \
       ! "$PY" "$ROOT_DIR/tools/ota_pack.py" keycheck --seed "$eff_seed" \
             --header "$ROOT_DIR/boot/ota_pubkey.h" >/dev/null 2>&1; then
        warn "signing seed ${eff_seed} does not match boot/ota_pubkey.h; the bootloader will reject this package (pass --seed with the release key)"
    fi
    log "Building ${PRODUCT} v${VERSION} (compiler: ${COMPILER:-PATH})..."
    log "Signing seed: ${eff_seed}"
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "    (dry-run) ${build_cmd[*]}"
    else
        ( cd "$ROOT_DIR" && "${build_cmd[@]}" )
    fi
fi

# --- 3. Resolve package path --------------------------------------------------
if [[ -z "$PKG" ]]; then
    exact="$OUTPUT_DIR/openterface-km-firmware-${PRODUCT}-v${VERSION}.ota"
    if [[ -f "$exact" ]]; then
        PKG="$exact"
    else
        # Non-default transport builds carry a suffix (-ncm / -ecm / -acm-ncm);
        # take the newest matching package of this product and version.
        shopt -s nullglob
        cands=("$OUTPUT_DIR"/openterface-km-firmware-${PRODUCT}*-v${VERSION}.ota)
        if [[ ${#cands[@]} -eq 0 ]]; then
            if [[ "$DRY_RUN" -eq 1 && "$NO_BUILD" -eq 0 ]]; then
                PKG="$exact"   # dry-run: the build above was only printed
            else
                die "package not found for ${PRODUCT} v${VERSION} in $OUTPUT_DIR (build failed?)"
            fi
        else
            PKG="$(ls -t "${cands[@]}" | head -1)"
        fi
    fi
    log "Package: $PKG"
fi
if [[ ! -f "$PKG" && "$DRY_RUN" -eq 0 ]]; then
    die "package not found: $PKG"
fi

# --- 4. Upload + self-reset ---------------------------------------------------
if [[ "$XHCI_REBIND" == "auto" ]]; then
    if [[ -e /sys/bus/pci/drivers/xhci_hcd/0000:00:15.0 ]]; then
        XHCI_REBIND="0000:00:15.0"
        log "Detected bench xHCI controller; will rebind 0000:00:15.0 if the port stalls after reset"
    else
        XHCI_REBIND="none"
    fi
fi
[[ "$XHCI_REBIND" == "none" ]] && XHCI_REBIND=""

up_cmd=("$PY" "$SCRIPT_DIR/ota_upload.py")
[[ -n "$PORT" ]] && up_cmd+=(--port "$PORT")
up_cmd+=(upload "$PKG" --reboot-timeout "$REBOOT_TIMEOUT")
[[ -n "$CHUNK" ]] && up_cmd+=(--chunk "$CHUNK")
[[ -n "$XHCI_REBIND" ]] && up_cmd+=(--xhci-rebind "$XHCI_REBIND")

log "Uploading: the device resets itself after APPLY (no power cycle)..."
if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "    (dry-run) ${up_cmd[*]}"
    ok "dry-run complete"
    exit 0
fi
if ! "${up_cmd[@]}"; then
    die "upload failed: the device keeps its current firmware. Fix the cause and re-run the same command."
fi

# --- 5. Verify ----------------------------------------------------------------
if [[ "$SKIP_VERIFY" -eq 0 ]]; then
    log "Verifying device state after reboot..."
    FINAL="$(query_info)"
    [[ -n "$FINAL" ]] || die "upload finished but OTA_INFO no longer answers"
    fin_ver="$(printf '%s' "$FINAL" | json_field installed_version)"
    fin_floor="$(printf '%s' "$FINAL" | json_field rollback_floor)"
    fin_meta="$(printf '%s' "$FINAL" | json_field meta_state_name)"
    fin_seq="$(printf '%s' "$FINAL" | json_field meta_seq)"
    fin_ok="$(printf '%s' "$FINAL" | json_field ok_state_name)"
    if [[ "$fin_ver" == "$VERSION" ]]; then
        ok "installed_version=${fin_ver} rollback_floor=${fin_floor} meta=${fin_meta} seq=${fin_seq} ok_state=${fin_ok}"
        ok "device is running v${VERSION}"
    else
        die "installed_version=${fin_ver}, expected ${VERSION} (floor=${fin_floor} meta=${fin_meta})"
    fi
fi
