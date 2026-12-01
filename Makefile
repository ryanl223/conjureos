# Build and run ConjureOS.
#
#   make            build build/esp, a complete UEFI boot tree
#   make run        boot it in QEMU (UEFI firmware, KVM, USB keyboard on xHCI)
#   make clean      remove build output (keeps the downloaded bootloader)
#   make distclean  remove everything under build/
#
# Needs gcc, make, python3 and curl to build, and QEMU with OVMF to run. The
# bootloader (Limine) and MicroPython are downloaded at pinned versions.
#
# Real hardware: copy the contents of build/esp onto a FAT32 USB stick and
# boot it from the firmware boot menu (Secure Boot must be off).

LIMINE_VERSION := v12.11.3
LIMINE_SHA256  := 1bd3116e73f58024abd4b288e6045aa5b2b74a3be5326820c7b06a0a9a6d30e6
LIMINE_URL     := https://github.com/Limine-Bootloader/Limine/releases/download/$(LIMINE_VERSION)/limine-binary.tar.gz

MICROPYTHON_VERSION := 1.29.0
MICROPYTHON_SHA256  := 8072f6ad42c0e3bbfca88ed09bf8f1106ce207a39129af920f70081b8f2fe286
MICROPYTHON_URL     := https://github.com/micropython/micropython/archive/refs/tags/v$(MICROPYTHON_VERSION).tar.gz

CC     := gcc
QEMU   := qemu-system-x86_64
BUILD  := build
KERNEL := $(BUILD)/conjure.elf
ESP    := $(BUILD)/esp
LIMINE := $(BUILD)/deps/limine-binary
MICROPYTHON := $(BUILD)/deps/micropython-$(MICROPYTHON_VERSION)
PYLIB  := $(BUILD)/python/libmicropython.a
SCRIPTS := $(wildcard python/scripts/*.py)

OVMF_CODE := /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS := /usr/share/OVMF/OVMF_VARS_4M.fd

CFLAGS := -g -O2 -std=gnu11 -Wall -Wextra \
    -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
    -fno-asynchronous-unwind-tables -fcf-protection=none -fno-strict-aliasing \
    -m64 -march=x86-64 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel \
    -Ikernel/src -Ithird_party/limine -MMD -MP

LDFLAGS := -nostdlib -static -no-pie \
    -Wl,-z,max-page-size=0x1000 -Wl,--build-id=none -Wl,-T,kernel/linker.lds

SRCS := $(shell find kernel/src libc/src -name '*.c' | sort)
OBJS := $(SRCS:%.c=$(BUILD)/obj/%.o)

# q35 without the PS/2 controller, like the real board: the only keyboard is
# a USB one behind the xHCI controller.
QEMU_FLAGS := -M q35,i8042=off -enable-kvm -cpu host -m 512 -net none \
    -drive if=pflash,unit=0,format=raw,readonly=on,file=$(OVMF_CODE) \
    -drive if=pflash,unit=1,format=raw,file=$(BUILD)/ovmf_vars.fd \
    -drive format=raw,file=fat:rw:$(ESP) \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 \
    -serial stdio

ESP_SCRIPTS := $(SCRIPTS:python/scripts/%=$(ESP)/boot/py/%)

.PHONY: all run clean distclean FORCE
all: $(ESP)/boot/conjure.elf $(ESP)/boot/limine/limine.conf $(ESP)/EFI/BOOT/BOOTX64.EFI $(ESP_SCRIPTS)

run: all $(BUILD)/ovmf_vars.fd
	$(QEMU) $(QEMU_FLAGS) $(QEMU_EXTRA)

$(BUILD)/obj/%.o: %.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL): $(OBJS) $(PYLIB) kernel/linker.lds
	$(CC) $(LDFLAGS) $(OBJS) $(PYLIB) -o $@

# MicroPython's build system tracks its own dependencies, so always ask it.
$(PYLIB): FORCE $(MICROPYTHON)/py/mkenv.mk
	$(MAKE) -C python MICROPYTHON_TOP=$(abspath $(MICROPYTHON)) BUILD=$(abspath $(BUILD)/python) lib

$(MICROPYTHON)/py/mkenv.mk:
	@mkdir -p $(BUILD)/deps
	curl -fsSL -o $(BUILD)/deps/micropython.tar.gz $(MICROPYTHON_URL)
	echo "$(MICROPYTHON_SHA256)  $(BUILD)/deps/micropython.tar.gz" | sha256sum -c -
	tar -xzf $(BUILD)/deps/micropython.tar.gz -C $(BUILD)/deps
	touch $@

$(ESP)/boot/conjure.elf: $(KERNEL)
	@mkdir -p $(dir $@)
	cp $< $@

# The bootloader loads each Python script next to the kernel; it has to be
# told about every file by name.
$(ESP)/boot/limine/limine.conf: limine.conf $(SCRIPTS) Makefile
	@mkdir -p $(dir $@)
	cp $< $@
	for f in $(notdir $(SCRIPTS)); do echo "    module_path: boot():/boot/py/$$f" >> $@; done

$(ESP)/boot/py/%: python/scripts/%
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
	rm -rf $(BUILD)/obj $(BUILD)/python $(KERNEL) $(ESP)

distclean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)
