#!/usr/bin/env python3
"""The ConjureOS start screen.

It runs on the first console and is the first thing shown: a short list of
things to open, and a panel about the machine. It is an ordinary program.
The kernel runs /root/.config/conjure/home.py instead of this file if there
is one, so a copy put there can be changed freely and is kept across
restarts.

Two files connect it to the kernel:

  /proc/conjure   what there is to know: consoles, network, storage, memory
  /dev/conjure    requests, one to a line: "switch 2", "python conjure.ember()"
"""
import os, select, sys, termios, time, tty

ESC = "\x1b"
ORANGE, BLUE, GREEN, CYAN, MAGENTA = (215, 119, 87), (97, 175, 239), (152, 195, 121), (86, 182, 194), (198, 120, 221)
WHITE, TEXT, SOFT, GREY, FAINT = (255, 255, 255), (208, 208, 208), (154, 160, 171), (92, 99, 112), (60, 66, 78)
BAR = (35, 39, 51)


def fg(color):
    return "%s[38;2;%d;%d;%dm" % ((ESC,) + color)


def bg(color):
    return "%s[48;2;%d;%d;%dm" % ((ESC,) + color)


RESET, BOLD = ESC + "[0m", ESC + "[1m"


def at(row, col):
    return "%s[%d;%dH" % (ESC, row + 1, col + 1)


def ask(request):
    """Sends a request to the kernel."""
    try:
        with open("/dev/conjure", "w") as f:
            f.write(request + "\n")
    except OSError:
        pass


def machine():
    """What /proc/conjure says, as a dictionary of lists of words."""
    facts = {}
    try:
        with open("/proc/conjure") as f:
            for line in f:
                key, _, value = line.partition(":")
                facts[key.strip()] = value.split()
    except OSError:
        pass
    return facts


def size(kib):
    kib = float(kib)
    for unit in ("KiB", "MiB", "GiB"):
        if kib < 1024 or unit == "GiB":
            return ("%.0f %s" if kib >= 10 or unit == "KiB" else "%.1f %s") % (kib, unit)
        kib /= 1024


def entries(facts):
    """The list on the left: (name, description, key hint, request)."""
    rows = []
    if facts.get("claude") == ["installed"]:
        rows.append(("Claude Code", "Claude, on this machine, with your files", "Alt+F2", "switch 2"))
    rows += [
        ("Shell", "bash, git and the usual tools", "Alt+F3", "switch 3"),
        ("Python", "the built-in prompt: draw, read keys, write a game", "Alt+F4", "switch 4"),
        ("Ember", "a game, written in C", "", "python conjure.ember(); conjure.console(1)"),
        ("Rain", "a game in fifty lines of Python", "", "python conjure.run('rain'); conjure.console(1)"),
    ]
    return rows


def meter(part, width, color):
    full = min(width, max(1, round(width * part))) if part > 0 else 0
    return fg(color) + "█" * full + fg(FAINT) + "█" * (width - full)


def draw(selected, facts):
    cols, rows = os.get_terminal_size()
    out = [ESC + "[H" + RESET + ESC + "[2J"]
    put = lambda row, col, text: out.append(at(row, col) + text + RESET)

    now = time.localtime()
    put(1, 4, BOLD + fg(WHITE) + "ConjureOS")
    stamp = time.strftime("%a %-d %b  %H:%M", now)
    put(1, cols - 4 - len(stamp), fg(SOFT) + stamp)
    put(2, 4, fg(FAINT) + "─" * (cols - 8))

    items = entries(facts)
    put(5, 8, fg(GREY) + "START")
    width = min(82, cols - 12)
    for i, (name, about, key, _) in enumerate(items):
        row, on = 7 + i, i == selected
        line = (bg(BAR) if on else "") + " " * width
        put(row, 6, line)
        put(row, 8, (bg(BAR) + BOLD + fg(ORANGE) + "❯ " + fg(WHITE) + name) if on else ("  " + fg(TEXT) + name))
        put(row, 28, (bg(BAR) if on else "") + fg(SOFT if on else GREY) + about[:width - 26 - len(key)])
        if key:
            put(row, 6 + width - 2 - len(key), (bg(BAR) if on else "") + fg(GREY) + key)

    # The panel about the machine, to the right if there is room for it.
    if cols >= 150:
        left, top, wide = 96, 5, min(58, cols - 100)
        lines = []
        address = facts.get("address")
        lines.append(("Network", (fg(GREEN) + "● " + fg(TEXT) + address[0]) if address else (fg(GREY) + "○ " + fg(SOFT) + "not connected"), None))
        storage = facts.get("storage")
        if storage:
            used, total = float(storage[0]), float(storage[1])
            lines.append(("Storage", fg(TEXT) + "%s of %s" % (size(used), size(total)) + fg(GREY) + "  /root, /home", (used / total, BLUE)))
        else:
            lines.append(("Storage", fg(SOFT) + "no data disk: nothing is kept", None))
        memory = facts.get("memory")
        if memory:
            used, total = float(memory[0]), float(memory[1])
            lines.append(("Memory", fg(TEXT) + "%s of %s" % (size(used), size(total)), (used / total, CYAN)))
        height = 2 + sum(3 if bar else 2 for _, _, bar in lines)
        put(top, left, fg(GREY) + "╭─ " + fg(SOFT) + "this machine" + fg(GREY) + " " + "─" * (wide - 17) + "╮")
        for r in range(1, height):
            put(top + r, left, fg(GREY) + "│")
            put(top + r, left + wide - 1, fg(GREY) + "│")
        put(top + height, left, fg(GREY) + "╰" + "─" * (wide - 2) + "╯")
        row = top + 2
        for label, value, bar in lines:
            put(row, left + 3, fg(SOFT) + label)
            put(row, left + 13, value)
            if bar:
                put(row + 1, left + 13, meter(bar[0], wide - 18, bar[1]))
            row += 3 if bar else 2

    hints = [("↑ ↓", "choose"), ("Enter", "open"), ("Alt+F1 … F4", "switch console")]
    col = 8
    for key, what in hints:
        put(rows - 2, col, fg(TEXT) + key + " " + fg(GREY) + what)
        col += len(key) + len(what) + 5
    sys.stdout.write("".join(out))
    sys.stdout.flush()


def keys(timeout):
    """Yields the keys typed within the time allowed, as names."""
    if not select.select([0], [], [], timeout)[0]:
        return
    data = os.read(0, 64).decode("utf-8", "replace")
    i = 0
    while i < len(data):
        if data[i] == ESC and data[i + 1:i + 2] in ("[", "O"):
            j = i + 2
            while j < len(data) and not ("@" <= data[j] <= "~"):
                j += 1
            yield {"A": "up", "B": "down"}.get(data[j:j + 1], "other")
            i = j + 1
        else:
            yield {"\r": "enter", "\n": "enter", "k": "up", "j": "down"}.get(data[i], data[i])
            i += 1


def main():
    # The clock in the status line is the kernel's; tell it where on the
    # Earth this is, which the C library knows from /etc/localtime.
    ask("utc-offset %d" % (time.localtime().tm_gmtoff // 60))
    settings = termios.tcgetattr(0)
    tty.setraw(0)
    sys.stdout.write(ESC + "[?1049h" + ESC + "[?25l")
    selected = 0
    try:
        while True:
            facts = machine()
            items = entries(facts)
            selected = min(selected, len(items) - 1)
            draw(selected, facts)
            for key in keys(5.0):
                if key == "up":
                    selected = (selected - 1) % len(items)
                elif key == "down":
                    selected = (selected + 1) % len(items)
                elif key == "enter":
                    ask(items[selected][3])
                elif key.isdigit() and 1 <= int(key) <= len(items):
                    selected = int(key) - 1
                    ask(items[selected][3])
    finally:
        sys.stdout.write(ESC + "[?25h" + ESC + "[?1049l" + RESET)
        sys.stdout.flush()
        termios.tcsetattr(0, termios.TCSADRAIN, settings)


if __name__ == "__main__":
    main()
