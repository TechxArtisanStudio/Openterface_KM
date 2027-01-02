#!/bin/bash
# =============================================================================
# Openterface KM Firmware Local Build Script
# Usage: ./build.sh [options] [product version]
# =============================================================================

set -e

# Color definitions
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m' # No Color

# Project directory
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build"
OUTPUT_DIR="${SCRIPT_DIR}/output"

# Default parameters
# Per-board flags live in build/makefile (PRODUCT=...). Anything set here only
# overrides that table.
EXTRA_MAKE_ARGS=""
TARGET_NAME=""
# Optional signed OTA package: empty OTA_VERSION = only build the full image.
OTA_VERSION=""
OTA_SEED="${SCRIPT_DIR}/tools/ota_devkey.seed"

# macOS ships no nproc, and an empty substitution turned this into a bare -j
# (unbounded parallel jobs), which stalls the machine on a full LTO build.
JOBS=$( (nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4) )

# Compiler path - specify via --compiler or use env variable RISC_COMPILER_PATH
RISC_COMPILER_PATH="/Users/txa/MRS_Toolchain_MAC_V240/Toolchain/RISC-V Embedded GCC/bin"

# Help information
show_help() {
    echo -e "${BLUE}Openterface KM Firmware Build Script${NC}"
    echo ""
    echo "Usage: ./build.sh [options] <product version>"
    echo ""
    echo "Product versions (flags come from the PRODUCT table in build/makefile):"
    echo "  kvmgo              KVMGo (BOARD_VERSION=1, mode 9: HID + CDC-ACM + CDC-NCM, BLE)"
    echo "  minikvm            Mini-KVM v1.2 (BOARD_VERSION=2, CDC ACM only, no BLE)"
    echo "  keymod-plus        KeyMod Plus (BOARD_VERSION=3, external 32KHz oscillator, BLE)"
    echo "  keymod-plus-beta   KeyMod Plus beta (BOARD_VERSION=3, internal RC oscillator, BLE)"
    echo "  keymod-mini        KeyMod Mini (BOARD_VERSION=3, internal RC oscillator, BLE, no serial)"
    echo "  all                Build all versions"
    echo ""
    echo "KeyMod USB transport:"
    echo "  keymod-plus / keymod-plus-beta default to CDC-NCM + CDC-ACM (mode 9):"
    echo "  the host sees the NCM NIC (Windows binds UsbNcm.sys in-box, ~1.22 MB/s"
    echo "  bus ceiling) and the COM port at the same time."
    echo "  keymod-mini defaults to CDC-NCM only (mode 8): no host COM port is"
    echo "  compiled."
    echo "  --acm-ncm          CDC-NCM + CDC-ACM, mode 9 (default for keymod-plus/-beta)."
    echo "  --ncm              CDC-NCM only, mode 8 (default for keymod-mini)."
    echo "  --ecm              CDC-ECM, mode 7/4: keeps the COM port, but Windows"
    echo "                     needs a driver; ~0.61 MB/s bus ceiling."
    echo ""
    echo "Options:"
    echo "  --no-ble           Disable Bluetooth (saves ~14KB RAM)"
    echo "  --make-arg VAR=V   Override one build/makefile flag for this run"
    echo "                     (USB_WORK_MODE_RUNTIME_PROFILES: 0 by default, matching"
    echo "                      CI: a static single-mode image. Pass =1 to compile"
    echo "                      modes 1..8 into one image switchable at runtime (RAM"
    echo "                      overlay HAL/Link_overlay.ld); mode 9 stays static-only)"
    echo "                     FIRMWARE_DEBUG=1 enables UART printf diagnostics, verbose"
    echo "                     NCM logs and Phase-1 ISP flash diagnostics (off by default)"
    echo "                     BLE_SLIM=1 wraps 25 peripheral-unused libwchble.a entry"
    echo "                     points so --gc-sections drops central/observer/periodic/"
    echo "                     initiator code (~19 KB smaller; off by default)"
    echo "  --compiler PATH    Specify RISC-V compiler path"
    echo "  --ota-version N    Also pack a signed OTA package (.ota) with monotonic"
    echo "                     fw_version N for this product's bootloader image"
    echo "  --ota-seed FILE    32-byte hex Ed25519 seed file for --ota-version"
    echo "                     (default: tools/ota_devkey.seed, a DEVELOPMENT key)"
    echo "  --help, -h         Show this help message"
    echo ""
    echo "Examples:"
    echo "  ./build.sh kvmgo                    # Build KVMGo firmware"
    echo "  ./build.sh keymod-plus              # KeyMod Plus, CDC-NCM + CDC-ACM (mode 9)"
    echo "  ./build.sh --ncm keymod-plus        # KeyMod Plus, CDC-NCM only (mode 8)"
    echo "  ./build.sh --ecm keymod-plus        # KeyMod Plus, CDC-ECM (mode 7)"
    echo "  ./build.sh --no-ble kvmgo           # Build KVMGo firmware without Bluetooth"
    echo "  ./build.sh all                      # Build all versions"
    echo "  ./build.sh --compiler /opt/risc-none-embed-gcc-8.2.0-3.1.1/bin kvmgo"
    echo ""
    echo "Output files: <product>.bin is the app only (linked at 0x7000, input to"
    echo "tools/ota_pack.py pack); <product>-full.bin is the image to write from"
    echo "address 0 via ROM ISP/wchisp: [IAP bootloader 24K][erased META 4K][app]."
    echo "<product> keeps the bare name (the product's default transport: mode 9"
    echo "for keymod-plus/-beta, mode 8 for keymod-mini); a non-default transport"
    echo "is written as <product>-ncm, <product>-ecm or <product>-acm-ncm so all"
    echo "of them can coexist."
    echo ""
    echo "Output directory: ${OUTPUT_DIR}/"
}

# Check compiler
check_compiler() {
    # If compiler path is specified, add it to PATH
    if [ -n "${RISC_COMPILER_PATH}" ]; then
        export PATH="${RISC_COMPILER_PATH}:${PATH}"
        echo -e "${BLUE}Using specified compiler path: ${RISC_COMPILER_PATH}${NC}"
    fi

    if ! command -v riscv-none-embed-gcc &> /dev/null; then
        echo -e "${RED}Error: riscv-none-embed-gcc compiler not found${NC}"
        echo ""
        echo "Please install the RISC-V toolchain (version 8.2.0) and add it to PATH:"
        echo "  1. Download: https://github.com/openwch/risc-none-embed-gcc/releases/tag/8.2.0-3.1.1"
        echo "     Select: risc-none-embed-gcc-8.2.0-3.1.1-linux-x86_64.tar.bz2"
        echo "  2. Extract to: /opt/risc-none-embed-gcc-8.2.0-3.1.1"
        echo "  3. Use one of the following methods:"
        echo "     a) export PATH=/opt/risc-none-embed-gcc-8.2.0-3.1.1/bin:\$PATH"
        echo "     b) ./build.sh --compiler /opt/risc-none-embed-gcc-8.2.0-3.1.1/bin kvmgo"
        echo "     c) export RISC_COMPILER_PATH=/opt/risc-none-embed-gcc-8.2.0-3.1.1/bin"
        exit 1
    fi

    local compiler_path=$(which riscv-none-embed-gcc)
    local compiler_version=$(riscv-none-embed-gcc --version | head -1)
    echo -e "${GREEN}✓ Compiler: ${compiler_path}${NC}"
    echo -e "${GREEN}  Version: ${compiler_version}${NC}"

    # Warning: check compiler version
    if echo "${compiler_version}" | grep -q "15\."; then
        echo -e "${YELLOW}⚠ Warning: Compiler version 15.x may be incompatible with WCH chips${NC}"
        echo -e "${YELLOW}  Recommended version 8.2.0: https://github.com/openwch/risc-none-embed-gcc/releases/tag/8.2.0-3.1.1${NC}"
    fi
}

# Create output directory
create_output_dir() {
    mkdir -p "${OUTPUT_DIR}"
}

# Is this one of the KeyMod boards whose bridge has both transports?
is_keymod() {
    case "$1" in
        keymod-plus|keymod-plus-beta|keymod-mini) return 0 ;;
    esac
    return 1
}

# Build firmware
build_firmware() {
    local target=$1

    echo ""
    echo -e "${BLUE}========================================${NC}"
    echo -e "${BLUE}Building: ${target}${NC}"
    echo -e "${BLUE}========================================${NC}"
    cd "${BUILD_DIR}"

    # Clean
    make clean > /dev/null 2>&1 || true

    # PRODUCT is the single flag table (build/makefile). Extra make arguments
    # from the command line, e.g. --no-ble, override it.
    local make_args="PRODUCT=${target} ${EXTRA_MAKE_ARGS}"
    local config effective_mode

    # The legacy 1-byte firmware info version (CH9329 GET_INFO data[3], BLE
    # firmware info) is a separate field from the OTA fw_version, but both come
    # from the release number. Derive it the way CI does (v0.0.7 -> 0x07)
    # whenever --ota-version is given, unless FIRMWARE_VERSION was passed via
    # --make-arg. The field is one byte, so 1..254 (up to v0.2.54) only.
    if [[ -n "${OTA_VERSION}" && " ${make_args} " != *" FIRMWARE_VERSION="* ]]; then
        if [[ ! "${OTA_VERSION}" =~ ^[0-9]+$ ]]; then
            echo -e "${RED}✗ --ota-version '${OTA_VERSION}' is not a number${NC}"
            return 1
        fi
        local fw_num=$(( 10#${OTA_VERSION} ))
        if (( fw_num < 1 || fw_num > 254 )); then
            echo -e "${RED}✗ --ota-version ${OTA_VERSION} does not fit the 1-byte FIRMWARE_VERSION (1..254, i.e. up to v0.2.54)${NC}"
            return 1
        fi
        make_args="${make_args} $(printf 'FIRMWARE_VERSION=0x%02X' "${fw_num}")"
    fi

    config=$(make --no-print-directory ${make_args} show-config)

    # USB_WORK_MODE_RUNTIME_PROFILES=1 compiles every descriptor variant of the
    # mode into the image, and the mode-8 NCM work made that overflow RAM on
    # every board (bss runs into the stack). CI pins the flag to 0 for all five
    # products; do the same here unless the caller asked for something else, so
    # a local build matches the artifact that gets flashed. minikvm is pinned
    # too: it is not a *_bridge mode, and it is the board that actually broke
    # when the NCM code landed.
    if [[ " ${EXTRA_MAKE_ARGS} " != *" USB_WORK_MODE_RUNTIME_PROFILES="* ]]; then
        make_args="${make_args} USB_WORK_MODE_RUNTIME_PROFILES=0"
        config=$(make --no-print-directory ${make_args} show-config)
        echo -e "${YELLOW}ℹ USB_WORK_MODE_RUNTIME_PROFILES=0 (matches CI; runtime profiles overflow RAM)${NC}"
    fi

    echo "  ${config}"

    # Resolved USB work mode, read from the final config: it drives the NCM note
    # below and the -ecm output suffix.
    effective_mode=$(printf '%s\n' "${config}" \
        | sed -n 's/.*USB_WORK_MODE=\([a-z0-9_]*\).*/\1/p')

    # Mode 8 carries no CDC-ACM interface, so a KeyMod Plus image built for NCM
    # enumerates without the host COM port that tools/kvmgo_tool.py and
    # verify_firmware.py open. Say so here: it is a deliberate trade, not a bug
    # discovered after flashing.
    case "${target}:${effective_mode}" in
        keymod-plus:hid_ncm_bridge|keymod-plus-beta:hid_ncm_bridge)
            echo -e "${YELLOW}ℹ NCM: no CDC-ACM in mode 8 — the host COM port is absent; use --acm-ncm (default) to keep it${NC}"
            ;;
    esac

    # Compile
    echo -e "${YELLOW}Compiling...${NC}"
    if ! make -j${JOBS} ${make_args} all; then
        echo -e "${RED}✗ Build failed: ${target}${NC}"
        return 1
    fi

    # WCH libwchble.a terminates the link with 0x28 (Instant Passed) when a
    # central's LL_CHANNEL_MAP_IND / LL_PHY_UPDATE_IND carries an instant that
    # has already elapsed on the slave's event counter. The central has
    # already switched at that instant, so apply the pending update instead of
    # dropping the link (see tools/patch_ll_instant.py). Only BLE images have
    # the symbol; skip others silently.
    if riscv-none-embed-nm "openterface-km-firmware.elf" 2>/dev/null \
            | grep -q " [Tt] ll_connect_action_in_connintervaltimeout$"; then
        python3 "${SCRIPT_DIR}/tools/patch_ll_instant.py" "${BUILD_DIR}/openterface-km-firmware.elf"
    fi

    # WCH libwchble.a validates the MIC (ble_ll_chkcrc) before it checks
    # whether a received PDU is a retransmission, so a retransmission after a
    # lost ACK is reported as a MIC failure and 16 in a row terminate the
    # link with 0x3d. Redirect the chkcrc call site through a hook in
    # ble_eth_protocol.c that lets duplicates take the library's duplicate
    # path (see tools/patch_ll_dupmic.py).
    if riscv-none-embed-nm "openterface-km-firmware.elf" 2>/dev/null \
            | grep -q " [Tt] ble_ll_rx_dupmic_hook$"; then
        python3 "${SCRIPT_DIR}/tools/patch_ll_dupmic.py" "${BUILD_DIR}/openterface-km-firmware.elf"
    fi

    # The .hex target ran when the ELF was linked, i.e. before the two patches
    # above rewrote it. Regenerate it from the patched ELF so every artifact
    # (.bin, .hex, .elf) carries the same workarounds; flashing the stale hex
    # would silently ship an unpatched image.
    riscv-none-embed-objcopy -O ihex "openterface-km-firmware.elf" "openterface-km-firmware.hex"

    # Generate binary file
    riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"

    # Get firmware size
    local size_info=$(riscv-none-embed-size --format=berkeley openterface-km-firmware.elf)

    # Copy to output directory. The KeyMod bridge has three transports on this
    # branch, and one file name would make the second build overwrite the
    # first — yet tools/flash.sh resolves "<product>.bin", so each product's
    # default transport has to keep the bare name: mode 9 for keymod-plus/-beta,
    # mode 8 for keymod-mini. Every non-default transport carries a suffix
    # (-ncm / -ecm / -acm-ncm) so all images can sit side by side.
    local suffix=""
    if is_keymod "${target}"; then
        case "${target}:${effective_mode}" in
            keymod-plus:hid_ncm_bridge|keymod-plus-beta:hid_ncm_bridge) suffix="-ncm" ;;
            keymod-plus:hid_acm_ecm_bridge|keymod-plus-beta:hid_acm_ecm_bridge|keymod-plus:hid_ecm_bridge|keymod-plus-beta:hid_ecm_bridge) suffix="-ecm" ;;
            keymod-mini:hid_acm_ecm_bridge|keymod-mini:hid_ecm_bridge) suffix="-ecm" ;;
            keymod-mini:hid_acm_ncm_bridge) suffix="-acm-ncm" ;;
        esac
    fi
    local output_name="openterface-km-firmware-${target}${suffix}"
    cp "openterface-km-firmware.hex" "${OUTPUT_DIR}/${output_name}.hex"
    cp "openterface-km-firmware.bin" "${OUTPUT_DIR}/${output_name}.bin"
    cp "openterface-km-firmware.elf" "${OUTPUT_DIR}/${output_name}.elf"
    cp "openterface-km-firmware.map" "${OUTPUT_DIR}/${output_name}.map"

    # --- Route I IAP: bootloader + full reprogramming image ----------------
    # The image written from address 0 (ROM ISP / wchisp) is
    # [boot 24K][META erased 4K][app @ 0x7000].  BOOT is product-specific
    # (BOOT_HW_ID = BOARD_VERSION is compiled in), so rebuild it per product.
    local hw_id full_bin
    hw_id=$(printf '%s\n' "${config}" | sed -n 's/.*BOARD_VERSION=\([0-9][0-9]*\).*/\1/p')
    if [[ -z "${hw_id}" ]]; then
        echo -e "${RED}✗ Could not resolve BOARD_VERSION from show-config${NC}"
        return 1
    fi
    echo -e "${YELLOW}Building IAP bootloader (HW_ID=${hw_id}) + full image...${NC}"
    if ! make -C "${SCRIPT_DIR}/boot" HW_ID="${hw_id}" clean all; then
        echo -e "${RED}✗ Bootloader build failed: ${target}${NC}"
        return 1
    fi
    full_bin="${BUILD_DIR}/openterface-km-firmware-full.bin"
    if ! python3 "${SCRIPT_DIR}/tools/ota_pack.py" combine \
            --boot "${SCRIPT_DIR}/boot/boot.bin" \
            --app "${BUILD_DIR}/openterface-km-firmware.bin" \
            -o "${full_bin}"; then
        echo -e "${RED}✗ Full image combine failed: ${target}${NC}"
        return 1
    fi
    cp "${full_bin}" "${OUTPUT_DIR}/${output_name}-full.bin"

    # Optional signed OTA package (tools/ota_pack.py pack).  The version is the
    # monotonic fw_version the bootloader checks against the rollback floor, so
    # the release caller has to supply it, and so does the signing seed unless
    # the dev key is acceptable.
    if [[ -n "${OTA_VERSION}" ]]; then
        local ota_file="${OUTPUT_DIR}/${output_name}-v${OTA_VERSION}.ota"
        if ! python3 "${SCRIPT_DIR}/tools/ota_pack.py" pack \
                --app "${BUILD_DIR}/openterface-km-firmware.bin" \
                --hw-id "${hw_id}" --version "${OTA_VERSION}" \
                --seed "${OTA_SEED}" -o "${ota_file}"; then
            echo -e "${RED}✗ OTA package failed: ${target}${NC}"
            return 1
        fi
        echo -e "${GREEN}  OTA package: ${ota_file}${NC}"
        if [[ "${OTA_SEED}" == "${SCRIPT_DIR}/tools/ota_devkey.seed" ]]; then
            echo -e "${YELLOW}  ⚠ signed with the repository DEVELOPMENT key (tools/ota_devkey.seed)${NC}"
        fi
    fi

    echo -e "${GREEN}✓ Build succeeded: ${target}${NC}"
    echo -e "${GREEN}  Flash image (0x0): ${OUTPUT_DIR}/${output_name}-full.bin${NC}"
    echo -e "${GREEN}  App-only image   : ${OUTPUT_DIR}/${output_name}.bin${NC}"
    echo ""
    echo "Firmware size:"
    echo "${size_info}"
    echo ""

    return 0
}

# Parse arguments
TARGET=""
TRANSPORT=""
while [[ $# -gt 0 ]]; do
    case $1 in
        --help|-h)
            show_help
            exit 0
            ;;
        --ecm|--ncm|--acm-ncm)
            TRANSPORT="${1#--}"
            shift
            ;;
        --no-ble)
            EXTRA_MAKE_ARGS="${EXTRA_MAKE_ARGS} ENABLE_BLE=0"
            shift
            ;;
        --make-arg)
            # Pass a make variable straight through, overriding the PRODUCT
            # table, e.g. --make-arg USB_WORK_MODE=hid_acm
            EXTRA_MAKE_ARGS="${EXTRA_MAKE_ARGS} $2"
            shift 2
            ;;
        --compiler)
            RISC_COMPILER_PATH="$2"
            shift 2
            ;;
        --ota-version)
            OTA_VERSION="$2"
            shift 2
            ;;
        --ota-seed)
            OTA_SEED="$2"
            shift 2
            ;;
        kvmgo|minikvm|keymod-plus|keymod-plus-beta|keymod-mini|all)
            TARGET=$1
            shift
            ;;
        *)
            echo -e "${RED}Error: Unknown argument '$1'${NC}"
            show_help
            exit 1
            ;;
    esac
done

# Check if target is specified
if [ -z "${TARGET}" ]; then
    echo -e "${RED}Error: Please specify a product version to build${NC}"
    echo ""
    show_help
    exit 1
fi

# The transport switch only reaches the KeyMod PRODUCT entries. kvmgo and
# minikvm have one fixed composition each (KVMGo mode 9 ACM+NCM, Mini-KVM
# mode 1 HID + CDC-ACM) — honouring --ncm/--ecm for them would change a
# released product's composition from a build flag, so refuse instead of
# pretending it worked.
if [ -n "${TRANSPORT}" ]; then
    case ${TARGET} in
        kvmgo|minikvm)
            echo -e "${RED}Error: --${TRANSPORT} does not apply to ${TARGET}${NC}"
            echo "  ${TARGET} has one fixed shipping composition (kvmgo: mode 9"
            echo "  HID + CDC-ACM + CDC-NCM; minikvm: mode 1 HID + CDC-ACM). For"
            echo "  the bench mode-8 image build it explicitly:"
            echo "    ./build.sh --make-arg USB_WORK_MODE=hid_ncm_bridge ${TARGET}"
            exit 1
            ;;
        keymod-mini)
            if [ "${TRANSPORT}" = "acm-ncm" ]; then
                echo -e "${RED}Error: --acm-ncm does not apply to keymod-mini${NC}"
                echo "  keymod-mini has no host CDC-ACM interface; use --ncm or --ecm."
                exit 1
            fi
            ;;
    esac
    EXTRA_MAKE_ARGS="${EXTRA_MAKE_ARGS} USB_TRANSPORT=${TRANSPORT}"
    echo -e "${BLUE}KeyMod USB transport: ${TRANSPORT}${NC}"
fi

# Start build
echo -e "${BLUE}Openterface KM Firmware Build${NC}"
echo "========================"
check_compiler
create_output_dir

# Build counter
BUILD_SUCCESS=0
BUILD_FAILED=0

# Build by target
build_one() {
    local target=$1

    if build_firmware "${target}"; then
        BUILD_SUCCESS=$((BUILD_SUCCESS + 1))
    else
        BUILD_FAILED=$((BUILD_FAILED + 1))
    fi
}

case ${TARGET} in
    all)
        build_one "kvmgo"
        build_one "minikvm"
        build_one "keymod-plus"
        build_one "keymod-plus-beta"
        build_one "keymod-mini"
        ;;
    *)
        build_one "${TARGET}"
        ;;
esac

# Summary
echo ""
echo -e "${BLUE}========================================${NC}"
echo -e "${BLUE}Build complete${NC}"
echo -e "${BLUE}========================================${NC}"
echo -e "  Success: ${GREEN}${BUILD_SUCCESS}${NC}"
echo -e "  Failed:  ${RED}${BUILD_FAILED}${NC}"
echo ""
echo "Output directory: ${OUTPUT_DIR}/"
ls -lh "${OUTPUT_DIR}"/*.bin 2>/dev/null || echo "(no output files)"

if [ ${BUILD_FAILED} -gt 0 ]; then
    exit 1
fi
