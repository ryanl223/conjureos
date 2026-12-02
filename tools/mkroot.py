#!/usr/bin/env python3
"""Packs files from the build machine into a root filesystem image.

ConjureOS loads the image into memory at boot and its contents appear at the
same paths they have here: /usr/bin/python3, /usr/lib/x86_64-linux-gnu/libc.so.6
and so on. It is how dynamically linked Linux programs and the shared
libraries they need get onto the system.

    mkroot.py OUT [--program PATH]... [--tree DIR]... [--file PATH]...
                  [--map SRC=DST]... [--exclude GLOB]... [--text DST=TEXT]...

  --program  an executable, plus every shared library it needs (found with ldd)
  --tree     a directory and everything under it; libraries needed by any
             shared objects inside come along too
  --file     a single file; skipped if it does not exist
  --map      a file from SRC, placed at DST in the image (with its libraries)
  --exclude  skip anything under --tree whose path matches (fnmatch)
  --text     add a small file holding the text given, and a newline

Symbolic links are kept as links, including those in the directories leading
to a file, so the layout matches the build machine's.

The format, all little-endian: "CONJROOT", u32 version (1), u32 entry count,
then one 32-byte entry per file: u32 mode, u32 offset of its path, u64 offset
of its contents, u64 size, u64 modification time. The paths (NUL-terminated)
follow, then the contents, each starting on a 4096-byte boundary. A
directory has no contents; a symbolic link's contents are its target.
"""
import argparse, fnmatch, os, stat, struct, subprocess, sys

PAGE = 4096


class Image:
    def __init__(self, excludes):
        self.entries = {}  # image path -> (mode, source path or bytes, size, mtime)
        self.excludes = excludes
        self.same_file = {}  # (device, inode) of files with several names: the name they are read by
        self.ldd_done = set()

    def add_dirs(self, path):
        parts = path.strip("/").split("/")[:-1]
        for i in range(1, len(parts) + 1):
            self.entries.setdefault("/" + "/".join(parts[:i]), (stat.S_IFDIR | 0o755, b"", 0, 0))

    def add(self, src, dst=None, deps=True):
        """Adds the file at src, keeping any symbolic links on the way to it."""
        src = os.path.abspath(src)
        dst = dst or src
        if dst == src:
            # Record links among the leading directories, then carry on from
            # where they point.
            parts = src.strip("/").split("/")
            for i in range(1, len(parts)):
                prefix = "/" + "/".join(parts[:i])
                if os.path.islink(prefix):
                    self.add_link(prefix)
                    target = os.path.normpath(os.path.join(os.path.dirname(prefix), os.readlink(prefix)))
                    return self.add(os.path.join(target, *parts[i:]), deps=deps)
        try:
            st = os.lstat(src)
        except OSError:
            return
        if stat.S_ISLNK(st.st_mode):
            self.add_link(src, dst)
            target = os.path.normpath(os.path.join(os.path.dirname(src), os.readlink(src)))
            return self.add(target, deps=deps)
        if stat.S_ISDIR(st.st_mode):
            self.add_dirs(dst + "/x")
            return
        if not stat.S_ISREG(st.st_mode) or dst in self.entries:
            return
        self.add_dirs(dst)
        # One file under several names (a program that is many commands,
        # say) is a file under each of them, but its contents go in once.
        if st.st_nlink > 1:
            src = self.same_file.setdefault((st.st_dev, st.st_ino), src)
        self.entries[dst] = (stat.S_IFREG | (st.st_mode & 0o777), src, st.st_size, int(st.st_mtime))
        if deps:
            self.add_libraries(src)

    def add_text(self, dst, text):
        """Adds a file with the given text as its contents."""
        self.add_dirs(dst)
        self.entries[dst] = (stat.S_IFREG | 0o644, text.encode(), len(text.encode()), 0)

    def add_link(self, src, dst=None):
        dst = dst or src
        if dst in self.entries:
            return
        self.add_dirs(dst)
        target = os.readlink(src).encode()
        self.entries[dst] = (stat.S_IFLNK | 0o777, target, len(target), 0)

    def add_libraries(self, path):
        """Adds the shared libraries an ELF file is linked against."""
        if path in self.ldd_done:
            return
        self.ldd_done.add(path)
        try:
            with open(path, "rb") as f:
                if f.read(4) != b"\x7fELF":
                    return
        except OSError:
            return
        out = subprocess.run(["ldd", path], capture_output=True, text=True).stdout
        for line in out.splitlines():
            words = line.split()
            # "libc.so.6 => /lib/x86_64-linux-gnu/libc.so.6 (0x...)" or "/lib64/ld-linux-x86-64.so.2 (0x...)"
            if "=>" in words and len(words) >= 3 and words[2].startswith("/"):
                self.add(words[2])
            elif words and words[0].startswith("/"):
                self.add(words[0])

    def add_tree(self, top):
        top = os.path.abspath(top)
        for folder, dirs, files in os.walk(top):
            dirs[:] = sorted(d for d in dirs if not self.excluded(os.path.join(folder, d)))
            self.add(folder)
            for name in sorted(files):
                path = os.path.join(folder, name)
                if not self.excluded(path):
                    self.add(path)
            for name in dirs:
                if os.path.islink(os.path.join(folder, name)):
                    self.add_link(os.path.join(folder, name))

    def excluded(self, path):
        return any(fnmatch.fnmatch(path, pattern) for pattern in self.excludes)

    def write(self, out):
        names = sorted(self.entries)  # a directory sorts before what is in it
        header_size = 16 + 32 * len(names)
        name_offsets, blob = [], bytearray()
        for name in names:
            name_offsets.append(header_size + len(blob))
            blob += name.encode() + b"\0"
        position = -(-(header_size + len(blob)) // PAGE) * PAGE
        table, placements, placed = bytearray(), [], {}
        for name, name_offset in zip(names, name_offsets):
            mode, source, size, mtime = self.entries[name]
            shared = isinstance(source, str) and source in placed
            where = placed[source] if shared else position
            table += struct.pack("<IIQQQ", mode, name_offset, where if size else 0, size, mtime)
            if size and not shared:
                placements.append((position, source, size))
                if isinstance(source, str):
                    placed[source] = position
                position += -(-size // PAGE) * PAGE
        with open(out, "wb") as f:
            f.write(b"CONJROOT" + struct.pack("<II", 1, len(names)) + table + blob)
            for offset, source, size in placements:
                f.seek(offset)
                if isinstance(source, bytes):
                    f.write(source)
                else:
                    with open(source, "rb") as data:
                        content = data.read()
                    if len(content) != size:
                        sys.exit("mkroot: %s changed size while being read" % source)
                    f.write(content)
            f.truncate(position)
        return len(names), position


def main():
    parser = argparse.ArgumentParser(description="Pack a ConjureOS root filesystem image.")
    parser.add_argument("out")
    parser.add_argument("--program", action="append", default=[])
    parser.add_argument("--tree", action="append", default=[])
    parser.add_argument("--file", action="append", default=[])
    parser.add_argument("--map", action="append", default=[])
    parser.add_argument("--exclude", action="append", default=[])
    parser.add_argument("--text", action="append", default=[])
    args = parser.parse_args()

    image = Image(args.exclude)
    for path in args.program:
        if not os.path.exists(path):
            sys.exit("mkroot: no such program: " + path)
        image.add(path)
    for path in args.tree:
        if not os.path.isdir(path):
            sys.exit("mkroot: no such directory: " + path)
        image.add_tree(path)
    for path in args.file:
        image.add(path, deps=False)
    for pair in args.map:
        src, _, dst = pair.partition("=")
        if not dst.startswith("/") or not os.path.isfile(src):
            sys.exit("mkroot: --map wants SOURCE=/path/in/image with a file as the source, not: " + pair)
        image.add(src, dst)
    for pair in args.text:
        dst, _, text = pair.partition("=")
        if not dst.startswith("/"):
            sys.exit("mkroot: --text wants /path/in/image=CONTENT, not: " + pair)
        image.add_text(dst, text + "\n")
    count, size = image.write(args.out)
    print("mkroot: %s: %d entries, %.1f MiB" % (args.out, count, size / 2**20))


if __name__ == "__main__":
    main()
