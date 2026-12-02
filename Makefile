# Build and run ConjureOS.
#
#   make            build build/conjureos.img, a bootable disk image
#   make run        boot it in QEMU (UEFI firmware, KVM, USB keyboard on xHCI)
#   make clean      remove build output (keeps the downloaded bootloader)
#   make distclean  remove everything under build/
#
# Needs gcc, make, python3 and curl to build, and QEMU with OVMF to run. The
# bootloader (Limine) and MicroPython are downloaded at pinned versions.
#
# Real hardware: write build/conjureos.img to a USB stick (for example with
# "sudo dd if=build/conjureos.img of=/dev/sdX bs=4M", where sdX is the stick),
# or copy the contents of build/esp onto a FAT32 stick. Then boot it from the
# firmware boot menu (Secure Boot must be off).

LIMINE_VERSION := v12.11.3
LIMINE_SHA256  := 1bd3116e73f58024abd4b288e6045aa5b2b74a3be5326820c7b06a0a9a6d30e6
LIMINE_URL     := https://github.com/Limine-Bootloader/Limine/releases/download/$(LIMINE_VERSION)/limine-binary.tar.gz

MICROPYTHON_VERSION := 1.29.0
MICROPYTHON_SHA256  := 8072f6ad42c0e3bbfca88ed09bf8f1106ce207a39129af920f70081b8f2fe286
MICROPYTHON_URL     := https://github.com/micropython/micropython/archive/refs/tags/v$(MICROPYTHON_VERSION).tar.gz

# The network stack and the TLS library, at the commits MicroPython
# $(MICROPYTHON_VERSION) is tested with (lwIP 2.2.1, Mbed TLS 3.6.6).
LWIP_COMMIT := 77dcd25a72509eb83f72b033d219b1d40cd8eb95
LWIP_SHA256 := 85a09ebe68c260d4876e800220588e5a0b624266c994cc25da978210c2813f14
LWIP_URL    := https://github.com/lwip-tcpip/lwip/archive/$(LWIP_COMMIT).tar.gz

MBEDTLS_COMMIT := 0bebf8b8c7f07abe3571ded48a11aa907a1ffb20
MBEDTLS_SHA256 := 61ac65f6362f898677b2a4cf2a769b41e4aee0985cb45f046d3b719388e5be59
MBEDTLS_URL    := https://github.com/Mbed-TLS/mbedtls/archive/$(MBEDTLS_COMMIT).tar.gz

# The console's fonts. Terminus is its typeface, in a size chosen to suit
# the screen; GNU Unifont supplies every character Terminus does not have.
TERMINUS_VERSION := 4.49.1
TERMINUS_SHA256  := d961c1b781627bf417f9b340693d64fc219e0113ad3a3af1a3424c7aa373ef79
TERMINUS_URL     := https://downloads.sourceforge.net/project/terminus-font/terminus-font-4.49/terminus-font-$(TERMINUS_VERSION).tar.gz

UNIFONT_VERSION := 18.0.02
UNIFONT_SHA256  := cc1e389bb3a473f7b0edca4356e5b04db5d96a997140898e35d88a49c5a4f476
UNIFONT_URL     := https://ftp.gnu.org/gnu/unifont/unifont-$(UNIFONT_VERSION)/unifont_all-$(UNIFONT_VERSION).hex.gz

CC     := gcc
QEMU   := qemu-system-x86_64
BUILD  := build
KERNEL := $(BUILD)/conjure.elf
ESP    := $(BUILD)/esp
IMAGE  := $(BUILD)/conjureos.img
LIMINE := $(BUILD)/deps/limine-binary
MICROPYTHON := $(BUILD)/deps/micropython-$(MICROPYTHON_VERSION)
PYLIB  := $(BUILD)/python/libmicropython.a
# Python scripts, plus the host's list of trusted certificate authorities,
# which TLS connections are checked against.
SCRIPTS := $(wildcard python/scripts/*.py)
CA_BUNDLE := /etc/ssl/certs/ca-certificates.crt

# Claude Code. "make run CLAUDE_CODE=1" adds the copy installed on this
# machine to the root filesystem image, as /usr/bin/claude, and gives the
# virtual machine the memory it needs; CLAUDE_CODE=/path/to/claude names
# another copy. Only the program is taken, not its settings or sign-in.
CLAUDE_CODE ?=
QEMU_MEMORY ?= $(if $(CLAUDE_CODE),6144,2048)
ifneq ($(CLAUDE_CODE),)
CLAUDE_BINARY := $(if $(filter 1 yes,$(CLAUDE_CODE)),$(shell readlink -f "$$(command -v claude)" 2>/dev/null),$(CLAUDE_CODE))
ifeq ($(wildcard $(CLAUDE_BINARY)),)
$(error CLAUDE_CODE is set but no Claude Code program was found; give its path, as in CLAUDE_CODE=/path/to/claude)
endif
CLAUDE_MAP := $(CLAUDE_BINARY)=/usr/bin/claude
endif

# Where /root and /home are kept between runs. It lives outside build/ so
# that cleaning up does not take your files with it; delete it to start
# afresh.
DATA_DISK := local/data.img

OVMF_CODE := /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS := /usr/share/OVMF/OVMF_VARS_4M.fd

CFLAGS := -g -O2 -std=gnu11 -Wall -Wextra \
    -ffreestanding -fno-stack-protector -fno-stack-check -fno-PIC \
    -fno-asynchronous-unwind-tables -fcf-protection=none -fno-strict-aliasing \
    -m64 -march=x86-64 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel \
    -Ikernel/src -Ithird_party/limine -MMD -MP

LDFLAGS := -nostdlib -static -no-pie \
    -Wl,-z,max-page-size=0x1000 -Wl,--build-id=none -Wl,-T,kernel/linker.lds

SRCS := $(shell find kernel/src libc/src -name '*.c' -o -name '*.S' | sort)
OBJS := $(patsubst %,$(BUILD)/obj/%.o,$(basename $(SRCS)))

# q35 without the PS/2 controller, like the real board: the only keyboard is
# a USB one behind the xHCI controller. The network card is an Intel e1000
# behind QEMU's built-in NAT, which needs no setup on the host. The disk is
# attached as virtio because the firmware (OVMF) intermittently stalls for
# half a minute before booting from an emulated SATA, NVMe or USB disk here.
QEMU_FLAGS := -M q35,i8042=off -enable-kvm -cpu host -m $(QEMU_MEMORY) \
    -drive if=pflash,unit=0,format=raw,readonly=on,file=$(OVMF_CODE) \
    -drive if=pflash,unit=1,format=raw,file=$(BUILD)/ovmf_vars.fd \
    -drive if=none,id=disk,format=raw,file=$(IMAGE) -device virtio-blk-pci,drive=disk,bootindex=0 \
    -drive if=none,id=data,format=raw,file=$(DATA_DISK) -device virtio-blk-pci,drive=data \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 \
    -netdev user,id=net0 -device e1000,netdev=net0 \
    -serial stdio

ESP_SCRIPTS := $(SCRIPTS:python/scripts/%=$(ESP)/boot/py/%) $(ESP)/boot/py/ca-certificates.crt
BOOT_FILES  := $(addprefix py/,$(notdir $(SCRIPTS))) py/ca-certificates.crt

# Programs of the system's own, such as the start screen, run by the
# CPython in the root filesystem image.
APPS        := $(wildcard apps/*.py)
ESP_SCRIPTS += $(APPS:apps/%=$(ESP)/boot/apps/%)
BOOT_FILES  += $(APPS)

# Linux test programs: built here as ordinary static Linux executables by the
# host's compiler, and run unmodified by ConjureOS (conjure.exec('hello')).
USER_PROGS  := $(patsubst user/%.c,%,$(wildcard user/*.c))
ESP_SCRIPTS += $(addprefix $(ESP)/boot/bin/,$(USER_PROGS))
BOOT_FILES  += $(addprefix bin/,$(USER_PROGS))

# If the host has a statically linked busybox, it comes along as a larger
# piece of real Linux software to try (conjure.exec('busybox', 'uname', '-a')).
BUSYBOX := $(shell command -v busybox 2>/dev/null)
ifneq ($(BUSYBOX),)
ifneq ($(shell file -L $(BUSYBOX) 2>/dev/null | grep -c "statically linked"),0)
ESP_SCRIPTS += $(ESP)/boot/bin/busybox
BOOT_FILES  += bin/busybox
endif
endif

# The root filesystem image: dynamically linked programs from the build
# machine, with the shared libraries they need, at the paths they have here.
# By default that is the C library (for the dynamically linked test
# programs) and, if installed, bash, less, the everyday commands and Python
# with its standard library.
# With Claude Code comes git, which it uses constantly. Add more
# programs with ROOT_PROGRAMS="/usr/bin/foo /usr/bin/bar", whole directories
# with ROOT_TREES="/usr/share/foo", and files under another name with
# ROOT_MAPS="/some/where/tool=/usr/bin/tool".
ROOT_IMAGE    := $(ESP)/boot/root.img
DYN_PROGS     := $(addsuffix -dyn,$(filter-out tiny,$(USER_PROGS)))
HOST_PYTHON   := $(shell command -v python3 2>/dev/null)
PYTHON_STDLIB := $(if $(HOST_PYTHON),$(shell python3 -c 'import sysconfig; print(sysconfig.get_path("stdlib"))'))
ROOT_PROGRAMS ?=
HOST_BASH     := $(wildcard /usr/bin/bash /usr/bin/less)
# The everyday commands, as many of them as the build machine has. Without
# them (HOST_TOOLS=) busybox, if the boot volume has it, stands in for the
# commonest.
HOST_TOOLS    ?= ls cat cp mv rm mkdir rmdir ln touch chmod chown pwd echo printf head tail wc sort uniq cut tr tee env     date sleep true false test [ expr seq basename dirname du df stat id whoami uname hostname readlink realpath     mktemp md5sum sha1sum sha256sum sha512sum base64 od nl tac paste join comm fold fmt split shuf yes tty stty nproc     timeout nohup install dd sync truncate printenv numfmt xargs find grep egrep fgrep sed awk diff cmp patch tar gzip     gunzip zcat bzip2 xz unzip zip ps pgrep pkill top free uptime kill watch which tree jq curl wget make nano file     clear tput reset rg sh dash mkfifo mknod setsid nice sha224sum cksum sum rev column pr expand unexpand tsort ptx \
    csplit uniq link unlink pathchk logname groups users who dircolors vdir dir factor pinky hostid arch b2sum \
    locale getconf ldd strings
HOST_TOOL_PATHS := $(if $(HOST_TOOLS),$(shell for t in $(HOST_TOOLS); do for d in /usr/bin /bin; do test -x "$$d/$$t" && echo "$$d/$$t" && break; done; done))
HOST_MAGIC    := $(if $(filter %/file,$(HOST_TOOL_PATHS)),$(wildcard /usr/share/misc/magic.mgc))
HOST_GIT      := $(if $(CLAUDE_CODE),$(wildcard /usr/bin/git))
GIT_TREES     := $(if $(HOST_GIT),$(wildcard /usr/lib/git-core /usr/share/git-core))
ROOT_TREES    ?=
ROOT_MAPS     ?=
# The time zone that programs and the clock in the status line go by until
# another is chosen in Settings: the build machine's, unless one is named,
# as in TIME_ZONE=Europe/Lisbon or TIME_ZONE=UTC. The zones to choose from
# are the build machine's too.
TIME_ZONE     ?=
ZONE_FILE     := $(realpath $(if $(TIME_ZONE),/usr/share/zoneinfo/$(TIME_ZONE),/etc/localtime))
ifeq ($(TIME_ZONE)$(ZONE_FILE),$(TIME_ZONE))
ifneq ($(TIME_ZONE),)
$(error TIME_ZONE=$(TIME_ZONE): there is no /usr/share/zoneinfo/$(TIME_ZONE) on this machine)
endif
endif
ZONE_NAME     := $(or $(TIME_ZONE),$(patsubst /usr/share/zoneinfo/%,%,$(filter /usr/share/zoneinfo/%,$(ZONE_FILE))))
ZONE_TREE     := $(wildcard /usr/share/zoneinfo)
# Tests to run inside ConjureOS go along, under /usr/share/conjure/tests.
TEST_MAPS     := $(foreach f,$(wildcard tests/*),$(f)=/usr/share/conjure/tests/$(notdir $(f)))
ROOT_ARGS     := $(foreach p,$(DYN_PROGS),--map $(BUILD)/user/$(p)=/usr/bin/$(p)) $(foreach m,$(ROOT_MAPS) $(CLAUDE_MAP) $(TEST_MAPS),--map $(m)) \
    $(foreach p,$(HOST_BASH) $(HOST_PYTHON) $(HOST_GIT) $(HOST_TOOL_PATHS) $(ROOT_PROGRAMS),--program '$(p)') \
    $(foreach f,$(HOST_MAGIC),--file $(f)) \
    $(if $(PYTHON_STDLIB),--tree $(PYTHON_STDLIB)) $(foreach t,$(GIT_TREES) $(ROOT_TREES),--tree $(t)) \
    $(foreach t,test idlelib tkinter turtledemo ensurepip pydoc_data,--exclude '$(PYTHON_STDLIB)/$(t)') \
    --exclude '*/config-3*' --exclude '*/_tkinter*' \
    $(foreach t,v/vt100 v/vt220 l/linux x/xterm x/xterm-256color x/xterm-color d/dumb a/ansi s/screen s/screen-256color t/tmux t/tmux-256color,--file /usr/share/terminfo/$(t) --file /lib/terminfo/$(t)) \
    --file /usr/bin/pager $(if $(ZONE_FILE),--map $(ZONE_FILE)=/etc/localtime) \
    $(if $(ZONE_TREE),--tree $(ZONE_TREE) --exclude $(ZONE_TREE)/localtime) $(if $(ZONE_NAME),--text /etc/timezone=$(ZONE_NAME))
ESP_SCRIPTS += $(ROOT_IMAGE)
BOOT_FILES  += root.img

# The console's font file.
UNIFONT     := $(BUILD)/deps/unifont_all-$(UNIFONT_VERSION).hex.gz
TERMINUS    := $(BUILD)/deps/terminus-font-$(TERMINUS_VERSION).tar.gz
ESP_SCRIPTS += $(ESP)/boot/font.bin
BOOT_FILES  += font.bin

# The Claude client reads an Anthropic API key from the boot volume. It is
# taken from the ANTHROPIC_API_KEY environment variable, or else from
# local/anthropic-api-key.txt; local/ is not tracked by git. Note that the key
# ends up in plain text in build/esp, and on any USB stick made from it.
API_KEY_FILE := $(ESP)/boot/py/anthropic-api-key.txt
ifneq ($(strip $(ANTHROPIC_API_KEY))$(wildcard local/anthropic-api-key.txt),)
ESP_SCRIPTS += $(API_KEY_FILE)
BOOT_FILES  += py/anthropic-api-key.txt
endif

.PHONY: all run clean distclean FORCE
.SECONDARY:  # keep the built test programs; they are not throwaway intermediates
ESP_FILES = $(ESP)/boot/conjure.elf $(ESP)/boot/limine/limine.conf $(ESP)/EFI/BOOT/BOOTX64.EFI $(ESP_SCRIPTS)

all: $(IMAGE)

# The boot tree as a disk image: one FAT32 partition, which QEMU boots from
# and which can be written to a USB stick.
$(IMAGE): $(ESP_FILES) remove-stale-key tools/mkimage.py
	python3 tools/mkimage.py $(ESP) $@

run: all $(BUILD)/ovmf_vars.fd $(DATA_DISK)
	$(QEMU) $(QEMU_FLAGS) $(QEMU_EXTRA)

$(DATA_DISK):
	@mkdir -p $(dir $@)
	python3 tools/mkdata.py $@

$(BUILD)/obj/%.o: %.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/obj/%.o: %.S Makefile
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# tiny.c has no C library at all; the others link the host's statically.
$(BUILD)/user/tiny: user/tiny.c
	@mkdir -p $(dir $@)
	gcc -O2 -static -nostdlib -ffreestanding -fno-stack-protector -o $@ $<

$(BUILD)/user/%: user/%.c
	@mkdir -p $(dir $@)
	gcc -O2 -static -o $@ $< -lpthread

# The same programs linked the usual way, against shared libraries.
$(BUILD)/user/%-dyn: user/%.c
	@mkdir -p $(dir $@)
	gcc -O2 -o $@ $< -lpthread

# Rebuilt when what goes into it changes, which includes ROOT_PROGRAMS given
# on the command line; the list is kept in a file to notice that.
$(BUILD)/root.args: FORCE
	@mkdir -p $(dir $@)
	$(file >$@.new,$(ROOT_ARGS))
	@cmp -s $@.new $@ || mv $@.new $@

$(ROOT_IMAGE): tools/mkroot.py Makefile $(BUILD)/root.args $(addprefix $(BUILD)/user/,$(DYN_PROGS)) $(foreach m,$(ROOT_MAPS) $(CLAUDE_MAP) $(TEST_MAPS),$(firstword $(subst =, ,$(m))))
	@mkdir -p $(dir $@)
	python3 tools/mkroot.py $@ $(ROOT_ARGS)

$(UNIFONT):
	@mkdir -p $(dir $@)
	curl -fsSL -o $@.part $(UNIFONT_URL)
	echo "$(UNIFONT_SHA256)  $@.part" | sha256sum -c -
	mv $@.part $@

$(TERMINUS):
	@mkdir -p $(dir $@)
	curl -fsSL -o $@.part $(TERMINUS_URL)
	echo "$(TERMINUS_SHA256)  $@.part" | sha256sum -c -
	mv $@.part $@

$(ESP)/boot/font.bin: $(TERMINUS) $(UNIFONT) tools/mkfont.py
	@mkdir -p $(dir $@)
	python3 tools/mkfont.py $@ --terminus $(TERMINUS) --unifont $(UNIFONT)

$(ESP)/boot/bin/%: $(BUILD)/user/%
	@mkdir -p $(dir $@)
	cp $< $@

$(ESP)/boot/bin/busybox: $(BUSYBOX)
	@mkdir -p $(dir $@)
	cp $< $@

$(KERNEL): $(OBJS) $(PYLIB) kernel/linker.lds
	$(CC) $(LDFLAGS) $(OBJS) $(PYLIB) -o $@

# MicroPython's build system tracks its own dependencies, so always ask it.
$(PYLIB): FORCE $(MICROPYTHON)/py/mkenv.mk $(MICROPYTHON)/lib/lwip/src/core/init.c $(MICROPYTHON)/lib/mbedtls/library/ssl_tls.c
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

# The bootloader loads each of these files next to the kernel; it has to be
# told about every one by name.
$(ESP)/boot/limine/limine.conf: limine.conf $(SCRIPTS) $(APPS) Makefile FORCE
	@mkdir -p $(dir $@)
	cp $< $@
	@for f in $(BOOT_FILES); do echo "    module_path: boot():/boot/$$f" >> $@; done

$(ESP)/boot/py/%: python/scripts/%
	@mkdir -p $(dir $@)
	cp $< $@

$(ESP)/boot/apps/%: apps/%
	@mkdir -p $(dir $@)
	cp $< $@

$(ESP)/boot/py/ca-certificates.crt: $(CA_BUNDLE)
	@mkdir -p $(dir $@)
	cp $< $@

# Written afresh every build, and quietly: the key must not appear in the
# build output. A key left over from an earlier build is removed when none
# is configured any more.
$(API_KEY_FILE): FORCE
	@mkdir -p $(dir $@)
	@if [ -n "$$ANTHROPIC_API_KEY" ]; then printf '%s' "$$ANTHROPIC_API_KEY" > $@; else cp local/anthropic-api-key.txt $@; fi

.PHONY: remove-stale-key
remove-stale-key:
	@$(if $(filter $(API_KEY_FILE),$(ESP_SCRIPTS)),true,rm -f $(API_KEY_FILE))

$(ESP)/EFI/BOOT/BOOTX64.EFI: $(LIMINE)/BOOTX64.EFI
	@mkdir -p $(dir $@)
	cp $< $@

$(LIMINE)/BOOTX64.EFI:
	@mkdir -p $(BUILD)/deps
	curl -fsSL -o $(BUILD)/deps/limine-binary.tar.gz $(LIMINE_URL)
	echo "$(LIMINE_SHA256)  $(BUILD)/deps/limine-binary.tar.gz" | sha256sum -c -
	tar -xzf $(BUILD)/deps/limine-binary.tar.gz -C $(BUILD)/deps
	touch $@

$(MICROPYTHON)/lib/lwip/src/core/init.c: $(MICROPYTHON)/py/mkenv.mk
	curl -fsSL -o $(BUILD)/deps/lwip.tar.gz $(LWIP_URL)
	echo "$(LWIP_SHA256)  $(BUILD)/deps/lwip.tar.gz" | sha256sum -c -
	mkdir -p $(MICROPYTHON)/lib/lwip
	tar -xzf $(BUILD)/deps/lwip.tar.gz -C $(MICROPYTHON)/lib/lwip --strip-components=1
	touch $@

$(MICROPYTHON)/lib/mbedtls/library/ssl_tls.c: $(MICROPYTHON)/py/mkenv.mk
	curl -fsSL -o $(BUILD)/deps/mbedtls.tar.gz $(MBEDTLS_URL)
	echo "$(MBEDTLS_SHA256)  $(BUILD)/deps/mbedtls.tar.gz" | sha256sum -c -
	mkdir -p $(MICROPYTHON)/lib/mbedtls
	tar -xzf $(BUILD)/deps/mbedtls.tar.gz -C $(MICROPYTHON)/lib/mbedtls --strip-components=1
	touch $@

$(BUILD)/ovmf_vars.fd: $(OVMF_VARS)
	@mkdir -p $(BUILD)
	cp $< $@

clean:
	rm -rf $(BUILD)/obj $(BUILD)/python $(BUILD)/user $(KERNEL) $(ESP) $(IMAGE)

distclean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d)
