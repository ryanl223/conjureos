#pragma once
#include <stdint.h>
#include "linux/vfs.h"

// File descriptors and the file system calls of the running Linux process.
// Every call returns a result or a negative errno, as the system call does.

struct process;
struct files;
struct pipe;
struct open_file;

// What can be done to something that has a descriptor but is not a file in
// the tree: an event queue, a timer, a socket. None of these wait: where
// there is nothing to read or no room to write they return -EAGAIN, and
// the caller does the waiting if the descriptor is a blocking one.
typedef struct file_ops {
    int64_t (*read)(struct open_file *f, void *buf, uint64_t len);
    int64_t (*write)(struct open_file *f, const void *buf, uint64_t len);
    int (*poll)(struct open_file *f);   // the POLLIN, POLLOUT, ... bits that hold right now
    void (*close)(struct open_file *f); // the last descriptor for it has gone
    int64_t (*ioctl)(struct open_file *f, uint64_t request, uint64_t arg);
} file_ops_t;

// An open file. Descriptors made by dup or inherited across fork share one
// of these, and so share its position.
typedef struct open_file {
    inode_t *inode;
    struct pipe *pipe;      // for the two ends of a pipe; which end is in the access mode
    const file_ops_t *ops;  // for the kinds above...
    void *object;           // ...and which one it is
    uint32_t *activity;     // counts the arrivals that edge-triggered polling reports; may be NULL
    uint64_t pos;
    int flags;
    int refs;
} open_file_t;

// For the code that provides such kinds.
int64_t fs_install(const file_ops_t *ops, void *object, uint32_t mode, int flags);  // a new descriptor, or -errno
open_file_t *fs_file(uint64_t fd);
int fs_poll_file(open_file_t *f);
void fs_files_init(struct process *p);              // descriptors 0-2 on the terminal, working directory /
struct files *fs_files_copy(const struct files *from);
void fs_files_drop(struct files *files);            // closes everything, if nobody else is using them
void fs_files_exec(struct process *p);              // closes what is marked close-on-exec

int64_t fs_pipe(uint64_t out, int flags);
int fs_poll_events(uint64_t fd);             // POLLIN, POLLOUT, ... as they stand now
int64_t fs_close_range(uint64_t first, uint64_t last, int flags);

int64_t fs_open(int64_t dirfd, uint64_t path, int flags, uint32_t mode);
int64_t fs_close(uint64_t fd);
int64_t fs_read(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_write(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_pread(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos);
int64_t fs_pwrite(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos);
int64_t fs_vector(uint64_t fd, uint64_t iov, uint64_t count, bool write);
int64_t fs_vector_at(uint64_t fd, uint64_t iov, uint64_t count, int64_t pos, bool write);
int64_t fs_lseek(uint64_t fd, int64_t offset, int whence);
int64_t fs_stat(int64_t dirfd, uint64_t path, uint64_t out, int flags);
int64_t fs_fstat(uint64_t fd, uint64_t out);
int64_t fs_statx(int64_t dirfd, uint64_t path, int flags, uint64_t out);
int64_t fs_statfs(uint64_t out);
int64_t fs_getdents(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_access(int64_t dirfd, uint64_t path);
int64_t fs_readlink(int64_t dirfd, uint64_t path, uint64_t buf, uint64_t len);
int64_t fs_mkdir(int64_t dirfd, uint64_t path, uint32_t mode);
int64_t fs_mknod(int64_t dirfd, uint64_t path, uint32_t mode);  // a plain file, a named pipe, or a socket's name
int64_t fs_unlink(int64_t dirfd, uint64_t path, int flags);
int64_t fs_rename(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to);
int64_t fs_symlink(uint64_t target, int64_t dirfd, uint64_t path);
int64_t fs_link(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to);
int64_t fs_chmod(int64_t dirfd, uint64_t path, uint32_t mode);
int64_t fs_fchmod(uint64_t fd, uint32_t mode);
int64_t fs_utimens(int64_t dirfd, uint64_t path, uint64_t times, int flags);
int64_t fs_truncate(uint64_t path, uint64_t size);
int64_t fs_ftruncate(uint64_t fd, uint64_t size);
int64_t fs_fallocate(uint64_t fd, int mode, uint64_t offset, uint64_t len);
int64_t fs_chdir(uint64_t path);
int64_t fs_fchdir(uint64_t fd);
int64_t fs_getcwd(uint64_t buf, uint64_t size);
int64_t fs_dup(uint64_t fd, uint64_t lowest, bool cloexec);
int64_t fs_dup2(uint64_t fd, uint64_t to, bool cloexec);
int64_t fs_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg);
int64_t fs_ioctl(uint64_t fd, uint64_t request, uint64_t arg);
int64_t fs_umask(uint32_t mask);

// For mmap: the regular file behind a descriptor, or NULL.
inode_t *fs_regular_file(uint64_t fd);

// For starting a program: finds it by path (relative ones from dir) or, if
// search is set and the name has no slash, in /bin and /usr/bin. On success
// the inode is held (release it when done) and real_path (4096 bytes) names
// the file itself, with any symbolic links resolved.
int fs_find_program(const char *name, inode_t *dir, bool search, inode_t **out, char *real_path);
