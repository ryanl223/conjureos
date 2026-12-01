# Build and run ConjureOS.
#
#   make            build build/esp, a complete UEFI boot tree
#   make run        boot it in QEMU (UEFI firmware, KVM, USB keyboard on xHCI)
#   make clean      remove build output (keeps the downloaded bootloader)
#   make distclean  remove everything under build/
#
# Real hardware: copy the contents of build/esp onto a FAT32 USB stick and
# boot it from the firmware boot menu (Secure Boot must be off).

LIMINE_VERSION := v12.11.3
LIMINE_SHA256  := 1bd3116e73f58024abd4b288e6045aa5b2b74a3be5326820c7b06a0a9a6d30e6
LIMINE_URL     := https://github.com/Limine-Bootloader/Limine/releases/download/$(LIMINE_VERSION)/limine-binary.tar.gz

CC     := gcc
QEMU   := qemu-system-x86_64
BUILD  := build
KERNEL := $(BUILD)/conjure.elf
ESP    := $(BUILD)/esp
LIMINE := $(BUILD)/deps/limine-binary

OVMF_CODE := /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS := /usr/share/OVMF/OVMF_VARS_4M.fd

CFLAGS := -g -O2 -std=gnu11 -Wall -Wextra \
    -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
    -fno-asynchronous-unwind-tables -fcf-protection=none -fno-strict-aliasing \
    -m64 -march=x86-64 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel \
    -Ikernel/src -Ithird_party/limine -MMD -MP

LDFLAGS := -nostdlib -static -no-pie \
    -Wl,-z,max-page-size=0x1000 -Wl,--build-id=none -Wl,-T,kernel/linker.lds

SRCS := $(shell find kernel/src -name '*.c' | sort)
OBJS := $(SRCS:%.c=$(BUILD)/obj/%.o)

# q35 without the PS/2 controller, like the real board: the only keyboard is
# a USB one behind the xHCI controller.
QEMU_FLAGS := -M q35,i8042=off -enable-kvm -cpu host -m 512 -net none \
    -drive if=pflash,unit=0,format=raw,readonly=on,file=$(OVMF_CODE) \
    -drive if=pflash,unit=1,format=raw,file=$(BUILD)/ovmf_vars.fd \
    -drive format=raw,file=fat:rw:$(ESP) \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 \
    -serial stdio

.PHONY: all run clean distclean
all: $(ESP)/boot/conjure.elf $(ESP)/boot/limine/limine.conf $(ESP)/EFI/BOOT/BOOTX64.EFI

run: all $(BUILD)/ovmf_vars.fd
	$(QEMU) $(QEMU_FLAGS) $(QEMU_EXTRA)

$(BUILD)/obj/%.o: %.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL): $(OBJS) kernel/linker.lds
	$(CC) $(LDFLAGS) $(OBJS) -o $@

$(ESP)/boot/conjure.elf: $(KERNEL)
	@mkdir -p $(dir $@)
	cp $< $@

$(ESP)/boot/limine/limine.conf: limine.conf
	@mkdir -p $(dir $@)
	cp $< $@

$(ESP)/EFI/BOOT/BOOTX64.EFI: $(LIMINE)/BOOTX64.EFI
	@mkdir -p $(dir $@)
	cp $< $@

$(LIMINE)/BOOTX64.EFI:
	@mkdir -p $(BUILD)/deps
	curl -fsSL -o $(BUILD)/deps/limine-binary.tar.gz $(LIMINE_URL)
	echo "$(LIMINE_SHA256)  $(BUILD)/deps/limine-binary.tar.gz" | sha256sum -c -
	tar -xzf $(BUILD)/deps/limine-binary.tar.gz -C $(BUILD)/deps
	touch $@

$(BUILD)/ovmf_vars.fd: $(OVMF_VARS)
	@mkdir -p $(BUILD)
	cp $< $@

clean:
	rm -rf $(BUILD)/obj $(KERNEL) $(ESP)

distclean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)
