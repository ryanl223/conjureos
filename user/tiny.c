// The smallest Linux program there is: no C library, two system calls.
// Built for Linux by the host compiler and run unmodified on ConjureOS.

static long syscall3(long number, long a, long b, long c) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return ret;
}

void _start(void) {
    static const char message[] = "tiny: hello from user mode\n";
    syscall3(1, 1, (long)message, sizeof message - 1);  // write(1, message, length)
    syscall3(60, 42, 0, 0);                              // exit(42)
    for (;;) {}
}
