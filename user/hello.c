// A static Linux program using the C library, to exercise ConjureOS's Linux
// compatibility: start-up, arguments, the environment, the heap, big
// allocations, floating point, the clock and terminal input.
//
//   conjure.exec('hello')              the tour
//   conjure.exec('hello', 'ask')       also reads a line from the keyboard
//   conjure.exec('hello', 'crash')     dereferences a null pointer
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    struct utsname u;
    uname(&u);
    printf("hello: a Linux program on %s (%s %s, %s)\n", u.nodename, u.sysname, u.release, u.machine);
    for (int i = 1; i < argc; i++) printf("hello: argument %d is \"%s\"\n", i, argv[i]);
    printf("hello: PATH is %s, process id %d\n", getenv("PATH"), (int)getpid());

    // Many small blocks from the heap, then one large one, which the C
    // library gets with mmap instead.
    unsigned long sum = 0;
    for (int i = 1; i <= 1000; i++) {
        char *p = malloc((size_t)i * 16);
        memset(p, i, (size_t)i * 16);
        sum += (unsigned char)p[i];
        free(p);
    }
    size_t big = 16u << 20;
    unsigned char *block = malloc(big);
    memset(block, 0x5a, big);
    for (size_t i = 0; i < big; i += 4096) sum += block[i];
    free(block);
    printf("hello: heap and a 16 MiB block work (checksum %lu)\n", sum);

    double x = 1.0;
    for (int i = 0; i < 10; i++) x = x * 1.5 + 0.25;
    printf("hello: floating point gives %.6f\n", x);

    time_t now = time(NULL);
    printf("hello: the time is %s", asctime(gmtime(&now)));

    if (argc > 1 && strcmp(argv[1], "ask") == 0) {
        char name[64];
        printf("hello: what is your name? ");
        fflush(stdout);
        if (fgets(name, sizeof name, stdin)) {
            name[strcspn(name, "\n")] = '\0';
            printf("hello: pleased to meet you, %s\n", name);
        }
    }
    if (argc > 1 && strcmp(argv[1], "crash") == 0) {
        volatile int *nowhere = NULL;
        *nowhere = 1;
    }
    return argc > 1 ? 7 : 0;
}
