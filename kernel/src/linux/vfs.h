#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The filesystem: one tree, held entirely in memory. It starts out holding
// the files the bootloader loaded, plus the directories and device files
// Linux programs expect, and forgets everything else at power-off.

#define S_IFMT  0170000
#define S_IFLNK 0120000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFIFO  0010000
#define S_IFSOCK 0140000

enum { DEV_NULL = 1, DEV_ZERO, DEV_FULL, DEV_RANDOM, DEV_TTY, DEV_CONTROL, DEV_TTY1 = 16 };  // DEV_TTY1 and up: /dev/tty1, /dev/tty2, ...

struct dir_entry;

typedef struct inode {
    uint32_t mode;   // type (S_IF...) and permission bits
    uint32_t nlink;  // names it has in the tree
    uint32_t refs;   // open descriptors and other users; it is freed when both reach 0
    uint64_t ino;
    uint64_t size;
    uint8_t *data;   // file contents, or a symbolic link's target
    uint64_t capacity;
    bool borrowed;   // data belongs to someone else (a boot file): copy before changing
    int dev;         // which device, for character devices
    int64_t mtime;
    struct inode *parent;       // the directory it is in (for a file with several names, the first)
    struct dir_entry *entries;  // directories only
    void *fifo;                 // a named pipe: the pipe behind the name, while anyone has it open (fs.c)
    void *listener;             // a socket's name: the socket listening there, while it does (socket.c)
    uint64_t store_id;          // its number on the data disk, if it is kept there (store.c)
    uint32_t store_mark;
} inode_t;

static inline bool inode_is(const inode_t *i, uint32_t type) { return (i->mode & S_IFMT) == type; }

void vfs_init(void);
inode_t *vfs_root(void);

// Finds the inode a path names. Relative paths start at cwd. follow_last says
// whether a symbolic link as the last component is followed. 0 or -errno.
int vfs_lookup(inode_t *cwd, const char *path, bool follow_last, inode_t **out);

// For creating or removing: finds the directory a path's last component
// would live in, and copies that component to name (256 bytes).
int vfs_lookup_parent(inode_t *cwd, const char *path, inode_t **dir, char *name);

inode_t *vfs_find(inode_t *dir, const char *name);
int vfs_create(inode_t *dir, const char *name, uint32_t mode, inode_t **out);  // a file, directory or device
int vfs_symlink(inode_t *dir, const char *name, const char *target);
int vfs_link(inode_t *dir, const char *name, inode_t *inode);
int vfs_unlink(inode_t *dir, const char *name, bool directory);
int vfs_rename(inode_t *from_dir, const char *from, inode_t *to_dir, const char *to);

int64_t vfs_read(inode_t *file, uint64_t pos, void *buf, uint64_t len);
int64_t vfs_write(inode_t *file, uint64_t pos, const void *buf, uint64_t len);
int vfs_truncate(inode_t *file, uint64_t size);

// Entries of a directory by position: 0 is ".", 1 is "..", then the rest.
bool vfs_entry(inode_t *dir, uint64_t index, const char **name, inode_t **inode);

// The same without "." and "..", one after another: start with *cursor
// NULL and call until it returns false. The directory must not change
// meanwhile.
bool vfs_next(inode_t *dir, void **cursor, const char **name, inode_t **inode);

void vfs_set_mode(inode_t *inode, uint32_t permissions);
void vfs_set_mtime(inode_t *inode, int64_t mtime);

// Writes the absolute path of a directory, or of a file by the name it was
// first given, into buf. Returns its length including the terminator,
// -ERANGE if it does not fit, or -ENOENT if it no longer has a name.
int vfs_path(inode_t *dir, char *buf, size_t size);

// Holding on to an inode that might otherwise be deleted meanwhile.
inode_t *vfs_new_unlinked(uint32_t mode);  // a file with no name; freed when released by its last holder
void vfs_hold(inode_t *inode);
void vfs_release(inode_t *inode);

// Convenience for setting things up: creates missing directories on the way.
inode_t *vfs_add_file(const char *path, const void *data, uint64_t size, uint32_t mode, bool borrowed);
void vfs_set_link(const char *path, const char *target);  // creates or retargets a symbolic link
