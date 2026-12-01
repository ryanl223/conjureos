#pragma once

#ifdef NDEBUG
#define assert(expr) ((void)0)
#else
_Noreturn void __assert_func(const char *file, int line, const char *func, const char *expr);
#define assert(expr) ((expr) ? (void)0 : __assert_func(__FILE__, __LINE__, __func__, #expr))
#endif

#ifndef static_assert
#define static_assert _Static_assert
#endif
