# ConjureOS

A from-scratch x86_64 operating system written in C, built as an experiment
with two goals: play native games and vibe code on it, on real hardware.

It boots straight into a Python prompt, and games can be written in C or in
Python.

![The Python prompt on ConjureOS](docs/prompt.png)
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
- A Python prompt as the system shell:
  [MicroPython](https://micropython.org) 1.29 running inside the kernel, with
  floats, big integers, `math`, `random`, `time`, `json` and `re`, line
  editing with history and tab completion, and Ctrl-C to stop a script.
- A `conjure` module that lets Python draw and read the keyboard, and Python
  scripts loaded from the boot volume.
- Two small games: **Ember** (in C) and **Rain** (in Python).

Known gaps: everything runs in kernel mode in one address space, drivers poll
instead of using interrupts, and there is no sound, storage or networking.
There is no filesystem either, so Python cannot open files; scripts are loaded
read-only at boot. High-speed and USB 3 hubs are written from the
specifications but untested, because QEMU only emulates a full-speed hub.

## Building and running

On Ubuntu or Debian:

```
sudo apt install build-essential python3 qemu-system-x86 ovmf curl
make run
```

`make run` builds the kernel, downloads pinned releases of Limine and
MicroPython (each checked against a SHA-256), and boots the result in QEMU
with a USB keyboard as the only input device. It needs KVM. The firmware paths
in the `Makefile` (`OVMF_CODE`, `OVMF_VARS`) are the Debian ones; override
them elsewhere.

To put the keyboard behind a hub:

```
make run QEMU_EXTRA="-device usb-hub,bus=xhci.0,port=2 -device usb-kbd,bus=xhci.0,port=2.1"
```

### Real hardware

Untested. The intended route: copy the contents of `build/esp` onto a
FAT32 USB stick and boot it from the firmware's boot menu, with Secure Boot
off and the keyboard in a motherboard port.

## Using it

At the `>>>` prompt:

```python
>>> help()                 # what there is to do
>>> conjure.scripts()      # Python scripts on the boot volume
['rain']
>>> conjure.run('rain')    # run one; Esc leaves the game
>>> conjure.ember()        # the built-in game, written in C
```

Ctrl-C stops a running script and Ctrl-D resets the interpreter.

### Writing a game in Python

Put a `.py` file in `python/scripts/`, run `make run` again, and start it
with `conjure.run('name')`. [`rain.py`](python/scripts/rain.py) is a complete
example in about fifty lines. The `conjure` module is small:

| Call | What it does |
|---|---|
| `clear(color=0)` | Fill the 640x400 canvas |
| `rect(x, y, w, h, color)` | Draw a filled rectangle |
| `text(x, y, string, color=0xffffff, size=1)` | Draw text in the 8x16 font |
| `flip()` | Show the canvas and wait for the next frame (60 a second) |
| `key(k)` | Is a key held? `k` is a `KEY_` constant or a character such as `'a'` |
| `read_key()` | Code of the next key pressed, or 0 |
| `rgb(r, g, b)` | Build a colour; colours are `0xRRGGBB` integers |
| `text_mode()` | Give the screen back to the prompt |

## Layout

| Path | What is in it |
|---|---|
| `kernel/src/` | Boot, log, memory, PCI, timing, input, console, graphics |
| `kernel/src/usb/` | xHCI controller, hub and keyboard drivers |
| `kernel/src/game/` | Ember |
| `python/` | The MicroPython port: configuration, glue and the `conjure` module |
| `python/scripts/` | Python scripts that end up on the boot volume |
| `libc/` | The small C library ported code is built against |
| `third_party/limine/` | The Limine boot protocol header |

## Roadmap

1. First boot on real hardware.
2. Networking and TLS, then a native AI coding client, so that software for
   ConjureOS can be vibe coded on ConjureOS.
3. User mode, a fuller C library and a filesystem, then CPython.
4. A native driver for a modern Radeon card: a long shot, and a long way off.

## Licence

MIT; see [LICENSE](LICENSE).

Third-party pieces: `third_party/limine/limine.h` is from the Limine
protocol project (0BSD). The Limine bootloader (BSD-2-Clause) and MicroPython
(MIT, including a maths library derived from musl) are downloaded at build
time and are not part of this repository. The console font is the 8x16
"Fixed" font from X11, which is in the public domain.
