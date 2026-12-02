# ConjureOS

A from-scratch x86_64 operating system written in C, built as an experiment
with two goals: play native games and vibe code on it, on real hardware.

It boots to a start screen in front of four consoles that run side by side:
the start screen itself, Claude Code, a Linux shell, and a Python prompt
built into the kernel. Games can be written in C or in Python. The Linux
programs are unmodified ones (bash, git, CPython, Node.js, Claude Code)
running on ConjureOS's own kernel; there is no Linux underneath.

![The start screen](docs/start.png)
![Claude Code's first-run screen on ConjureOS](docs/claude-code.png)
![A Linux shell running on ConjureOS](docs/shell.png)
![The built-in Python prompt](docs/prompt.png)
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
- A console that is a terminal emulator in its own right: UTF-8 text,
  24-bit colour, bold, dim, underline and inverse, scrolling regions, the
  alternate screen, and the questions programs ask a terminal (cursor
  position, colours). It presents itself as `xterm-256color`.
- Its typeface is Terminus, regular and bold, in whichever of five sizes
  (8 by 16 up to 16 by 32 pixels) gives about 160 columns on the screen at
  hand, with a margin round the text. GNU Unifont supplies every character
  Terminus lacks, across Unicode's first two planes. Lines, blocks, shading
  and a few markers the console draws itself, so that boxes join exactly
  and shading is a flat tint at any size.
- Four consoles, each a terminal of its own, switched with Alt+F1 to
  Alt+F4. Programs on the ones out of sight keep running. A status line
  along the bottom names them, marks any that has written something since
  it was last looked at, and shows the network, how much of the data disk
  is used, and the time.
- Each console keeps the last thousand lines that scrolled off its top;
  Shift+PageUp and Shift+PageDown look back through them.
- A start screen on the first console: an ordinary Python program
  ([`apps/home.py`](apps/home.py)) that can be replaced with one of your own.
  Its Settings page changes the size of the text, the time zone and which
  console shows at start-up, and keeps the choices on the data disk.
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
  what it wrote with `/run`.
- Linux programs: x86-64 Linux executables run unmodified in user mode, each
  in its own address space, through the Linux system-call interface. Several
  run at once: a timer interrupt and a scheduler share the CPU among them,
  and `fork`, `exec`, `wait`, pipes and signals work.
- Threads: a process can have many, sharing its memory and files, with the
  futex call that locks, condition variables and joins are built on.
  Programs using pthreads run, as does Python's `threading`.
- Sockets for Linux programs: TCP and UDP over IPv4 (through the same lwIP
  stack), loopback, and local sockets, in pairs or listening at a name,
  with `epoll`, `eventfd` and `timerfd` for event loops. Name lookups go through the C library's own
  resolver, and TLS is the program's own: Python's `urllib` and Node's
  `https` and `fetch` make verified HTTPS requests.
- Node.js 22 runs when added to the root filesystem image: its prompt,
  the file system, child processes, worker threads, and HTTP servers and
  clients.
- Claude Code (a 400 MB program built on the Bun runtime) runs when added
  to the image: it signs in, holds a conversation and reads files, in
  colour, and its settings and sign-in are kept across reboots. Its
  runtime starts and collects child processes here, and
  [a test](tests/shelltool.js) that drives `bash` the way its shell tool
  does (pipes, a process group for each command, time limits, killing the
  whole tree) passes under Node. The tool itself has not been tried in a
  signed-in session since `bash` was added.
- The everyday commands are the build machine's own: `bash` 5.3, the core
  utilities, `grep`, `sed`, `awk`, `find`, `diff`, `tar`, `ps`,
  `top`, `curl`, `jq`, `make`, `nano` and the like, about a hundred and
  fifty in all, and `git` with Claude Code. busybox fills in for any the
  build machine lacks.
- Job control: Ctrl-Z stops the job in front, `jobs`, `fg` and `bg` work,
  and a background job that reads the terminal waits until it is brought
  forward.
- `/proc` has an entry for each process, so `ps`, `pgrep`, `pkill` and
  `top` show what is running.
- Dynamic linking: programs that use shared libraries are started through
  the real Linux dynamic linker, with the libraries coming from a root
  filesystem image made from the build machine's files. Files are mapped
  into memory a page at a time as they are used. The build machine's
  CPython 3.14 runs this way, standard library, `sqlite3`, `subprocess` and
  interactive prompt included.
- Without any of those (`make HOST_TOOLS=` on a machine without bash),
  busybox alone still gives an interactive shell with pipelines,
  redirection, scripts, background jobs, and full-screen programs such as
  `vi` and `less`.
- A filesystem in memory, with the usual `/bin`, `/dev`, `/etc`, `/proc`
  and `/tmp`, shared by Linux programs and the Python prompt (`open()` works
  as in Python). The files from the boot volume appear under `/boot`.
- Storage that survives a reboot, in the virtual machine: `/root` and
  `/home` are also written to a data disk (a virtio disk driver, and a
  checksummed log of changes that is replayed at boot and rewrites itself
  when it has grown long). A log cut short by a power failure loses only
  what had not been written yet.
- Two small games: **Ember** (in C) and **Rain** (in Python).

Known gaps:

- The kernel's own shell (Python) and drivers still run in kernel mode, and
  drivers poll instead of using interrupts. The one interrupt in use is the
  timer that shares the CPU among Linux programs.
- Linux compatibility is still partial. Only one CPU core is used, so
  threads take turns rather than run in parallel. There is no IPv6, local
  sockets carry streams only, and descriptors cannot be passed over one.
  There are no pseudo-terminals, so programs that give another program a
  terminal of its own (`script`, `tmux`, `ssh` servers) do not work.
  File locks are granted without being enforced, changes made through a
  shared mapping of a file are not written back to it, `/proc` says
  nothing of a process's threads, open files or memory map but its own,
  watching files for changes (inotify) never reports any, and a bad
  pointer passed to a system call ends the program instead of returning
  an error. When the program a console started exits, any others it left
  behind are ended too. There is one processor core in use, shared in turn
  by the Linux programs and the built-in Python, so a busy program on one
  console slows a game on another.
- There are four consoles, each with a fixed purpose. Text is not wrapped
  afresh when its size changes: lines keep the breaks they had. The
  keyboard layout is US English and cannot be changed yet.
- No sound. Storage works only on the virtual machine's disk: there is no
  NVMe or USB storage driver yet, so on real hardware nothing would be
  saved. Only `/root` and `/home` are kept, and everything in them is also
  held in memory.
- The only network card supported is the emulated one. There is no driver yet
  for the Realtek and Wi-Fi hardware on the target board, so on real hardware
  there would be no network.
- The Claude client has been run against the live API only as far as its
  authentication check (no API key was at hand while writing it); its handling
  of replies is tested against canned responses. Replies arrive whole, not
  streamed.
- High-speed and USB 3 hubs are written from the specifications but untested,
  because QEMU only emulates a full-speed hub.
- The console has been seen at 1280 by 800, 1920 by 1080 and 2560 by 1440.
  On a 4K screen it would draw a 12 by 24 font at double size, which has
  not been tried: QEMU's display would not go that high here.

## Building and running

On Ubuntu or Debian:

```
sudo apt install build-essential python3 qemu-system-x86 ovmf curl ca-certificates file
make run
```

`make run` builds the kernel, downloads pinned releases of Limine,
MicroPython, lwIP, Mbed TLS and the Terminus and GNU Unifont fonts (each checked
against a SHA-256), packs
everything into a disk image and boots it in QEMU with a USB keyboard, a
network card and 2 GB of memory. It needs KVM. The firmware paths in the `Makefile`
(`OVMF_CODE`, `OVMF_VARS`) are the Debian ones; override them elsewhere.

The first run also makes `local/data.img`, an (initially empty) 8 GB data
disk on which `/root` and `/home` are kept between runs. It is a sparse
file, taking only the room that has been written to; delete it to start
afresh. Changes reach it within a second, or at once when a program asks
(`sync`, `fsync`).

The terminal `make run` was started from is a second way in, over the
virtual machine's serial port: it shows what the console on the screen
shows, and what is typed or pasted there reaches that console as typing. That is the way to copy
a link out of the machine or paste text into it. (Ctrl-C in that terminal
stops QEMU.)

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

The machine comes up on the start screen. The arrow keys and Enter open
what is listed there, and these keys work everywhere:

| Keys | Console |
|---|---|
| Alt+F1 | The start screen |
| Alt+F2 | Claude Code (if it was built in, see below) |
| Alt+F3 | A Linux shell: bash, with git and the usual tools |
| Alt+F4 | The Python prompt built into the kernel, where the kernel's own messages also appear |
| Shift+PageUp, Shift+PageDown | Look back through what has scrolled off the console, and forward again; typing returns to the present |

A console's program is started the first time the console is shown, keeps
running while another is on the screen, and is started afresh the next time
if it has ended; leaving one (`exit` in the shell, say) returns to the
start screen. While a game has the whole screen the keys do nothing.

The start screen is [`apps/home.py`](apps/home.py), run by CPython. Copy it
to `/root/.config/conjure/home.py` and that copy is run instead, so it can
be changed from inside (by you or by Claude Code) and the change is kept. A
copy that fails as soon as it starts is set aside for the built-in one. Two
files connect it to the kernel. `/proc/conjure` says what there is to know
(consoles, network, storage, memory, the sizes text can be, the time zone),
and lines written to `/dev/conjure` ask for things:

| Request | What it does |
|---|---|
| `switch 3` | Show a console, 1 to 4 |
| `python conjure.ember()` | Type a line at the Python prompt, and show that console |
| `text-size 12x24` | Draw text with characters that size in pixels (one of the sizes `/proc/conjure` lists), or `text-size auto` for about 160 columns |
| `time-zone Europe/Lisbon` | Set the time zone programs see |
| `utc-offset 60` | Minutes the clock in the status line is ahead of UTC; the start screen keeps this in step with the time zone |

They work from the shell too: `echo text-size 10x20 > /dev/conjure`.
Requests in `/root/.config/conjure/settings`, one to a line, are carried
out each time the machine starts. That file is all the Settings page
writes. Settings is the last entry on the start screen (or press `s`
there): Display has the text sizes this screen can show, Clock a list of
time zones to search by typing, Start-up the console to begin on, and
Network, Storage and About say how things stand.

![The Settings page](docs/settings.png)

The time zone starts out as the build machine's;
`make run TIME_ZONE=Europe/Lisbon` builds an image with another.

At the `>>>` prompt on the fourth console:

```python
>>> help()                 # what there is to do
>>> conjure.scripts()      # Python scripts on the boot volume
['claude', 'https', 'rain']
>>> conjure.run('rain')    # run one; Esc leaves the game
>>> conjure.ember()        # the built-in game, written in C
>>> conjure.run('claude')  # chat with Claude (needs an API key, see below)
>>> conjure.exec('ls', '-l', '/')   # run a Linux program; returns its exit status
>>> conjure.exec('sh')              # a Linux shell on this console; "exit" comes back here
>>> conjure.console(1)              # show another console
>>> open('/root/note', 'w').write('hi')  # files, as in Python
```

Ctrl-C stops a running script and Ctrl-D resets the interpreter.

### Claude

The client needs an [Anthropic API key](https://platform.claude.com/). Give it
to the build in either of two ways, then run `make run`:

```
export ANTHROPIC_API_KEY=...          # in the shell that runs make
# or
mkdir -p local && echo ... > local/anthropic-api-key.txt
```

`local/` is ignored by git. The key is copied in plain text into
`build/esp` and into the disk image, so treat a USB stick made from that
image like the key itself.

In the chat, `/run` runs the most recent program Claude wrote, `/save NAME`
keeps it as `/home/NAME.py`, `/new` starts a fresh conversation and `/quit`
leaves. If a program fails, the error
is passed along with your next message, so "fix it" is enough. The model
(`claude-opus-5-5`) and how hard it thinks are constants at the top of
[`claude.py`](python/scripts/claude.py).

### Linux programs

The shell on the third console is the place for these. The commands there
are the build machine's own, copied into the root filesystem image with the
libraries they need: `HOST_TOOLS` in the [Makefile](Makefile) lists the
names looked for, and `make run HOST_TOOLS=` leaves them out, for a
smaller image in which busybox does what it can. `/bin` is another name
for `/usr/bin`.

Two tests ride along in the image:

```
bash /usr/share/conjure/tests/tools.sh          # the commands, one line each
node /usr/share/conjure/tests/shelltool.js      # bash driven as a coding agent drives it (needs Node, below)
```

`echo trace on > /dev/conjure` logs every system call programs make to the
serial port, with the paths they name; `trace off` stops it.

From the Python prompt, `conjure.exec(name, *arguments)` runs a Linux
program with that console as its terminal, and returns its exit status once
it (and anything it started) has finished. The name is a path, or a command
to look for in `/usr/bin`. Ctrl-C interrupts whatever is running in the
foreground.

```python
>>> conjure.exec('hello', 'ask')
>>> conjure.exec('ls', '-l', '/bin')
>>> conjure.exec('sh', '-c', 'ls /bin | sort | head -3')
>>> conjure.exec('bash')
```

The last of these is an interactive shell:

```
bash-5.3# cd /tmp
bash-5.3# seq 1 100 | awk '{ s += $1 } END { print s }'
5050
bash-5.3# nano notes.txt
bash-5.3# sleep 30 &
[1] 7
bash-5.3# jobs
[1]+  Running                    sleep 30 &
bash-5.3# exit
```

The programs in [`user/`](user) are built by the host's compiler as ordinary
Linux executables and are not modified for ConjureOS. If the build machine has
a statically linked `busybox`, that is copied onto the boot volume as well,
and its commands (`ls`, `cat`, `sh`, ...) are available by name.

Dynamically linked programs come from the root filesystem image, which
[`tools/mkroot.py`](tools/mkroot.py) builds out of files on the build
machine: each program, the shared libraries `ldd` says it needs, and
anything else it is told to include, at the same paths they have there. By
default that is the C library and, where installed, `bash`, `less` and
Python with its standard library:

```python
>>> conjure.exec('python3')                      # CPython's own prompt
>>> conjure.exec('python3', '-c', 'print(2**100)')
```

To add other programs, name them when building; `ROOT_TREES` adds whole
directories and `ROOT_MAPS` puts a file in under another name
(`ROOT_MAPS=/some/where/tool=/usr/bin/tool`). Node.js as packaged by Debian and Ubuntu, for example, keeps
part of itself under `/usr/share/nodejs`:

```
make run ROOT_PROGRAMS="/usr/bin/file /usr/bin/xxd"
make run ROOT_PROGRAMS=/usr/bin/node ROOT_TREES=/usr/share/nodejs
```

```python
>>> conjure.exec('node', '-e', 'fetch("https://example.org").then(r => console.log(r.status))')
```

Claude Code has a switch of its own, which adds the copy installed on the
build machine as `/usr/bin/claude` and gives the virtual machine 6 GB of
memory (`CLAUDE_CODE=/path/to/claude` names a different copy):

```
make run CLAUDE_CODE=1
```

It is then the first entry on the start screen, and Alt+F2 from anywhere.

Only the program is copied; settings and sign-in from the build machine
are not. What Claude Code saves under `/root` stays on the data disk. Its
sign-in shows a link to open in a browser and asks for a code in return;
the terminal `make run` was started from is where to copy the one and
paste the other.

The image is loaded into memory whole at boot, so it counts against the
machine's memory.
A system call that is not implemented yet is reported on the console the first
time a program uses it, and `conjure.trace(True)` logs every system call
programs make to the serial port.

### Writing a game in Python

Put a `.py` file in `python/scripts/`, run `make run` again, and start it
with `conjure.run('name')`. Or write one from inside: save it with `open()`
(or `/save` in the Claude chat) and run it by path, as in
`conjure.run('/home/game')`; such files last until power-off. [`rain.py`](python/scripts/rain.py) is a complete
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
| `files()`, `read(name)` | List the files from the boot volume; read a file as bytes |
| `columns()` | Width of the text console in characters |
| `listdir(path)`, `mkdir(path)`, `remove(path)` | Directories and deleting; `open()` is Python's own |
| `exec(name, *args)` | Run a Linux program on this console and wait for it; returns its exit status |
| `trace(on)` | Log the system calls Linux programs make to the serial port |
| `console(n)` | Show console `n`, 1 to 4 |

For the network, [`https.py`](python/scripts/https.py) is a small HTTPS client
(`https.request(method, host, path, headers, body)`), and `socket` and `tls`
are there for anything lower-level.

## Layout

| Path | What is in it |
|---|---|
| `kernel/src/` | Boot, log, memory, PCI, timing, clock, input, console, graphics |
| `kernel/src/usb/` | xHCI controller, hub and keyboard drivers |
| `kernel/src/net/` | Network card driver |
| `kernel/src/block/` | Disks: the block-device interface and the virtio disk driver |
| `kernel/src/arch/` | Segments, the timer interrupt, and the entry to and exit from user mode |
| `kernel/src/linux/` | Linux compatibility: processes, threads and the scheduler, the program loader, system calls, signals, futexes, the terminals and the consoles they belong to, the filesystem and what of it is kept on disk, event queues and sockets |
| `kernel/src/game/` | Ember |
| `user/` | Linux test programs |
| `tests/` | Tests run inside ConjureOS: the everyday commands, and a shell driven as Claude Code drives one |
| `apps/` | Programs of the system's own, run by CPython: the start screen |
| `python/` | The MicroPython port: configuration, glue for the console, network and TLS, the `conjure` module, and the kernel's TCP and UDP endpoints (`ksock.c`, built with the network stack) |
| `python/scripts/` | Python scripts that end up on the boot volume |
| `libc/` | The small C library ported code is built against |
| `tools/mkimage.py` | Packs the boot files into a FAT32 disk image |
| `tools/mkroot.py` | Packs programs and libraries from the build machine into the root filesystem image |
| `tools/mkfont.py` | Builds the console's font file from Terminus and GNU Unifont |
| `tools/mkdata.py` | Makes an empty data disk |
| `third_party/limine/` | The Limine boot protocol header |

## Roadmap

The main line of work is Linux compatibility, towards running Claude Code on
ConjureOS itself:

1. ~~Static Linux programs, one at a time.~~ Done.
2. ~~Files: a filesystem in memory, the file system calls, and the usual
   `/dev` and `/proc` entries programs expect.~~ Done.
3. ~~Processes: a timer interrupt and a scheduler, `fork`, `exec` and `wait`,
   pipes and signals. The milestone is an interactive shell.~~ Done.
4. ~~Dynamic linking, threads, event polling and sockets. The milestones are
   Python, then Node or Bun.~~ Done: CPython and Node.js run.
5. ~~A fuller terminal (colour, cursor movement, a Unicode font) and storage
   that survives a reboot.~~ Done, with storage so far only on the virtual
   machine's disk.
6. Claude Code. It signs in and holds a conversation; next is getting all
   of its tools working, starting with the shell.
7. ~~The interface: consoles side by side, a status line, a start screen
   with settings, and scrolling back through what a console has shown.~~
   Done.

Alongside it:

- First boot on real hardware, and network and storage drivers for the
  real board.
- A native driver for a modern Radeon card: a long shot, and a long way off.

## Licence

MIT; see [LICENSE](LICENSE).

Third-party pieces: `third_party/limine/limine.h` is from the Limine
protocol project (0BSD). The following are downloaded at build time and are
not part of this repository: the Limine bootloader (BSD-2-Clause), MicroPython
(MIT, including a maths library derived from musl), lwIP (BSD-3-Clause),
Mbed TLS (Apache-2.0 or GPL-2.0-or-later), the Terminus font (SIL Open Font
License 1.1) and GNU Unifont (GPL-2.0-or-later with the font embedding
exception, or the SIL Open Font License 1.1). The list of certificate authorities
is copied from the build machine, as are busybox and the programs and
libraries in the root filesystem image. The console font is the 8x16 "Fixed" font
from X11, which is in the public domain.
