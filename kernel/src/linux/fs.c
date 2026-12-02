#include "linux/fs.h"
#include "console.h"
#include "cpu.h"
#include "fbcon.h"
#include "heap.h"
#include "io.h"
#include "lib.h"
#include "linux/consoles.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "mm.h"
#include "rtc.h"

#define PATH_MAX 4096
#define AT_FDCWD (-100)
#define S_IFIFO  0010000
#define PIPE_SIZE 65536
#define SIGPIPE  13

#define O_ACCMODE   3
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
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

// A pipe: bytes in transit from its writers to its readers.
typedef struct pipe {
    uint8_t *data;
    uint32_t size;         // how much it holds
    uint32_t head, len;
    int readers, writers;  // open ends of each kind
    uint32_t activity;     // goes up whenever something is put in, taken out or closed
    // A pipe with a name in the filesystem (made by mkfifo): the file it
    // is behind, while anyone has that open, and whether it has had a
    // reader and a writer yet. Until both have turned up, the one that came
    // first waits instead of finding the pipe finished.
    inode_t *named;
    bool had_reader, had_writer;
} pipe_t;

#define PIPE_MOST (1u << 20)  // the largest a program may make one

static pipe_t *pipe_new(void) {
    pipe_t *pipe = kzalloc(sizeof *pipe);
    pipe->data = kmalloc(PIPE_SIZE);
    pipe->size = PIPE_SIZE;
    return pipe;
}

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

// Which console's terminal a device file is: for /dev/tty and
// /dev/console, the one the calling program belongs to; for /dev/tty1 and
// so on, the one named. -1 for anything else.
static int terminal_of(const inode_t *inode) {
    if (!inode_is(inode, S_IFCHR)) return -1;
    if (inode->dev == DEV_TTY) return current ? current->console : CONSOLE_PYTHON;
    if (inode->dev >= DEV_TTY1 && inode->dev < DEV_TTY1 + CONSOLES) return inode->dev - DEV_TTY1;
    return -1;
}

// ---- descriptors ----

static open_file_t *file_of(uint64_t fd) {
    return fd < MAX_FDS ? current->files->fds[fd] : NULL;
}

open_file_t *fs_file(uint64_t fd) {
    return file_of(fd);
}

static int64_t install(open_file_t *f, uint64_t lowest, bool cloexec) {
    for (uint64_t fd = lowest; fd < MAX_FDS; fd++) {
        if (current->files->fds[fd]) continue;
        current->files->fds[fd] = f;
        current->files->cloexec[fd] = cloexec;
        f->refs++;
        return (int64_t)fd;
    }
    return -EMFILE;
}

static void drop(open_file_t *f) {
    if (--f->refs) return;
    event_forget_file(f);  // no event queue should go on watching it
    if (f->ops) f->ops->close(f);
    if (f->pipe) {
        if ((f->flags & O_ACCMODE) == 0) f->pipe->readers--;
        else f->pipe->writers--;
        if ((f->flags & O_ACCMODE) == O_RDWR && f->pipe->named) f->pipe->readers--;  // opened by name for both
        f->pipe->activity++;
        if (!f->pipe->readers && !f->pipe->writers) {
            if (f->pipe->named) f->pipe->named->fifo = NULL;  // the next to open the name starts afresh
            kfree(f->pipe->data);
            kfree(f->pipe);
        }
    }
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

// Gives one of the kinds of thing that are not files in the tree a
// descriptor. If that fails the object is still the caller's to free.
int64_t fs_install(const file_ops_t *ops, void *object, uint32_t mode, int flags) {
    static uint64_t next_ino = 1ULL << 32;
    inode_t *inode = kzalloc(sizeof *inode);  // not in the tree: it exists while this is open
    inode->mode = mode;
    inode->ino = next_ino++;
    open_file_t *f = kzalloc(sizeof *f);
    f->inode = inode;
    f->flags = 2 | (flags & O_NONBLOCK);  // readable and writable
    int64_t fd = install(f, 0, flags & O_CLOEXEC);
    if (fd < 0) {
        kfree(f);
        kfree(inode);
        return fd;
    }
    vfs_hold(inode);
    f->ops = ops;
    f->object = object;
    return fd;
}

void fs_files_init(process_t *p) {
    files_t *files = kzalloc(sizeof *files);
    files->refs = 1;
    files->umask = 022;
    files->cwd = vfs_root();
    vfs_hold(files->cwd);
    p->files = files;
    process_t *saved = current;
    current = p;  // the helpers below act on the current process
    inode_t *tty;
    if (vfs_lookup(files->cwd, "/dev/tty", true, &tty) == 0)
        for (int i = 0; i < 3; i++) open_inode(tty, 2, (uint64_t)i);
    current = saved;
}

// For fork: a table of its own, referring to the same open files.
files_t *fs_files_copy(const files_t *from) {
    files_t *files = kmalloc(sizeof *files);
    memcpy(files, from, sizeof *files);
    files->refs = 1;
    for (int fd = 0; fd < MAX_FDS; fd++)
        if (files->fds[fd]) files->fds[fd]->refs++;
    vfs_hold(files->cwd);
    return files;
}

void fs_files_drop(files_t *files) {
    if (--files->refs) return;
    for (int fd = 0; fd < MAX_FDS; fd++)
        if (files->fds[fd]) drop(files->fds[fd]);
    vfs_release(files->cwd);
    kfree(files);
}

void fs_files_exec(process_t *p) {
    if (p->files->refs > 1) {  // the new program must not go on sharing with whoever is left
        files_t *own = fs_files_copy(p->files);
        p->files->refs--;
        p->files = own;
    }
    for (int fd = 0; fd < MAX_FDS; fd++)
        if (p->files->fds[fd] && p->files->cloexec[fd]) {
            drop(p->files->fds[fd]);
            p->files->fds[fd] = NULL;
        }
}

// Where a relative path given with this directory descriptor starts.
static int base_dir(int64_t dirfd, const char *path, inode_t **out) {
    if (path[0] == '/' || dirfd == AT_FDCWD) {
        *out = current->files->cwd;
        return 0;
    }
    open_file_t *f = dirfd >= 0 ? file_of((uint64_t)dirfd) : NULL;
    if (!f) return -EBADF;
    if (!inode_is(f->inode, S_IFDIR)) return -ENOTDIR;
    *out = f->inode;
    return 0;
}

// Copies a path in from the program and looks it up.
// "/proc/self/fd/N" (and "/dev/fd/N") stand for whatever descriptor N is
// open on. Programs use them to find out the path of a file they have
// open, and to open it again.
static open_file_t *descriptor_named(const char *path) {
    const char *digits = NULL;
    if (strncmp(path, "/proc/self/fd/", 14) == 0) digits = path + 14;
    else if (strncmp(path, "/dev/fd/", 8) == 0) digits = path + 8;
    if (!digits || !*digits) return NULL;
    uint64_t fd = 0;
    for (; *digits; digits++) {
        if (*digits < '0' || *digits > '9' || fd >= MAX_FDS) return NULL;
        fd = fd * 10 + (uint64_t)(*digits - '0');
    }
    return file_of(fd);
}

static int resolve(int64_t dirfd, uint64_t path, bool follow, inode_t **out) {
    inode_t *base;
    int err = user_path(path, path_a);
    if (err) return err;
    open_file_t *named = descriptor_named(path_a);
    if (named) {
        *out = named->inode;
        return 0;
    }
    if (strcmp(path_a, "/proc/self/cwd") == 0 && follow) {
        *out = current->files->cwd;
        return 0;
    }
    err = base_dir(dirfd, path_a, &base);
    return err ? err : vfs_lookup(base, path_a, follow, out);
}

// What readlink says about a descriptor: the path of a file or directory,
// or a description of anything else.
static int describe(open_file_t *f, char *buf, size_t size) {
    if (f->pipe) return ksnprintf(buf, size, "pipe:[%lu]", f->inode->ino);
    if (f->ops) return ksnprintf(buf, size, (f->inode->mode & 0170000) == 0140000 ? "socket:[%lu]" : "anon_inode:[%lu]", f->inode->ino);
    int n = vfs_path(f->inode, buf, size);
    return n > 0 ? n - 1 : ksnprintf(buf, size, "/ (deleted)");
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
        if (!err) err = vfs_create(dir, name, S_IFREG | (mode & 0777 & ~current->files->umask), &inode);
    } else if (!err && (flags & O_CREAT) && (flags & O_EXCL)) {
        err = -EEXIST;
    }
    if (err) return err;

    bool writing = (flags & O_ACCMODE) != 0;
    open_file_t *named = descriptor_named(path_a);
    if (named && (named->pipe || named->ops)) {
        // Opening a pipe or socket again by its descriptor's name gives
        // another descriptor for the same end of it.
        return install(named, 0, flags & O_CLOEXEC);
    }
    if (inode_is(inode, S_IFREG) && inode->dev) {
        // A file whose contents the kernel makes up when asked, such as
        // /proc/self/maps: what is opened is a copy made at this moment.
        if (writing) return -EACCES;
        inode = proc_snapshot(inode->dev);
        vfs_hold(inode);
        int64_t fd = open_inode(inode, flags & ~(O_CREAT | O_TRUNC), 0);
        vfs_release(inode);
        return fd;
    }
    if (inode_is(inode, S_IFLNK)) return -ELOOP;  // only reachable with O_NOFOLLOW
    if (inode_is(inode, S_IFDIR) && writing) return -EISDIR;
    if ((flags & O_DIRECTORY) && !inode_is(inode, S_IFDIR)) return -ENOTDIR;
    if ((flags & O_TRUNC) && writing && inode_is(inode, S_IFREG)) vfs_truncate(inode, 0);
    if (inode_is(inode, S_IFSOCK)) return -ENXIO;  // a socket's name is for connecting to, not opening
    int64_t fd = open_inode(inode, flags, 0);
    if (fd >= 0 && inode_is(inode, S_IFIFO)) {
        // A named pipe: everyone who opens the name gets an end of the one
        // pipe behind it.
        pipe_t *pipe = inode->fifo;
        if (!pipe) {
            pipe = inode->fifo = pipe_new();
            pipe->named = inode;
        }
        open_file_t *f = current->files->fds[fd];
        f->pipe = pipe;
        f->activity = &pipe->activity;
        if ((flags & O_ACCMODE) != O_WRONLY) pipe->readers++, pipe->had_reader = true;
        if ((flags & O_ACCMODE) != O_RDONLY) pipe->writers++, pipe->had_writer = true;
        pipe->activity++;
    }
    return fd;
}

// mknod: only the kinds of file that need no device behind them.
int64_t fs_mknod(int64_t dirfd, uint64_t path, uint32_t mode) {
    inode_t *dir;
    char name[256];
    uint32_t type = mode & S_IFMT ? mode & S_IFMT : S_IFREG;
    if (type != S_IFREG && type != S_IFIFO && type != S_IFSOCK) return -EPERM;
    int err = resolve_parent(dirfd, path, path_a, &dir, name);
    return err ? err : vfs_create(dir, name, type | (mode & 0777 & ~current->files->umask), NULL);
}

int64_t fs_close(uint64_t fd) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    current->files->fds[fd] = NULL;
    drop(f);
    return 0;
}

// ---- pipes ----

int64_t fs_pipe(uint64_t out, int flags) {
    if (!user_ok(out, 8)) return -EFAULT;
    pipe_t *pipe = pipe_new();
    inode_t *inode = kzalloc(sizeof *inode);  // not in the tree: it exists while the pipe is open
    static uint64_t next_pipe = 1ULL << 40;  // each pipe is a different "file" to anyone comparing them
    inode->mode = S_IFIFO | 0600;
    inode->ino = next_pipe++;
    int64_t fd[2];
    for (int end = 0; end < 2; end++) {
        fd[end] = open_inode(inode, end | (flags & (O_CLOEXEC | O_NONBLOCK)), 0);
        if (fd[end] < 0) {
            // Closing what was opened lets go of the pipe and its inode too.
            if (end) fs_close((uint64_t)fd[0]);
            else { kfree(pipe->data); kfree(pipe); }
            return -EMFILE;
        }
        current->files->fds[fd[end]]->pipe = pipe;
        current->files->fds[fd[end]]->activity = &pipe->activity;
        if (end) pipe->writers++;
        else pipe->readers++;
    }
    int fds32[2] = {(int)fd[0], (int)fd[1]};
    memcpy((void *)out, fds32, sizeof fds32);
    return 0;
}

static int64_t wait_for_pipe(open_file_t *f, bool write) {
    if (f->flags & O_NONBLOCK) return -EAGAIN;
    (void)write;
    process_block(WAIT_RETRY);  // looks again on its next turn
    return -ERESTARTSYS;
}

static int64_t pipe_read(open_file_t *f, uint8_t *buf, uint64_t len) {
    pipe_t *pipe = f->pipe;
    // Empty and nobody left to write: end of file. (A named pipe no writer
    // has opened yet is still to begin.)
    if (!pipe->len) return pipe->writers || (pipe->named && !pipe->had_writer) ? wait_for_pipe(f, false) : 0;
    uint64_t n = len < pipe->len ? len : pipe->len;
    for (uint64_t i = 0; i < n; i++) buf[i] = pipe->data[(pipe->head + i) % pipe->size];
    pipe->head = (pipe->head + (uint32_t)n) % pipe->size;
    pipe->len -= (uint32_t)n;
    pipe->activity++;
    return (int64_t)n;
}

static int64_t pipe_write(open_file_t *f, const uint8_t *buf, uint64_t len) {
    pipe_t *pipe = f->pipe;
    if (!pipe->readers) {
        if (pipe->named && !pipe->had_reader) return wait_for_pipe(f, true);  // its reader is still to come
        signal_send(current, SIGPIPE);
        return -EPIPE;
    }
    if (pipe->len == pipe->size) return wait_for_pipe(f, true);
    // Writes what fits now; the caller comes back with the rest.
    uint64_t n = len < pipe->size - pipe->len ? len : pipe->size - pipe->len;
    for (uint64_t i = 0; i < n; i++) pipe->data[(pipe->head + pipe->len + i) % pipe->size] = buf[i];
    pipe->len += (uint32_t)n;
    pipe->activity++;
    return (int64_t)n;
}

// What can be done with a descriptor right now, as poll() reports it.
int fs_poll_events(uint64_t fd) {
    open_file_t *f = file_of(fd);
    return f ? fs_poll_file(f) : 32;  // POLLNVAL
}

int fs_poll_file(open_file_t *f) {
    enum { IN = 1, OUT = 4, ERR = 8, HUP = 16 };
    if (f->ops) return f->ops->poll(f);
    if (f->pipe) {
        bool begun = !f->pipe->named || (f->pipe->had_reader && f->pipe->had_writer);
        if ((f->flags & O_ACCMODE) == 0) return (f->pipe->len ? IN : 0) | (f->pipe->writers || !begun ? 0 : HUP);
        return (f->pipe->len < f->pipe->size && (f->pipe->readers || begun) ? OUT : 0) | (f->pipe->readers || !begun ? 0 : ERR);
    }
    if (terminal_of(f->inode) >= 0) return (tty_readable(terminal_of(f->inode)) ? IN : 0) | OUT;
    return IN | OUT;
}

static int64_t device_read(inode_t *inode, void *buf, uint64_t len) {
    if (terminal_of(inode) >= 0) return tty_read(terminal_of(inode), buf, len);
    switch (inode->dev) {
    case DEV_CONTROL: return 0;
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
    if (terminal_of(inode) >= 0) return tty_write(terminal_of(inode), buf, len);
    if (inode->dev == DEV_CONTROL) return consoles_control(buf, len);
    if (inode->dev == DEV_FULL) return -ENOSPC;
    return (int64_t)len;
}

// Turns "nothing there yet" from a kind that never waits into a wait, for a
// descriptor that is meant to block.
static int64_t or_wait(open_file_t *f, int64_t result) {
    if (result != -EAGAIN || (f->flags & O_NONBLOCK)) return result;
    process_block(WAIT_RETRY);  // looks again on its next turn
    return -ERESTARTSYS;
}

static int64_t read_at(open_file_t *f, uint64_t buf, uint64_t len, uint64_t *pos) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    if ((f->flags & O_ACCMODE) == 1) return -EBADF;
    if (f->ops) return or_wait(f, f->ops->read ? f->ops->read(f, (void *)buf, len) : -EINVAL);
    if (f->pipe) return pipe_read(f, (uint8_t *)buf, len);
    if (inode_is(f->inode, S_IFDIR)) return -EISDIR;
    if (inode_is(f->inode, S_IFCHR)) {
        if (terminal_of(f->inode) >= 0 && (f->flags & O_NONBLOCK)) {  // a read that must not wait for typing
            tty_poll();
            if (!tty_readable(terminal_of(f->inode))) return -EAGAIN;
        }
        return device_read(f->inode, (void *)buf, len);
    }
    int64_t n = vfs_read(f->inode, *pos, (void *)buf, len);
    if (n > 0) *pos += (uint64_t)n;
    return n;
}

static int64_t write_at(open_file_t *f, uint64_t buf, uint64_t len, uint64_t *pos) {
    if (!len) return 0;
    if (!user_ok(buf, len)) return -EFAULT;
    if ((f->flags & O_ACCMODE) == 0) return -EBADF;
    if (f->ops) return or_wait(f, f->ops->write ? f->ops->write(f, (const void *)buf, len) : -EINVAL);
    if (f->pipe) return pipe_write(f, (const uint8_t *)buf, len);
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

// The same with a position given (preadv and pwritev); -1 means the
// file's own position.
int64_t fs_vector_at(uint64_t fd, uint64_t iov, uint64_t count, int64_t pos, bool write) {
    if (pos == -1) return fs_vector(fd, iov, count, write);
    if (pos < 0 || count > 1024 || (count && !user_ok(iov, count * 16))) return -EINVAL;
    const uint64_t *v = (const uint64_t *)iov;
    int64_t total = 0;
    for (uint64_t i = 0; i < count; i++) {
        int64_t n = write ? fs_pwrite(fd, v[2 * i], v[2 * i + 1], (uint64_t)(pos + total)) : fs_pread(fd, v[2 * i], v[2 * i + 1], (uint64_t)(pos + total));
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < v[2 * i + 1]) break;
    }
    return total;
}

int64_t fs_lseek(uint64_t fd, int64_t offset, int whence) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (f->pipe || f->ops || inode_is(f->inode, S_IFCHR)) return -ESPIPE;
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
    case DEV_CONTROL: return (10 << 8) | 200;
    }
    if (inode->dev >= DEV_TTY1) return (4 << 8) | (uint64_t)(inode->dev - DEV_TTY1 + 1);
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
    int err = user_path(path, path_a);
    if (err) return err;
    open_file_t *named = descriptor_named(path_a);
    if (named || strcmp(path_a, "/proc/self/cwd") == 0) {
        if (!user_ok(buf, len)) return -EFAULT;
        int n = named ? describe(named, path_b, sizeof path_b) : vfs_path(current->files->cwd, path_b, sizeof path_b) - 1;
        if (n < 0) return -ENOENT;
        if ((uint64_t)n > len) n = (int)len;
        memcpy((void *)buf, path_b, (size_t)n);
        return n;
    }
    err = resolve(dirfd, path, false, &inode);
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
    return err ? err : vfs_create(dir, name, S_IFDIR | (mode & 0777 & ~current->files->umask), NULL);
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
    vfs_set_mode(inode, mode);
    return 0;
}

int64_t fs_fchmod(uint64_t fd, uint32_t mode) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (!f->ops && !f->pipe) vfs_set_mode(f->inode, mode);
    return 0;
}

// Sets a file's modification time (utimensat, and futimens when there is
// no path). times points at two timespecs, access then modification, of
// which only the second is kept; NULL means now.
int64_t fs_utimens(int64_t dirfd, uint64_t path, uint64_t times, int flags) {
    inode_t *inode;
    if (path) {
        int err = resolve(dirfd, path, !(flags & AT_SYMLINK_NOFOLLOW), &inode);
        if (err) return err;
    } else {
        open_file_t *f = dirfd >= 0 ? file_of((uint64_t)dirfd) : NULL;
        if (!f) return -EBADF;
        inode = f->inode;
    }
    int64_t when = (int64_t)rtc_now();
    if (times) {
        if (!user_ok(times, 32)) return -EFAULT;
        const int64_t *t = (const int64_t *)times;
        if (t[3] == 0x3ffffffe) return 0;        // UTIME_OMIT: leave it alone
        if (t[3] != 0x3fffffff) when = t[2];     // unless UTIME_NOW
    }
    vfs_set_mtime(inode, when);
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
    vfs_release(current->files->cwd);
    current->files->cwd = dir;
    return 0;
}

// Makes sure a file is at least offset + len bytes long.
int64_t fs_fallocate(uint64_t fd, int mode, uint64_t offset, uint64_t len) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (!inode_is(f->inode, S_IFREG)) return -ENODEV;
    if (mode & ~1) return -EOPNOTSUPP;  // only plain allocation, with or without "keep the size"
    if (!(mode & 1) && offset + len > f->inode->size) return vfs_truncate(f->inode, offset + len);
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
    int n = vfs_path(current->files->cwd, path_a, sizeof path_a);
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
    if (current->files->fds[to]) drop(current->files->fds[to]);
    current->files->fds[to] = f;
    current->files->cloexec[to] = cloexec;
    f->refs++;
    return (int64_t)to;
}

int64_t fs_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    switch (cmd) {
    case 0: return fs_dup(fd, arg, false);              // F_DUPFD
    case 1030: return fs_dup(fd, arg, true);            // F_DUPFD_CLOEXEC
    case 1: return current->files->cloexec[fd];                   // F_GETFD
    case 2: current->files->cloexec[fd] = arg & 1; return 0;      // F_SETFD
    case 3: return f->flags;                            // F_GETFL
    case 4:                                             // F_SETFL: only these two can change
        f->flags = (f->flags & ~(O_APPEND | O_NONBLOCK)) | ((int)arg & (O_APPEND | O_NONBLOCK));
        return 0;
    // File locks are granted without being recorded: nothing here yet has
    // two programs contending for a file.
    case 5: case 36:                                    // F_GETLK, F_OFD_GETLK: nobody holds one
        if (!user_ok(arg, 32)) return -EFAULT;
        *(int16_t *)arg = 2;                            // F_UNLCK
        return 0;
    case 6: case 7: case 37: case 38: return 0;         // F_SETLK, F_SETLKW and the "open file description" forms
    case 8: case 9: return 0;                           // F_SETOWN, F_GETOWN
    case 1032: return f->pipe ? (int64_t)f->pipe->size : -EBADF;  // F_GETPIPE_SZ
    case 1031: {                                        // F_SETPIPE_SZ: a size, rounded up to a power of two
        pipe_t *pipe = f->pipe;
        if (!pipe) return -EBADF;
        uint32_t size = 4096;
        while (size < arg && size < PIPE_MOST) size *= 2;
        if (arg > PIPE_MOST) return -EPERM;
        if (size < pipe->len) return -EBUSY;
        uint8_t *data = kmalloc(size);
        for (uint32_t i = 0; i < pipe->len; i++) data[i] = pipe->data[(pipe->head + i) % pipe->size];
        kfree(pipe->data);
        pipe->data = data, pipe->size = size, pipe->head = 0;
        pipe->activity++;
        return size;
    }
    }
    return -EINVAL;
}

int64_t fs_ioctl(uint64_t fd, uint64_t request, uint64_t arg) {
    open_file_t *f = file_of(fd);
    if (!f) return -EBADF;
    if (request == 0x5421 && user_ok(arg, 4)) {  // FIONBIO: switch non-blocking mode
        f->flags = (f->flags & ~O_NONBLOCK) | (*(const int *)arg ? O_NONBLOCK : 0);
        return 0;
    }
    if (request == 0x5451 || request == 0x5450) {  // FIOCLEX, FIONCLEX: close-on-exec on and off
        current->files->cloexec[fd] = request == 0x5451;
        return 0;
    }
    if (f->ops) return f->ops->ioctl ? f->ops->ioctl(f, request, arg) : -ENOTTY;
    if (request == 0x541b && f->pipe && user_ok(arg, 4)) {  // FIONREAD
        *(int *)arg = (int)f->pipe->len;
        return 0;
    }
    return terminal_of(f->inode) >= 0 ? tty_ioctl(terminal_of(f->inode), request, arg) : -ENOTTY;
}

int64_t fs_close_range(uint64_t first, uint64_t last, int flags) {
    if (first > last || (flags & ~4)) return -EINVAL;
    for (uint64_t fd = first; fd <= last && fd < MAX_FDS; fd++) {
        if (!current->files->fds[fd]) continue;
        if (flags & 4) current->files->cloexec[fd] = true;  // CLOSE_RANGE_CLOEXEC
        else fs_close(fd);
    }
    return 0;
}

int64_t fs_umask(uint32_t mask) {
    uint32_t old = current->files->umask;
    current->files->umask = mask & 0777;
    return old;
}

inode_t *fs_regular_file(uint64_t fd) {
    open_file_t *f = file_of(fd);
    return f && !f->ops && inode_is(f->inode, S_IFREG) ? f->inode : NULL;
}

// ---- finding programs ----

int fs_find_program(const char *name, inode_t *dir, bool search, inode_t **out, char *real_path) {
    static const char *const dirs[] = {"/bin/", "/usr/bin/"};
    inode_t *inode = NULL, *root = vfs_root();
    int err = -ENOENT;
    if (strlen(name) >= PATH_MAX - 16) return -ENAMETOOLONG;
    if (strchr(name, '/') || !search) {
        // Made absolute, so that the link-following below can work on it.
        int n = name[0] == '/' ? 0 : vfs_path(dir, path_a, sizeof path_a);
        if (n < 0) return n;
        ksnprintf(path_a + (n ? n - 1 : 0), sizeof path_a - (size_t)n, "%s%s", n > 2 ? "/" : "", name);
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
        inode_t *parent, *entry;
        char leaf[256];
        if (vfs_lookup_parent(root, path_a, &parent, leaf) != 0) break;
        entry = vfs_find(parent, leaf);
        int n = vfs_path(parent, path_b, sizeof path_b);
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
