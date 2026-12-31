# Route I IAP bootloader (CH32V208, BOOT partition 0x0000-0x5FFF, 24K).
#
# Standalone from build/makefile on purpose: BOOT is a separate image with its
# own linker script, stack size and trust boundary, and must not inherit any
# app flag (BLE, USB modes, LTO, libwchble.a).
#
#   make -C boot                 # -> boot/boot.elf, boot/boot.bin
#   make -C boot HW_ID=1         # KVM-GO (BOARD_VERSION of the target)
#   make -C boot clean
#
# Needs riscv-none-embed-gcc (MRS GCC 8.2.0, same toolchain as the app) in
# PATH.  build.sh calls it automatically and assembles the full image.

PREFIX  ?= riscv-none-embed-
CC      := $(PREFIX)gcc
OBJCOPY := $(PREFIX)objcopy
SIZE    := $(PREFIX)size

# BOARD_VERSION of the target product: 1 KVM-GO, 2 Mini-KVM, 3 KeyMod.
HW_ID ?= 3

CFLAGS := -march=rv32imac -mabi=ilp32 -mcmodel=medany -msmall-data-limit=8 \
          -mno-save-restore -Os -fmessage-length=0 -fsigned-char \
          -ffunction-sections -fdata-sections -fno-common -g \
          -DCH32V20x_D8W -DBOOT_HW_ID=$(HW_ID) \
          -I. -Ied25519 -I../APP/include -I../SRC/Core -I../SRC/Peripheral/inc \
          -I../SRC/Startup -I../SRC/Debug -std=gnu99

LDFLAGS := -march=rv32imac -mabi=ilp32 -mcmodel=medany -msmall-data-limit=8 \
           -mno-save-restore -Os -T link_boot.ld -nostartfiles \
           -Wl,--gc-sections -Wl,-Map=boot.map \
           --specs=nano.specs --specs=nosys.specs

OBJ_DIR := obj
OBJS := $(OBJ_DIR)/startup_boot.o \
        $(OBJ_DIR)/main.o \
        $(OBJ_DIR)/inflate.o \
        $(OBJ_DIR)/monocypher.o \
        $(OBJ_DIR)/monocypher-ed25519.o \
        $(OBJ_DIR)/ota_shared.o \
        $(OBJ_DIR)/ch32v20x_flash.o \
        $(OBJ_DIR)/system_ch32v20x.o

DEPS := $(OBJS:.o=.d)

all: boot.bin

boot.elf: $(OBJS) link_boot.ld
	$(CC) $(LDFLAGS) -o $@ $(OBJS)

boot.bin: boot.elf
	$(OBJCOPY) -O binary $< $@
	@$(SIZE) --format=berkeley $<
	@sz=$$(stat -c %s $@ 2>/dev/null || stat -f %z $@); \
	 echo "boot.bin: $$sz bytes (limit 24576)"; \
	 test $$sz -le 24576 || { echo "ERROR: bootloader exceeds the 24K BOOT partition"; exit 1; }

$(OBJ_DIR)/startup_boot.o: startup_boot.S | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ_DIR)/main.o: main.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/inflate.o: inflate.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/monocypher.o: ed25519/monocypher.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/monocypher-ed25519.o: ed25519/monocypher-ed25519.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/ota_shared.o: ../APP/ota_shared.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/ch32v20x_flash.o: ../SRC/Peripheral/src/ch32v20x_flash.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR)/system_ch32v20x.o: ../APP/system_ch32v20x.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -MMD -MP -MF$(@:.o=.d) -c -o $@ $<

$(OBJ_DIR):
	mkdir -p $@

clean:
	rm -rf $(OBJ_DIR) boot.elf boot.bin boot.hex boot.map

-include $(DEPS)

.PHONY: all clean
