/* qjs shim: <sys/time.h> */
#ifndef QJS_SHIM_SYS_TIME_H
#define QJS_SHIM_SYS_TIME_H
#include <time.h>
struct timeval { time_t tv_sec; long tv_usec; };
int gettimeofday(struct timeval *tv, void *tz);
#endif
