// Number parsing for ported code.
#include <stddef.h>

static int digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

long strtol(const char *s, char **end, int base) {
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    int negative = *s == '-';
    if (*s == '-' || *s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && digit(s[2]) < 16) {
        s += 2;
        base = 16;
    } else if (base == 0) {
        base = s[0] == '0' ? 8 : 10;
    }
    long value = 0;
    while (digit(*s) < base) value = value * base + digit(*s++);
    if (end) *end = (char *)s;
    return negative ? -value : value;
}

int atoi(const char *s) {
    return (int)strtol(s, NULL, 10);
}

int abs(int v) {
    return v < 0 ? -v : v;
}
