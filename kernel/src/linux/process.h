#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "linux/vfs.h"

// Running unmodified Linux programs: processes, their memory, and the
// scheduler. Signals are in signal.c, the terminal in tty.c, files in fs.c.

#define USER_TOP 0x0000800000000000ULL  // the user half of the address space ends here
#define MAX_VMAS 65536
#define MAX_FDS  256
#define NSIG     64

// Internal results of a system call handler, never seen by programs.
#define ERESTARTSYS 512  // it has to wait: run the call again once the wait is over
#define EKEEPREGS   513  // it replaced the registers itself (exec, sigreturn)

// The registers of a user program, as saved on every entry to the kernel.
// The layout is fixed by arch/usermode.S.
struct user_regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, cs, rflags, rsp, ss;
};

// A stretch of the address space a process may use. Pages inside one are
// given real memory the first time they are touched: zeroes, or for a
// mapping of a file, a private copy of that part of the file.
typedef struct {
    uint64_t start, end;
    int prot;
    inode_t *file;      // NULL for anonymous memory; held while mapped
    uint64_t offset;    // where in the file the mapping starts
    uint64_t file_len;  // how many bytes from start come from the file; beyond that, zeroes
} vma_t;

struct open_file;
struct sigaction_k {
    uint64_t handler, flags, restorer, mask;
};

enum { PROC_RUNNABLE, PROC_BLOCKED, PROC_ZOMBIE };

// What a blocked process is waiting for.
enum { WAIT_NONE, WAIT_CHILD, WAIT_PIPE, WAIT_TTY, WAIT_SLEEP, WAIT_VFORK, WAIT_SIGNAL, WAIT_RETRY };

typedef struct process {
    struct process *next;
    int pid, ppid, pgid, sid;
    int state;
    int exit_status;  // in the encoding wait() reports: exit code << 8, or the signal that killed it
    char name[64];
    char exe[512];    // what /proc/self/exe says while this process runs

    int wait;
    void *wait_object;
    bool wait_write;
    int wait_pid;
    uint64_t sleep_until;  // WAIT_SLEEP
    uint64_t timeout_at;   // deadline of a restarting call that has a timeout; 0 if none
    bool restarting;       // blocked inside a system call that will be run again
    bool vfork_done;       // has called exec, for a parent waiting in vfork

    struct user_regs regs;
    uint8_t fpu[512] __attribute__((aligned(16)));
    uint64_t fs_base;

    uint64_t pml4;
    vma_t *vmas;  // sorted by address, never overlapping
    int nvmas, vma_capacity;
    uint64_t brk_start, brk, mmap_next;

    struct open_file *fds[MAX_FDS];
    bool cloexec[MAX_FDS];
    inode_t *cwd;
    uint32_t umask;

    struct sigaction_k actions[NSIG + 1];
    uint64_t pending, blocked;
    uint64_t saved_blocked;  // the mask to return to after sigsuspend
    bool in_sigsuspend;
    uint64_t clear_child_tid;
} process_t;

extern process_t *current;  // the process whose system call or fault is being handled

void linux_init(void);

// Runs a statically linked x86-64 Linux executable, and whatever processes
// it starts, until it exits. The name is a path, or a bare name to look for
// in /bin and /usr/bin. Returns the exit status (128 + signal number if it
// was killed), or a negative errno if it could not be started.
int linux_run(const char *name, int argc, const char *const argv[]);

// From the exception handlers.
bool linux_page_fault(uint64_t addr, uint64_t error);
bool linux_owns_fault(uint64_t addr, bool from_user);
_Noreturn void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip);

// Processes.
process_t *process_first(void);
process_t *process_find(int pid);
_Noreturn void process_exit(int wait_status);          // the current process
void process_block(int wait, void *object);            // then return -ERESTARTSYS
void process_sleep(uint64_t until);                    // the call completes; the process rests
void process_poll(void);                               // gives the device drivers and the terminal a turn
int64_t process_fork(struct user_regs *r, uint64_t flags, uint64_t stack, uint64_t child_tid);
int64_t process_exec(struct user_regs *r, uint64_t path, uint64_t argv, uint64_t envp);
int64_t process_wait(int64_t pid, uint64_t status, int options);
bool process_range_ok(const process_t *p, uint64_t start, uint64_t len, bool write);

// Memory calls. Each returns an address or a negative errno.
int64_t linux_mmap(uint64_t addr, uint64_t len, int prot, int flags, int64_t fd, uint64_t offset);
int64_t linux_munmap(uint64_t addr, uint64_t len);
int64_t linux_mremap(uint64_t addr, uint64_t old_len, uint64_t new_len, int flags);
int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot);
int64_t linux_brk(uint64_t addr);

// Signals.
void signal_send(process_t *p, int sig);
int signal_send_group(int pgid, int sig);              // returns how many processes got it
bool signal_deliverable(const process_t *p);
bool signal_deliver(process_t *p);                     // false if the signal ended the process
void signal_reset_for_exec(process_t *p);
int64_t signal_action(int sig, uint64_t act, uint64_t old);
int64_t signal_mask(int how, uint64_t set, uint64_t old);
int64_t signal_pending(uint64_t out);
int64_t signal_suspend(uint64_t mask);
int64_t signal_return(struct user_regs *r);
int64_t signal_kill(int64_t pid, int sig);

// The terminal.
void tty_reset(int pgid);
void tty_poll(void);  // moves typed keys into the terminal's input
bool tty_readable(void);
int64_t tty_read(void *buf, uint64_t len);
int64_t tty_write(const void *buf, uint64_t len);
int64_t tty_ioctl(uint64_t request, uint64_t arg);
