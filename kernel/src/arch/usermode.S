# Getting into user mode and back. The C side is in linux/process.c.

    .text

# Every entry from user mode leaves the same frame on the kernel stack: the
# general registers, then what iretq needs. It must match struct user_regs
# in linux/process.h (first pushed is highest in memory, last in the struct).
    .macro PUSH_REGS
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    .endm

    .macro POP_REGS
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    .endm

# Where the syscall instruction lands. The CPU has put the return address in
# rcx and the flags in r11, and has not switched stacks.
    .global syscall_entry
syscall_entry:
    movq %rsp, user_rsp_scratch(%rip)
    movq user_entry_stack(%rip), %rsp
    pushq $0x1b                         # user stack segment
    pushq user_rsp_scratch(%rip)
    pushq %r11                          # flags
    pushq $0x23                         # user code segment
    pushq %rcx                          # return address
    PUSH_REGS
    movq %rsp, %rdi
    call syscall_dispatch               # void syscall_dispatch(struct user_regs *)
    POP_REGS
    iretq

# The timer interrupt. Interrupts are only ever enabled in user mode, so
# this always arrives from there, on the stack named in the TSS, with the
# CPU having pushed what iretq needs: the frame is the same as a system
# call's.
    .global timer_entry
timer_entry:
    PUSH_REGS
    movq %rsp, %rdi
    call timer_interrupt                # void timer_interrupt(struct user_regs *)
    POP_REGS
    iretq

# Any other interrupt: nothing is expected, so it is ignored.
    .global ignored_interrupt_entry
ignored_interrupt_entry:
    iretq

# int user_enter(const struct user_regs *regs)
# Starts running user code with the given registers. It returns only when
# user_leave() is called, with the value passed to that.
    .global user_enter
user_enter:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, kernel_resume_rsp(%rip)
    movq %rdi, %rsp
    POP_REGS
    iretq

# void user_leave(int status)
# Abandons whatever kernel stack is in use and makes user_enter() return.
    .global user_leave
user_leave:
    movq kernel_resume_rsp(%rip), %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    movl %edi, %eax
    ret

    .bss
    .balign 8
user_rsp_scratch:   .quad 0
kernel_resume_rsp:  .quad 0

    .section .note.GNU-stack, "", @progbits
