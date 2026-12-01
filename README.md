# ConjureOS

A from-scratch x86_64 operating system written in C, built as an experiment
with two goals: play native games and vibe code on it, on real hardware.

![Ember, the first game, running on ConjureOS](docs/ember.png)

## Status

Early, and so far tested only in a virtual machine (QEMU with UEFI firmware).
It has not yet been booted on a physical machine.

What works today:

- Boots through the [Limine](https://github.com/Limine-Bootloader/Limine)
  bootloader on UEFI, straight into 64-bit C code.
- Kernel log on the screen and on the serial port, CPU exception reports,
  timing from the TSC, a page allocator and PCI device discovery.
- USB: its own xHCI host controller driver, hub support and a keyboard
  driver. There is no PS/2 code at all; the target machine has no PS/2 port.
- Graphics: a 640x400 canvas scaled up to whatever framebuffer the firmware
  provides, drawn in software at 60 frames a second.
- **Ember**, a small game: steer a spark, gather fuel, stay clear of the frost.

Known gaps: everything runs in kernel mode in one address space, drivers poll
instead of using interrupts, there is no sound, storage or networking, and no
floating point. High-speed and USB 3 hubs are written from the specifications
but untested, because QEMU only emulates a full-speed hub.

## Building and running

On Ubuntu or Debian:

```
sudo apt install build-essential qemu-system-x86 ovmf curl
make run
```

`make run` builds the kernel, downloads a pinned Limine release (checked
against a SHA-256), and boots the result in QEMU with a USB keyboard as the
only input device. It needs KVM. The firmware paths in the `Makefile`
(`OVMF_CODE`, `OVMF_VARS`) are the Debian ones; override them elsewhere.

At the `conjure>` prompt, typed keys are echoed. Press Enter to play Ember:
arrow keys or WASD to steer, Esc to go back.

To put the keyboard behind a hub:

```
make run QEMU_EXTRA="-device usb-hub,bus=xhci.0,port=2 -device usb-kbd,bus=xhci.0,port=2.1"
```

### Real hardware

Untested. The intended route: copy the contents of `build/esp` onto a
FAT32 USB stick and boot it from the firmware's boot menu, with Secure Boot
off and the keyboard in a motherboard port.

## Layout

| Path | What is in it |
|---|---|
| `kernel/src/` | Boot, log, memory, PCI, timing, input, graphics |
| `kernel/src/usb/` | xHCI controller, hub and keyboard drivers |
| `kernel/src/game/` | Ember |
| `third_party/limine/` | The Limine boot protocol header |

## Roadmap

1. First boot on real hardware.
2. A scripting language for games (MicroPython or Lua).
3. Networking and TLS, then a native AI coding client, so that software for
   ConjureOS can be vibe coded on ConjureOS.
4. User mode, a C library and a filesystem, then CPython.
5. A native driver for a modern Radeon card: a long shot, and a long way off.

## Licence

MIT; see [LICENSE](LICENSE).

Third-party pieces: `third_party/limine/limine.h` is from the Limine
protocol project (0BSD). The Limine bootloader itself is downloaded at build
time and is BSD-2-Clause. The console font is the 8x16 "Fixed" font from X11,
which is in the public domain.
