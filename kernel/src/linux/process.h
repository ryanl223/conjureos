#pragma once
#include <stdbool.h>
#include <stdint.h>

// Running unmodified Linux programs. One process at a time for now, run to
// completion: there is no scheduler, no fork and no threads yet.

// The registers of the user program, as saved on every entry to the kernel.
// The layout is fixed by arch/usermode.S.
struct user_regs {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, cs, rflags, rsp, ss;
};

void linux_init(void);

// Loads a statically linked x86-64 Linux executable from memory and runs it
// until it exits. Returns its exit status (128 + signal number if it was
// killed), or a negative errno if it could not be started.
int linux_run(const char *name, const void *image, uint64_t size, int argc, const char *const argv[]);

// From the page fault handler: true if the fault was an ordinary first touch
// of the process's memory and has been dealt with.
bool linux_page_fault(uint64_t addr, uint64_t error);

// Is addr something a process fault should be blamed for (rather than a
// kernel bug)?
bool linux_owns_fault(uint64_t addr, bool from_user);

// Ends the running process as a signal would. Does not return.
_Noreturn void linux_kill(int signal, const char *what, uint64_t addr, uint64_t rip);

// Ends the running process normally. Does not return.
_Noreturn void linux_exit(int status);

// Memory calls, used by the system-call layer. Each returns an address or a
// negative errno.
int64_t linux_mmap(uint64_t addr, uint64_t len, int prot, int flags);
int64_t linux_munmap(uint64_t addr, uint64_t len);
int64_t linux_mprotect(uint64_t addr, uint64_t len, int prot);
int64_t linux_brk(uint64_t addr);
const char *linux_name(void);
void linux_syscall_reset(void);  // forget terminal input left over from the last program
