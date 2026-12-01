#include "lib.h"
#include "fbcon.h"
#include "serial.h"

// The compiler emits calls to these even in freestanding code. They use the
// string instructions so that the compiler cannot turn them back into calls
// to themselves.
void *memcpy(void *restrict dst, const void *restrict src, size_t n) {
    void *ret = dst;
    __asm__ volatile("rep movsb" : "+D"(dst), "+S"(src), "+c"(n) : : "memory");
    return ret;
}

void *memset(void *dst, int c, size_t n) {
    void *ret = dst;
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(c) : "memory");
    return ret;
}

void *memmove(void *dst, const void *src, size_t n) {
    if ((uintptr_t)dst <= (uintptr_t)src || (uintptr_t)dst >= (uintptr_t)src + n)
        return memcpy(dst, src, n);
    void *d = (uint8_t *)dst + n - 1;
    const void *s = (const uint8_t *)src + n - 1;
    __asm__ volatile("std; rep movsb; cld" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

void kputc(char c) {
    serial_putc(c);
    fbcon_putc(c);
}

// Formatting is shared by the log and by ksnprintf: characters go to a sink.
typedef void (*put_fn)(char c, void *ctx);

static void print_num(put_fn put, void *ctx, uint64_t v, unsigned base, bool upper, int width, char pad) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[24];
    int n = 0;
    do { buf[n++] = digits[v % base]; v /= base; } while (v);
    while (width-- > n) put(pad, ctx);
    while (n) put(buf[--n], ctx);
}

static void vformat(put_fn put, void *ctx, const char *fmt, va_list ap) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') { put(*fmt, ctx); continue; }
        fmt++;
        char pad = ' ';
        int width = 0, longs = 0;
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        int most = -1;  // "%.8s" and "%.*s": no more than so many characters of a string
        if (*fmt == '.') {
            fmt++;
            if (*fmt == '*') { most = va_arg(ap, int); fmt++; }
            else for (most = 0; *fmt >= '0' && *fmt <= '9'; fmt++) most = most * 10 + (*fmt - '0');
        }
        while (*fmt == 'l' || *fmt == 'z') { longs++; fmt++; }
        switch (*fmt) {
        case 'd': case 'i': {
            int64_t v = longs ? va_arg(ap, int64_t) : va_arg(ap, int);
            if (v < 0) { put('-', ctx); v = -v; width--; }
            print_num(put, ctx, (uint64_t)v, 10, false, width, pad);
            break;
        }
        case 'u': print_num(put, ctx, longs ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 10, false, width, pad); break;
        case 'x': print_num(put, ctx, longs ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16, false, width, pad); break;
        case 'X': print_num(put, ctx, longs ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16, true, width, pad); break;
        case 'p': put('0', ctx); put('x', ctx); print_num(put, ctx, (uintptr_t)va_arg(ap, void *), 16, false, 16, '0'); break;
        case 's': { const char *s = va_arg(ap, const char *); while (*s && most-- != 0) put(*s++, ctx); break; }
        case 'c': put((char)va_arg(ap, int), ctx); break;
        case '%': put('%', ctx); break;
        case '\0': return;
        default: put('%', ctx); put(*fmt, ctx); break;
        }
    }
}

static void put_log(char c, void *ctx) {
    (void)ctx;
    kputc(c);
}

void kprintf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vformat(put_log, NULL, fmt, ap);
    va_end(ap);
}

struct strbuf { char *next, *last; };

static void put_strbuf(char c, void *ctx) {
    struct strbuf *b = ctx;
    if (b->next < b->last) *b->next++ = c;
}

int kvsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    if (!size) return 0;
    struct strbuf b = {buf, buf + size - 1};
    vformat(put_strbuf, &b, fmt, ap);
    *b.next = '\0';
    return (int)(b.next - buf);
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

void halt_forever(void) {
    for (;;) __asm__ volatile("cli; hlt");
}

void panic(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    kprintf("\nPANIC: ");
    vformat(put_log, NULL, fmt, ap);
    va_end(ap);
    kputc('\n');
    halt_forever();
}
