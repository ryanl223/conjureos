#include "io.h"
#include "lib.h"
#include "linux/errno.h"
#include "linux/process.h"

// Signals: who they go to, what they do by default, and running a program's
// own handler for one on its stack, with the frame Linux programs expect.

#define SIGINT  2
#define SIGKILL 9
#define SIGSEGV 11
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19

#define SIG_DFL 0
#define SIG_IGN 1

#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SA_RESTART   0x10000000

#define BIT(sig) (1ULL << ((sig) - 1))
#define UNBLOCKABLE (BIT(SIGKILL) | BIT(SIGSTOP))

// Signals whose default is to be ignored: a child's news, being continued,
// urgent data, a change in the terminal's size.
static bool default_ignored(int sig) {
    return sig == SIGCHLD || sig == SIGCONT || sig == 23 || sig == 28;
}

// And those whose default is to stop the process: SIGSTOP, the terminal's
// Ctrl-Z, and reading from or writing to the terminal from the background.
static bool stops(int sig) {
    return sig >= SIGSTOP && sig <= 22;
}
#define STOPPERS (BIT(19) | BIT(20) | BIT(21) | BIT(22))

// Is there anyone to notice a process stopping and set it going again? Its
// parent, if that is in the same session (a shell, of its job). Without
// one a stop would be for ever, so there is none.
static bool can_be_stopped(const process_t *p) {
    const process_t *parent = p->ppid ? process_find(p->ppid) : NULL;
    return parent && parent->sid == p->sid;
}

bool signal_would_stop(const process_t *p, int sig) {
    return stops(sig) && can_be_stopped(p) && (sig == SIGSTOP || (p->sighand->actions[sig].handler == SIG_DFL && !(p->blocked & BIT(sig))));
}

void signal_send_thread(process_t *t, int sig) {
    if (!t || !process_alive(t) || sig < 1 || sig > NSIG) return;
    // Being continued or killed takes effect as it is sent, since a stopped
    // process is not there to receive anything; and continuing cancels any
    // stop on its way, as stopping does any continuing.
    if (sig == SIGCONT || sig == SIGKILL) {
        if (process_stopped(t)) process_continue(t, sig == SIGCONT);
        if (sig == SIGCONT)
            for (process_t *q = process_first(); q; q = q->next)
                if (q->tgid == t->tgid) q->pending &= ~STOPPERS;
    } else if (stops(sig)) {
        for (process_t *q = process_first(); q; q = q->next)
            if (q->tgid == t->tgid) q->pending &= ~BIT(SIGCONT);
    }
    // A signal that would be ignored is dropped here, unless it is blocked:
    // then it waits, for a program may be collecting it with sigtimedwait.
    uint64_t handler = t->sighand->actions[sig].handler;
    bool ignored = handler == SIG_IGN || (handler == SIG_DFL && default_ignored(sig));
    if (sig != SIGKILL && ignored && !(t->blocked & BIT(sig))) return;
    t->pending |= BIT(sig);
}

// A signal for a process goes to one of its threads: one that has not
// blocked it if there is one, and the thread named if that will do.
void signal_send(process_t *p, int sig) {
    if (!p || sig < 1 || sig > NSIG) return;
    process_t *target = NULL;
    for (process_t *q = process_first(); q; q = q->next) {
        if (q->tgid != p->tgid || !process_alive(q)) continue;
        bool open = !(q->blocked & BIT(sig));
        if (!target || (open && ((target->blocked & BIT(sig)) || q == p))) target = q;
    }
    signal_send_thread(target, sig);
}

// Has this process not ended yet? Asked of its leader.
static bool running(const process_t *p) {
    return p->pid == p->tgid && p->state != PROC_ZOMBIE && p->state != PROC_DEAD;
}

int signal_send_group(int pgid, int sig) {
    int count = 0;
    for (process_t *p = process_first(); p; p = p->next)
        if (p->pgid == pgid && running(p)) {
            signal_send(p, sig);
            count++;
        }
    return count;
}

bool signal_deliverable(const process_t *p) {
    return (p->pending & (~p->blocked | UNBLOCKABLE)) != 0;
}

void signal_reset_for_exec(process_t *p) {
    // Handlers were code in the old program; ignored signals stay ignored.
    for (int sig = 1; sig <= NSIG; sig++)
        if (p->sighand->actions[sig].handler != SIG_IGN) memset(&p->sighand->actions[sig], 0, sizeof p->sighand->actions[sig]);
}

// What the handler finds on its stack, as on Linux: where to return to, the
// interrupted context, and details of the signal.
struct sigcontext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
};

struct ucontext {
    uint64_t flags, link;
    uint64_t stack_sp;
    int32_t stack_flags, pad;
    uint64_t stack_size;
    struct sigcontext mc;
    uint64_t sigmask;
};

struct sigframe {
    uint64_t return_address;  // the C library's stub that calls rt_sigreturn
    struct ucontext uc;
    uint8_t info[128];
};

// Arranges for the process to run its handler next. False if its stack
// cannot take the frame.
static bool push_frame(process_t *p, int sig, const struct sigaction_k *action) {
    struct user_regs *r = &p->regs;
    uint64_t fp = (r->rsp - 128 - 512) & ~63ULL;  // below the red zone: the floating-point state
    uint64_t at = ((fp - sizeof(struct sigframe)) & ~15ULL) - 8;
    if (!process_range_ok(p, at, r->rsp - at, true)) return false;

    struct sigframe *frame = (struct sigframe *)at;
    memset(frame, 0, sizeof *frame);
    memcpy((void *)fp, p->fpu, 512);
    frame->return_address = action->restorer;
    struct sigcontext *mc = &frame->uc.mc;
    mc->r8 = r->r8, mc->r9 = r->r9, mc->r10 = r->r10, mc->r11 = r->r11;
    mc->r12 = r->r12, mc->r13 = r->r13, mc->r14 = r->r14, mc->r15 = r->r15;
    mc->rdi = r->rdi, mc->rsi = r->rsi, mc->rbp = r->rbp, mc->rbx = r->rbx;
    mc->rdx = r->rdx, mc->rax = r->rax, mc->rcx = r->rcx, mc->rsp = r->rsp;
    mc->rip = r->rip, mc->eflags = r->rflags;
    mc->cs = (uint16_t)r->cs, mc->ss = (uint16_t)r->ss;
    mc->fpstate = fp;
    frame->uc.sigmask = p->in_sigsuspend ? p->saved_blocked : p->blocked;
    memcpy(frame->info, &sig, 4);  // si_signo; the rest is zero: sent by nobody in particular

    r->rip = action->handler;
    r->rsp = at;
    r->rdi = (uint64_t)sig;
    r->rsi = (uint64_t)frame->info;
    r->rdx = (uint64_t)&frame->uc;
    r->rax = 0;
    r->rflags &= ~0x400ULL;  // handlers start with the direction flag clear
    return true;
}

bool signal_deliver(process_t *p) {
    for (;;) {
        uint64_t ready = p->pending & (~p->blocked | UNBLOCKABLE);
        if (!ready) return true;
        int sig = __builtin_ctzll(ready) + 1;
        p->pending &= ~BIT(sig);
        struct sigaction_k action = p->sighand->actions[sig];
        if (sig != SIGKILL && (action.handler == SIG_IGN || (action.handler == SIG_DFL && default_ignored(sig)))) continue;
        if (stops(sig) && (sig == SIGSTOP || action.handler == SIG_DFL)) {
            if (!can_be_stopped(p)) continue;
            process_stop(p, sig);
            return false;  // not to run until it is continued
        }
        if (sig == SIGKILL || action.handler == SIG_DFL) {
            process_end(p, sig);
            return false;
        }

        // A system call that was waiting gives up with EINTR, unless the
        // handler asked for such calls to be picked up again afterwards.
        if (p->restarting) {
            if (p->in_sigsuspend || !(action.flags & SA_RESTART)) {
                p->regs.rip += 2;
                p->regs.rax = (uint64_t)-EINTR;
            }
            p->restarting = false;
            p->timeout_at = 0;
        }
        p->state = PROC_RUNNABLE;
        if (!push_frame(p, sig, &action)) {
            process_end(p, SIGSEGV);
            return false;
        }
        p->in_sigsuspend = false;
        p->blocked |= action.mask | ((action.flags & SA_NODEFER) ? 0 : BIT(sig));
        p->blocked &= ~UNBLOCKABLE;
        if (action.flags & SA_RESETHAND) p->sighand->actions[sig].handler = SIG_DFL;
        return true;  // one handler at a time; anything else waits for the next return to user mode
    }
}

int64_t signal_return(struct user_regs *r) {
    // The handler's return popped the return address, so the frame starts
    // just below the stack pointer.
    uint64_t at = r->rsp - 8;
    if (!process_range_ok(current, at, sizeof(struct sigframe), false)) process_exit(SIGSEGV);
    const struct sigframe *frame = (const struct sigframe *)at;
    const struct sigcontext *mc = &frame->uc.mc;
    r->r8 = mc->r8, r->r9 = mc->r9, r->r10 = mc->r10, r->r11 = mc->r11;
    r->r12 = mc->r12, r->r13 = mc->r13, r->r14 = mc->r14, r->r15 = mc->r15;
    r->rdi = mc->rdi, r->rsi = mc->rsi, r->rbp = mc->rbp, r->rbx = mc->rbx;
    r->rdx = mc->rdx, r->rax = mc->rax, r->rcx = mc->rcx, r->rsp = mc->rsp;
    r->rip = mc->rip;
    r->rflags = (mc->eflags & 0xcd5) | 0x202;  // only the arithmetic flags are the program's to set
    current->blocked = frame->uc.sigmask & ~UNBLOCKABLE;

    if (mc->fpstate && process_range_ok(current, mc->fpstate, 512, false)) {
        static uint8_t image[512] __attribute__((aligned(16)));
        memcpy(image, (const void *)mc->fpstate, 512);
        uint32_t mxcsr;
        memcpy(&mxcsr, image + 24, 4);
        mxcsr &= 0xffbf;  // bits the CPU would refuse
        memcpy(image + 24, &mxcsr, 4);
        __asm__ volatile("fxrstor %0" : : "m"(image));
    }
    return -EKEEPREGS;
}

int64_t signal_action(int sig, uint64_t act, uint64_t old) {
    if (sig < 1 || sig > NSIG) return -EINVAL;
    if (old) {
        if (!process_range_ok(current, old, 32, true)) return -EFAULT;
        memcpy((void *)old, &current->sighand->actions[sig], 32);
    }
    if (act) {
        if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
        if (!process_range_ok(current, act, 32, false)) return -EFAULT;
        memcpy(&current->sighand->actions[sig], (const void *)act, 32);
    }
    return 0;
}

int64_t signal_mask(int how, uint64_t set, uint64_t old) {
    uint64_t before = current->blocked;
    if (set) {
        if (!process_range_ok(current, set, 8, false)) return -EFAULT;
        uint64_t mask = *(const uint64_t *)set;
        if (how == 0) current->blocked |= mask;        // SIG_BLOCK
        else if (how == 1) current->blocked &= ~mask;  // SIG_UNBLOCK
        else if (how == 2) current->blocked = mask;    // SIG_SETMASK
        else return -EINVAL;
        current->blocked &= ~UNBLOCKABLE;
    }
    if (old) {
        if (!process_range_ok(current, old, 8, true)) return -EFAULT;
        *(uint64_t *)old = before;
    }
    return 0;
}

int64_t signal_pending(uint64_t out) {
    if (!process_range_ok(current, out, 8, true)) return -EFAULT;
    *(uint64_t *)out = current->pending & current->blocked;
    return 0;
}

int64_t signal_suspend(uint64_t mask) {
    if (!process_range_ok(current, mask, 8, false)) return -EFAULT;
    if (!current->in_sigsuspend) {
        current->saved_blocked = current->blocked;
        current->in_sigsuspend = true;
    }
    current->blocked = *(const uint64_t *)mask & ~UNBLOCKABLE;
    process_block(WAIT_SIGNAL);
    return -ERESTARTSYS;
}

// Waits for one of a set of signals, which the caller has normally blocked,
// and takes it without any handler running. Returns the signal, or -EAGAIN
// when the time is up.
int64_t signal_timedwait(uint64_t set, uint64_t info, int64_t timeout_us) {
    if (!process_range_ok(current, set, 8, false) || (info && !process_range_ok(current, info, 128, true))) return -EFAULT;
    uint64_t have = current->pending & *(const uint64_t *)set & ~UNBLOCKABLE;
    if (have) {
        int sig = __builtin_ctzll(have) + 1;
        current->pending &= ~BIT(sig);
        current->timeout_at = 0;
        if (info) {
            memset((void *)info, 0, 128);
            memcpy((void *)info, &sig, 4);
        }
        return sig;
    }
    if (timeout_us == 0) return -EAGAIN;
    int64_t waited = process_wait_retry(timeout_us);
    return waited == 0 ? -EAGAIN : waited;
}

int64_t signal_kill(int64_t pid, int sig) {
    if (sig < 0 || sig > NSIG) return -EINVAL;
    int count = 0;
    if (pid > 0) {
        process_t *p = process_find((int)pid);
        if (p && running(p)) {
            signal_send(p, sig);
            count = 1;
        }
    } else if (pid == -1) {
        for (process_t *p = process_first(); p; p = p->next)
            if (p->tgid != current->tgid && running(p)) {
                signal_send(p, sig);
                count++;
            }
    } else {
        count = signal_send_group(pid == 0 ? current->pgid : (int)-pid, sig);
    }
    return count ? 0 : -ESRCH;
}

int64_t signal_kill_thread(int tid, int sig) {
    if (sig < 0 || sig > NSIG) return -EINVAL;
    process_t *t = process_find(tid);
    if (!t || !process_alive(t)) return -ESRCH;
    signal_send_thread(t, sig);
    return 0;
}
