/* bootguard.c — see include/amdroid/bootguard.h. */
#include "amdroid/bootguard.h"
#include "amdroid/console.h"
#include "amdroid/serial.h"
#include "amdroid/timer.h"
#include "amdroid/sched.h"
#include "amdroid/acpi.h"
#include "amdroid/fb.h"
#include "amdroid/logo.h"
#include <string.h>

static const char *names[BG_COUNT] = {
    "ACPI", "extra CPU cores", "IDE disk", "SATA (AHCI)", "NVMe", "SD card reader", "TPM", "Wi-Fi", "USB 3 (xHCI)", "network card", "CPU speed request"
};
/* the command-line word that turns a step off for one boot */
static const char *noflag[BG_COUNT] = { "noacpi", "nosmp", "nodisk", "nodisk", "nodisk", "nosd", "notpm", "nowifi", "noxhci", "nonet", "nocpuboost" };
/* how long a step may run before it is given up, in timer ticks (100 a second) */
static const u32 limit[BG_COUNT] = { 800, 1500, 1000, 1500, 1500, 1500, 800, 1500, 1500, 2000, 800 };

static char cmdline[256];
static u32  skip;                         /* bit per step: skipped (kept in CMOS) */
static u32  once;                         /* skipped for this boot only (menu flags, safe mode) */
static u32  tried;                        /* steps that ran this boot */
static u32  gave_up;                      /* steps given up this boot (fault / hang) */
static int  last_step = -1;               /* the step the previous boot died in; -1 none */
static int  last_vec = -1; static u32 last_rip;   /* its crash, when it left one */

/* ---- the clock chip's memory: 10 bytes, checksummed; a BIOS that uses them just resets us to "nothing happened" ---- */
#define CM_BASE 0x60
#define CM_LEN  10
#define CM_MAGIC 0xB7
static inline void outb_(u16 p, u8 v){ __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline u8 inb_(u16 p){ u8 v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static u8 cmos_rd(u8 i){ outb_(0x70, i); return inb_(0x71); }
static void cmos_wr(u8 i, u8 v){ outb_(0x70, i); outb_(0x71, v); }

static u8 st[CM_LEN];    /* [0] magic [1] step+1 running [2..3] skip mask [4] crash vector+1 [5..7] rip [8] step+1 it crashed in [9] check */
static void st_load(void){
    for(int i = 0; i < CM_LEN; i++) st[i] = cmos_rd((u8)(CM_BASE + i));
    u8 x = 0;
    for(int i = 0; i < CM_LEN - 1; i++) x ^= st[i];
    if(st[0] != CM_MAGIC || st[9] != x){ memset(st, 0, sizeof st); st[0] = CM_MAGIC; }
}
static void st_save(void){
    u8 x = 0;
    st[0] = CM_MAGIC;
    for(int i = 0; i < CM_LEN - 1; i++) x ^= st[i];
    st[9] = x;
    for(int i = 0; i < CM_LEN; i++) cmos_wr((u8)(CM_BASE + i), st[i]);
}

/* ---- the command line ---- */
void bg_cmdline(const char *s){
    u32 i = 0;
    if(s) for(; s[i] && i + 1 < sizeof cmdline; i++) cmdline[i] = s[i];
    cmdline[i] = 0;
}
int bg_flag(const char *w){
    u32 n = (u32)strlen(w);
    for(const char *p = cmdline; *p; ){
        while(*p == ' ') p++;
        const char *e = p;
        while(*e && *e != ' ') e++;
        if((u32)(e - p) == n && !memcmp(p, w, n)) return 1;
        p = e;
    }
    return 0;
}
/* the value of "word=value" ("" when absent) */
static const char *flag_val(const char *w, char *out, u32 cap){
    u32 n = (u32)strlen(w);
    out[0] = 0;
    for(const char *p = cmdline; *p; ){
        while(*p == ' ') p++;
        const char *e = p;
        while(*e && *e != ' ') e++;
        if((u32)(e - p) > n + 1 && !memcmp(p, w, n) && p[n] == '='){
            u32 l = (u32)(e - p) - n - 1;
            if(l >= cap) l = cap - 1;
            memcpy(out, p + n + 1, l); out[l] = 0;
            return out;
        }
        p = e;
    }
    return out;
}

void bg_init(void){
    st_load();
    skip = (u32)st[2] | ((u32)st[3] << 8);
    int running = (int)st[1] - 1;
    if(st[4] && st[8]){                              /* the last boot crashed and said where */
        last_vec = (int)st[4] - 1;
        last_rip = (u32)st[5] | ((u32)st[6] << 8) | ((u32)st[7] << 16);
        last_step = (int)st[8] - 1;
    } else if(running >= 0 && running < BG_COUNT){   /* it never finished this step: it hung or reset the machine */
        last_step = running;
    }
    if(last_step >= 0 && last_step < BG_COUNT) skip |= 1u << last_step; else last_step = -1;
    if(bg_flag("retry")){ skip = 0; last_step = -1; last_vec = -1; }
    if(bg_flag("safe")) once |= (1u << BG_SMP) | (1u << BG_WIFI) | (1u << BG_TPM) | (1u << BG_XHCI) | (1u << BG_CPU);
    for(int i = 0; i < BG_COUNT; i++) if(bg_flag(noflag[i])) once |= 1u << i;
    st[1] = 0; st[4] = 0; st[5] = st[6] = st[7] = 0; st[8] = 0;
    st[2] = (u8)skip; st[3] = (u8)(skip >> 8);
    st_save();
    if(skip || once){
        console_printf("[guard] left out this boot:");
        for(int i = 0; i < BG_COUNT; i++) if((skip | once) >> i & 1) console_printf(" %s", names[i]);
        console_printf("\n");
        if(last_step >= 0){
            console_printf("[guard] the last boot stopped in: %s", names[last_step]);
            if(last_vec >= 0) console_printf(" (exception %d at rip 0x%x)", last_vec, last_rip);
            console_printf("\n");
        }
    }
}

int bg_skipped(int step){ return step >= 0 && step < BG_COUNT && ((skip | once) >> step & 1); }
const char *bg_name(int step){ return step >= 0 && step < BG_COUNT ? names[step] : "?"; }
void bg_retry_all(void){
    skip = 0; last_step = -1; last_vec = -1;
    st_load(); st[2] = st[3] = 0; st[4] = st[8] = 0; st_save();
}

/* ---- running a step ---- */
static volatile int active = -1;          /* the step running now; -1 none */
static volatile u64 deadline;
static volatile int owner;                /* the process that started it */
static void *jb[5];
static volatile u64 fault_vec, fault_rip;

static void unwind(void) __attribute__((noreturn));
static void unwind(void){ __builtin_longjmp(jb, 1); }

static void give_up(int step, u64 vec, u64 rip){
    gave_up |= 1u << step;
    skip |= 1u << step;
    st_load();
    st[1] = 0;
    st[2] = (u8)skip; st[3] = (u8)(skip >> 8);
    if(vec != ~0ull){ st[4] = (u8)(vec + 1); st[5] = (u8)rip; st[6] = (u8)(rip >> 8); st[7] = (u8)(rip >> 16); st[8] = (u8)(step + 1); }
    st_save();
}

/* a deliberate fault for testing the guard: "fault=<step word>:<kind>" on the command line */
static void do_fault(const char *k){
    if(!strcmp(k, "pf")) *(volatile int *)0x7FFF0000 = 1;
    else if(!strcmp(k, "ud")) __asm__ volatile("ud2");
    else if(!strcmp(k, "gp")) __asm__ volatile("mov $0x40000000, %%ecx; xor %%eax, %%eax; xor %%edx, %%edx; wrmsr" ::: "eax", "ecx", "edx");   /* a model-specific register that is not there */
    else if(!strcmp(k, "de")) __asm__ volatile("mov $1, %%eax; xor %%edx, %%edx; xor %%ecx, %%ecx; div %%ecx" ::: "eax", "ecx", "edx");
    else if(!strcmp(k, "hang")) for(;;) __asm__ volatile("pause");
    else if(!strcmp(k, "dead")) for(;;) __asm__ volatile("cli; hlt");     /* nothing can save this one: the next boot skips it */
}
static int fault_for(const char *word, const char **kind){
    char v[24];
    flag_val("fault", v, sizeof v);
    if(!v[0]) return 0;
    u32 n = (u32)strlen(word);
    if(strncmp(v, word, n) != 0 || v[n] != ':') return 0;
    static char k[16];
    u32 i = 0;
    for(const char *p = v + n + 1; *p && i < sizeof k - 1; p++) k[i++] = *p;
    k[i] = 0;
    *kind = k;
    return 1;
}
static void selftest(int step){
    static const char *w[BG_COUNT] = { "acpi", "smp", "ide", "ahci", "nvme", "sd", "tpm", "wifi", "xhci", "nic", "cpu" };
    const char *k;
    if(!fault_for(w[step], &k)) return;
    console_printf("[guard] test fault in %s: %s\n", names[step], k);
    do_fault(k);
}
/* "fault=late:<kind>": a fault outside every guarded step, to see the crash screen */
void bg_selftest_late(void){
    const char *k;
    if(!fault_for("late", &k)) return;
    console_printf("[guard] test fault, unguarded: %s\n", k);
    do_fault(k);
}

static void cat3(char *o, u32 cap, const char *a, const char *b, const char *c){
    u32 l = 0;
    for(const char *s = a; *s && l + 1 < cap; s++) o[l++] = *s;
    for(const char *s = b; *s && l + 1 < cap; s++) o[l++] = *s;
    for(const char *s = c; *s && l + 1 < cap; s++) o[l++] = *s;
    o[l] = 0;
}

int bg_run(int step, int (*fn)(void)){
    if(step < 0 || step >= BG_COUNT) return fn();
    char msg[80];
    if(bg_skipped(step)){
        console_printf("[guard] %s: skipped\n", names[step]);
        cat3(msg, sizeof msg, "Left out: ", names[step], " (it stopped an earlier start)");
        boot_status(msg, -1);
        return BG_SKIPPED;
    }
    cat3(msg, sizeof msg, "Starting: ", names[step], "");
    boot_status(msg, -1);
    if(active >= 0){ tried |= 1u << step; return fn(); }       /* inside another guarded step: it covers this one */
    st_load(); st[1] = (u8)(step + 1); st_save();
    tried |= 1u << step;
    owner = proc_current();
    deadline = timer_ticks() + limit[step];
    if(__builtin_setjmp(jb) == 0){
        active = step;
        selftest(step);
        int r = fn();
        active = -1;
        st_load(); st[1] = 0; st_save();
        return r;
    }
    /* here after a fault or a hang */
    __asm__ volatile("sti");
    int s = active; active = -1;
    console_printf("[guard] %s: %s at rip %p - given up, the boot goes on without it\n", names[s],
                   fault_vec == 0xFFFF ? "stuck" : "stopped", (void *)fault_rip);
    give_up(s, fault_vec == 0xFFFF ? ~0ull : fault_vec, fault_rip);
    return BG_FAILED;
}

int bg_recover(u64 *frame, u64 vec){
    if(active < 0 || (frame[18] & 3) || proc_current() != owner) return 0;
    fault_vec = vec; fault_rip = frame[17];
    u64 sp = (frame[20] - 512) & ~0xFull;
    frame[17] = (u64)(unsigned long)unwind;
    frame[20] = sp - 8;                  /* as if called */
    frame[19] = 0x2;                     /* flags: interrupts off until we are back in bg_run */
    return 1;
}
int bg_watchdog(u64 *frame){
    if(active < 0 || (frame[18] & 3)) return 0;
    if(timer_ticks() < deadline) return 0;
    if(proc_current() != owner) return 0;
    fault_vec = 0xFFFF; fault_rip = frame[17];
    u64 sp = (frame[20] - 512) & ~0xFull;
    frame[17] = (u64)(unsigned long)unwind;
    frame[20] = sp - 8;
    frame[19] = 0x2;
    return 1;
}

/* ---- what to tell the person ---- */
void bg_report(char *out, u32 cap){
    out[0] = 0;
    u32 l = 0;
    for(int i = 0; i < BG_COUNT; i++){
        const char *state = (gave_up >> i & 1) ? "given up just now" : (skip >> i & 1) ? "skipped (it stopped a boot)" :
                            (once >> i & 1) ? "off (boot menu option)" : (tried >> i & 1) ? "ok" : "not started";
        for(const char *s = names[i]; *s && l + 2 < cap; s++) out[l++] = *s;
        for(const char *s = ": "; *s && l + 2 < cap; s++) out[l++] = *s;
        for(const char *s = state; *s && l + 2 < cap; s++) out[l++] = *s;
        if(l + 2 < cap) out[l++] = '\n';
    }
    if(last_step >= 0){
        const char *pre = "last boot stopped in ";
        for(const char *s = pre; *s && l + 2 < cap; s++) out[l++] = *s;
        for(const char *s = names[last_step]; *s && l + 2 < cap; s++) out[l++] = *s;
        if(l + 2 < cap) out[l++] = '\n';
    }
    out[l] = 0;
}

const char *bg_notice(void){
    static char buf[160];
    u32 quiet = 1u << BG_CPU;                 /* not having a speed request to make is nothing to tell anyone */
    u32 m = (skip | gave_up) & ~quiet;
    once &= ~quiet;
    if(!m && !once) return "";
    buf[0] = 0;
    u32 l = 0;
    const char *lead = "Skipped: ";
    for(const char *s = lead; *s; s++) buf[l++] = *s;
    int first = 1;
    for(int i = 0; i < BG_COUNT; i++){
        if(!((m | once) >> i & 1)) continue;
        if(!first && l + 3 < sizeof buf){ buf[l++] = ','; buf[l++] = ' '; }
        first = 0;
        for(const char *s = names[i]; *s && l + 2 < sizeof buf; s++) buf[l++] = *s;
    }
    const char *tail = ". Boot menu: retry all hardware";
    if(m) for(const char *s = tail; *s && l + 1 < sizeof buf; s++) buf[l++] = *s;
    buf[l] = 0;
    return buf;
}

/* ---- the crash screen ---- */
static volatile int crashing;
static const char *vec_name(u64 v){
    switch(v){
        case 0: return "divide error"; case 4: return "overflow"; case 5: return "bound range"; case 6: return "invalid opcode";
        case 7: return "device not available"; case 8: return "double fault"; case 10: return "invalid TSS"; case 11: return "segment not present";
        case 12: return "stack fault"; case 13: return "general protection fault"; case 14: return "page fault"; case 16: return "x87 error";
        case 17: return "alignment check"; case 18: return "machine check"; case 19: return "SIMD error"; default: return "exception";
    }
}
static void hex(char *o, u64 v){
    static const char *d = "0123456789abcdef";
    o[0] = '0'; o[1] = 'x';
    int n = 2, started = 0;
    for(int s = 60; s >= 0; s -= 4){ int nib = (int)((v >> s) & 15); if(nib) started = 1; if(started || s == 0) o[n++] = d[nib]; }
    o[n] = 0;
}
static void line(u32 *y, const char *a, const char *b, u32 col){
    char t[120]; u32 l = 0;
    for(const char *s = a; *s && l < 100; s++) t[l++] = *s;
    if(b) for(const char *s = b; *s && l < 118; s++) t[l++] = *s;
    t[l] = 0;
    if(fb_ready()) fb_draw_text(40, *y, t, col, 0x200808);
    for(const char *s = t; *s; s++) serial_putc(*s);
    serial_putc('\n');
    *y += 22;
}

void bg_crash(u64 vec, u64 err, u64 rip, u64 cr2){
    if(crashing) for(;;) __asm__ volatile("cli; hlt");
    crashing = 1;
    __asm__ volatile("cli");
    int step = active;
    st_load();
    int run = (int)st[1] - 1;
    if(step < 0) step = run;
    st[4] = (u8)(vec + 1); st[5] = (u8)rip; st[6] = (u8)(rip >> 8); st[7] = (u8)(rip >> 16); st[8] = (u8)(step >= 0 ? step + 1 : 0);
    if(step >= 0){ skip |= 1u << step; st[1] = 0; st[2] = (u8)skip; st[3] = (u8)(skip >> 8); }
    st_save();

    char a[24], b[24], c[24];
    if(fb_ready()){ fb_clear(0x200808); }
    u32 y = 40;
    line(&y, "Am-Droid stopped", 0, 0xFF8080);
    line(&y, "", 0, 0xFFFFFF);
    line(&y, "What:  ", vec_name(vec), 0xFFFFFF);
    hex(a, vec); hex(b, rip); hex(c, cr2);
    char t[100]; u32 l = 0;
    for(const char *s = "vector "; *s; s++) t[l++] = *s;
    for(const char *s = a; *s; s++) t[l++] = *s;
    for(const char *s = "   rip "; *s; s++) t[l++] = *s;
    for(const char *s = b; *s; s++) t[l++] = *s;
    for(const char *s = "   address "; *s; s++) t[l++] = *s;
    for(const char *s = c; *s; s++) t[l++] = *s;
    t[l] = 0;
    line(&y, "Where: ", t, 0xFFFFFF);
    hex(a, err);
    line(&y, "Error code: ", a, 0xFFFFFF);
    line(&y, "Doing: ", step >= 0 ? names[step] : "running normally", 0xFFFFFF);
    line(&y, "", 0, 0xFFFFFF);
    if(step >= 0) line(&y, "Next boot leaves this out: ", names[step], 0x80FF80);
    if(step >= 0) line(&y, "Pick 'retry all hardware' in the boot menu to try it again.", 0, 0xC0C0C0);
    else line(&y, "If it keeps happening, pick 'safe mode' in the boot menu.", 0, 0xC0C0C0);
    line(&y, "", 0, 0xFFFFFF);
    line(&y, "Restarting in 20 seconds. Press any key to restart now.", 0, 0xC0C0FF);
    line(&y, "(Take a photo of this screen: the numbers say what went wrong.)", 0, 0xC0C0C0);
    if(fb_ready()) fb_swap();

    /* wait: a key or about 20 seconds (the clock may be dead, so count CPU cycles) */
    u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    u64 t0 = ((u64)hi << 32) | lo;
    for(;;){
        if(inb_(0x64) & 1){ (void)inb_(0x60); break; }
        __asm__ volatile("pause");
        __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        if((((u64)hi << 32) | lo) - t0 > 60000000000ull) break;
    }
    acpi_reboot();
    for(;;) __asm__ volatile("cli; hlt");
}
