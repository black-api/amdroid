/* qjs_shim.c — the freestanding C-library gap-fill for the vendored quickjs-ng objects.
 *
 * Husser links the project's string.c (mem/str), kmath.c (k* math primitives) and
 * heap_shim.c (kmalloc family). QuickJS needs a bit more: the transcendental math it
 * builds Math.* on, a printf-family formatter for its debug/error paths, a wall clock
 * for Date (derived from the 100 Hz monotonic tick — there is no RTC syscall in ring 3,
 * so the absolute base is fixed and only deltas are exact), and malloc_usable_size for
 * the GC's allocation accounting. Compiled with the qjs shim on the include path so the
 * types here match what QuickJS sees. */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/time.h>

/* ---- raw syscalls (same int 0x80 ABI as husser.c) ---- */
#define SYS_WRITE 1
#define SYS_TICKS 5
static long qsc(long n, long a, long b, long c){
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c)
                     : "memory", "rcx", "r11");
    return r;
}
static uint64_t qjs_ticks(void){ return (uint64_t)qsc(SYS_TICKS, 0, 0, 0); }

/* ---- stdlib ---- */
void abort(void){ qsc(2 /*SYS_EXIT*/, 134, 0, 0); for(;;) __asm__ volatile("hlt"); }
int  abs(int x){ return x < 0 ? -x : x; }
long labs(long x){ return x < 0 ? -x : x; }
long long llabs(long long x){ return x < 0 ? -x : x; }

/* kmath.c */
extern int kstrtod(const char *s, double *out, const char **end);
extern int kfmt_double(char *buf, int cap, double d);
double strtod(const char *s, char **end){
    double v = 0; const char *e = s;
    kstrtod(s, &v, &e);
    if(end) *end = (char *)e;
    return v;
}

/* ---- string ---- */
void *memchr(const void *s, int c, size_t n){
    const unsigned char *p = s, ch = (unsigned char)c;
    for(size_t i = 0; i < n; i++) if(p[i] == ch) return (void *)(p + i);
    return NULL;
}
size_t strnlen(const char *s, size_t n){
    size_t i = 0; while(i < n && s[i]) i++; return i;
}

/* ---- math built on the k* primitives ---- */
double copysign(double x, double y){ return __builtin_copysign(x, y); }
double round(double x){ return x >= 0 ? kfloor(x + 0.5) : kceil(x - 0.5); }
long   lrint(double x){ return (long)(x >= 0 ? kfloor(x + 0.5) : kceil(x - 0.5)); }
double scalbn(double x, int n){ return x * kpow(2.0, (double)n); }
double ldexp(double x, int n){ return x * kpow(2.0, (double)n); }
double frexp(double x, int *e){
    int n = 0;
    if(x == 0.0 || __builtin_isnan(x) || __builtin_isinf(x)){ *e = 0; return x; }
    double a = kfabs(x);
    while(a >= 1.0){ a *= 0.5; n++; }
    while(a < 0.5){ a *= 2.0; n--; }
    *e = n;
    return x < 0 ? -a : a;
}
double modf(double x, double *ip){ double t = ktrunc(x); *ip = t; return x - t; }
double nan(const char *tag){ (void)tag; return __builtin_nan(""); }

double hypot(double x, double y){ return ksqrt(x*x + y*y); }
double cbrt(double x){ double a = kpow(kfabs(x), 1.0/3.0); return x < 0 ? -a : a; }
double log2(double x){ return klog(x) * 1.4426950408889634074; }
double log10(double x){ return klog(x) * 0.43429448190325182765; }
double log1p(double x){ return klog(1.0 + x); }
double expm1(double x){ return kexp(x) - 1.0; }
double asin(double x){ return katan2(x, ksqrt(1.0 - x*x)); }
double acos(double x){ return katan2(ksqrt(1.0 - x*x), x); }
double sinh(double x){ return (kexp(x) - kexp(-x)) * 0.5; }
double cosh(double x){ return (kexp(x) + kexp(-x)) * 0.5; }
double tanh(double x){
    if(x > 20.0) return 1.0;
    if(x < -20.0) return -1.0;
    double e = kexp(2.0 * x);
    return (e - 1.0) / (e + 1.0);
}
double asinh(double x){ return klog(x + ksqrt(x*x + 1.0)); }
double acosh(double x){ return klog(x + ksqrt(x*x - 1.0)); }
double atanh(double x){ return 0.5 * klog((1.0 + x) / (1.0 - x)); }

/* ---- allocation accounting: heap_shim knows each block's usable size ---- */
size_t heap_usable_size(void *ptr);   /* heap_shim.c */
size_t malloc_usable_size(void *ptr){ return ptr ? heap_usable_size(ptr) : 0; }

/* ---- wall clock / Date ---- */
/* Fixed base: 2026-11-27T00:00:00Z. No RTC in ring 3, so absolute time is approximate;
 * Date.now() differences are exact (100 Hz tick). */
#define QJS_EPOCH_BASE 1764201600L
int gettimeofday(struct timeval *tv, void *tz){
    (void)tz;
    uint64_t t = qjs_ticks();
    if(tv){ tv->tv_sec = QJS_EPOCH_BASE + (long)(t / 100); tv->tv_usec = (long)((t % 100) * 10000); }
    return 0;
}
int clock_gettime(clockid_t id, struct timespec *ts){
    uint64_t t = qjs_ticks();
    if(ts){
        ts->tv_sec = (long)(t / 100) + (id == CLOCK_REALTIME ? QJS_EPOCH_BASE : 0);
        ts->tv_nsec = (long)((t % 100) * 10000000);
    }
    return 0;
}
time_t time(time_t *tp){
    time_t s = QJS_EPOCH_BASE + (time_t)(qjs_ticks() / 100);
    if(tp) *tp = s;
    return s;
}
/* epoch seconds -> civil date (UTC), Howard Hinnant's algorithm */
static void civil_from_days(long z, int *year, int *month, int *day){
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
    unsigned mp = (5*doy + 2) / 153;
    unsigned d = doy - (153*mp + 2)/5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    *year = (int)(y + (m <= 2));
    *month = (int)m;
    *day = (int)d;
}
struct tm *gmtime_r(const time_t *tp, struct tm *out){
    long secs = (long)*tp;
    long days = secs / 86400;
    long rem = secs % 86400;
    if(rem < 0){ rem += 86400; days--; }
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    out->tm_sec = (int)(rem % 60);
    out->tm_min = (int)((rem / 60) % 60);
    out->tm_hour = (int)(rem / 3600);
    out->tm_mday = d;
    out->tm_mon = m - 1;
    out->tm_year = y - 1900;
    out->tm_wday = (int)(((days % 7) + 4 + 7) % 7);   /* 1970-01-01 was Thursday */
    out->tm_yday = 0;
    out->tm_isdst = 0;
    out->tm_gmtoff = 0;
    out->tm_zone = "UTC";
    return out;
}
struct tm *localtime_r(const time_t *tp, struct tm *out){ return gmtime_r(tp, out); }
static int is_leap(int y){ return (y%4==0 && y%100!=0) || y%400==0; }
time_t mktime(struct tm *tm){
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int y = tm->tm_year + 1900;
    long days = 0;
    for(int i = 1970; i < y; i++) days += is_leap(i) ? 366 : 365;
    for(int i = 1970; i > y; i--) days -= is_leap(i-1) ? 366 : 365;
    for(int mo = 0; mo < tm->tm_mon; mo++){ days += mdays[mo]; if(mo==1 && is_leap(y)) days++; }
    days += tm->tm_mday - 1;
    return (time_t)(days*86400L + tm->tm_hour*3600L + tm->tm_min*60L + tm->tm_sec);
}

/* ---- printf family (debug / error paths only; JS number->string uses dtoa.c) ---- */
FILE *qjs_stdout = (FILE *)1;
FILE *qjs_stderr = (FILE *)2;
FILE *qjs_stdin  = (FILE *)0;

static void out_ch(char **p, char *end, size_t *n, char c){
    if(*p < end) *(*p)++ = c;
    (*n)++;
}
static void out_str(char **p, char *end, size_t *n, const char *s, int len){
    for(int i = 0; i < len; i++) out_ch(p, end, n, s[i]);
}
static int utoa_base(uint64_t v, char *buf, int base, int upper){
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char tmp[32]; int k = 0;
    if(v == 0) tmp[k++] = '0';
    while(v){ tmp[k++] = dig[v % base]; v /= base; }
    for(int i = 0; i < k; i++) buf[i] = tmp[k-1-i];
    return k;
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap){
    char *p = buf, *end = buf + (cap ? cap - 1 : 0);
    size_t n = 0;
    for(; *fmt; fmt++){
        if(*fmt != '%'){ out_ch(&p, end, &n, *fmt); continue; }
        fmt++;
        /* flags */
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0;
        for(;; fmt++){
            if(*fmt == '-') left = 1;
            else if(*fmt == '0') zero = 1;
            else if(*fmt == '+') plus = 1;
            else if(*fmt == ' ') space = 1;
            else if(*fmt == '#') alt = 1;
            else break;
        }
        /* width */
        int width = 0;
        if(*fmt == '*'){ width = va_arg(ap, int); fmt++; if(width < 0){ left = 1; width = -width; } }
        else while(*fmt >= '0' && *fmt <= '9') width = width*10 + (*fmt++ - '0');
        /* precision */
        int prec = -1;
        if(*fmt == '.'){
            fmt++; prec = 0;
            if(*fmt == '*'){ prec = va_arg(ap, int); fmt++; if(prec < 0) prec = -1; }
            else while(*fmt >= '0' && *fmt <= '9') prec = prec*10 + (*fmt++ - '0');
        }
        /* length */
        int lng = 0;    /* 1=l, 2=ll/z/t/j */
        for(;;){
            if(*fmt == 'l'){ lng = lng >= 1 ? 2 : 1; fmt++; }
            else if(*fmt == 'z' || *fmt == 't' || *fmt == 'j'){ lng = 2; fmt++; }
            else if(*fmt == 'h'){ fmt++; }
            else break;
        }
        char c = *fmt;
        char numbuf[64]; int nl; const char *prefix = ""; int plen = 0;
        switch(c){
        case '%': out_ch(&p, end, &n, '%'); break;
        case 'c': { char ch = (char)va_arg(ap, int); out_ch(&p, end, &n, ch); break; }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if(!s) s = "(null)";
            int len = prec >= 0 ? (int)strnlen(s, (size_t)prec) : (int)strlen(s);
            int pad = width - len;
            if(!left) while(pad-- > 0) out_ch(&p, end, &n, ' ');
            out_str(&p, end, &n, s, len);
            while(pad-- > 0) out_ch(&p, end, &n, ' ');
            break;
        }
        case 'd': case 'i': {
            long long v = lng == 2 ? va_arg(ap, long long) : (lng == 1 ? va_arg(ap, long) : va_arg(ap, int));
            int neg = v < 0;
            uint64_t uv = neg ? (uint64_t)(-(v+1)) + 1 : (uint64_t)v;
            nl = utoa_base(uv, numbuf, 10, 0);
            if(neg) prefix = "-", plen = 1;
            else if(plus) prefix = "+", plen = 1;
            else if(space) prefix = " ", plen = 1;
            goto emit_num;
        }
        case 'u': case 'x': case 'X': case 'o': {
            uint64_t uv = lng == 2 ? va_arg(ap, unsigned long long) : (lng == 1 ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int));
            int base = (c == 'o') ? 8 : (c == 'u') ? 10 : 16;
            nl = utoa_base(uv, numbuf, base, c == 'X');
            if(alt && uv){ if(c=='x'){ prefix="0x"; plen=2; } else if(c=='X'){ prefix="0X"; plen=2; } else if(c=='o'){ prefix="0"; plen=1; } }
            goto emit_num;
        }
        case 'p': {
            uint64_t uv = (uint64_t)(uintptr_t)va_arg(ap, void *);
            nl = utoa_base(uv, numbuf, 16, 0);
            prefix = "0x"; plen = 2;
            goto emit_num;
        }
        case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': {
            double d = va_arg(ap, double);
            nl = kfmt_double(numbuf, (int)sizeof numbuf, d);
            int pad = width - nl;
            if(!left) while(pad-- > 0) out_ch(&p, end, &n, zero ? '0' : ' ');
            out_str(&p, end, &n, numbuf, nl);
            while(pad-- > 0) out_ch(&p, end, &n, ' ');
            break;
        }
        default:
            out_ch(&p, end, &n, '%');
            if(c) out_ch(&p, end, &n, c);
            break;
        emit_num: {
            int zeros = (prec > nl) ? prec - nl : 0;
            int total = plen + zeros + nl;
            int pad = width - total;
            if(!left && !zero) while(pad-- > 0) out_ch(&p, end, &n, ' ');
            out_str(&p, end, &n, prefix, plen);
            if(!left && zero && prec < 0) while(pad-- > 0) out_ch(&p, end, &n, '0');
            while(zeros-- > 0) out_ch(&p, end, &n, '0');
            out_str(&p, end, &n, numbuf, nl);
            if(left) while(pad-- > 0) out_ch(&p, end, &n, ' ');
            break;
        }
        }
    }
    if(cap) *p = 0;
    return (int)n;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...){
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}
int sprintf(char *buf, const char *fmt, ...){
    va_list ap; va_start(ap, fmt);
    int r = vsnprintf(buf, (size_t)1 << 30, fmt, ap);
    va_end(ap);
    return r;
}
static void console_write(int fd, const char *s, int len){ qsc(SYS_WRITE, fd, (long)s, len); }
int vfprintf(FILE *f, const char *fmt, va_list ap){
    char tmp[1024];
    int r = vsnprintf(tmp, sizeof tmp, fmt, ap);
    int len = r < (int)sizeof tmp ? r : (int)sizeof tmp - 1;
    console_write(f == qjs_stderr ? 2 : 1, tmp, len);
    return r;
}
int fprintf(FILE *f, const char *fmt, ...){
    va_list ap; va_start(ap, fmt);
    int r = vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int printf(const char *fmt, ...){
    va_list ap; va_start(ap, fmt);
    int r = vfprintf(qjs_stdout, fmt, ap);
    va_end(ap);
    return r;
}
int fputc(int c, FILE *f){ char ch = (char)c; console_write(f == qjs_stderr ? 2 : 1, &ch, 1); return c; }
int putchar(int c){ return fputc(c, qjs_stdout); }
int fputs(const char *s, FILE *f){ int len = (int)strlen(s); console_write(f == qjs_stderr ? 2 : 1, s, len); return len; }
int puts(const char *s){ fputs(s, qjs_stdout); char nlch = '\n'; console_write(1, &nlch, 1); return 0; }
size_t fwrite(const void *ptr, size_t sz, size_t nmemb, FILE *f){ console_write(f == qjs_stderr ? 2 : 1, (const char *)ptr, (int)(sz*nmemb)); return nmemb; }
int fflush(FILE *f){ (void)f; return 0; }
