/* qjs shim: <time.h> — civil-calendar conversions for Date, on a wall clock derived
 * from the 100 Hz monotonic tick (qjs_shim.c). No RTC syscall exists in ring 3, so the
 * absolute base is a fixed boot epoch; deltas (Date.now() differences) are exact. */
#ifndef QJS_SHIM_TIME_H
#define QJS_SHIM_TIME_H
#include <stddef.h>
#include <stdint.h>

typedef long time_t;
typedef int  clockid_t;

#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

struct timespec { time_t tv_sec; long tv_nsec; };

struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff;
    const char *tm_zone;
};

time_t time(time_t *t);
struct tm *gmtime_r(const time_t *t, struct tm *out);
struct tm *localtime_r(const time_t *t, struct tm *out);
time_t mktime(struct tm *tm);
int clock_gettime(clockid_t id, struct timespec *ts);
#endif
