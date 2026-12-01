# ConjureOS

A from-scratch x86_64 operating system written in C, built as an experiment
with two goals: play native games and vibe code on it, on real hardware.

It boots straight into a Python prompt. Games can be written in C or in
Python, and with a network connection Claude can write them for you from
inside the OS.

![The Python prompt on ConjureOS](docs/prompt.png)
![Claude writing and running a program on ConjureOS](docs/claude.png)
![Ember, the first game, running on ConjureOS](docs/ember.png)

## Status

Early, and so far tested only in a virtual machine (QEMU with UEFI firmware).
It has not yet been booted on a physical machine.

What works today:

- Boots through the [Limine](https://github.com/Limine-Bootloader/Limine)
  bootloader on UEFI, straight into 64-bit C code.
- Kernel log on the screen and on the serial port, CPU exception reports,
  timing from the TSC, the date from the battery-backed clock, a page
  allocator and PCI device discovery.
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
- Networking: a driver for the Intel e1000 card that QEMU emulates, the lwIP
  TCP/IP stack (DHCP, DNS, TCP, UDP) behind Python's `socket` module, and
  Mbed TLS behind the `tls` module, with certificates checked against the
  build machine's list of trusted authorities.
- A Claude client in Python: chat at the prompt, ask for a program, and run
  what it wrote with `/run`. It works with a Claude subscription through
  Claude Code on the host, or with an API key.
- Two small games: **Ember** (in C) and **Rain** (in Python).

Known gaps:

- Everything runs in kernel mode in one address space, and drivers poll
  instead of using interrupts.
- No sound and no storage. There is no filesystem, so Python cannot open
  files; scripts are loaded read-only at boot.
- The only network card supported is the emulated one. There is no driver yet
  for the Realtek and Wi-Fi hardware on the target board, so on real hardware
  there would be no network.
- The Claude client's API-key route has been run against the live API only
  as far as its authentication check (no key was at hand while writing it);
  its handling of replies is tested against canned responses. The Claude Code
  route is tested end to end. Either way, replies arrive whole, not streamed.
- High-speed and USB 3 hubs are written from the specifications but untested,
  because QEMU only emulates a full-speed hub.

## Building and running

On Ubuntu or Debian:

```
sudo apt install build-essential python3 qemu-system-x86 ovmf curl ca-certificates
make run
```

`make run` builds the kernel, downloads pinned releases of Limine,
MicroPython, lwIP and Mbed TLS (each checked against a SHA-256), packs
everything into a disk image and boots it in QEMU with a USB keyboard and a
network card. It needs KVM. The firmware paths in the `Makefile`
(`OVMF_CODE`, `OVMF_VARS`) are the Debian ones; override them elsewhere.

To put the keyboard behind a hub:

```
make run QEMU_EXTRA="-device usb-hub,bus=xhci.0,port=2 -device usb-kbd,bus=xhci.0,port=2.1"
```

### Real hardware

Untested. `build/conjureos.img` is a complete disk image: write it to a USB
stick (for example `sudo dd if=build/conjureos.img of=/dev/sdX bs=4M`, where
`sdX` is the stick and everything on it is lost), then boot it from the
firmware's boot menu with Secure Boot off and the keyboard in a motherboard
port.

## Using it

At the `>>>` prompt:

```python
>>> help()                 # what there is to do
>>> conjure.scripts()      # Python scripts on the boot volume
['claude', 'https', 'rain']
>>> conjure.run('rain')    # run one; Esc leaves the game
>>> conjure.ember()        # the built-in game, written in C
>>> conjure.run('claude')  # chat with Claude (see below)
```

Ctrl-C stops a running script and Ctrl-D resets the interpreter.

### Claude

`conjure.run('claude')` reaches Claude in one of two ways.

**With a Claude subscription, through Claude Code.** If
[Claude Code](https://code.claude.com) is installed and signed in on the
machine that runs `make run`, there is nothing to set up. ConjureOS cannot
sign in to a subscription itself, so `make run` starts a small bridge
([`tools/claude-bridge.py`](tools/claude-bridge.py)) next to the virtual
machine, and each message is handed to Claude Code in its non-interactive
mode. Worth knowing:

- Your login never leaves the host; ConjureOS only ever sees the replies.
- Claude Code runs with all its tools switched off, so a message from the
  virtual machine cannot make it read or change files on the host.
- The bridge listens on the host's own loopback address only and requires a
  random token that the build puts on the boot volume.
- Usage counts against your plan like any other Claude Code use, and this is
  meant for your own use on your own machine.
- It works in the virtual machine only: on real hardware there is no host
  next door.

**With an API key.** Give an [Anthropic API key](https://platform.claude.com/)
to the build in either of two ways, then run `make run`. A key takes
precedence over the bridge.

```
export ANTHROPIC_API_KEY=...          # in the shell that runs make
# or
mkdir -p local && echo ... > local/anthropic-api-key.txt
```

`local/` is ignored by git. The key is copied in plain text into
`build/esp` and into the disk image, so treat a USB stick made from that
image like the key itself. With a key the model is `claude-opus-5-5`; with
Claude Code it is whichever model your Claude Code uses.

In the chat, `/run` runs the most recent program Claude wrote, `/new`
starts a fresh conversation and `/quit` leaves. If a program fails, the error
is passed along with your next message, so "fix it" is enough.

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
| `key(k)` | Is a key held, or was it tapped during the last frame? `k` is a `KEY_` constant or a character such as `'a'` |
| `read_key()` | Code of the next key pressed, or 0 |
| `rgb(r, g, b)` | Build a colour; colours are `0xRRGGBB` integers |
| `text_mode()` | Give the screen back to the prompt |
| `net()` | `(address, gateway, dns)`, or `None` without a network |
| `files()`, `read(name)` | List the files on the boot volume; read one as bytes |
| `columns()` | Width of the text console in characters |

For the network, [`https.py`](python/scripts/https.py) is a small HTTPS client
(`https.request(method, host, path, headers, body)`), and `socket` and `tls`
are there for anything lower-level.

## Layout

| Path | What is in it |
|---|---|
| `kernel/src/` | Boot, log, memory, PCI, timing, clock, input, console, graphics |
| `kernel/src/usb/` | xHCI controller, hub and keyboard drivers |
| `kernel/src/net/` | Network card driver |
| `kernel/src/game/` | Ember |
| `python/` | The MicroPython port: configuration, glue for the console, network and TLS, and the `conjure` module |
| `python/scripts/` | Python scripts that end up on the boot volume |
| `libc/` | The small C library ported code is built against |
| `tools/mkimage.py` | Packs the boot files into a FAT32 disk image |
| `tools/claude-bridge.py` | Runs on the host: relays the chat to Claude Code |
| `third_party/limine/` | The Limine boot protocol header |

## Roadmap

1. First boot on real hardware.
2. A network driver for the real board, so Claude works there too.
3. User mode, a fuller C library and a filesystem, then CPython.
4. A native driver for a modern Radeon card: a long shot, and a long way off.

## Licence

MIT; see [LICENSE](LICENSE).

Third-party pieces: `third_party/limine/limine.h` is from the Limine
protocol project (0BSD). The following are downloaded at build time and are
not part of this repository: the Limine bootloader (BSD-2-Clause), MicroPython
(MIT, including a maths library derived from musl), lwIP (BSD-3-Clause) and
Mbed TLS (Apache-2.0 or GPL-2.0-or-later). The list of certificate authorities
is copied from the build machine. The console font is the 8x16 "Fixed" font
from X11, which is in the public domain.
