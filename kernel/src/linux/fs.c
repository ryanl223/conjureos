#include "linux/fs.h"
#include "console.h"
#include "cpu.h"
#include "fbcon.h"
#include "heap.h"
#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "mm.h"

#define USER_TOP 0x0000800000000000ULL
#define PATH_MAX 4096
#define MAX_FDS  256
#define AT_FDCWD (-100)

#define O_ACCMODE   3
#define O_CREAT     0x40
#define O_EXCL      0x80
#define O_TRUNC     0x200
#define O_APPEND    0x400
#define O_NONBLOCK  0x800
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000

#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EMPTY_PATH       0x1000

// An open file. Descriptors made by dup share one of these, and so share
// its position.
typedef struct {
    inode_t *inode;
    uint64_t pos;
    int flags;
    int refs;
} open_file_t;

static open_file_t *fds[MAX_FDS];
static bool close_on_exec[MAX_FDS];
static inode_t *cwd;
static uint32_t umask_bits = 022;
static char path_a[PATH_MAX], path_b[PATH_MAX];  // scratch; the kernel runs one call at a time

// ---- user memory ----

static bool user_ok(uint64_t ptr, uint64_t len) {
    return ptr && ptr < USER_TOP && len <= USER_TOP - ptr;
}

static int user_path(uint64_t ptr, char *buf) {
    if (!ptr || ptr >= USER_TOP) return -EFAULT;
    for (uint64_t i = 0; i < PATH_MAX; i++) {
        if (ptr + i >= USER_TOP) return -EFAULT;
        if (!(buf[i] = ((const char *)ptr)[i])) return 0;
    }
    return -ENAMETOOLONG;
}

// ---- the terminal ----

static char line[512];  // input typed but not yet read by the program
static unsigned line_len, line_pos;

static int64_t tty_write(const char *buf, uint64_t len) {
    for (uint64_t i = 0; i < len; i++) kputc(buf[i]);
    return (int64_t)len;
}

// Line-at-a-time input with echo, as a terminal in its default mode gives:
// Backspace edits, Enter delivers the line, Ctrl-D ends the input, Ctrl-C
// ends the program.
static int64_t tty_read(char *buf, uint64_t len) {
    if (line_pos == line_len) {
        line_len = line_pos = 0;
        for (;;) {
            int c = console_getc();
            if (c == 27) {  // an arrow key or similar: skip the whole sequence
                if (console_getc() == '[')
                    do c = console_getc(); while (c < 0x40 || c > 0x7e);
                continue;
            }
            if (c == 3) {
                kprintf("^C\n");
                linux_exit(128 + 2);
            }
            if (c == 4) {
                if (!line_len) return 0;
                break;
            }
            if (c == 127 || c == 8) {
                if (line_len) {
                    line_len--;
                    kprintf("\b \b");
                }
                continue;
            }
            if (c == '\r') c = '\n';
            if (c != '\n' && c != '\t' && (c < 32 || c > 126)) continue;
            if (line_len == sizeof line - 1 && c != '\n') continue;
            line[line_len++] = (char)c;
            kputc((char)c);
            if (c == '\n') break;
        }
    }
    uint64_t n = line_len - line_pos;
    if (n > len) n = len;
    memcpy(buf, line + line_pos, n);
    line_pos += n;
    return (int64_t)n;
}

static int64_t tty_ioctl(uint64_t request, uint64_t arg) {
    switch (request) {
    case 0x5401: {  // TCGETS: the default cooked mode
        if (!user_ok(arg, 36)) return -EFAULT;
        struct { uint32_t iflag, oflag, cflag, lflag; uint8_t line, cc[19]; } t = {
            .iflag = 0x100, .oflag = 0x5, .cflag = 0xbf, .lflag = 0x803b,
            .cc = {3, 28, 127, 21, 4, 0, 1},  // interrupt, quit, erase, kill, end of file, time, min
        };
        memcpy((void *)arg, &t, 36);
        return 0;
    }
    case 0x5402: case 0x5403: case 0x5404:  // TCSETS and friends: accepted, not acted on yet
        return 0;
    case 0x5413: {  // TIOCGWINSZ
        if (!user_ok(arg, 8)) return -EFAULT;
        uint16_t size[4] = {(uint16_t)fbcon_rows(), (uint16_t)fbcon_columns(), 0, 0};
        memcpy((void *)arg, size, sizeof size);
        return 0;
    }
    case 0x540f:  // TIOCGPGRP: this process is the terminal's foreground group
        if (!user_ok(arg, 4)) return -EFAULT;
        *(int *)arg = 1;
        return 0;
    case 0x5410:  // TIOCSPGRP
        return 0;
    }
    return -ENOTTY;
}

// ---- descriptors ----

static open_file_t *file_of(uint64_t fd) {
    return fd < MAX_FDS ? fds[fd] : NULL;
}

static int64_t install(open_file_t *f, uint64_t lowest, bool cloexec) {
    for (uint64_t fd = lowest; fd < MAX_FDS; fd++) {
        if (fds[fd]) continue;
        fds[fd] = f;
        close_on_exec[fd] = cloexec;
        f->refs++;
        return (int64_t)fd;
    }
    return -EMFILE;
}

static void drop(open_file_t *f) {
    if (--f->refs) return;
    vfs_release(f->inode);
    kfree(f);
}

static int64_t open_inode(inode_t *inode, int flags, uint64_t lowest) {
    open_file_t *f = kzalloc(sizeof *f);
    f->inode = inode;
    f->flags = flags & ~(O_CREAT | O_EXCL | O_TRUNC | O_CLOEXEC);
    vfs_hold(inode);
    int64_t fd = install(f, lowest, flags & O_CLOEXEC);
    if (fd < 0) {
        f->refs = 1;
        drop(f);
    }
    return fd;
}

void fs_process_start(void) {
    line_len = line_pos = 0;
    umask_bits = 022;
    cwd = vfs_root();
    vfs_hold(cwd);
    inode_t *tty;
    if (vfs_lookup(cwd, "/dev/tty", true, &tty) == 0)
        for (int i = 0; i < 3; i++) open_inode(tty, 2, (uint64_t)i);
}

void fs_process_end(void) {
    for (int fd = 0; fd < MAX_FDS; fd++)
        if (fds[fd]) {
            drop(fds[fd]);
            fds[fd] = NULL;
        }
    vfs_release(cwd);
    cwd = NULL;
}

// Where a relative path given with this directory descriptor starts.
static int base_dir(int64_t dirfd, const char *path, inode_t **out) {
    if (path[0] == '/' || dirfd == AT_FDCWD) {
        *out = cwd;
        return 0;
    }
    open_file_t *f = dirfd >= 0 ? file_of((uint64_t)dirfd) : NULL;
    if (!f) return -EBADF;
    if (!inode_is(f->inode, S_IFDIR)) return -ENOTDIR;
    *out = f->inode;
    return 0;
}

// Copies a path in from the program and looks it up.
static int resolve(int64_t dirfd, uint64_t path, bool follow, inode_t **out) {
    inode_t *base;
    int err = user_path(path, path_a);
    if (!err) err = base_dir(dirfd, path_a, &base);
    return err ? err : vfs_lookup(base, path_a, follow, out);
}

static int resolve_parent(int64_t dirfd, uint64_t path, char *buf, inode_t **dir, char *name) {
    inode_t *base;
    int err = user_path(path, buf);
    if (!err) err = base_dir(dirfd, buf, &base);
    return err ? err : vfs_lookup_parent(base, buf, dir, name);
}

// ---- opening, reading, writing ----

int64_t fs_open(int64_t dirfd, uint64_t path, int flags, uint32_t mode) {
    inode_t *inode;
    int err = resolve(dirfd, path, !(flags & O_NOFOLLOW), &inode);
    if (err == -ENOENT && (flags & O_CREAT)) {
        inode_t *dir;
        char name[256];
        err = resolve_parent(dirfd, path, path_a, &dir, name);
        if (!err) err = vfs_create(dir, name, S_IFREG | (mode & 0777 & ~umask_bits), &inode);
    } else if (!err && (flags & O_CREAT) && (flags & O_EXCL)) {
        err = -EEXIST;
    }
    if (err) return err;

    bool writing = (flags & O_ACCMODE) != 0;
    if (inode_is(inode, S_IFLNK)) return -ELOOP;  // only reachable with O_NOFOLLOW
    if (inode_is(inode, S_IFDIR) && writing) return -EISDIR;
    if ((flags & O_DIRECTORY) && !inode_is(inode, S_IFDIR)) return -ENOTDIR;
    if ((flags & O_TRUNC) && writing && inode_is(inode, S_IFREG)) vfs_truncate(inode, 0);
    return open_inode(inode, flags, 0);
}

int64_t fs_close(uint64_t fd) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    fds[fd] = NULL;
    drop(f);
    return 0;
}

static int64_t device_read(inode_t *inode, void *buf, uint64_t len) {
    switch (inode->dev) {
    case DEV_TTY: return tty_read(buf, len);
    case DEV_ZERO: case DEV_FULL: memset(buf, 0, len); return (int64_t)len;
    case DEV_RANDOM:
        for (uint64_t i = 0; i < len;) {
            uint64_t v;
            if (!cpu_random(&v)) v = rdtsc() * 0x9e3779b97f4a7c15ULL;
            for (int k = 0; k < 8 && i < len; k++) ((uint8_t *)buf)[i++] = v >> (8 * k);
        }
        return (int64_t)len;
    }
    return 0;  // /dev/null: always at end of file
}

static int64_t device_write(inode_t *inode, const void *buf, uint64_t len) {
    if (inode->dev == DEV_TTY) return tty_write(buf, len);
    if (inode->dev == DEV_FULL) return -ENOSPC;
    return (int64_t)len;
}

static int64_t read_at(open_file_t *f, uint64_t buf, uint64_t len, uint64_t *pos) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    if ((f->flags & O_ACCMODE) == 1) return -EBADF;
    if (inode_is(f->inode, S_IFDIR)) return -EISDIR;
    if (inode_is(f->inode, S_IFCHR)) return device_read(f->inode, (void *)buf, len);
    int64_t n = vfs_read(f->inode, *pos, (void *)buf, len);
    if (n > 0) *pos += (uint64_t)n;
    return n;
}

static int64_t write_at(open_file_t *f, uint64_t buf, uint64_t len, uint64_t *pos) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    if ((f->flags & O_ACCMODE) == 0) return -EBADF;
    if (inode_is(f->inode, S_IFCHR)) return device_write(f->inode, (const void *)buf, len);
    if (f->flags & O_APPEND) *pos = f->inode->size;
    int64_t n = vfs_write(f->inode, *pos, (const void *)buf, len);
    if (n > 0) *pos += (uint64_t)n;
    return n;
}

int64_t fs_read(uint64_t fd, uint64_t buf, uint64_t len) {
    open_file_t *f = file_of(fd);
    return f ? read_at(f, buf, len, &f->pos) : -EBADF;
}

int64_t fs_write(uint64_t fd, uint64_t buf, uint64_t len) {
    open_file_t *f = file_of(fd);
    return f ? write_at(f, buf, len, &f->pos) : -EBADF;
}

int64_t fs_pread(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    return inode_is(f->inode, S_IFREG) ? read_at(f, buf, len, &pos) : -ESPIPE;
}

int64_t fs_pwrite(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (!inode_is(f->inode, S_IFREG)) return -ESPIPE;
    int saved = f->flags;
    f->flags &= ~O_APPEND;  // a positioned write goes where it says
    int64_t n = write_at(f, buf, len, &pos);
    f->flags = saved;
    return n;
}

int64_t fs_vector(uint64_t fd, uint64_t iov, uint64_t count, bool write) {
    if (count > 1024 || (count && !user_ok(iov, count * 16))) return -EINVAL;
    const uint64_t *v = (const uint64_t *)iov;
    int64_t total = 0;
    for (uint64_t i = 0; i < count; i++) {
        int64_t n = write ? fs_write(fd, v[2 * i], v[2 * i + 1]) : fs_read(fd, v[2 * i], v[2 * i + 1]);
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < v[2 * i + 1]) break;
    }
    return total;
}

int64_t fs_lseek(uint64_t fd, int64_t offset, int whence) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (inode_is(f->inode, S_IFCHR)) return -ESPIPE;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->pos : whence == 2 ? (int64_t)f->inode->size : -1;
    if (base < 0 || base + offset < 0) return -EINVAL;
    f->pos = (uint64_t)(base + offset);
    return (int64_t)f->pos;
}

// ---- information about files ----

static uint64_t device_number(const inode_t *inode) {
    switch (inode->dev) {
    case DEV_NULL: return (1 << 8) | 3;
    case DEV_ZERO: return (1 << 8) | 5;
    case DEV_FULL: return (1 << 8) | 7;
    case DEV_RANDOM: return (1 << 8) | 9;
    case DEV_TTY: return (5 << 8) | 0;
    }
    return 0;
}

static uint64_t shown_size(const inode_t *inode) {
    return inode_is(inode, S_IFDIR) ? PAGE_SIZE : inode->size;
}

static int64_t put_stat(const inode_t *inode, uint64_t out) {
    if (!user_ok(out, 144)) return -EFAULT;
    uint64_t st[18] = {0};  // struct stat
    st[0] = 1;                              // st_dev
    st[1] = inode->ino;
    st[2] = inode->nlink;
    st[3] = inode->mode;                    // st_mode, with st_uid (0) in the upper half
    st[5] = device_number(inode);           // st_rdev
    st[6] = shown_size(inode);
    st[7] = PAGE_SIZE;                      // st_blksize
    st[8] = (shown_size(inode) + 511) / 512;
    st[9] = st[11] = st[13] = (uint64_t)inode->mtime;  // access, modify and change times
    memcpy((void *)out, st, sizeof st);
    return 0;
}

int64_t fs_fstat(uint64_t fd, uint64_t out) {
    open_file_t *f = file_of(fd);
    return f ? put_stat(f->inode, out) : -EBADF;
}

// The inode named either by a path or, with AT_EMPTY_PATH and an empty
// path, by the descriptor itself.
static int stat_target(int64_t dirfd, uint64_t path, int flags, inode_t **out) {
    if ((flags & AT_EMPTY_PATH) && user_ok(path, 1) && *(const char *)path == '\0') {
        open_file_t *f = dirfd >= 0 ? file_of((uint64_t)dirfd) : NULL;
        if (!f) return -EBADF;
        *out = f->inode;
        return 0;
    }
    return resolve(dirfd, path, !(flags & AT_SYMLINK_NOFOLLOW), out);
}

int64_t fs_stat(int64_t dirfd, uint64_t path, uint64_t out, int flags) {
    inode_t *inode;
    int err = stat_target(dirfd, path, flags, &inode);
    return err ? err : put_stat(inode, out);
}

int64_t fs_statx(int64_t dirfd, uint64_t path, int flags, uint64_t out) {
    inode_t *inode;
    int err = stat_target(dirfd, path, flags, &inode);
    if (err) return err;
    if (!user_ok(out, 256)) return -EFAULT;
    struct {
        uint32_t mask, blksize;
        uint64_t attributes;
        uint32_t nlink, uid, gid;
        uint16_t mode, pad;
        uint64_t ino, size, blocks, attributes_mask;
        struct { int64_t sec; uint32_t nsec; int32_t pad; } atime, btime, ctime, mtime;
        uint32_t rdev_major, rdev_minor, dev_major, dev_minor;
        uint64_t spare[14];
    } sx = {0};
    sx.mask = 0x7ff;  // the basic fields are all filled in
    sx.blksize = PAGE_SIZE;
    sx.nlink = inode->nlink;
    sx.mode = (uint16_t)inode->mode;
    sx.ino = inode->ino;
    sx.size = shown_size(inode);
    sx.blocks = (sx.size + 511) / 512;
    sx.atime.sec = sx.btime.sec = sx.ctime.sec = sx.mtime.sec = inode->mtime;
    sx.rdev_major = (uint32_t)(device_number(inode) >> 8);
    sx.rdev_minor = (uint32_t)(device_number(inode) & 0xff);
    sx.dev_minor = 1;
    memcpy((void *)out, &sx, 256);
    return 0;
}

int64_t fs_statfs(uint64_t out) {
    if (!user_ok(out, 120)) return -EFAULT;
    uint64_t sf[15] = {0};  // struct statfs
    sf[0] = 0x01021994;                // f_type: tmpfs
    sf[1] = PAGE_SIZE;                 // f_bsize
    sf[2] = pmm_total_kb() / 4;        // f_blocks
    sf[3] = sf[4] = pmm_free_kb() / 4; // f_bfree, f_bavail
    sf[8] = 255;                       // f_namelen
    sf[9] = PAGE_SIZE;                 // f_frsize
    memcpy((void *)out, sf, sizeof sf);
    return 0;
}

int64_t fs_getdents(uint64_t fd, uint64_t buf, uint64_t len) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (!inode_is(f->inode, S_IFDIR)) return -ENOTDIR;
    if (!user_ok(buf, len)) return -EFAULT;
    uint64_t used = 0;
    const char *name;
    inode_t *inode;
    while (vfs_entry(f->inode, f->pos, &name, &inode)) {
        // struct linux_dirent64: inode, offset of the next, record length, type, name
        uint64_t n = strlen(name), size = (19 + n + 1 + 7) & ~7ULL;
        if (used + size > len) break;
        uint8_t *d = (uint8_t *)buf + used;
        uint64_t next = f->pos + 1;
        uint16_t reclen = (uint16_t)size;
        memset(d, 0, size);
        memcpy(d, &inode->ino, 8);
        memcpy(d + 8, &next, 8);
        memcpy(d + 16, &reclen, 2);
        d[18] = (uint8_t)((inode->mode & S_IFMT) >> 12);  // the d_type codes are the mode's type bits
        memcpy(d + 19, name, n);
        used += size;
        f->pos = next;
    }
    if (!used && vfs_entry(f->inode, f->pos, &name, &inode)) return -EINVAL;  // buffer too small for one entry
    return (int64_t)used;
}

int64_t fs_access(int64_t dirfd, uint64_t path) {
    inode_t *inode;
    return resolve(dirfd, path, true, &inode);  // everything that exists is accessible: there is one user
}

int64_t fs_readlink(int64_t dirfd, uint64_t path, uint64_t buf, uint64_t len) {
    inode_t *inode;
    int err = resolve(dirfd, path, false, &inode);
    if (err) return err;
    if (!inode_is(inode, S_IFLNK)) return -EINVAL;
    if (!user_ok(buf, len)) return -EFAULT;
    uint64_t n = inode->size < len ? inode->size : len;
    memcpy((void *)buf, inode->data, n);
    return (int64_t)n;
}

// ---- changing the tree ----

int64_t fs_mkdir(int64_t dirfd, uint64_t path, uint32_t mode) {
    inode_t *dir;
    char name[256];
    int err = resolve_parent(dirfd, path, path_a, &dir, name);
    return err ? err : vfs_create(dir, name, S_IFDIR | (mode & 0777 & ~umask_bits), NULL);
}

int64_t fs_unlink(int64_t dirfd, uint64_t path, int flags) {
    inode_t *dir;
    char name[256];
    int err = resolve_parent(dirfd, path, path_a, &dir, name);
    return err ? err : vfs_unlink(dir, name, flags & AT_REMOVEDIR);
}

int64_t fs_rename(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to) {
    inode_t *from_dir, *to_dir;
    char from_name[256], to_name[256];
    int err = resolve_parent(from_dirfd, from, path_a, &from_dir, from_name);
    if (!err) err = resolve_parent(to_dirfd, to, path_b, &to_dir, to_name);
    return err ? err : vfs_rename(from_dir, from_name, to_dir, to_name);
}

int64_t fs_symlink(uint64_t target, int64_t dirfd, uint64_t path) {
    inode_t *dir;
    char name[256];
    int err = user_path(target, path_b);
    if (!err) err = resolve_parent(dirfd, path, path_a, &dir, name);
    return err ? err : vfs_symlink(dir, name, path_b);
}

int64_t fs_link(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to) {
    inode_t *inode, *dir;
    char name[256];
    int err = resolve(from_dirfd, from, false, &inode);
    if (!err) err = resolve_parent(to_dirfd, to, path_b, &dir, name);
    return err ? err : vfs_link(dir, name, inode);
}

int64_t fs_chmod(int64_t dirfd, uint64_t path, uint32_t mode) {
    inode_t *inode;
    int err = resolve(dirfd, path, true, &inode);
    if (err) return err;
    inode->mode = (inode->mode & S_IFMT) | (mode & 07777);
    return 0;
}

int64_t fs_truncate(uint64_t path, uint64_t size) {
    inode_t *inode;
    int err = resolve(AT_FDCWD, path, true, &inode);
    if (err) return err;
    return inode_is(inode, S_IFREG) ? vfs_truncate(inode, size) : -EINVAL;
}

int64_t fs_ftruncate(uint64_t fd, uint64_t size) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    return inode_is(f->inode, S_IFREG) ? vfs_truncate(f->inode, size) : -EINVAL;
}

// ---- the working directory ----

static int64_t change_dir(inode_t *dir) {
    if (!inode_is(dir, S_IFDIR)) return -ENOTDIR;
    vfs_hold(dir);
    vfs_release(cwd);
    cwd = dir;
    return 0;
}

int64_t fs_chdir(uint64_t path) {
    inode_t *dir;
    int err = resolve(AT_FDCWD, path, true, &dir);
    return err ? err : change_dir(dir);
}

int64_t fs_fchdir(uint64_t fd) {
    open_file_t *f = file_of(fd);
    return f ? change_dir(f->inode) : -EBADF;
}

int64_t fs_getcwd(uint64_t buf, uint64_t size) {
    int n = vfs_path(cwd, path_a, sizeof path_a);
    if (n < 0) return n;
    if ((uint64_t)n > size) return -ERANGE;
    if (!user_ok(buf, (uint64_t)n)) return -EFAULT;
    memcpy((void *)buf, path_a, (size_t)n);
    return n;
}

// ---- descriptor housekeeping ----

int64_t fs_dup(uint64_t fd, uint64_t lowest, bool cloexec) {
    open_file_t *f = file_of(fd);
    return f ? install(f, lowest, cloexec) : -EBADF;
}

int64_t fs_dup2(uint64_t fd, uint64_t to, bool cloexec) {
    open_file_t *f = file_of(fd);
    if (!f || to >= MAX_FDS) return -EBADF;
    if (fd == to) return (int64_t)to;
    if (fds[to]) drop(fds[to]);
    fds[to] = f;
    close_on_exec[to] = cloexec;
    f->refs++;
    return (int64_t)to;
}

int64_t fs_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    switch (cmd) {
    case 0: return fs_dup(fd, arg, false);              // F_DUPFD
    case 1030: return fs_dup(fd, arg, true);            // F_DUPFD_CLOEXEC
    case 1: return close_on_exec[fd];                   // F_GETFD
    case 2: close_on_exec[fd] = arg & 1; return 0;      // F_SETFD
    case 3: return f->flags;                            // F_GETFL
    case 4:                                             // F_SETFL: only these two can change
        f->flags = (f->flags & ~(O_APPEND | O_NONBLOCK)) | ((int)arg & (O_APPEND | O_NONBLOCK));
        return 0;
    }
    return -EINVAL;
}

int64_t fs_ioctl(uint64_t fd, uint64_t request, uint64_t arg) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    return inode_is(f->inode, S_IFCHR) && f->inode->dev == DEV_TTY ? tty_ioctl(request, arg) : -ENOTTY;
}

int64_t fs_umask(uint32_t mask) {
    uint32_t old = umask_bits;
    umask_bits = mask & 0777;
    return old;
}

inode_t *fs_regular_file(uint64_t fd) {
    open_file_t *f = file_of(fd);
    return f && inode_is(f->inode, S_IFREG) ? f->inode : NULL;
}

// ---- finding programs ----

int fs_find_program(const char *name, inode_t **out, char *real_path) {
    static const char *const dirs[] = {"/bin/", "/usr/bin/"};
    inode_t *inode = NULL, *root = vfs_root();
    int err = -ENOENT;
    if (strchr(name, '/')) {
        if (strlen(name) >= PATH_MAX) return -ENAMETOOLONG;
        memcpy(path_a, name, strlen(name) + 1);
        err = vfs_lookup(root, path_a, true, &inode);
    } else {
        for (unsigned i = 0; i < 2 && err; i++) {
            ksnprintf(path_a, sizeof path_a, "%s%s", dirs[i], name);
            err = vfs_lookup(root, path_a, true, &inode);
        }
    }
    if (err) return err;
    if (!inode_is(inode, S_IFREG)) return -EACCES;

    // Programs ask for their own path through /proc/self/exe, and expect the
    // file itself rather than a link to it: follow links by hand to name it.
    for (int hops = 0; hops < 16; hops++) {
        inode_t *dir, *entry;
        char leaf[256];
        if (vfs_lookup_parent(root, path_a, &dir, leaf) != 0) break;
        entry = vfs_find(dir, leaf);
        int n = vfs_path(dir, path_b, sizeof path_b);
        if (!entry || n < 0) break;
        if (!inode_is(entry, S_IFLNK)) {
            ksnprintf(real_path, PATH_MAX, "%s%s%s", path_b, n > 2 ? "/" : "", leaf);
            vfs_hold(inode);
            *out = inode;
            return 0;
        }
        if (entry->data[0] == '/') ksnprintf(path_a, sizeof path_a, "%s", (const char *)entry->data);
        else ksnprintf(path_a, sizeof path_a, "%s%s%s", path_b, n > 2 ? "/" : "", (const char *)entry->data);
    }
    return -ELOOP;
}
