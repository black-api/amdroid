/* qjs shim: <math.h> — standard names map to the project's k* primitives (src/lib/
 * kmath.c) where they exist; the rest are implemented in qjs_shim.c. Classification is
 * done with GCC builtins (pure bit ops, no libcall). */
#ifndef QJS_SHIM_MATH_H
#define QJS_SHIM_MATH_H

/* direct aliases to kmath.c */
double kfabs(double);  double ktrunc(double); double kfloor(double); double kceil(double);
double kfmod(double,double); double ksqrt(double); double kexp(double); double klog(double);
double kpow(double,double); double ksin(double); double kcos(double); double ktan(double);
double katan(double); double katan2(double,double);
#define fabs  kfabs
#define trunc ktrunc
#define floor kfloor
#define ceil  kceil
#define fmod  kfmod
#define sqrt  ksqrt
#define exp   kexp
#define log   klog
#define pow   kpow
#define sin   ksin
#define cos   kcos
#define tan   ktan
#define atan  katan
#define atan2 katan2

/* implemented in qjs_shim.c */
double asin(double);  double acos(double);
double sinh(double);  double cosh(double);  double tanh(double);
double asinh(double); double acosh(double); double atanh(double);
double cbrt(double);  double hypot(double, double);
double round(double); double log2(double);  double log10(double);
double log1p(double); double expm1(double);
double modf(double, double *);
double nan(const char *);
double copysign(double, double);
double scalbn(double, int);
double ldexp(double, int);
double frexp(double, int *);
long   lrint(double);

/* classification — GCC builtins, no library dependency */
#define isnan(x)    __builtin_isnan(x)
#define isinf(x)    __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x)  __builtin_signbit(x)
#define fpclassify(x) __builtin_fpclassify(FP_NAN,FP_INFINITE,FP_NORMAL,FP_SUBNORMAL,FP_ZERO,x)
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_NORMAL 2
#define FP_SUBNORMAL 3
#define FP_ZERO 4

#ifndef INFINITY
#define INFINITY (__builtin_inff())
#endif
#ifndef NAN
#define NAN (__builtin_nanf(""))
#endif
#ifndef HUGE_VAL
#define HUGE_VAL (__builtin_huge_val())
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#endif
