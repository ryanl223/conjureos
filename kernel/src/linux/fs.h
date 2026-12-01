#pragma once
#include <stdint.h>
#include "linux/vfs.h"

// File descriptors and the file system calls of the running Linux process.
// Every call returns a result or a negative errno, as the system call does.

struct process;
void fs_files_init(struct process *p);   // descriptors 0-2 on the terminal, working directory /
void fs_files_fork(struct process *parent, struct process *child);
void fs_files_exec(struct process *p);   // closes what is marked close-on-exec
void fs_files_close(struct process *p);  // closes everything

int64_t fs_pipe(uint64_t out, int flags);
bool fs_pipe_ready(void *pipe, bool write);  // would a read or write on it get anywhere now?
int fs_poll_events(uint64_t fd);             // POLLIN, POLLOUT, ... as they stand now

int64_t fs_open(int64_t dirfd, uint64_t path, int flags, uint32_t mode);
int64_t fs_close(uint64_t fd);
int64_t fs_read(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_write(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_pread(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos);
int64_t fs_pwrite(uint64_t fd, uint64_t buf, uint64_t len, uint64_t pos);
int64_t fs_vector(uint64_t fd, uint64_t iov, uint64_t count, bool write);
int64_t fs_lseek(uint64_t fd, int64_t offset, int whence);
int64_t fs_stat(int64_t dirfd, uint64_t path, uint64_t out, int flags);
int64_t fs_fstat(uint64_t fd, uint64_t out);
int64_t fs_statx(int64_t dirfd, uint64_t path, int flags, uint64_t out);
int64_t fs_statfs(uint64_t out);
int64_t fs_getdents(uint64_t fd, uint64_t buf, uint64_t len);
int64_t fs_access(int64_t dirfd, uint64_t path);
int64_t fs_readlink(int64_t dirfd, uint64_t path, uint64_t buf, uint64_t len);
int64_t fs_mkdir(int64_t dirfd, uint64_t path, uint32_t mode);
int64_t fs_unlink(int64_t dirfd, uint64_t path, int flags);
int64_t fs_rename(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to);
int64_t fs_symlink(uint64_t target, int64_t dirfd, uint64_t path);
int64_t fs_link(int64_t from_dirfd, uint64_t from, int64_t to_dirfd, uint64_t to);
int64_t fs_chmod(int64_t dirfd, uint64_t path, uint32_t mode);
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
