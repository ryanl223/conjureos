#include "linux/vfs.h"
#include "boot.h"
#include "heap.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"
#include "linux/store.h"
#include "mm.h"
#include "rtc.h"

#define PATH_MAX   4096
#define MAX_LINKS  16  // symbolic links followed in one lookup before giving up

struct dir_entry {
    struct dir_entry *next;
    inode_t *inode;
    char name[];
};

static inode_t *root;
static uint64_t next_ino = 2;

inode_t *vfs_root(void) {
    return root;
}

static inode_t *new_inode(uint32_t mode) {
    inode_t *i = kzalloc(sizeof *i);
    i->mode = mode;
    i->ino = next_ino++;
    i->mtime = (int64_t)rtc_now();
    return i;
}

// A file with no name anywhere: it lasts as long as someone holds it.
inode_t *vfs_new_unlinked(uint32_t mode) {
    return new_inode(mode);
}

void vfs_hold(inode_t *inode) {
    inode->refs++;
}

static void free_if_unused(inode_t *inode) {
    if (inode->nlink || inode->refs) return;
    if (inode->store_id) store_forget(inode);
    if (!inode->borrowed) kfree(inode->data);
    kfree(inode);
}

void vfs_release(inode_t *inode) {
    inode->refs--;
    free_if_unused(inode);
}

inode_t *vfs_find(inode_t *dir, const char *name) {
    for (struct dir_entry *e = dir->entries; e; e = e->next)
        if (strcmp(e->name, name) == 0) return e->inode;
    return NULL;
}

static void add_entry(inode_t *dir, const char *name, inode_t *inode) {
    size_t n = strlen(name) + 1;
    struct dir_entry *e = kmalloc(sizeof *e + n);
    e->next = NULL;
    e->inode = inode;
    memcpy(e->name, name, n);
    struct dir_entry **tail = &dir->entries;  // at the end, so listings keep creation order
    while (*tail) tail = &(*tail)->next;
    *tail = e;
    inode->nlink++;
    if (inode_is(inode, S_IFDIR)) {
        inode->parent = dir;
        dir->nlink++;  // the new directory's ".."
    } else if (!inode->parent) {
        inode->parent = dir;  // where to find a name for it, when asked for its path
    }
    dir->mtime = (int64_t)rtc_now();
}

static inode_t *remove_entry(inode_t *dir, const char *name) {
    for (struct dir_entry **link = &dir->entries; *link; link = &(*link)->next) {
        struct dir_entry *e = *link;
        if (strcmp(e->name, name) != 0) continue;
        inode_t *inode = e->inode;
        *link = e->next;
        kfree(e);
        inode->nlink--;
        if (!inode_is(inode, S_IFDIR) && inode->parent == dir) inode->parent = NULL;
        if (inode_is(inode, S_IFDIR)) dir->nlink--;
        dir->mtime = (int64_t)rtc_now();
        return inode;
    }
    return NULL;
}

// The path walk behind both lookups. With want_parent it stops one component
// early and reports the directory reached and the component left over.
static int walk(inode_t *cwd, const char *path, bool follow_last, bool want_parent, inode_t **out, char *last_name) {
    size_t len = strlen(path);
    if (!len) return -ENOENT;
    if (len >= PATH_MAX) return -ENAMETOOLONG;
    char *buf = kmalloc(2 * PATH_MAX);
    memcpy(buf, path, len + 1);
    char *p = buf;
    inode_t *cur = *p == '/' ? root : cwd;
    int links = 0, result = 0;

    for (;;) {
        while (*p == '/') p++;
        if (!*p) {  // nothing left: the path named cur itself
            if (want_parent) result = -EEXIST;
            else *out = cur;
            break;
        }
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t n = (size_t)(p - start);
        const char *rest = p;
        while (*rest == '/') rest++;
        bool last = !*rest, slash_after = *p == '/';
        char name[256];
        if (n > 255) { result = -ENAMETOOLONG; break; }
        memcpy(name, start, n);
        name[n] = '\0';

        if (!inode_is(cur, S_IFDIR)) { result = -ENOTDIR; break; }
        if (want_parent && last) {
            memcpy(last_name, name, n + 1);
            *out = cur;
            break;
        }
        if (strcmp(name, ".") == 0) continue;
        if (strcmp(name, "..") == 0) { cur = cur->parent; continue; }
        inode_t *child = vfs_find(cur, name);
        if (!child) { result = -ENOENT; break; }
        if (inode_is(child, S_IFLNK) && (!last || follow_last || slash_after)) {
            // Carry on from the link's target with what was left of the path.
            if (++links > MAX_LINKS) { result = -ELOOP; break; }
            size_t rest_len = strlen(p);
            if (child->size + rest_len >= 2 * PATH_MAX) { result = -ENAMETOOLONG; break; }
            char *next = kmalloc(2 * PATH_MAX);
            memcpy(next, child->data, child->size);
            memcpy(next + child->size, p, rest_len + 1);
            kfree(buf);
            buf = p = next;
            if (*p == '/') cur = root;
            continue;
        }
        if ((!last || slash_after) && !inode_is(child, S_IFDIR)) { result = -ENOTDIR; break; }
        cur = child;
    }
    kfree(buf);
    return result;
}

int vfs_lookup(inode_t *cwd, const char *path, bool follow_last, inode_t **out) {
    return walk(cwd, path, follow_last, false, out, NULL);
}

int vfs_lookup_parent(inode_t *cwd, const char *path, inode_t **dir, char *name) {
    return walk(cwd, path, false, true, dir, name);
}

int vfs_create(inode_t *dir, const char *name, uint32_t mode, inode_t **out) {
    if (!inode_is(dir, S_IFDIR)) return -ENOTDIR;
    if (!strcmp(name, ".") || !strcmp(name, "..") || vfs_find(dir, name)) return -EEXIST;
    inode_t *inode = new_inode(mode);
    if (inode_is(inode, S_IFDIR)) inode->nlink = 1;  // its own "."
    add_entry(dir, name, inode);
    store_note_create(dir, name, inode);
    if (out) *out = inode;
    return 0;
}

int vfs_symlink(inode_t *dir, const char *name, const char *target) {
    inode_t *link;
    int err = vfs_create(dir, name, S_IFLNK | 0777, &link);
    if (err) return err;
    link->size = link->capacity = strlen(target);
    link->data = memcpy(kmalloc(link->size + 1), target, link->size + 1);
    store_note_write(link, 0, target, link->size);
    return 0;
}

int vfs_link(inode_t *dir, const char *name, inode_t *inode) {
    if (inode_is(inode, S_IFDIR)) return -EPERM;
    if (vfs_find(dir, name)) return -EEXIST;
    add_entry(dir, name, inode);
    store_note_link(dir, name, inode);
    return 0;
}

int vfs_unlink(inode_t *dir, const char *name, bool directory) {
    inode_t *inode = vfs_find(dir, name);
    if (!inode) return -ENOENT;
    if (directory) {
        if (!inode_is(inode, S_IFDIR)) return -ENOTDIR;
        if (inode->entries) return -ENOTEMPTY;
        if (inode == root) return -EBUSY;
        inode->nlink--;  // its "."
    } else if (inode_is(inode, S_IFDIR)) {
        return -EISDIR;
    }
    remove_entry(dir, name);
    store_note_unlink(dir, name);
    free_if_unused(inode);
    return 0;
}

int vfs_rename(inode_t *from_dir, const char *from, inode_t *to_dir, const char *to) {
    inode_t *inode = vfs_find(from_dir, from);
    if (!inode) return -ENOENT;
    inode_t *existing = vfs_find(to_dir, to);
    if (existing == inode) return 0;
    // A directory cannot be moved into itself or anything below itself.
    if (inode_is(inode, S_IFDIR))
        for (inode_t *d = to_dir; ; d = d->parent) {
            if (d == inode) return -EINVAL;
            if (d == root) break;
        }
    if (existing) {
        bool dir = inode_is(existing, S_IFDIR);
        if (dir != inode_is(inode, S_IFDIR)) return dir ? -EISDIR : -ENOTDIR;
        int err = vfs_unlink(to_dir, to, dir);
        if (err) return err;
    }
    inode->nlink++;  // keep it alive while it has no name
    remove_entry(from_dir, from);
    add_entry(to_dir, to, inode);
    inode->nlink--;
    store_note_rename(from_dir, from, to_dir, to, inode);
    return 0;
}

// Makes sure a file's data is ours to change and has room for size bytes.
static void reserve(inode_t *file, uint64_t size) {
    if (!file->borrowed && size <= file->capacity) return;
    uint64_t capacity = file->borrowed ? size : file->capacity * 2;
    if (capacity < size) capacity = size;
    if (capacity < 64) capacity = 64;
    if (file->borrowed) {
        uint8_t *copy = kmalloc(capacity);
        memcpy(copy, file->data, file->size);
        file->data = copy;
        file->borrowed = false;
    } else {
        file->data = krealloc(file->data, capacity);
    }
    file->capacity = capacity;
}

int64_t vfs_read(inode_t *file, uint64_t pos, void *buf, uint64_t len) {
    if (pos >= file->size) return 0;
    if (len > file->size - pos) len = file->size - pos;
    memcpy(buf, file->data + pos, len);
    return (int64_t)len;
}

int64_t vfs_write(inode_t *file, uint64_t pos, const void *buf, uint64_t len) {
    if (!len) return 0;
    if (pos + len < pos) return -EINVAL;
    reserve(file, pos + len);
    if (pos > file->size) memset(file->data + file->size, 0, pos - file->size);  // a hole reads as zeros
    memcpy(file->data + pos, buf, len);
    if (pos + len > file->size) file->size = pos + len;
    file->mtime = (int64_t)rtc_now();
    store_note_write(file, pos, buf, len);
    return (int64_t)len;
}

int vfs_truncate(inode_t *file, uint64_t size) {
    if (size > file->size) {
        reserve(file, size);
        memset(file->data + file->size, 0, size - file->size);
    } else if (file->borrowed && size < file->size) {
        reserve(file, size);
    }
    file->size = size;
    file->mtime = (int64_t)rtc_now();
    store_note_truncate(file);
    return 0;
}

void vfs_set_mode(inode_t *inode, uint32_t permissions) {
    inode->mode = (inode->mode & S_IFMT) | (permissions & 07777);
    store_note_attr(inode);
}

void vfs_set_mtime(inode_t *inode, int64_t mtime) {
    inode->mtime = mtime;
    store_note_attr(inode);
}

bool vfs_next(inode_t *dir, void **cursor, const char **name, inode_t **inode) {
    struct dir_entry *e = *cursor ? ((struct dir_entry *)*cursor)->next : dir->entries;
    if (!e) return false;
    *cursor = e;
    *name = e->name;
    *inode = e->inode;
    return true;
}

bool vfs_entry(inode_t *dir, uint64_t index, const char **name, inode_t **inode) {
    if (index == 0) { *name = "."; *inode = dir; return true; }
    if (index == 1) { *name = ".."; *inode = dir->parent; return true; }
    struct dir_entry *e = dir->entries;
    for (uint64_t i = 2; e && i < index; i++) e = e->next;
    if (!e) return false;
    *name = e->name;
    *inode = e->inode;
    return true;
}

int vfs_path(inode_t *dir, char *buf, size_t size) {
    // Built backwards from the directory up to the root.
    char *tmp = kmalloc(PATH_MAX);
    size_t at = PATH_MAX - 1;
    tmp[at] = '\0';
    int result = 0;
    for (inode_t *d = dir; d != root; d = d->parent) {
        const char *name = NULL;
        for (struct dir_entry *e = d->parent ? d->parent->entries : NULL; e; e = e->next)
            if (e->inode == d) name = e->name;
        size_t n = name ? strlen(name) : 0;
        if (!name || n + 1 > at) { result = -ENOENT; break; }
        at -= n;
        memcpy(tmp + at, name, n);
        tmp[--at] = '/';
    }
    if (result == 0) {
        if (at == PATH_MAX - 1) tmp[--at] = '/';
        size_t n = PATH_MAX - at;
        if (n > size) result = -ERANGE;
        else { memcpy(buf, tmp + at, n); result = (int)n; }
    }
    kfree(tmp);
    return result;
}

// ---- setting up ----

static inode_t *make_dirs(const char *path, char *leaf) {
    inode_t *dir = root;
    while (*path == '/') path++;
    for (;;) {
        const char *slash = strchr(path, '/');
        if (!slash) {
            memcpy(leaf, path, strlen(path) + 1);
            return dir;
        }
        char name[256];
        size_t n = (size_t)(slash - path);
        memcpy(name, path, n);
        name[n] = '\0';
        inode_t *next = vfs_find(dir, name);
        if (!next) vfs_create(dir, name, S_IFDIR | 0755, &next);
        dir = next;
        path = slash + 1;
    }
}

inode_t *vfs_add_file(const char *path, const void *data, uint64_t size, uint32_t mode, bool borrowed) {
    char leaf[256];
    inode_t *dir = make_dirs(path, leaf), *file;
    if (vfs_create(dir, leaf, mode, &file) != 0) return NULL;
    if (borrowed) {
        file->data = (uint8_t *)data;
        file->size = file->capacity = size;
        file->borrowed = true;
    } else if (size) {
        vfs_write(file, 0, data, size);
    }
    return file;
}

void vfs_set_link(const char *path, const char *target) {
    char leaf[256];
    inode_t *dir = make_dirs(path, leaf);
    if (vfs_find(dir, leaf)) vfs_unlink(dir, leaf, false);
    vfs_symlink(dir, leaf, target);
}

static void add_text(const char *path, const char *text) {
    vfs_add_file(path, text, strlen(text), S_IFREG | 0644, false);
}

static void add_device(const char *path, int dev) {
    inode_t *node = vfs_add_file(path, NULL, 0, S_IFCHR | 0666, false);
    if (node) node->dev = dev;
}

// The root filesystem image made by tools/mkroot.py: a table of entries,
// their paths, then the contents of each file on a page boundary. Files are
// not copied; the tree points into the image.
struct root_entry {
    uint32_t mode, name;
    uint64_t data, size, mtime;
};

static void unpack_root(const uint8_t *image, uint64_t size) {
    uint32_t version, count;
    if (size < 16 || memcmp(image, "CONJROOT", 8) != 0) {
        kprintf("vfs: /boot/root.img is not a root filesystem image\n");
        return;
    }
    memcpy(&version, image + 8, 4);
    memcpy(&count, image + 12, 4);
    if (version != 1 || count > (size - 16) / sizeof(struct root_entry)) {
        kprintf("vfs: /boot/root.img is damaged, or made by a different version\n");
        return;
    }
    const struct root_entry *entry = (const void *)(image + 16);
    unsigned added = 0;
    for (uint32_t i = 0; i < count; i++) {
        const struct root_entry *e = &entry[i];
        if (e->name >= size || (e->size && (e->data > size || e->size > size - e->data))) continue;
        const char *path = (const char *)image + e->name;
        char leaf[256];
        inode_t *dir, *node;
        // Entries are sorted, so the directory an entry goes in is already there.
        if (vfs_lookup_parent(root, path, &dir, leaf) != 0 || vfs_find(dir, leaf)) continue;
        if ((e->mode & S_IFMT) == S_IFLNK) {
            char target[1024];
            if (e->size >= sizeof target) continue;
            memcpy(target, image + e->data, e->size);
            target[e->size] = '\0';
            if (vfs_symlink(dir, leaf, target) == 0) added++;
            continue;
        }
        if ((e->mode & S_IFMT) != S_IFDIR && (e->mode & S_IFMT) != S_IFREG) continue;
        if (vfs_create(dir, leaf, e->mode, &node) != 0) continue;
        if (inode_is(node, S_IFREG)) {
            node->data = (uint8_t *)(image + e->data);
            node->size = node->capacity = e->size;
            node->borrowed = true;
            node->mtime = (int64_t)e->mtime;
        }
        added++;
    }
    kprintf("vfs: root filesystem image: %u files and directories, %lu MiB\n", added, size >> 20);
}

void vfs_init(void) {
    root = new_inode(S_IFDIR | 0755);
    root->nlink = 2;
    root->parent = root;

    static const char *const dirs[] = {"/bin/", "/dev/", "/etc/", "/home/", "/proc/self/fd/", "/root/", "/tmp/", "/usr/bin/", "/var/tmp/"};
    char leaf[256];
    for (unsigned i = 0; i < sizeof dirs / sizeof dirs[0]; i++) make_dirs(dirs[i], leaf);

    // Everything the bootloader loaded appears under its own path, and
    // programs from /boot/bin are also in /bin, where they are looked for.
    for (unsigned i = 0; i < boot_file_count(); i++) {
        uint64_t size;
        const void *data = boot_file_data(i, &size);
        const char *path = boot_file_path(i);
        if (strcmp(path, "/boot/root.img") == 0) {
            unpack_root(data, size);
            continue;
        }
        bool program = strncmp(path, "/boot/bin/", 10) == 0;
        inode_t *file = vfs_add_file(path, data, size, S_IFREG | (program ? 0755 : 0644), true);
        if (file && program) vfs_link(vfs_find(root, "bin"), path + 10, file);
    }

    add_device("/dev/null", DEV_NULL);
    add_device("/dev/zero", DEV_ZERO);
    add_device("/dev/full", DEV_FULL);
    add_device("/dev/random", DEV_RANDOM);
    add_device("/dev/urandom", DEV_RANDOM);
    add_device("/dev/tty", DEV_TTY);
    add_device("/dev/console", DEV_TTY);
    add_device("/dev/conjure", DEV_CONTROL);
    for (int i = 0; i < 4; i++) {
        char path[16];
        ksnprintf(path, sizeof path, "/dev/tty%d", i + 1);
        add_device(path, DEV_TTY1 + i);
    }
    vfs_set_link("/dev/stdin", "/dev/tty");
    vfs_set_link("/dev/stdout", "/dev/tty");
    vfs_set_link("/dev/stderr", "/dev/tty");
    vfs_set_link("/dev/fd", "/proc/self/fd");

    add_text("/etc/passwd", "root:x:0:0:root:/root:/bin/sh\n");
    add_text("/etc/group", "root:x:0:\n");
    add_text("/etc/hostname", "conjureos\n");
    add_text("/etc/os-release", "NAME=\"ConjureOS\"\nID=conjureos\nPRETTY_NAME=\"ConjureOS\"\n");
    add_text("/proc/version", "Linux version 6.1.0-conjureos (ConjureOS)\n");
    add_text("/proc/cpuinfo", "processor\t: 0\nvendor_id\t: GenuineIntel\nmodel name\t: ConjureOS virtual processor\n\n");
    add_text("/proc/mounts", "none / tmpfs rw 0 0\n");
    add_text("/proc/filesystems", "nodev\ttmpfs\n");
    add_text("/proc/self/cgroup", "0::/\n");
    add_text("/proc/sys/kernel/osrelease", "6.1.0-conjureos\n");
    add_text("/proc/sys/kernel/pid_max", "4194304\n");
    add_text("/proc/sys/vm/overcommit_memory", "0\n");
    add_text("/proc/sys/vm/max_map_count", "65530\n");
    add_text("/sys/devices/system/cpu/online", "0\n");
    add_text("/sys/devices/system/cpu/possible", "0\n");
    add_text("/sys/devices/system/cpu/present", "0\n");
    add_text("/etc/hosts", "127.0.0.1 localhost conjureos\n");
    add_text("/etc/nsswitch.conf", "passwd: files\ngroup: files\nhosts: files dns\n");
    // These describe whoever reads them, at that moment (proc.c).
    static const struct { const char *path; int which; } live[] = {
        {"/proc/self/maps", PROC_MAPS}, {"/proc/self/status", PROC_STATUS}, {"/proc/self/stat", PROC_STAT}, {"/proc/self/statm", PROC_STATM},
        {"/proc/meminfo", PROC_MEMINFO}, {"/proc/uptime", PROC_UPTIME}, {"/proc/loadavg", PROC_LOADAVG},
        {"/proc/stat", PROC_CPU_STAT}, {"/etc/resolv.conf", PROC_RESOLV}, {"/proc/conjure", PROC_CONJURE},
    };
    for (unsigned i = 0; i < sizeof live / sizeof live[0]; i++) {
        inode_t *node = vfs_add_file(live[i].path, NULL, 0, S_IFREG | 0444, false);
        if (node) node->dev = live[i].which;
    }

    // The certificate authorities TLS libraries trust, where they look for them.
    if (vfs_lookup(root, "/boot/py/ca-certificates.crt", true, &(inode_t *){0}) == 0) {
        inode_t *existing;
        if (vfs_lookup(root, "/etc/ssl/certs/ca-certificates.crt", false, &existing) != 0)
            vfs_set_link("/etc/ssl/certs/ca-certificates.crt", "/boot/py/ca-certificates.crt");
        if (vfs_lookup(root, "/etc/ssl/cert.pem", false, &existing) != 0) vfs_set_link("/etc/ssl/cert.pem", "certs/ca-certificates.crt");
        // OpenSSL as Debian and Ubuntu build it looks under /usr/lib/ssl.
        if (vfs_lookup(root, "/usr/lib/ssl/cert.pem", false, &existing) != 0)
            vfs_set_link("/usr/lib/ssl/cert.pem", "/etc/ssl/certs/ca-certificates.crt");
    }

    // bash, if the root filesystem image brought one, where scripts expect it.
    {
        inode_t *found;
        if (vfs_lookup(root, "/usr/bin/bash", true, &found) == 0 && vfs_lookup(root, "/bin/bash", false, &found) != 0)
            vfs_set_link("/bin/bash", "/usr/bin/bash");
    }

    // busybox is many commands in one program, chosen by the name it is run
    // under; give each its name.
    if (vfs_find(vfs_find(root, "bin"), "busybox")) {
        static const char *const applets[] = {
            "sh", "ash", "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "ln", "touch", "echo", "printf", "pwd",
            "head", "tail", "wc", "sort", "uniq", "grep", "sed", "awk", "cut", "tr", "tee", "find", "xargs", "env",
            "date", "sleep", "true", "false", "test", "expr", "seq", "basename", "dirname", "du", "df", "stat",
            "chmod", "uname", "hostname", "id", "whoami", "clear", "more", "less", "vi", "hexdump", "od", "md5sum",
            "sha256sum", "cal", "which", "yes", "dd", "tar", "gzip", "gunzip", "free", "uptime", "ps", "kill",
            "[", "[[", "base64", "bc", "chgrp", "chown", "cksum", "cmp", "comm", "diff", "ed", "fold", "install",
            "killall", "mktemp", "nl", "nohup", "nproc", "paste", "patch", "pgrep", "pkill", "printenv",
            "readlink", "realpath", "reset", "rev", "setsid", "sha1sum", "sha512sum", "shuf", "split", "strings",
            "stty", "sync", "tac", "time", "timeout", "top", "tree", "truncate", "tty", "unzip", "usleep", "watch",
            "xxd", "zcat",
        };
        for (unsigned i = 0; i < sizeof applets / sizeof applets[0]; i++) {
            char path[32];
            ksnprintf(path, sizeof path, "/bin/%s", applets[i]);
            vfs_set_link(path, "busybox");
        }
        vfs_set_link("/usr/bin/env", "/bin/busybox");  // where scripts expect to find it
    }
}
