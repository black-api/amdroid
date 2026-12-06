/* cpuboost.c — ask an Intel CPU for its top speed (see cpuboost.h). */
#include "amdroid/cpuboost.h"
#include "amdroid/console.h"
#include <string.h>

#define MSR_PLATFORM_INFO   0xCE
#define MSR_MISC_ENABLE     0x1A0
#define MSR_PERF_STATUS     0x198
#define MSR_PERF_CTL        0x199
#define MSR_TURBO_RATIO     0x1AD

static u64 rdmsr(u32 m){ u32 lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return ((u64)hi << 32) | lo; }
static void wrmsr(u32 m, u64 v){ __asm__ volatile("wrmsr" :: "c"(m), "a"((u32)v), "d"((u32)(v >> 32))); }

static int ratio_before = -1, ratio_after = -1, ratio_asked = -1, max_ratio = -1;
static const char *why = "not run";

int cpuboost(void){
    u32 a, b, c, d;
    a = 0; __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    if(!(b == 0x756E6547 && d == 0x49656E69 && c == 0x6C65746E)){ why = "not an Intel CPU"; return 0; }       /* "GenuineIntel" */
    a = 1; __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    u32 family = (a >> 8) & 0xF;
    if(family != 6){ why = "not an Intel Core family CPU"; return 0; }
    if(!(c & (1u << 7))){ why = "no EIST (speed steps)"; return 0; }
    if(!(d & (1u << 5))){ why = "no model-specific registers"; return 0; }

    u64 misc = rdmsr(MSR_MISC_ENABLE);
    ratio_before = (int)((rdmsr(MSR_PERF_STATUS) >> 8) & 0xFF);
    if(!(misc & (1ull << 16))){ why = "speed steps are off in the BIOS"; return 0; }
    int base = (int)((rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFF);
    int top = base;
    if(!(misc & (1ull << 38))){                     /* turbo not disabled */
        int t = (int)(rdmsr(MSR_TURBO_RATIO) & 0xFF);
        if(t > top) top = t;
    }
    max_ratio = top;
    if(top < 8 || top > 70){ why = "the CPU reports no usable top speed"; return 0; }
    wrmsr(MSR_PERF_CTL, (u64)top << 8);
    ratio_asked = top;
    for(volatile int i = 0; i < 2000000; i++) {}    /* let it settle */
    ratio_after = (int)((rdmsr(MSR_PERF_STATUS) >> 8) & 0xFF);
    why = "asked";
    console_printf("[cpu] speed ratio %d -> asked for %d (top %d), now %d (x 100 MHz)\n", ratio_before, top, top, ratio_after);
    return 0;
}

static void put(char *o, u32 cap, u32 *l, const char *s){ while(*s && *l + 1 < cap) o[(*l)++] = *s++; o[*l] = 0; }
static void putn(char *o, u32 cap, u32 *l, int v){
    char t[12]; int n = 0;
    if(v < 0){ put(o, cap, l, "?"); return; }
    if(!v) t[n++] = '0';
    while(v){ t[n++] = (char)('0' + v % 10); v /= 10; }
    char r[12]; for(int i = 0; i < n; i++) r[i] = t[n - 1 - i]; r[n] = 0;
    put(o, cap, l, r);
}
void cpuboost_report(char *out, u32 cap){
    u32 l = 0; out[0] = 0;
    put(out, cap, &l, "CPU speed: ");
    if(ratio_asked < 0){ put(out, cap, &l, "not changed ("); put(out, cap, &l, why); put(out, cap, &l, ")"); if(ratio_before >= 0){ put(out, cap, &l, ", now ratio "); putn(out, cap, &l, ratio_before); } }
    else { put(out, cap, &l, "was ratio "); putn(out, cap, &l, ratio_before); put(out, cap, &l, ", asked for "); putn(out, cap, &l, ratio_asked); put(out, cap, &l, ", now "); putn(out, cap, &l, ratio_after); put(out, cap, &l, " (x 100 MHz)"); }
    put(out, cap, &l, "\n");
}
