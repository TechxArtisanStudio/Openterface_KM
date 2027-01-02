# MRS Version: 2.1.0
# Automatically-generated file. Do not edit!
################################################################################

# Define the source directory
SRC_DIR := $(abspath $(dir $(CURDIR)))

# The first rule pulled in from subdir.mk would otherwise become the default
# goal, so `make` / `make kvmgo` would only build one startup object.
.DEFAULT_GOAL := all

# Include other makefiles
-include ../makefile.init

RM := rm -rf

# ---------------------------------------------------------------------------
# Product table — the only place that decides what a shipped image contains.
# Keyed by product name, not BOARD_VERSION: keymod-plus and keymod-mini are the
# same v3 silicon with different USB composites and different 32KHz clocks.
# The four entry points that used to repeat these values (the CI workflow,
# build.sh, the board targets further down, and the BOARD_VERSION fallbacks
# below) had all drifted apart, so the CI image was not the bench-tested image.
# Everything here is ?=, so a command-line override still wins:
#   make PRODUCT=kvmgo ENABLE_BLE=1
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# USB transport for the KeyMod family (BOARD_VERSION=3 only).
#   acm-ncm (default for keymod-plus/-beta) — mode 9: the host sees the
#                   CDC-NCM NIC and the CDC-ACM COM port at the same time;
#                   Windows needs no driver for either. The endpoint layout
#                   matches mode 7's ACM+ECM.
#   ncm (default for keymod-mini) — mode 8: the host sees a CDC-NCM NIC,
#                   which Windows binds with its in-box UsbNcm.sys. Mode 8
#                   compiles no CDC-ACM interface, so there is no host COM
#                   port. keymod-mini has no COM port, so it stays on mode 8.
#   ecm           — mode 7/4: the host sees a CDC-ECM NIC and keeps the
#                   CDC-ACM port (mode 7). Windows needs a driver for it.
# kvmgo and minikvm are deliberately not affected: they keep their fixed
# compositions (KVMGo mode 9 ACM+NCM, Mini-KVM mode 1 HID + CDC-ACM), and
# silently changing a released product's composition to make a local build look
# like the bench image is how entry points drift apart.
# A command-line override still wins: make USB_TRANSPORT=ecm PRODUCT=keymod-plus
# ---------------------------------------------------------------------------
PRODUCT ?=
USB_TRANSPORT ?= $(if $(filter keymod-plus keymod-plus-beta,$(PRODUCT)),acm-ncm,ncm)
ifneq ($(filter $(USB_TRANSPORT),ncm ecm acm-ncm),$(USB_TRANSPORT))
$(error USB_TRANSPORT must be ncm, ecm or acm-ncm, got '$(USB_TRANSPORT)')
endif

ifeq ($(PRODUCT),kvmgo)
BOARD_VERSION ?= 1
ENABLE_BLE ?= 1
USE_LTO ?= 1
# KVM-GO ships mode 9 (target HID + host CDC-ACM + host CDC-NCM, BLE enabled):
# the ACM port keeps the CH9329 serial control path, the NCM NIC gives the
# host a driver-free Ethernet link to the target side, and the target side is
# the same 4xHID + NCM bridge as mode 8. Mode 1 (hid_acm, no NIC) stays
# reachable with `--make-arg USB_WORK_MODE=hid_acm`.
# Mode 7 (hid_acm_ecm_bridge) must not be used: it compiles the static
# 269-byte/8-interface MyCfgDescr whose target-side descriptor contradicts the
# USBFS HID endpoint layout (EP1-EP4 HID vs. EP3/EP4 declared as ECM), so the
# target never enumerates the HID keyboard/mouse and target_connected stays 0.
# See docs/platform-notes.md §3.13 in the host app repo.
USB_WORK_MODE ?= hid_acm_ncm_bridge
else ifeq ($(PRODUCT),minikvm)
# Mini-KVM uses the CDC-ACM serial port only (mode 1): target HID + host ACM.
# Mode 6 (hid_acm_ecm) compiled the static ACM+ECM+Target-ECM descriptor that
# the host could not bind; the ECM compositions are for the *_bridge products.
BOARD_VERSION ?= 2
ENABLE_BLE ?= 0
USE_LTO ?= 1
USB_WORK_MODE ?= hid_acm
else ifeq ($(PRODUCT),keymod-plus)
BOARD_VERSION ?= 3
ENABLE_BLE ?= 1
USE_LTO ?= 1
ENABLE_OSCILLATOR ?= 1
USB_WORK_MODE ?= $(if $(filter ecm,$(USB_TRANSPORT)),hid_acm_ecm_bridge,$(if $(filter acm-ncm,$(USB_TRANSPORT)),hid_acm_ncm_bridge,hid_ncm_bridge))
else ifeq ($(PRODUCT),keymod-mini)
BOARD_VERSION ?= 3
ENABLE_BLE ?= 1
USE_LTO ?= 1
ENABLE_OSCILLATOR ?= 0
USB_WORK_MODE ?= $(if $(filter ecm,$(USB_TRANSPORT)),hid_ecm_bridge,hid_ncm_bridge)
ifneq ($(filter acm-ncm,$(USB_TRANSPORT)),)
$(error USB_TRANSPORT=acm-ncm does not apply to keymod-mini (it has no host CDC-ACM interface))
endif
else ifeq ($(PRODUCT),keymod-plus-beta)
BOARD_VERSION ?= 3
ENABLE_BLE ?= 1
USE_LTO ?= 1
ENABLE_OSCILLATOR ?= 0
USB_WORK_MODE ?= $(if $(filter ecm,$(USB_TRANSPORT)),hid_acm_ecm_bridge,$(if $(filter acm-ncm,$(USB_TRANSPORT)),hid_acm_ncm_bridge,hid_ncm_bridge))
else ifneq ($(PRODUCT),)
$(error Unknown PRODUCT '$(PRODUCT)' — use kvmgo, minikvm, keymod-plus, keymod-plus-beta or keymod-mini)
else
$(warning PRODUCT is not set — falling back to defaults by BOARD_VERSION (1 = KVM-GO mode 9 ACM+NCM, 2 = Mini-KVM mode 1). Build with PRODUCT=kvmgo|minikvm|keymod-plus|keymod-plus-beta|keymod-mini.)
endif

# Feature flags — define BEFORE includes so subdir.mk files can use them
# BLE support: build with 'make ENABLE_BLE=0' to omit BLE (frees ~14 KB RAM)
ENABLE_BLE ?= 1
ENABLE_UAC_ORIGIN := $(origin ENABLE_UAC)
ENABLE_UAC ?= 0

# External 32KHz crystal oscillator for RTC/BLE timing.
#   1 = board has external 32KHz crystal (CLK_OSC32K=0) — "Plus" variant
#   0 = use internal 32K RC oscillator (CLK_OSC32K=1) — "Mini" variant
ENABLE_OSCILLATOR ?= 0

# EP3 USB endpoint mode: 0 = Absolute Mouse (default), 1 = Stylus/Touchscreen
ENABLE_STYLUS ?= 0

BOARD_VERSION ?= 1

# Fallback work mode for a bare `make` with no PRODUCT (legacy MounRiver IDE
# and the build-win.sh/build.ps1 entry points). Every shipping image selects a
# product above; this block is what a PRODUCT-less build gets, kept equal to
# the product table so BOARD_VERSION=1 still gets KVM-GO's mode 9 and
# BOARD_VERSION=2 Mini-KVM's mode 1.
override ENABLE_UAC := 0
ifndef USB_WORK_MODE
ifneq ($(filter 1,$(BOARD_VERSION)),)
USB_WORK_MODE := hid_acm_ncm_bridge
else ifneq ($(filter 2,$(BOARD_VERSION)),)
USB_WORK_MODE := hid_acm
else
USB_WORK_MODE := hid_acm_ecm
endif
endif

# USB work modes (see APP/include/usb_work_mode.h for the per-mode capability
# flags):
#   hid_acm             = target HID, host CDC ACM                          (kvmgo, minikvm)
#   hid_uac_acm         = + UAC
#   hid_acm_bridge      = target CDC ACM scaffold + host CDC ACM
#   hid_ecm_bridge      = CDC ECM toward host and target, no CDC ACM  (keymod-mini, ECM)
#   hid_uac_ecm         = ECM + UAC; no shipping product uses it
#   hid_acm_ecm         = CDC ACM + CDC ECM
#   hid_acm_ecm_bridge  = CDC ACM + CDC ECM + target-side ECM bridge         (keymod-plus/-beta ECM)
#   hid_ncm_bridge      = CDC NCM toward host, target-side NCM bridge        (KeyMod default)
#   hid_acm_ncm_bridge  = CDC ACM + CDC NCM toward host, target-side NCM bridge (kvmgo, keymod-plus/-beta ACM+NCM)
USB_WORK_MODE ?= $(if $(filter 0,$(ENABLE_UAC)),hid_acm,hid_uac_acm)

ifeq ($(USB_WORK_MODE),hid_acm)
USB_WORK_MODE_ID := 1
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_uac_acm)
USB_WORK_MODE_ID := 2
USB_WORK_MODE_ENABLE_UAC := 1
else ifeq ($(USB_WORK_MODE),hid_acm_bridge)
USB_WORK_MODE_ID := 3
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_ecm_bridge)
USB_WORK_MODE_ID := 4
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_uac_ecm)
USB_WORK_MODE_ID := 5
USB_WORK_MODE_ENABLE_UAC := 1
else ifeq ($(USB_WORK_MODE),hid_acm_ecm)
USB_WORK_MODE_ID := 6
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_acm_ecm_bridge)
USB_WORK_MODE_ID := 7
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_ncm_bridge)
USB_WORK_MODE_ID := 8
USB_WORK_MODE_ENABLE_UAC := 0
else ifeq ($(USB_WORK_MODE),hid_acm_ncm_bridge)
USB_WORK_MODE_ID := 9
USB_WORK_MODE_ENABLE_UAC := 0
else
$(error Unsupported USB_WORK_MODE '$(USB_WORK_MODE)')
endif

ifeq ($(ENABLE_UAC_ORIGIN),undefined)
ENABLE_UAC := $(USB_WORK_MODE_ENABLE_UAC)
else ifneq ($(ENABLE_UAC),$(USB_WORK_MODE_ENABLE_UAC))
$(error ENABLE_UAC=$(ENABLE_UAC) conflicts with USB_WORK_MODE=$(USB_WORK_MODE))
endif

HOST_CC ?= cc
PKG_CONFIG ?= pkg-config
WCHISP ?= ../tools/wchisp_c
BUILD_CONFIG_STAMP := .build-config.stamp

# BLE name per board version: 1=KVMGo, 2=Mini-KVM, 3=KeyMod
ifeq ($(BOARD_VERSION),1)
BLE_NAME ?= KVM-GO
else ifeq ($(BOARD_VERSION),2)
BLE_NAME ?= Mini-KVM
else
BLE_NAME ?= KeyMod
endif

LIBUSB_CFLAGS ?= $(shell $(PKG_CONFIG) --cflags libusb-1.0 2>/dev/null)
LIBUSB_LIBS ?= $(shell $(PKG_CONFIG) --libs libusb-1.0 2>/dev/null)

ifeq ($(strip $(LIBUSB_LIBS)),)
ifneq ($(wildcard /opt/homebrew/include/libusb-1.0/libusb.h),)
LIBUSB_CFLAGS := -I/opt/homebrew/include/libusb-1.0
LIBUSB_LIBS := -L/opt/homebrew/lib -lusb-1.0
else ifneq ($(wildcard /usr/local/include/libusb-1.0/libusb.h),)
LIBUSB_CFLAGS := -I/usr/local/include/libusb-1.0
LIBUSB_LIBS := -L/usr/local/lib -lusb-1.0
endif
endif

# All of the sources participating in the build are defined here
-include sources.mk
-include SRC/Startup/subdir.mk
-include SRC/Peripheral/src/subdir.mk
-include SRC/Debug/subdir.mk
-include SRC/Core/subdir.mk
-include Profile/subdir.mk
-include LIB/subdir.mk
-include HAL/subdir.mk
-include APP/USBLIB/USB-Driver/src/subdir.mk
-include APP/USBLIB/CONFIG/subdir.mk
-include APP/UART/subdir.mk
-include APP/subdir.mk
-include subdir.mk
-include objects.mk

ifneq ($(MAKECMDGOALS),clean)
ifneq ($(strip $(S_DEPS)),)
-include $(S_DEPS)
endif
ifneq ($(strip $(S_UPPER_DEPS)),)
-include $(S_UPPER_DEPS)
endif
ifneq ($(strip $(ASM_DEPS)),)
-include $(ASM_DEPS)
endif
ifneq ($(strip $(ASM_UPPER_DEPS)),)
-include $(ASM_UPPER_DEPS)
endif
ifneq ($(strip $(C_DEPS)),)
-include $(C_DEPS)
endif
endif

-include ../makefile.defs

# Add inputs and outputs from these tool invocations to the build variables 
SECONDARY_FLASH += \
openterface-km-firmware.hex \

SECONDARY_LIST += \
openterface-km-firmware.lst \

SECONDARY_SIZE += \
openterface-km-firmware.siz \


# All Target
all:
	$(MAKE) --no-print-directory main-build

# Print the flags a product resolves to. Entry points echo this instead of
# restating the table, which is how build.sh and CI drifted from each other.
show-config:
	@echo "PRODUCT=$(PRODUCT) BOARD_VERSION=$(BOARD_VERSION) USB_WORK_MODE=$(USB_WORK_MODE) (mode $(USB_WORK_MODE_ID)) USB_TRANSPORT=$(USB_TRANSPORT) ENABLE_BLE=$(ENABLE_BLE) ENABLE_OSCILLATOR=$(ENABLE_OSCILLATOR) USE_LTO=$(USE_LTO) BLE_NAME=$(BLE_NAME) ENABLE_STYLUS=$(ENABLE_STYLUS) FIRMWARE_DEBUG=$(FIRMWARE_DEBUG) BLE_SLIM=$(BLE_SLIM)"

# Board targets: convenience wrappers over the product table above, for the
# MounRiver IDE and manual builds. They run cp/objcopy locally, so the CI
# workflow calls make PRODUCT=... directly and copies with PowerShell.
kvmgo:
	$(MAKE) --no-print-directory PRODUCT=kvmgo
	@riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"
	@cp openterface-km-firmware.elf openterface-km-firmware-kvmgo.elf
	@cp openterface-km-firmware.bin openterface-km-firmware-kvmgo.bin
	@cp openterface-km-firmware.hex openterface-km-firmware-kvmgo.hex
	@echo "Built: openterface-km-firmware-kvmgo (HID + CDC-ACM + CDC-NCM, mode 9)"

# Mini-KVM build configuration (BOARD_VERSION=2, CDC ACM only)
minikvm:
	$(MAKE) --no-print-directory PRODUCT=minikvm
	@riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"
	@cp openterface-km-firmware.elf openterface-km-firmware-minikvm.elf
	@cp openterface-km-firmware.bin openterface-km-firmware-minikvm.bin
	@cp openterface-km-firmware.hex openterface-km-firmware-minikvm.hex
	@echo "Built: openterface-km-firmware-minikvm (CDC ACM only)"

# KeyMod Plus build configuration (BOARD_VERSION=3, same personality as KVMGo)
keymod-plus:
	$(MAKE) --no-print-directory PRODUCT=keymod-plus
	@riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"
	@cp openterface-km-firmware.elf openterface-km-firmware-keymod-plus.elf
	@cp openterface-km-firmware.bin openterface-km-firmware-keymod-plus.bin
	@cp openterface-km-firmware.hex openterface-km-firmware-keymod-plus.hex
	@echo "Built: openterface-km-firmware-keymod-plus (HID+ACM+ECM bridge, osc=on)"

# KeyMod Plus Beta — same as keymod-plus but with internal RC oscillator (no external crystal)
keymod-plus-beta:
	$(MAKE) --no-print-directory PRODUCT=keymod-plus-beta
	@riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"
	@cp openterface-km-firmware.elf openterface-km-firmware-keymod-plus-beta.elf
	@cp openterface-km-firmware.bin openterface-km-firmware-keymod-plus-beta.bin
	@cp openterface-km-firmware.hex openterface-km-firmware-keymod-plus-beta.hex
	@echo "Built: openterface-km-firmware-keymod-plus-beta (HID+ACM+ECM bridge, osc=off)"

# KeyMod Mini build configuration (BOARD_VERSION=3, no CDC-ACM serial)
keymod-mini:
	$(MAKE) --no-print-directory PRODUCT=keymod-mini
	@riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"
	@cp openterface-km-firmware.elf openterface-km-firmware-keymod-mini.elf
	@cp openterface-km-firmware.bin openterface-km-firmware-keymod-mini.bin
	@cp openterface-km-firmware.hex openterface-km-firmware-keymod-mini.hex
	@echo "Built: openterface-km-firmware-keymod-mini (HID+ECM bridge, no serial, osc=off)"

main-build: openterface-km-firmware.elf secondary-outputs

bin: openterface-km-firmware.bin

flash: openterface-km-firmware.bin $(WCHISP)
	@echo 'Flashing...'
	$(WCHISP) flash openterface-km-firmware.bin

probe: $(WCHISP)
	$(WCHISP) probe

openterface-km-firmware.bin: openterface-km-firmware.elf
	@echo 'Generating BIN file for flashing...'
	riscv-none-embed-objcopy -O binary "openterface-km-firmware.elf" "openterface-km-firmware.bin"

ifeq ($(strip $(LIBUSB_LIBS)),)
$(WCHISP):
	@echo 'libusb-1.0 development files not found. Install with: brew install libusb pkg-config' >&2
	@false
else
$(WCHISP): ../tools/wchisp_c.c
	@echo 'Building host WCH ISP tool: $@'
	$(HOST_CC) -O2 -Wall -Wextra -o "$@" "$<" $(LIBUSB_CFLAGS) $(LIBUSB_LIBS)
endif

CFLAGS += -include stdint.h -include stddef.h
CFLAGS += -Dversion=$(BOARD_VERSION)
CFLAGS += -DUSB_WORK_MODE=$(USB_WORK_MODE_ID)

# Legacy 1-byte firmware info version (CH9329 GET_INFO data[3], BLE firmware
# info). The default lives in APP/include/Version_selection.h; CI derives it
# from the release tag and passes it on the command line, e.g.
#   make PRODUCT=keymod-plus FIRMWARE_VERSION=0x07
# Empty (the default) keeps the header value.
ifneq ($(strip $(FIRMWARE_VERSION)),)
CFLAGS += -DFIRMWARE_VERSION=$(FIRMWARE_VERSION)
endif

# Firmware diagnostic output (UART printf, verbose NCM logs, Phase-1 ISP
# flash diagnostics). Off (0) in shipping images: keeps newlib's printf
# engine and the debug strings out of the binary. Development builds:
#   make PRODUCT=keymod-plus FIRMWARE_DEBUG=1
#   ./build.sh --make-arg FIRMWARE_DEBUG=1 keymod-plus
FIRMWARE_DEBUG ?= 0
CFLAGS += -DFIRMWARE_DEBUG=$(FIRMWARE_DEBUG)

# libwchble.a is a single all-role archive (peripheral + central + observer,
# periodic advertising, PAwR, initiator SMP, HCI test modes, CTE, resolving
# list). The firmware only ever runs as a bonded GATT-server peripheral, yet
# the library's internal cross-member references keep that dead code alive
# past --gc-sections. BLE_SLIM=1 links APP/bleslim_stubs.c through
# -Wl,--wrap=<entry> for the 25 peripheral-unused entry points, so
# --gc-sections can drop those archive members whole (gap_central, ll_master,
# ll_periodic, ll_scan, ll_sync, sm_initiator) and the image shrinks by ~19 KB.
# Default 0 (stock library). Re-run the BLE regression after bumping
# libwchble.a or adding GAPRole calls:
#   make PRODUCT=keymod-plus BLE_SLIM=1
#   ./build.sh --make-arg BLE_SLIM=1 keymod-plus
BLE_SLIM ?= 0
ifeq ($(BLE_SLIM),1)
ifeq ($(ENABLE_BLE),0)
$(error BLE_SLIM=1 requires ENABLE_BLE=1)
endif
CFLAGS += -DBLE_SLIM=1
BLE_SLIM_WRAPPED := \
	GAP_CentConnRegister GAP_CentDevMgrInit GAP_CentralParamInit \
	gapProcessPeriodicAdvertisingSyncEstablishedEvt \
	gapProcessPeriodicAdvertisingSyncLostEvt gapSendDevDiscEvent \
	smpInitiatorProcessIncoming smInitiatorSendNextKeyInfo \
	LL_ScanSetRF LL_ScanToStandby ll_scan_start_periodic_advertising \
	LL_SetPeriodicAdvertisingEnable LL_SetPeriodicAdvertisingData \
	LL_SetPeriodicAdvertisingParameters \
	LL_TransmitterTest LL_TransmitterTestV3 LL_TestEnd CreatePRBS9 CreatePRBS15 \
	LL_SetConnectionlessCTETransmitParameters \
	LL_SetConnectionlessCTETransmitEnable \
	LL_AddDeviceToResolvingList LL_SetAddressResolvableEnable \
	LL_ClearResolvingList LL_SetResolvableAddressTimeout
LDFLAGS += $(foreach s,$(BLE_SLIM_WRAPPED),-Wl,--wrap=$(s))
USER_OBJS += ./APP/bleslim_stubs.o
./APP/bleslim_stubs.o: ../APP/bleslim_stubs.c
	@echo 'Building file: $<'
	riscv-none-embed-gcc -march=rv32imac -mabi=ilp32 -mcmodel=medany -msmall-data-limit=8 -mno-save-restore -Os -fmessage-length=0 -fsigned-char -ffunction-sections -fdata-sections -fno-common -c -o "$@" "$<"
endif

# All firmware versions: disable runtime profile switching to prevent
# accidental mode changes. Each board uses its compiled work mode.
# Keep this in sync with CI and build.sh: =1 compiles every bridge's buffers
# into one image and overflows RAM on the shipping boards.
USB_WORK_MODE_RUNTIME_PROFILES ?= 0
CFLAGS += -DUSB_WORK_MODE_RUNTIME_PROFILES=$(USB_WORK_MODE_RUNTIME_PROFILES)
# Runtime-profile images carry every mode's buffers.  APP/include/ram_lanes.h
# tags the mode-exclusive ones for the shared overlay in Link_overlay.ld; static
# per-mode builds keep .bss and the default linker script.
ifeq ($(USB_WORK_MODE_RUNTIME_PROFILES),1)
LINKER_SCRIPT ?= ../HAL/Link_overlay.ld
# GNU ld 2.32 --print-memory-usage sums every section in the RAM region and
# therefore reports the overlaid lanes twice (RAM > 100% even when the link
# fits).  The overlay link prints its real footprint from _sbss/_ebss instead.
MEMORY_USAGE_FLAG :=
else
LINKER_SCRIPT ?= ../HAL/Link.ld
MEMORY_USAGE_FLAG := -Xlinker --print-memory-usage
endif

ifeq ($(ENABLE_OSCILLATOR),1)
CFLAGS += -DCLK_OSC32K=0
else
CFLAGS += -DCLK_OSC32K=1
endif

# UAC support is derived from USB_WORK_MODE. Legacy ENABLE_UAC=0 maps to hid_acm
# when USB_WORK_MODE is not specified.
ifeq ($(ENABLE_UAC),1)
CFLAGS += -DENABLE_UAC
endif

ifeq ($(ENABLE_STYLUS),1)
CFLAGS += -DEP3_USE_STYLUS
endif

ifeq ($(ENABLE_BLE),1)
CFLAGS += -DENABLE_BLE
CFLAGS += -DBLE_DEVICE_NAME="\"$(BLE_NAME)\""
# BLE heap size in bytes — WCH minimum is 6144 (6 KB).
# 10 KB gives the ATT pool and the enlarged controller cache (251-byte packets
# x 8 buffers x up to 2 connections) enough headroom; the BLE-Eth tunnel needs
# 246-byte fragments, so 8 KB leaves too little margin.
BLE_MEMHEAP_SIZE ?= 10240
CFLAGS += -DBLE_MEMHEAP_SIZE=$(BLE_MEMHEAP_SIZE)
# Max BLE packet length (ATT_MTU = BLE_BUFF_MAX_LEN - 4).
# 64 (ATT_MTU 60) is the WCH default and enough for HID reports, but it forces
# the BLE-Eth 246-byte fragments to span many notifications and throttles the
# tunnel. 251 -> ATT_MTU 247 lets one fragment ride in a single notification.
BLE_BUFF_MAX_LEN ?= 251
CFLAGS += -DBLE_BUFF_MAX_LEN=$(BLE_BUFF_MAX_LEN)
# Controller packet cache, shared by TX and RX (WCH default 5). Four TX
# packets per event would leave the RX side a single buffer, so raise the
# pool. 12 covers 4 in-flight TX notifies plus bidirectional tunnel traffic;
# with 8 the RX side dropped write-without-response frames under load
# (observed as one host DATA-ACK timeout per session on large echoes).
BLE_BUFF_NUM ?= 12
CFLAGS += -DBLE_BUFF_NUM=$(BLE_BUFF_NUM)
# Max TX packets per connection event. One is enough for HID reports, but it
# also caps every notification stream (BLE-Eth, CH9329 replies) to one packet
# per interval; four lifts that ceiling and drains ACKs sooner.
BLE_TX_NUM_EVENT ?= 4
CFLAGS += -DBLE_TX_NUM_EVENT=$(BLE_TX_NUM_EVENT)
# We only use peripheral role, no central connections needed.
CFLAGS += -DCENTRAL_MAX_CONNECTION=0
else
# Strip -lwchble from LIBS (defined in objects.mk) when BLE is disabled
LIBS := -lm
# Exclude BLE-related source files when BLE is disabled
OBJS := $(filter-out ./Profile/%.o, $(OBJS))
OBJS := $(filter-out ./HAL/RTC.o ./HAL/SLEEP.o, $(OBJS))
endif

# Link Time Optimization (LTO) — reduces code size by ~15-25%
# Enable with: make USE_LTO=1
USE_LTO ?= 0
ifeq ($(USE_LTO),1)
CFLAGS += -flto=auto -fuse-linker-plugin
LDFLAGS += -flto=auto -fuse-linker-plugin
# More aggressive dead code elimination
CFLAGS += -ffat-lto-objects
endif

$(BUILD_CONFIG_STAMP): FORCE
	@{ \
		printf 'BOARD_VERSION=%s\n' "$(BOARD_VERSION)"; \
		printf 'USB_WORK_MODE=%s\n' "$(USB_WORK_MODE)"; \
		printf 'USB_WORK_MODE_RUNTIME_PROFILES=%s\n' "$(USB_WORK_MODE_RUNTIME_PROFILES)"; \
		printf 'FIRMWARE_DEBUG=%s\n' "$(FIRMWARE_DEBUG)"; \
		printf 'BLE_SLIM=%s\n' "$(BLE_SLIM)"; \
		printf 'ENABLE_UAC=%s\n' "$(ENABLE_UAC)"; \
		printf 'ENABLE_BLE=%s\n' "$(ENABLE_BLE)"; \
			printf 'ENABLE_STYLUS=%s\n' "$(ENABLE_STYLUS)"; \
		printf 'BLE_NAME=%s\n' "$(BLE_NAME)"; \
		printf 'ENABLE_OSCILLATOR=%s\n' "$(ENABLE_OSCILLATOR)"; \
		printf 'BLE_MEMHEAP_SIZE=%s\n' "$(BLE_MEMHEAP_SIZE)"; \
		printf 'BLE_BUFF_MAX_LEN=%s\n' "$(BLE_BUFF_MAX_LEN)"; \
		printf 'BLE_BUFF_NUM=%s\n' "$(BLE_BUFF_NUM)"; \
		printf 'BLE_TX_NUM_EVENT=%s\n' "$(BLE_TX_NUM_EVENT)"; \
	} > "$@.tmp"
	@if test ! -f "$@" || test "$$(cat "$@.tmp")" != "$$(cat "$@")"; then \
		mv "$@.tmp" "$@"; \
	else \
		rm -f "$@.tmp"; \
	fi

$(OBJS): $(BUILD_CONFIG_STAMP)

# Tool invocations
openterface-km-firmware.elf: $(OBJS) $(USER_OBJS)
	@echo 'Building target: $@'
	@echo 'Invoking: GNU RISC-V Cross C Linker'
	riscv-none-embed-gcc -march=rv32imac -mabi=ilp32 -mcmodel=medany -msmall-data-limit=8 -mno-save-restore -fmax-errors=20 -Os -fmessage-length=0 -fsigned-char -ffunction-sections -fdata-sections -fno-common -g $(CFLAGS) $(LDFLAGS) -T "$(LINKER_SCRIPT)" -nostartfiles -Xlinker --gc-sections -L"../" -L"../LIB" $(MEMORY_USAGE_FLAG) -Wl,-Map,"openterface-km-firmware.map" --specs=nano.specs --specs=nosys.specs -o "openterface-km-firmware.elf" $(OBJS) $(USER_OBJS) $(LIBS)
	@if [ "$(USB_WORK_MODE_RUNTIME_PROFILES)" = "1" ]; then \
		eb=$$(riscv-none-embed-nm "$@" | awk '$$3=="_ebss"{print $$1}'); \
		he=$$(riscv-none-embed-nm "$@" | awk '$$3=="_heap_end"{print $$1}'); \
		echo "RAM (data + overlay + bss): $$((0x$$eb - 0x20000000)) B / 63488 B, headroom to stack: $$((0x$$he - 0x$$eb)) B"; \
	fi
	@echo 'Finished building target: $@'
	@
openterface-km-firmware.hex: openterface-km-firmware.elf
	@echo 'Invoking: GNU RISC-V Cross Create Binary Image'
	@	riscv-none-embed-objcopy -O ihex "openterface-km-firmware.elf" "openterface-km-firmware.hex"
	@echo 'Finished building $@'
	@
openterface-km-firmware.lst: openterface-km-firmware.elf
	@echo 'Invoking: GNU RISC-V Cross Create Listing'
	@	riscv-none-embed-objdump --source --all-headers --demangle -M xw --line-numbers --wide "openterface-km-firmware.elf" > "openterface-km-firmware.lst"
	@echo 'Finished building $@'
	@
openterface-km-firmware.siz: openterface-km-firmware.elf
	@echo 'Invoking: GNU RISC-V Cross Print Size'
	riscv-none-embed-size --format=berkeley "openterface-km-firmware.elf"
	@echo 'Finished building $@'
	@

# Other Targets
clean:
	-$(RM) $(OBJS) $(USER_OBJS) $(SECONDARY_FLASH)$(SECONDARY_LIST)$(SECONDARY_SIZE)$(S_DEPS)$(S_UPPER_DEPS)$(ASM_DEPS)$(ASM_UPPER_DEPS)$(C_DEPS) openterface-km-firmware.elf openterface-km-firmware.hex openterface-km-firmware.bin openterface-km-firmware-plus.elf openterface-km-firmware-plus.hex openterface-km-firmware-plus.bin openterface-km-firmware-mini.elf openterface-km-firmware-mini.hex openterface-km-firmware-mini.bin $(BUILD_CONFIG_STAMP)

secondary-outputs: $(SECONDARY_FLASH) $(SECONDARY_LIST) $(SECONDARY_SIZE)

.PHONY: all clean dependents bin flash probe FORCE keymod-plus keymod-plus-beta keymod-mini kvmgo minikvm

FORCE:

-include ../makefile.targets