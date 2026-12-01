#pragma once
#include <stddef.h>

_Noreturn void abort(void);

int atoi(const char *s);
long strtol(const char *s, char **end, int base);
int abs(int v);
