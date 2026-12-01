#pragma once

// Double-precision maths. The functions come from MicroPython's bundled
// libm (derived from musl); the classification macros are compiler builtins.

typedef float float_t;
typedef double double_t;

#define NAN       __builtin_nan("")
#define INFINITY  __builtin_inf()
#define HUGE_VAL  __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()

#define FP_NAN       0
#define FP_INFINITE  1
#define FP_ZERO      2
#define FP_SUBNORMAL 3
#define FP_NORMAL    4

#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
#define isnan(x)      __builtin_isnan(x)
#define isinf(x)      __builtin_isinf(x)
#define isfinite(x)   __builtin_isfinite(x)
#define isnormal(x)   __builtin_isnormal(x)
#define signbit(x)    __builtin_signbit(x)

#define nan(tag) __builtin_nan(tag)

#define M_E  2.7182818284590452354
#define M_PI 3.14159265358979323846

double acos(double), acosh(double), asin(double), asinh(double), atan(double), atan2(double, double), atanh(double);
double ceil(double), copysign(double, double), cos(double), cosh(double), erf(double), erfc(double);
double exp(double), expm1(double), fabs(double), floor(double), fmod(double, double), frexp(double, int *);
double ldexp(double, int), lgamma(double), log(double), log10(double), log1p(double), log2(double);
double modf(double, double *), nearbyint(double), pow(double, double), rint(double), round(double);
double scalbn(double, int), sin(double), sinh(double), sqrt(double), tan(double), tanh(double);
double tgamma(double), trunc(double);
