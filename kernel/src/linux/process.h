#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "linux/vfs.h"

// Running unmodified Linux programs: processes and threads, their memory,
// and the scheduler. Signals are in signal.c, the terminal in tty.c, files
// in fs.c, and the locks threads wait on in futex.c.

#define USER_TOP 0x0000800000000000ULL  // the user half of the address space ends here
#define MAX_VMAS 65536
#define MAX_FDS  1024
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

// What threads of one process share. Each is counted, and goes when the
// last thread using it does.

// An address space.
typedef struct mm {
    int refs;
    uint64_t pml4;
    vma_t *vmas;  // sorted by address, never overlapping
    int nvmas, vma_capacity;
    uint64_t brk_start, brk, mmap_next;
} mm_t;

// Open files and the working directory.
typedef struct files {
    int refs;
    struct open_file *fds[MAX_FDS];
    bool cloexec[MAX_FDS];
    inode_t *cwd;
    uint32_t umask;
} files_t;

// What each signal does.
typedef struct sighand {
    int refs;
    struct sigaction_k actions[NSIG + 1];
} sighand_t;

enum {
    PROC_RUNNABLE,
    PROC_BLOCKED,
    PROC_ZOMBIE,       // a process that has ended and waits for its parent to ask how
    PROC_DEAD,         // a thread that has ended; removed at the next opportunity
    PROC_LEADER_GONE,  // the first thread of a process, ended while others carry on
};

// What a blocked thread is waiting for.
enum { WAIT_NONE, WAIT_CHILD, WAIT_TTY, WAIT_SLEEP, WAIT_VFORK, WAIT_SIGNAL, WAIT_FUTEX, WAIT_RETRY };

// One thread. A process is one or more of these with the same tgid; the
// thread whose pid equals it is the leader, and stands for the process
// where one is waited for or signalled.
typedef struct process {
    struct process *next;
    int pid;   // of this thread
    int tgid;  // of the process: what getpid() reports
    int ppid, pgid, sid;
    int console;   // whose terminal /dev/tty is for it
    bool watched;  // the kernel started it and will ask how it ended; nobody else will
    int state;
    int exit_status;  // in the encoding wait() reports: exit code << 8, or the signal that killed it
    char name[64];
    char exe[512];    // what /proc/self/exe says while this process runs
    char cmdline[512];     // its arguments, each ended by a zero byte, as far as they fit
    uint16_t cmdline_len;
    uint64_t cpu_us;       // how long this thread has had the processor
    uint64_t started_us;   // when it began, on the clock that starts at boot

    int wait;
    int wait_pid;
    uint64_t sleep_until;  // WAIT_SLEEP, and WAIT_FUTEX when it has a time limit (0: none)
    uint64_t futex_addr;   // WAIT_FUTEX: the word waited on, which bits of it, and whether it has been woken
    uint32_t futex_bits;
    bool futex_woken;
    uint64_t timeout_at;   // deadline of a restarting call that has a timeout; 0 if none
    bool restarting;       // blocked inside a system call that will be run again
    bool vfork_done;       // has called exec, for a parent waiting in vfork

    struct user_regs regs;
    uint8_t fpu[512] __attribute__((aligned(16)));
    uint64_t fs_base;

    mm_t *mm;
    files_t *files;
    sighand_t *sighand;
    uint64_t pending, blocked;
    uint64_t saved_blocked;  // the mask to return to after sigsuspend
    bool in_sigsuspend;
    uint64_t clear_child_tid;
    // On a process's leader: stopped by a signal until another continues
    // it; which signal; whether its parent has been told of the stop; and
    // whether it has gone on since, which the parent has not been told.
    bool stopped, stop_reported, continued;
    int stop_signal;
    int wait_options;      // WAIT_CHILD: which kinds of news the wait is for
    uint64_t alarm_at, alarm_every;  // on a process's leader: when SIGALRM is next due, and how often after (0: not set)
    struct process_timer {           // likewise: the timers it has made with timer_create
        bool used;
        int signo, tid, clock;       // what to send (0: nothing), to which thread (0: the process), and the clock it runs on
        uint64_t at, every;          // in microseconds since boot; at is 0 while it is not set
    } timers[8];
} process_t;

extern process_t *current;  // the thread whose system call or fault is being handled
extern bool linux_trace;    // log every system call to the serial port

void linux_init(void);

// Starts a Linux program as a new session on a console's terminal. The
// first argument is its name: a path, or a bare name to look for in /bin
// and /usr/bin. Returns its process id, or a negative errno.
int linux_spawn(int console, int argc, const char *const argv[], const char *directory);

// Gives every thread that can run a turn. This is what makes Linux programs
// go: it has to be called over and over by whatever is waiting. Returns
// false if none had anything to do.
bool linux_step(void);

// Has a program started with linux_spawn ended? If so its record is
// cleared away and *status is its exit status (128 + signal number if it
// was killed).
bool linux_collect(int pid, int *status);

// Ends whatever is left of the session a program started.
void linux_end_session(int session);

// For the built-in prompt: runs a program on its console and waits for it,
// with the same result as linux_collect, or a negative errno.
int linux_run(const char *name, int argc, const char *const argv[]);

// From the exception handlers.
bool linux_page_fault(uint64_t addr, uint64_t error);
bool linux_owns_fault(uint64_t addr, bool from_user);
_Noreturn void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip);

// Processes.
process_t *process_first(void);
process_t *process_find(int pid);
_Noreturn void process_exit(int wait_status);          // the current process, all its threads
_Noreturn void thread_exit(int status);                // the current thread only
void process_end(process_t *p, int wait_status);       // the process p belongs to
bool process_stopped(const process_t *p);              // the process it belongs to is stopped
void process_stop(process_t *p, int sig);
void process_continue(process_t *p, bool tell);        // tell: let its parent know it went on
bool process_alive(const process_t *p);                // a thread that has not ended
void process_block(int wait);                          // then return -ERESTARTSYS
void process_sleep(uint64_t until);                    // the call completes; the process rests
void process_poll(void);                               // gives the device drivers and the terminal a turn
// For calls that wait by looking again: parks the thread until its next
// turn (returning -ERESTARTSYS), or returns 0 once the time it was willing
// to wait, in microseconds, has run out. Negative means for ever.
int64_t process_wait_retry(int64_t timeout_us);
void process_write_maps(inode_t *out);                 // the text of /proc/self/maps
uint64_t process_memory_size(const process_t *p);      // bytes of address space mapped
int64_t process_clone(struct user_regs *r, uint64_t flags, uint64_t stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls);
int64_t process_exec(struct user_regs *r, uint64_t path, uint64_t argv, uint64_t envp);
int64_t process_wait(int64_t pid, uint64_t status, int options);
// The timer that sends SIGALRM: when it should first go off and how often
// after that, in microseconds (0 and 0 to cancel). Returns what was left.
int64_t process_timer_create(int clock, uint64_t event, uint64_t id_out);
int64_t process_timer_settime(int id, int flags, uint64_t new_value, uint64_t old_value);
int64_t process_timer_gettime(int id, uint64_t value);
int64_t process_timer_delete(int id);
uint64_t process_set_alarm(uint64_t first_us, uint64_t every_us, uint64_t *was_every);
bool process_range_ok(const process_t *p, uint64_t start, uint64_t len, bool write);

// Memory calls. Each returns an address or a negative errno.
int64_t linux_mmap(uint64_t addr, uint64_t len, int prot, int flags, int64_t fd, uint64_t offset);
int64_t linux_munmap(uint64_t addr, uint64_t len);
int64_t linux_mremap(uint64_t addr, uint64_t old_len, uint64_t new_len, int flags);
int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot);
int64_t linux_madvise(uint64_t addr, uint64_t len, int advice);
int64_t linux_brk(uint64_t addr);

// Futexes: the kernel's half of the locks and condition variables threads use.
int64_t futex_call(uint64_t addr, int op, uint32_t value, uint64_t timeout, uint64_t addr2, uint32_t value3);
int futex_wake(const mm_t *mm, uint64_t addr, uint32_t count, uint32_t bits);

// Signals.
void signal_send(process_t *p, int sig);               // to the process p belongs to
void signal_send_thread(process_t *t, int sig);        // to that thread
int signal_send_group(int pgid, int sig);              // returns how many processes got it
bool signal_deliverable(const process_t *p);
bool signal_deliver(process_t *p);                     // false if the signal ended the process
void signal_reset_for_exec(process_t *p);
int64_t signal_action(int sig, uint64_t act, uint64_t old);
int64_t signal_mask(int how, uint64_t set, uint64_t old);
int64_t signal_pending(uint64_t out);
int64_t signal_suspend(uint64_t mask);
int64_t signal_timedwait(uint64_t set, uint64_t info, int64_t timeout_us);  // a negative time: for as long as it takes
bool signal_would_stop(const process_t *p, int sig);   // would sending this stop it, rather than be ignored or handled?
int64_t signal_return(struct user_regs *r);
int64_t signal_kill(int64_t pid, int sig);
int64_t signal_kill_thread(int tid, int sig);

// Event queues, counters and timers that have descriptors (event.c).
struct open_file;
void event_forget_file(struct open_file *f);
int64_t event_epoll_create(int flags);
int64_t event_epoll_ctl(uint64_t epfd, int op, uint64_t fd, uint64_t event);
int64_t event_epoll_wait(uint64_t epfd, uint64_t events, int64_t max, int64_t timeout_us);
int64_t event_eventfd(uint64_t initial, int flags);
int64_t event_inotify(int flags);
int64_t event_timerfd_create(int clock, int flags);
int64_t event_timerfd_settime(uint64_t fd, int flags, uint64_t new_value, uint64_t old_value);
int64_t event_timerfd_gettime(uint64_t fd, uint64_t value);

// Sockets (socket.c).
int64_t socket_create(int domain, int type, int protocol);
int64_t socket_pair(int domain, int type, int protocol, uint64_t out);
int64_t socket_connect(uint64_t fd, uint64_t addr, uint64_t len);
int64_t socket_bind(uint64_t fd, uint64_t addr, uint64_t len);
int64_t socket_listen(uint64_t fd, int backlog);
int64_t socket_accept(uint64_t fd, uint64_t addr, uint64_t len_ptr, int flags);
int64_t socket_sendto(uint64_t fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len);
int64_t socket_recvfrom(uint64_t fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t addr_len_ptr);
int64_t socket_message(uint64_t fd, uint64_t msg, int flags, bool sending);
int64_t socket_messages(uint64_t fd, uint64_t list, uint64_t count, int flags, bool sending);
int64_t socket_shutdown(uint64_t fd, int how);
int64_t socket_name(uint64_t fd, uint64_t addr, uint64_t len_ptr, bool peer);
int64_t socket_setopt(uint64_t fd, int level, int option, uint64_t value, uint64_t len);
int64_t socket_getopt(uint64_t fd, int level, int option, uint64_t value, uint64_t len_ptr);
uint32_t socket_dns_server(void);  // IPv4 address in network byte order, or 0
uint32_t socket_address(void);     // this machine's own, likewise
uint32_t socket_gateway(void);
const uint8_t *socket_hardware_address(void);  // six bytes, or NULL without a network card

// Files whose contents are made up when they are opened (proc.c).
enum { PROC_MAPS = 1, PROC_STATUS, PROC_STAT, PROC_MEMINFO, PROC_UPTIME, PROC_LOADAVG, PROC_CPU_STAT, PROC_RESOLV, PROC_STATM, PROC_CONJURE,
       PROC_CMDLINE, PROC_COMM, PROC_ENVIRON };
// The contents of one of those files at this moment. The number is the
// file's "dev": which file in the low byte and, above it, the process it is
// about (0: whoever is asking).
inode_t *proc_snapshot(int dev);
void proc_add(int pid);                         // /proc/PID for a new process
void proc_remove(int pid);
void proc_set_exe(int pid, const char *path);   // where /proc/PID/exe points

// The terminals, one for each console (tty.c).
void tty_reset(int console, int pgid);
void tty_poll(void);  // moves typed keys into the input of the terminal on the screen
void tty_inject(int console, const char *text);
int tty_take(int console);
void tty_flush(int console);
void tty_resized(void);
bool tty_owned(int console);
int tty_foreground(int console);  // the process group in front on it, or 0
bool tty_readable(int console);
bool tty_raw(int console);
// A note for whoever is debugging: on the screen, unless a full-screen
// program has it, and always on the serial port.
void linux_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int64_t tty_read(int console, void *buf, uint64_t len);
int64_t tty_write(int console, const void *buf, uint64_t len);
int64_t tty_ioctl(int console, uint64_t request, uint64_t arg);
