/* The notification history (include/amdroid/nlog.h). File NOTIFY.LOG, one notification a line,
 * oldest first: when|app|title|body. Written at most every 3 seconds, and only when it changed. */
#include "amdroid/nlog.h"
#include "amdroid/ui.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/fat32.h"
#include "amdroid/timer.h"
#include "string.h"

static nlog_t log_[NLOG_MAX];          /* newest first */
static int n_log = 0, loaded = 0, dirty = 0;
static u64 dirty_at = 0;
#define FILE_NAME "NOTIFY.LOG"
#define LINE_MAX_ 200

static void clean(char *dst, u32 cap, const char *src){
    u32 n = 0;
    for(; src && src[n] && n + 1 < cap; n++){
        char c = src[n];
        dst[n] = (c == '|' || c == '\n' || c == '\r') ? ' ' : c;
    }
    dst[n] = 0;
}

static void load(void){
    if(loaded || !fat32_ready()) return;         /* before the disk is up, new ones just wait in memory */
    loaded = 1;
    static char buf[NLOG_MAX * LINE_MAX_ + 1];
    static char *lines[NLOG_MAX * 2];
    u32 got = 0;
    if(fat32_read_path(FILE_NAME, buf, sizeof buf - 1, &got) != 0) return;
    buf[got] = 0;
    int nl = 0;
    for(char *p = buf; *p && nl < (int)(sizeof lines / sizeof lines[0]); ){
        lines[nl++] = p;
        while(*p && *p != '\n') p++;
        if(*p) *p++ = 0;
    }
    for(int li = nl - 1; li >= 0 && n_log < NLOG_MAX; li--){      /* the file is oldest first: newest from the end */
        char *f[4] = { lines[li], 0, 0, 0 };
        int k = 0;
        for(char *q = lines[li]; *q && k < 3; q++) if(*q == '|'){ *q = 0; f[++k] = q + 1; }
        if(k != 3 || ui_len(f[0]) != 12) continue;
        nlog_t *e = &log_[n_log++];
        clean(e->when, sizeof e->when, f[0]);
        clean(e->app, sizeof e->app, f[1]);
        clean(e->title, sizeof e->title, f[2]);
        clean(e->body, sizeof e->body, f[3]);
    }
}

static void stamp(char *out){
    rtc_time_t t;
    clock_display_time(&t);
    u32 v[5] = { t.year, t.month, t.day, t.hour, t.min };
    static const int w[5] = { 4, 2, 2, 2, 2 };
    int k = 0;
    for(int i = 0; i < 5; i++){
        for(int d = w[i] - 1; d >= 0; d--){ out[k + d] = (char)('0' + v[i] % 10); v[i] /= 10; }
        k += w[i];
    }
    out[k] = 0;
}

void nlog_add(int app, const char *title, const char *body){
    load();
    for(int i = (n_log < NLOG_MAX ? n_log : NLOG_MAX - 1); i > 0; i--) log_[i] = log_[i - 1];
    if(n_log < NLOG_MAX) n_log++;
    stamp(log_[0].when);
    const char *name = app >= 0 && app < UI_MAX_APPS && ui_apps[app] ? ui_apps[app]->name : "System";
    clean(log_[0].app, sizeof log_[0].app, name);
    clean(log_[0].title, sizeof log_[0].title, title);
    clean(log_[0].body, sizeof log_[0].body, body);
    if(!dirty) dirty_at = timer_ticks();
    dirty = 1;
}

int nlog_count(void){ load(); return n_log; }
const nlog_t *nlog_at(int i){ load(); return i >= 0 && i < n_log ? &log_[i] : 0; }

void nlog_clear(void){
    load();
    n_log = 0;
    if(!dirty) dirty_at = timer_ticks();
    dirty = 1;
}

void nlog_tick(void){
    if(!dirty || timer_ticks() - dirty_at < 300) return;
    if(!fat32_ready()) return;
    load();                                       /* never write over a file that was not read yet */
    dirty = 0;
    static char buf[NLOG_MAX * LINE_MAX_ + 1];
    u32 n = 0;
    for(int i = n_log - 1; i >= 0; i--){
        const nlog_t *e = &log_[i];
        const char *parts[4] = { e->when, e->app, e->title, e->body };
        for(int k = 0; k < 4; k++){
            for(const char *c = parts[k]; *c && n + 2 < sizeof buf; c++) buf[n++] = *c;
            buf[n++] = k < 3 ? '|' : '\n';
        }
    }
    if(n == 0) fat32_delete_path(FILE_NAME);
    else fat32_write_path(FILE_NAME, buf, n);
}
