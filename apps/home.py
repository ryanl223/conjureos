#!/usr/bin/env python3
"""The ConjureOS start screen, and its Settings page.

It runs on the first console and is the first thing shown: a short list of
things to open, and a panel about the machine. It is an ordinary program.
The kernel runs /root/.config/conjure/home.py instead of this file if there
is one, so a copy put there can be changed freely and is kept across
restarts.

Three files connect it to the kernel:

  /proc/conjure   what there is to know: consoles, network, storage, memory,
                  the sizes text can be, the time zone
  /dev/conjure    requests, one to a line: "switch 2", "text-size 12x24",
                  "time-zone Europe/Lisbon", "python conjure.ember()"
  /root/.config/conjure/settings
                  requests in the same form, which the kernel carries out at
                  start-up; Settings writes it
"""
import os, select, signal, sys, termios, time, tty

ESC = "\x1b"
ORANGE, BLUE, GREEN, CYAN = (215, 119, 87), (97, 175, 239), (152, 195, 121), (86, 182, 194)
WHITE, TEXT, SOFT, GREY, FAINT = (255, 255, 255), (208, 208, 208), (154, 160, 171), (92, 99, 112), (60, 66, 78)
BAR = (35, 39, 51)
SETTINGS = "/root/.config/conjure/settings"
ZONES = "/usr/share/zoneinfo/"


def fg(color):
    return "%s[38;2;%d;%d;%dm" % ((ESC,) + color)


def bg(color):
    return "%s[48;2;%d;%d;%dm" % ((ESC,) + color)


RESET, BOLD = ESC + "[0m", ESC + "[1m"


def at(row, col):
    return "%s[%d;%dH" % (ESC, row + 1, col + 1)


# A change in the terminal's size arrives as a signal, at any moment. All the
# signal does is put a byte in this pipe, which the wait for a key also
# watches; the screen is drawn again when the wait ends.
WAKE_READ, WAKE_WRITE = os.pipe()


def resized(*_):
    try:
        os.write(WAKE_WRITE, b"!")
    except OSError:
        pass


# ---- the kernel ----

def ask(request):
    """Sends a request to the kernel; false if it would not have it."""
    try:
        with open("/dev/conjure", "w") as f:
            f.write(request + "\n")
        return True
    except OSError:
        return False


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


def load_settings():
    values = {}
    try:
        with open(SETTINGS) as f:
            for line in f:
                key, _, value = line.strip().partition(" ")
                if key and not key.startswith("#"):
                    values[key] = value.strip()
    except OSError:
        pass
    return values


def save_settings(values):
    try:
        os.makedirs(os.path.dirname(SETTINGS), exist_ok=True)
        with open(SETTINGS + ".new", "w") as f:
            f.write("# Requests to /dev/conjure, carried out at start-up. Settings writes this file.\n")
            for key in sorted(values):
                f.write("%s %s\n" % (key, values[key]))
        os.replace(SETTINGS + ".new", SETTINGS)
        return True
    except OSError:
        return False


def zone_names():
    """Every time zone there is a file for, by its usual name."""
    names = {"UTC"}
    for table in ("zone1970.tab", "zone.tab"):
        try:
            with open(ZONES + table) as f:
                for line in f:
                    fields = line.rstrip("\n").split("\t")
                    if not line.startswith("#") and len(fields) >= 3:
                        names.add(fields[2])
        except OSError:
            continue
        break
    return sorted(name for name in names if os.path.isfile(ZONES + name))


def time_in(zone, when):
    """The time of day somewhere, as text, or nothing if that cannot be told."""
    try:
        from datetime import datetime
        from zoneinfo import ZoneInfo
        there = datetime.fromtimestamp(when, ZoneInfo(zone))
        offset = there.utcoffset().total_seconds() / 3600
        return "%s  UTC%+g" % (there.strftime("%H:%M"), offset) if offset else there.strftime("%H:%M") + "  UTC"
    except Exception:
        return ""


def size(kib):
    kib = float(kib)
    for unit in ("KiB", "MiB", "GiB"):
        if kib < 1024 or unit == "GiB":
            return ("%.0f %s" if kib >= 10 or unit == "KiB" else "%.1f %s") % (kib, unit)
        kib /= 1024


def duration(seconds):
    minutes = int(seconds) // 60
    if minutes < 1:
        return "under a minute"
    if minutes < 60:
        return "%d min" % minutes
    return "%d h %d min" % (minutes // 60, minutes % 60) if minutes < 1440 else "%d d %d h" % (minutes // 1440, minutes % 1440 // 60)


def meter(part, width, color):
    full = min(width, max(1, round(width * part))) if part > 0 else 0
    return fg(color) + "█" * full + fg(FAINT) + "█" * (width - full)


# ---- the screen ----

class Screen:
    """Text put at places, gathered up and written in one go."""

    def __init__(self):
        self.cols, self.rows = os.get_terminal_size()
        self.out = [ESC + "[H" + RESET + ESC + "[2J"]

    def put(self, row, col, text):
        if 0 <= row < self.rows:
            self.out.append(at(row, col) + text + RESET)

    def header(self, title):
        stamp = time.strftime("%a %-d %b  %H:%M")
        self.put(1, 4, BOLD + fg(WHITE) + "ConjureOS" + (RESET + fg(GREY) + "  ›  " + fg(TEXT) + title if title else ""))
        self.put(1, self.cols - 4 - len(stamp), fg(SOFT) + stamp)
        self.put(2, 4, fg(FAINT) + "─" * (self.cols - 8))

    def hints(self, hints):
        col = 8
        for key, what in hints:
            if not key:
                continue
            if col + len(key) + len(what) + 1 > self.cols - 4:
                break
            self.put(self.rows - 2, col, fg(TEXT) + key + " " + fg(GREY) + what)
            col += len(key) + len(what) + 5

    def row(self, row, col, width, on, label, detail="", mark="", label_width=20):
        """One line of a list: highlighted when it is the one chosen."""
        back = bg(BAR) if on else ""
        self.put(row, col - 2, back + " " * width)
        self.put(row, col, (back + BOLD + fg(ORANGE) + "❯ " + fg(WHITE) + label) if on else ("  " + fg(TEXT) + label))
        room = width - label_width - 6 - len(mark)
        if detail and room > 0:
            self.put(row, col + label_width, back + fg(SOFT if on else GREY) + detail[:room])
        if mark:
            self.put(row, col - 2 + width - 2 - len(mark), back + fg(GREEN if mark == "✔" else GREY) + mark)

    def show(self):
        sys.stdout.write("".join(self.out))
        sys.stdout.flush()


def keys(timeout):
    """Yields the keys typed within the time allowed, as names or characters."""
    ready = select.select([0, WAKE_READ], [], [], timeout)[0]
    if WAKE_READ in ready:
        os.read(WAKE_READ, 64)
    if 0 not in ready:
        return
    data = os.read(0, 64).decode("utf-8", "replace")
    i = 0
    while i < len(data):
        if data[i] == ESC and data[i + 1:i + 2] in ("[", "O"):
            j = i + 2
            while j < len(data) and not ("@" <= data[j] <= "~"):
                j += 1
            yield {"A": "up", "B": "down", "C": "right", "D": "left"}.get(data[j:j + 1], "other")
            i = j + 1
        else:
            yield {"\r": "enter", "\n": "enter", ESC: "esc", "\x7f": "backspace", "\b": "backspace"}.get(data[i], data[i])
            i += 1


# ---- the start screen ----

def entries(facts):
    """The list on the left: (name, description, key hint, what to do)."""
    rows = []
    if facts.get("claude") == ["installed"]:
        rows.append(("Claude Code", "Claude, on this machine, with your files", "Alt+F2", "switch 2"))
    rows += [
        ("Shell", "bash, git and the usual tools", "Alt+F3", "switch 3"),
        ("Python", "the built-in prompt: draw, read keys, write a game", "Alt+F4", "switch 4"),
        ("Ember", "a game, written in C", "", "python conjure.ember(); conjure.console(1)"),
        ("Rain", "a game in fifty lines of Python", "", "python conjure.run('rain'); conjure.console(1)"),
        ("Settings", "text size, time zone, what shows at start-up", "", "settings"),
    ]
    return rows


def draw_start(home, facts):
    s = Screen()
    s.header("")
    items = entries(facts)
    s.put(5, 8, fg(GREY) + "START")
    width = min(82, s.cols - 12)
    for i, (name, about, key, _) in enumerate(items):
        s.row(7 + i, 8, width, i == home.selected, name, about, key)

    # The panel about the machine, to the right if there is room for it.
    if s.cols >= 150:
        left, top, wide = 96, 5, min(58, s.cols - 100)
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
        s.put(top, left, fg(GREY) + "╭─ " + fg(SOFT) + "this machine" + fg(GREY) + " " + "─" * (wide - 17) + "╮")
        for r in range(1, height):
            s.put(top + r, left, fg(GREY) + "│")
            s.put(top + r, left + wide - 1, fg(GREY) + "│")
        s.put(top + height, left, fg(GREY) + "╰" + "─" * (wide - 2) + "╯")
        row = top + 2
        for label, value, bar in lines:
            s.put(row, left + 3, fg(SOFT) + label)
            s.put(row, left + 13, value)
            if bar:
                s.put(row + 1, left + 13, meter(bar[0], wide - 18, bar[1]))
            row += 3 if bar else 2

    s.hints([("↑ ↓", "choose"), ("Enter", "open"), ("Alt+F1 … F4", "switch console"), ("Shift+PgUp", "look back")])
    s.show()


# ---- settings ----

SECTIONS = ["Display", "Clock", "Start-up", "Network", "Storage", "About"]
CONSOLES = [("Start screen", "1"), ("Claude Code", "2"), ("Shell", "3"), ("Python", "4")]


def options(home, facts):
    """What can be chosen in the section shown: (label, detail, current?, value)."""
    section = SECTIONS[home.section]
    if section == "Display":
        now = (facts.get("text-size") or ["?", "auto"])
        pixels = [int(n) for n in facts.get("resolution", ["0", "0"])]

        def fits(name):
            w, h = (int(n) for n in name.split("x"))
            return "%d columns, %d lines" % ((pixels[0] - 2 * w) // w, (pixels[1] - 2 * w) // h - 1) if pixels[0] else ""

        rows = [("Automatic", "about 160 columns" + (": %s on this screen" % now[0].replace("x", " × ") if now[1] == "auto" else ""),
                 now[1] == "auto", "auto")]
        for name in facts.get("text-sizes", []):
            rows.append((name.replace("x", " × "), fits(name), now[1] != "auto" and name == now[0], name))
        return rows
    if section == "Clock":
        zone = (facts.get("time-zone") or ["UTC"])[0]
        return [("Time zone", zone.replace("_", " ") + "    " + time_in(zone, time.time()), False, "zone")]
    if section == "Start-up":
        start = home.settings.get("switch", "1")
        return [(name, "", number == start, number) for name, number in CONSOLES
                if number != "2" or facts.get("claude") == ["installed"]]
    return []


def facts_of(home, facts):
    """What a section has to say besides its choices: (label, text, meter)."""
    section = SECTIONS[home.section]
    if section == "Network":
        if not facts.get("network-card"):
            return [("Status", "no network card that ConjureOS can drive", None)]
        address = facts.get("address")
        return [("Status", "connected" if address else "not connected", None),
                ("Address", address[0] if address else "none", None),
                ("Gateway", (facts.get("gateway") or ["none"])[0], None),
                ("Name server", (facts.get("dns") or ["none"])[0], None),
                ("Network card", facts["network-card"][0], None)]
    if section == "Storage":
        storage = facts.get("storage")
        if not storage:
            return [("Data disk", "none: nothing is kept when the machine is switched off", None)]
        used, total = float(storage[0]), float(storage[1])
        return [("Data disk", "%s of %s used" % (size(used), size(total)), (used / total, BLUE)),
                ("Kept", "/root and /home; everything else comes fresh from the system image", None)]
    if section == "About":
        memory, pixels, cells = facts.get("memory"), facts.get("resolution"), facts.get("screen")
        rows = [("System", "ConjureOS", None)]
        if facts.get("processor"):
            rows.append(("Processor", " ".join(facts["processor"]), None))
        if memory:
            rows.append(("Memory", "%s of %s in use" % (size(memory[0]), size(memory[1])), (float(memory[0]) / float(memory[1]), CYAN)))
        if pixels and cells:
            rows.append(("Screen", "%s × %s pixels, %s columns by %s lines" % (pixels[0], pixels[1], cells[0], cells[1]), None))
        rows.append(("Python", "%d.%d.%d here; MicroPython on console 4" % sys.version_info[:3], None))
        rows.append(("Claude Code", "installed" if facts.get("claude") == ["installed"] else "not in this system image", None))
        if facts.get("uptime"):
            rows.append(("Running for", duration(int(facts["uptime"][0])), None))
        return rows
    if section == "Display":
        return [("", "The size of a character in pixels. Every console changes at once.", None)]
    if section == "Clock":
        return [("", "The clock in the status line and the time programs see.", None)]
    if section == "Start-up":
        return [("", "The console on the screen once the machine has started.", None)]
    return []


def matches(home):
    wanted = home.filter.lower().replace(" ", "_")
    return [name for name in home.zones if wanted in name.lower()]


def draw_settings(home, facts):
    s = Screen()
    s.header("Settings")
    left, right = 8, 30
    wide = min(s.cols - right - 6, 96)
    for i, name in enumerate(SECTIONS):
        on = i == home.section
        chosen = on and not home.inside
        s.put(5 + i, left - 2, (bg(BAR) if chosen else "") + " " * 18)
        s.put(5 + i, left, (bg(BAR) + BOLD + fg(ORANGE) + "❯ " + fg(WHITE) + name) if chosen else
              ("  " + (BOLD + fg(WHITE) if on else fg(TEXT)) + name))
    for r in range(4, s.rows - 3):
        s.put(r, right - 4, fg(FAINT) + "│")

    row = 5
    if home.picking:
        found = matches(home)
        home.pick = max(0, min(home.pick, len(found) - 1))
        s.put(row, right, fg(SOFT) + "Time zone" + fg(GREY) + "   type to search: " + fg(WHITE) + BOLD + home.filter + RESET + fg(ORANGE) + "▏")
        room = max(3, s.rows - row - 6)
        first = max(0, min(home.pick - room // 2, len(found) - room))
        now, current = time.time(), (facts.get("time-zone") or [""])[0]
        for i, name in enumerate(found[first:first + room]):
            s.row(row + 2 + i, right + 2, wide, first + i == home.pick, name.replace("_", " "), time_in(name, now),
                  "✔" if name == current else "", label_width=36)
        if not found:
            s.put(row + 2, right + 2, fg(GREY) + "No time zone has that in its name.")
        elif len(found) > room:
            s.put(row + 2 + room, right + 2, fg(GREY) + "%d of %d" % (home.pick + 1, len(found)))
        s.hints([("↑ ↓", "choose"), ("Enter", "set"), ("Esc", "cancel")])
    else:
        choices = options(home, facts)
        for i, (label, detail, current, _) in enumerate(choices):
            s.row(row, right + 2, wide, home.inside and i == home.option, label, detail, "✔" if current else "")
            row += 1
        if choices:
            row += 1
        for label, text, bar in facts_of(home, facts):
            if label:
                s.put(row, right + 2, fg(SOFT) + label)
                s.put(row, right + 18, fg(TEXT) + text[:max(0, s.cols - right - 22)])
            else:
                s.put(row, right + 2, fg(GREY) + text[:max(0, s.cols - right - 6)])
            if bar:
                s.put(row + 1, right + 18, meter(bar[0], min(40, s.cols - right - 24), bar[1]))
            row += 3 if bar else 2 if label else 1
        if home.note:
            s.put(row + 1, right + 2, fg(GREEN if home.note_good else ORANGE) + home.note)
        if home.inside:
            s.hints([("↑ ↓", "choose"), ("Enter", "set"), ("Esc", "back")])
        else:
            s.hints([("↑ ↓", "choose"), ("Enter", "change") if choices else ("", ""), ("Esc", "back to start")])
    s.show()


class Home:
    def __init__(self):
        self.page = "start"
        self.selected = 0                 # on the start screen
        self.section, self.inside, self.option = 0, False, 0
        self.picking, self.filter, self.pick, self.zones = False, "", 0, []
        self.note, self.note_good = "", True
        self.settings = load_settings()

    def keep(self, key, value, default, facts):
        """Records a setting for the next start-up, and says how that went."""
        if value == default:
            self.settings.pop(key, None)
        else:
            self.settings[key] = value
        if not facts.get("storage"):
            self.note, self.note_good = "Set for now. There is no data disk to keep it on.", False
        elif save_settings(self.settings):
            self.note, self.note_good = "Saved.", True
        else:
            self.note, self.note_good = "Set for now, but it could not be saved.", False

    def clock(self):
        """Tells the kernel how far local time is from UTC, for its clock."""
        time.tzset()
        ask("utc-offset %d" % (time.localtime().tm_gmtoff // 60))

    def start_key(self, key, facts):
        items = entries(facts)
        if key in ("up", "k"):
            self.selected = (self.selected - 1) % len(items)
        elif key in ("down", "j"):
            self.selected = (self.selected + 1) % len(items)
        elif key == "s" or (key == "enter" and items[self.selected][3] == "settings"):
            self.page, self.inside, self.note = "settings", False, ""
        elif key == "enter":
            ask(items[self.selected][3])

    def settings_key(self, key, facts):
        if self.picking:
            found = matches(self)
            if key == "esc":
                self.picking = False
            elif key == "up":
                self.pick -= 1
            elif key == "down":
                self.pick += 1
            elif key == "backspace":
                self.filter, self.pick = self.filter[:-1], 0
            elif key == "enter" and found:
                zone = found[max(0, min(self.pick, len(found) - 1))]
                self.picking = False
                if ask("time-zone " + zone):
                    self.clock()
                    self.keep("time-zone", zone, None, facts)
                else:
                    self.note, self.note_good = "The kernel would not take that time zone.", False
            elif len(key) == 1 and (key.isalnum() or key in " /_-+") and len(self.filter) < 30:
                self.filter, self.pick = self.filter + key, 0
            return
        choices = options(self, facts)
        if not self.inside:
            if key in ("up", "k"):
                self.section, self.note = (self.section - 1) % len(SECTIONS), ""
            elif key in ("down", "j"):
                self.section, self.note = (self.section + 1) % len(SECTIONS), ""
            elif key in ("enter", "right", "l") and choices:
                current = [i for i, choice in enumerate(choices) if choice[2]]
                self.inside, self.option = True, current[0] if current else 0
            elif key in ("esc", "left", "h", "q"):
                self.page = "start"
            return
        if key in ("up", "k"):
            self.option = (self.option - 1) % len(choices)
        elif key in ("down", "j"):
            self.option = (self.option + 1) % len(choices)
        elif key in ("esc", "left", "h"):
            self.inside = False
        elif key == "enter":
            value, section = choices[self.option][3], SECTIONS[self.section]
            if section == "Display":
                if ask("text-size " + value):
                    self.keep("text-size", value, "auto", facts)
                else:
                    self.note, self.note_good = "This screen cannot show text at that size.", False
            elif section == "Clock":
                self.zones = self.zones or zone_names()
                if self.zones:
                    current = (facts.get("time-zone") or [""])[0]
                    self.picking, self.filter = True, ""
                    self.pick = self.zones.index(current) if current in self.zones else 0
                else:
                    self.note, self.note_good = "This system image has no time zones in it.", False
            elif section == "Start-up":
                self.keep("switch", value, "1", facts)

    def run(self):
        while True:
            facts = machine()
            self.clock()
            if self.page == "start":
                self.selected = min(self.selected, len(entries(facts)) - 1)
                draw_start(self, facts)
            else:
                draw_settings(self, facts)
            for key in keys(5.0):
                (self.start_key if self.page == "start" else self.settings_key)(key, facts)


def main():
    settings = termios.tcgetattr(0)
    tty.setraw(0)
    sys.stdout.write(ESC + "[?1049h" + ESC + "[?25l")
    signal.signal(signal.SIGWINCH, resized)
    try:
        Home().run()
    finally:
        signal.signal(signal.SIGWINCH, signal.SIG_DFL)
        sys.stdout.write(ESC + "[?25h" + ESC + "[?1049l" + RESET)
        sys.stdout.flush()
        termios.tcsetattr(0, termios.TCSADRAIN, settings)


if __name__ == "__main__":
    main()
