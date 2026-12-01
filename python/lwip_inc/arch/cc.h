// What lwIP needs to know about the compiler and platform.
#pragma once
#include <assert.h>
#include <stdio.h>

#define LWIP_PLATFORM_DIAG(x)   do { printf x; } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { printf("lwip: assertion failed: %s\n", x); } while (0)
#define LWIP_NO_CTYPE_H 1
