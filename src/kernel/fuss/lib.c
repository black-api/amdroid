/* lib.c — Fuss standard library plus am-droid specific builtins.
 * Writes are not supported yet: the FAT32 driver is read-only. */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/console.h"
#include "amdroid/serial.h"
#include "amdroid/keyboard.h"
#include "amdroid/fat32.h"
#include "amdroid/fb.h"
#include "amdroid/mouse.h"
#include "amdroid/timer.h"
#include "amdroid/kmath.h"
#include "amdroid/sched.h"
#include "amdroid/auth.h"
#include "amdroid/markdown.h"
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/elf.h"
#include "amdroid/amd.h"     /* shell_exec, for shell_run */
#include "amdroid/sysdlg.h"  /* sysdlg_done, when a task that asked ends */
#include "amdroid/img.h"
#include "amdroid/uvc.h"     /* UVC camera, for cam_gray */
#include "quirc/quirc.h"     /* vendored QR decoder (ISC), for qr_decode */
#include <string.h>

#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n

static u64 rng_state;
static int rng_seeded;
static Arr *files_acc;

/* Console-mode pointer (no window task: `open <id>` / `fuss <file>` on the
 * text VT). Windowed apps get their pointer from the desktop (task.c), but
 * here fz_task_mouse_state() only ever answered -1/0, so raw mouse_x() /
 * poll_click() apps were deaf. Track the pointer by draining mouse_poll()
 * ourselves (the GUI loop is not running on this VT), seeded from the
 * desktop's last known position. ui.c's snapshot notes its own integrated
 * position here too, so widget apps and raw polls agree. */
static int cons_mx = -1, cons_my = -1, cons_held = 0;
static int cons_click_x = -1, cons_click_y = -1, cons_click_pending = 0;
void fz_cons_mouse_note(int x, int y, int down, int pressed){
    cons_mx = x; cons_my = y; cons_held = down;
    if(pressed & 1){ cons_click_x = x; cons_click_y = y; cons_click_pending = 1; }
}
static void cons_mouse_update(void){
    if(fz_task_cur) return;
    u32 fw = fb_width(), fh = fb_height();
    if(cons_mx < 0){
        int ux = ui_mouse_x(), uy = ui_mouse_y();
        if(ux > 0 || uy > 0){ cons_mx = ux; cons_my = uy; }
        else { cons_mx = fw ? (int)fw / 2 : 0; cons_my = fh ? (int)fh / 2 : 0; }
        cons_held = ui_mouse_held();
    }
    mouse_event_t ev;
    while(mouse_poll(&ev)){
        if(ev.abs){
            if(fw > 1) cons_mx = (int)((long)ev.ax * (long)(fw - 1) / 32767);
            if(fh > 1) cons_my = (int)((long)ev.ay * (long)(fh - 1) / 32767);
        } else {
            cons_mx += ev.dx; cons_my += ev.dy;
            if(cons_mx < 0) cons_mx = 0;
            if(cons_my < 0) cons_my = 0;
            if(fw && cons_mx >= (int)fw) cons_mx = (int)fw - 1;
            if(fh && cons_my >= (int)fh) cons_my = (int)fh - 1;
        }
        cons_held = ev.btns;
        if(ev.pressed & 1){
            cons_click_x = cons_mx; cons_click_y = cons_my; cons_click_pending = 1;
        }
    }
}
void fz_lib_swap(fz_state_t *st, int save){
    if(save){ st->rng_state = rng_state; st->rng_seeded = rng_seeded; st->files_acc = files_acc; }
    else { rng_state = st->rng_state; rng_seeded = st->rng_seeded; files_acc = st->files_acc; }
}

static u64 rng_next(void){
    if(!rng_seeded){ rng_state = timer_ticks() * 2654435761ULL + 1; rng_seeded = 1; }
    rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
    return rng_state >> 33;   /* 31 bits */
}

static void need_str(Val v, const char *what){
    if(v.t != V_STR) fz_die("%s expects a string", what);
}

/* ----- core ----- */
BI(len){
    UNUSED_ARGS;
    switch(a[0].t){
        case V_ARR: return fz_num(a[0].a->len);
        case V_BYTES: return fz_num(a[0].by->len);
        case V_DICT: return fz_num(a[0].d->n);
        case V_STR: return fz_num((double)strlen(a[0].s));
        case V_STRUCT: return fz_num(a[0].o->n);
        default: fz_die("len() expects an array, string, bytes or struct");
    }
    return fz_num(0);
}
BI(push){
    UNUSED_ARGS;
    if(a[0].t != V_ARR) fz_die("push() expects an array");
    fz_arr_push(a[0].a, a[1]);
    return a[0];
}
BI(pop){
    UNUSED_ARGS;
    if(a[0].t != V_ARR) fz_die("pop() expects an array");
    if(a[0].a->len == 0) fz_die("pop() from an empty array");
    return a[0].a->items[--a[0].a->len];
}
BI(type){
    UNUSED_ARGS;
    switch(a[0].t){
        case V_NUM: return fz_strv("num");
        case V_STR: return fz_strv("str");
        case V_BOOL: return fz_strv("bool");
        case V_ARR: return fz_strv("arr");
        case V_BYTES: return fz_strv("bytes");
        case V_DICT: return fz_strv("dict");
        default: return fz_strv("struct");
    }
}

/* ----- bytes: pack/unpack in network (big-endian) order -----
 * pack_*(buf, off, value) -> new offset (buf grows, zero-filled).
 * unpack_*(buf, off) -> [value, new offset]. Bounds-checked.
 * Mirrors the host compiler runtime (~/py/fuss/src/runtime.c). */
static void need_bytes(Val v, const char *what){
    if(v.t != V_BYTES) fz_die("%s expects a bytes value", what);
}
static void bytes_ensure(Bytes *b, int need){
    if(need <= b->cap && need <= b->len) return;
    if(need > b->cap){
        int nc = b->cap ? b->cap : 4;
        while(nc < need) nc *= 2;
        b->data = fz_realloc_copy(b->data, (size_t)b->len, (size_t)nc);
        memset(b->data + b->cap, 0, (size_t)(nc - b->cap));
        b->cap = nc;
    }
    if(need > b->len){
        memset(b->data + b->len, 0, (size_t)(need - b->len));
        b->len = need;
    }
}
static Val pack_u(Val *a, int nbytes){
    need_bytes(a[0], "pack_*");
    int o = (int)fz_numof(a[1]);
    if(o < 0) fz_die("pack offset out of bounds");
    u64 u = (u64)(long long)fz_numof(a[2]);
    bytes_ensure(a[0].by, o + nbytes);
    for(int i = 0; i < nbytes; i++)
        a[0].by->data[o + i] = (unsigned char)((u >> (8 * (nbytes - 1 - i))) & 0xffULL);
    return fz_num(o + nbytes);
}
static Val unpack_u(Val *a, int nbytes, int is_signed){
    need_bytes(a[0], "unpack_*");
    int o = (int)fz_numof(a[1]);
    if(o < 0 || o + nbytes > a[0].by->len) fz_die("unpack out of bounds");
    u64 u = 0;
    for(int i = 0; i < nbytes; i++) u = (u << 8) | a[0].by->data[o + i];
    long long sv = (long long)u;
    if(is_signed && nbytes < 8 && (u >> (8 * nbytes - 1) & 1ULL))
        sv = (long long)(u | (~0ULL << (8 * nbytes)));
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_num((double)sv));
    fz_arr_push(out, fz_num(o + nbytes));
    return fz_arrv(out);
}
BI(bytes){
    UNUSED_ARGS;
    int sz = (int)fz_numof(a[0]);
    if(sz < 0) fz_die("bytes() needs a non-negative size");
    Bytes *b = fz_alloc(sizeof(Bytes));
    b->cap = sz ? sz : 1;
    b->len = sz;
    b->data = fz_alloc((size_t)b->cap);
    return fz_bytesv(b);
}
BI(pack_u8){ UNUSED_ARGS; return pack_u(a, 1); }
BI(pack_i8){ UNUSED_ARGS; return pack_u(a, 1); }
BI(pack_u16){ UNUSED_ARGS; return pack_u(a, 2); }
BI(pack_i16){ UNUSED_ARGS; return pack_u(a, 2); }
BI(pack_u32){ UNUSED_ARGS; return pack_u(a, 4); }
BI(pack_i32){ UNUSED_ARGS; return pack_u(a, 4); }
BI(pack_f32){
    UNUSED_ARGS;
    union { float f; u32 u; } cvt;
    cvt.f = (float)fz_numof(a[2]);
    Val tmp[3]; tmp[0] = a[0]; tmp[1] = a[1]; tmp[2] = fz_num((double)cvt.u);
    return pack_u(tmp, 4);
}
BI(pack_f64){
    UNUSED_ARGS;
    need_bytes(a[0], "pack_f64");
    union { double d; u64 u; } cvt;
    cvt.d = fz_numof(a[2]);
    int o = (int)fz_numof(a[1]);
    if(o < 0) fz_die("pack offset out of bounds");
    bytes_ensure(a[0].by, o + 8);
    for(int i = 0; i < 8; i++)
        a[0].by->data[o + i] = (unsigned char)((cvt.u >> (8 * (7 - i))) & 0xffULL);
    return fz_num(o + 8);
}
BI(unpack_u8){ UNUSED_ARGS; return unpack_u(a, 1, 0); }
BI(unpack_i8){ UNUSED_ARGS; return unpack_u(a, 1, 1); }
BI(unpack_u16){ UNUSED_ARGS; return unpack_u(a, 2, 0); }
BI(unpack_i16){ UNUSED_ARGS; return unpack_u(a, 2, 1); }
BI(unpack_u32){ UNUSED_ARGS; return unpack_u(a, 4, 0); }
BI(unpack_i32){ UNUSED_ARGS; return unpack_u(a, 4, 1); }
BI(unpack_f32){
    UNUSED_ARGS;
    Val r = unpack_u(a, 4, 0);
    union { float f; u32 u; } cvt;
    cvt.u = (u32)(long long)fz_numof(r.a->items[0]);
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_num(cvt.f));
    fz_arr_push(out, r.a->items[1]);
    return fz_arrv(out);
}
BI(unpack_f64){
    UNUSED_ARGS;
    need_bytes(a[0], "unpack_f64");
    int o = (int)fz_numof(a[1]);
    if(o < 0 || o + 8 > a[0].by->len) fz_die("unpack out of bounds");
    union { double d; u64 u; } cvt;
    cvt.u = 0;
    for(int i = 0; i < 8; i++) cvt.u = (cvt.u << 8) | a[0].by->data[o + i];
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_num(cvt.d));
    fz_arr_push(out, fz_num(o + 8));
    return fz_arrv(out);
}

/* ----- bulk bytes/string copy helpers (PackString-style) ----- */
BI(pack_bytes){
    UNUSED_ARGS;
    need_bytes(a[0], "pack_bytes");
    need_bytes(a[2], "pack_bytes source");
    int o = (int)fz_numof(a[1]);
    if(o < 0) fz_die("pack offset out of bounds");
    bytes_ensure(a[0].by, o + a[2].by->len);
    memcpy(a[0].by->data + o, a[2].by->data, (size_t)a[2].by->len);
    return fz_num(o + a[2].by->len);
}
BI(pack_str){
    UNUSED_ARGS;
    need_bytes(a[0], "pack_str");
    if(a[2].t != V_STR) fz_die("pack_str expects a string");
    int o = (int)fz_numof(a[1]);
    if(o < 0) fz_die("pack offset out of bounds");
    int len = (int)strlen(a[2].s);
    bytes_ensure(a[0].by, o + len);
    memcpy(a[0].by->data + o, a[2].s, (size_t)len);
    return fz_num(o + len);
}
BI(pack_data){
    UNUSED_ARGS;
    int len = (int)fz_numof(a[3]);
    if(len < 0) fz_die("pack_data length out of bounds");
    int o = (int)fz_numof(a[1]);
    if(o < 0) fz_die("pack offset out of bounds");
    need_bytes(a[0], "pack_data");
    if(a[2].t == V_BYTES){
        if(len > a[2].by->len) fz_die("pack_data source too short");
        bytes_ensure(a[0].by, o + len);
        memcpy(a[0].by->data + o, a[2].by->data, (size_t)len);
        return fz_num(o + len);
    }
    if(a[2].t == V_STR){
        if(len > (int)strlen(a[2].s)) fz_die("pack_data source too short");
        bytes_ensure(a[0].by, o + len);
        memcpy(a[0].by->data + o, a[2].s, (size_t)len);
        return fz_num(o + len);
    }
    fz_die("pack_data expects a bytes or string source");
    return fz_num(0);
}
BI(unpack_bytes){
    UNUSED_ARGS;
    need_bytes(a[0], "unpack_bytes");
    int o = (int)fz_numof(a[1]);
    int len = (int)fz_numof(a[2]);
    if(o < 0 || len < 0 || o + len > a[0].by->len) fz_die("unpack out of bounds");
    Bytes *b = fz_alloc(sizeof(Bytes));
    b->cap = len ? len : 1;
    b->len = len;
    b->data = fz_alloc((size_t)b->cap);
    memcpy(b->data, a[0].by->data + o, (size_t)len);
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_bytesv(b));
    fz_arr_push(out, fz_num(o + len));
    return fz_arrv(out);
}
BI(unpack_str){
    UNUSED_ARGS;
    need_bytes(a[0], "unpack_str");
    int o = (int)fz_numof(a[1]);
    int len = (int)fz_numof(a[2]);
    if(o < 0 || len < 0 || o + len > a[0].by->len) fz_die("unpack out of bounds");
    char *tmp = fz_alloc((size_t)len + 1);
    memcpy(tmp, a[0].by->data + o, (size_t)len);
    tmp[len] = 0;
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_strv(tmp));
    fz_arr_push(out, fz_num(o + len));
    return fz_arrv(out);
}

/* ----- dict builtins ----- */
BI(keys){
    UNUSED_ARGS;
    if(a[0].t != V_DICT) fz_die("keys() expects a dict");
    Arr *out = fz_arr_new();
    for(int i = 0; i < a[0].d->n; i++) fz_arr_push(out, fz_strv(a[0].d->keys[i]));
    return fz_arrv(out);
}
BI(values){
    UNUSED_ARGS;
    if(a[0].t != V_DICT) fz_die("values() expects a dict");
    Arr *out = fz_arr_new();
    for(int i = 0; i < a[0].d->n; i++) fz_arr_push(out, a[0].d->vals[i]);
    return fz_arrv(out);
}
BI(has_key){
    UNUSED_ARGS;
    if(a[0].t != V_DICT || a[1].t != V_STR) fz_die("has_key() expects a dict and a string key");
    return fz_bool(fz_dict_find(a[0].d, a[1].s) >= 0);
}

/* ----- math ----- */
BI(abs){ UNUSED_ARGS; return fz_num(kfabs(fz_numof(a[0]))); }
BI(min){ UNUSED_ARGS; double x = fz_numof(a[0]), y = fz_numof(a[1]); return fz_num(x < y ? x : y); }
BI(max){ UNUSED_ARGS; double x = fz_numof(a[0]), y = fz_numof(a[1]); return fz_num(x > y ? x : y); }
BI(floor){ UNUSED_ARGS; return fz_num(kfloor(fz_numof(a[0]))); }
BI(ceil){ UNUSED_ARGS; return fz_num(kceil(fz_numof(a[0]))); }
BI(sqrt){
    UNUSED_ARGS;
    double d = fz_numof(a[0]);
    if(d < 0) fz_die("sqrt of a negative number");
    return fz_num(ksqrt(d));
}
BI(pow){ UNUSED_ARGS; return fz_num(kpow(fz_numof(a[0]), fz_numof(a[1]))); }
BI(sin){ UNUSED_ARGS; return fz_num(ksin(fz_numof(a[0]))); }
BI(cos){ UNUSED_ARGS; return fz_num(kcos(fz_numof(a[0]))); }
BI(tan){ UNUSED_ARGS; return fz_num(ktan(fz_numof(a[0]))); }
BI(atan2){ UNUSED_ARGS; return fz_num(katan2(fz_numof(a[0]), fz_numof(a[1]))); }
BI(atan){ UNUSED_ARGS; return fz_num(katan(fz_numof(a[0]))); }
BI(asin){
    UNUSED_ARGS; double d = fz_numof(a[0]);
    if(d < -1 || d > 1) fz_die("asin argument out of range");
    return fz_num(katan2(d, ksqrt(1 - d * d)));
}
BI(acos){
    UNUSED_ARGS; double d = fz_numof(a[0]);
    if(d < -1 || d > 1) fz_die("acos argument out of range");
    return fz_num(3.14159265358979323846 / 2 - katan2(d, ksqrt(1 - d * d)));
}
BI(ln){ UNUSED_ARGS; double d = fz_numof(a[0]); if(d <= 0) fz_die("ln of a non-positive number"); return fz_num(klog(d)); }
BI(log10){ UNUSED_ARGS; double d = fz_numof(a[0]); if(d <= 0) fz_die("log10 of a non-positive number"); return fz_num(klog(d) / klog(10)); }
BI(exp){ UNUSED_ARGS; return fz_num(kexp(fz_numof(a[0]))); }
/* integer bitwise ops on the numeric values (a calculator's << >> & | ^ ~) */
BI(band){ UNUSED_ARGS; return fz_num((double)((long long)fz_numof(a[0]) & (long long)fz_numof(a[1]))); }
BI(bor){ UNUSED_ARGS; return fz_num((double)((long long)fz_numof(a[0]) | (long long)fz_numof(a[1]))); }
BI(bxor){ UNUSED_ARGS; return fz_num((double)((long long)fz_numof(a[0]) ^ (long long)fz_numof(a[1]))); }
BI(bnot){ UNUSED_ARGS; return fz_num((double)~(long long)fz_numof(a[0])); }
BI(shl){
    UNUSED_ARGS;
    long long cnt = (long long)fz_numof(a[1]);
    if(cnt < 0) cnt = 0;
    if(cnt > 62) cnt = 62;
    return fz_num((double)((long long)fz_numof(a[0]) << cnt));
}
BI(shr){
    UNUSED_ARGS;
    long long cnt = (long long)fz_numof(a[1]);
    if(cnt < 0) cnt = 0;
    if(cnt > 62) cnt = 62;
    return fz_num((double)((long long)fz_numof(a[0]) >> cnt));
}

/* ----- conversions ----- */
BI(num){ UNUSED_ARGS; return fz_num(fz_numof(a[0])); }
BI(str){ UNUSED_ARGS; return fz_strv(fz_tostr(a[0])); }
BI(bool){ UNUSED_ARGS; return fz_bool(fz_truthy(a[0])); }

/* ----- random ----- */
BI(rand){ UNUSED_ARGS; return fz_num((double)rng_next()); }
BI(rand_seed){
    UNUSED_ARGS;
    rng_state = (u64)(long long)fz_numof(a[0]);
    rng_seeded = 1;
    return fz_num(0);
}
BI(randbelow){
    UNUSED_ARGS;
    double d = fz_numof(a[0]);
    if(d <= 0) fz_die("randbelow needs a positive number");
    return fz_num((double)(rng_next() % (unsigned long long)d));
}

/* ----- strings ----- */
BI(upper){
    UNUSED_ARGS;
    need_str(a[0], "upper()");
    char *r = fz_strdup(a[0].s);
    for(char *p = r; *p; p++) if(*p >= 'a' && *p <= 'z') *p = (char)(*p - 32);
    return fz_strv(r);
}
BI(lower){
    UNUSED_ARGS;
    need_str(a[0], "lower()");
    char *r = fz_strdup(a[0].s);
    for(char *p = r; *p; p++) if(*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    return fz_strv(r);
}
BI(contains){
    UNUSED_ARGS;
    need_str(a[0], "contains()");
    need_str(a[1], "contains()");
    return fz_bool(strstr(a[0].s, a[1].s) != NULL);
}
BI(substr){
    if(n != 2 && n != 3) fz_die("substr takes 2 or 3 arguments");
    need_str(a[0], "substr()");
    int len = (int)strlen(a[0].s);
    int start = (int)fz_numof(a[1]);
    if(start < 0) start = 0;
    if(start > len) start = len;
    int count = n == 3 ? (int)fz_numof(a[2]) : len - start;
    if(count < 0) count = 0;
    if(count > len - start) count = len - start;
    return fz_strv(fz_strndup(a[0].s + start, (size_t)count));
}
BI(split){
    UNUSED_ARGS;
    need_str(a[0], "split()");
    need_str(a[1], "split()");
    size_t dl = strlen(a[1].s);
    if(dl == 0) fz_die("split(): empty separator");
    Arr *out = fz_arr_new();
    const char *p = a[0].s, *q;
    while((q = strstr(p, a[1].s)) != NULL){
        fz_arr_push(out, fz_strv(fz_strndup(p, (size_t)(q - p))));
        p = q + dl;
    }
    fz_arr_push(out, fz_strv(fz_strdup(p)));
    return fz_arrv(out);
}
BI(join){
    UNUSED_ARGS;
    if(a[0].t != V_ARR) fz_die("join() expects an array");
    char *sep = fz_tostr(a[1]);
    Sb sb = { NULL, 0, 0 };
    for(int i = 0; i < a[0].a->len; i++){
        if(i) fz_sb_adds(&sb, sep);
        fz_emit(&sb, a[0].a->items[i], 0);
    }
    return fz_strv(fz_sb_done(&sb));
}
BI(char_code_at){
    UNUSED_ARGS;
    need_str(a[0], "char_code_at()");
    int idx = (int)fz_numof(a[1]);
    if(idx < 0 || idx >= (int)strlen(a[0].s)) fz_die("char_code_at index out of bounds");
    return fz_num((unsigned char)a[0].s[idx]);
}
BI(range){
    UNUSED_ARGS;
    double lo = kfloor(fz_numof(a[0])), hi = kfloor(fz_numof(a[1]));
    Arr *out = fz_arr_new();
    for(double i = lo; i < hi; i += 1) fz_arr_push(out, fz_num(i));
    return fz_arrv(out);
}

/* ----- input, time, environment ----- */
static int getkey(void){
    if(fz_task_cur){                            /* in a window: keys come from its queue */
        for(;;){ int k = fz_task_key(); if(k >= 0) return k; fz_task_wait(); }
    }
    for(;;){
        if(serial_has_input()) return serial_getc();
        if(keyboard_has_input()) return keyboard_getchar();
        proc_yield();
    }
}
BI(input){
    UNUSED_ARGS;
    Sb sb = { NULL, 0, 0 };
    for(;;){
        int c = getkey();
        if(c == '\r' || c == '\n'){ console_putc('\n'); break; }
        if(c == '\b'){
            if(sb.len > 0){ sb.len--; sb.b[sb.len] = 0; console_puts("\b \b"); }
            continue;
        }
        if(c >= 32 && c < 127){ fz_sb_addc(&sb, (char)c); console_putc((char)c); }
    }
    return fz_strv(fz_sb_done(&sb));
}
BI(ticks){ UNUSED_ARGS; return fz_num((double)timer_ticks()); }
BI(time){ UNUSED_ARGS; return fz_num((double)(timer_ticks() / 100)); }   /* seconds since boot */
/* run_linux(path[, arg1, ...]): start a static Linux ELF under the Linux
 * ABI (kernel/linux_abi.c) and wait for it; returns its exit code, or -1
 * if it could not start. Dynamic binaries are refused by the loader.
 * run_linux0(path, argv0[, arg1, ...]): same, but with an explicit argv[0]
 * (multicall binaries like busybox dispatch on it; converted apps pass the
 * original .desktop Exec basename, since the packed name is DATA####.DAT). */
static Val run_linux_common(Val *a, int n, int explicit0){
    char *argv[8];
    int na = explicit0 ? n - 1 : n;
    if(na < 1 || na > 8) return fz_num(-1);
    /* a bare 8.3 name resolves next to the running app file (fz_file) */
    char fullpath[96];
    const char *path = a[0].s;
    if(!strchr(path, '/') && fz_file){
        const char *sl = strrchr(fz_file, '/');
        if(sl){
            size_t dl = (size_t)(sl - fz_file) + 1;
            if(dl + strlen(path) + 1 < sizeof fullpath){
                memcpy(fullpath, fz_file, dl);
                strcpy(fullpath + dl, path);
                path = fullpath;
            }
        }
    }
    if(explicit0){
        argv[0] = (char*)a[1].s;
        for(int i = 2; i < n; i++) argv[i - 1] = (char*)a[i].s;
    } else {
        argv[0] = (char*)path;
        for(int i = 1; i < n; i++) argv[i] = (char*)a[i].s;
    }
    int pid = elf_spawn_linux(path, na, argv);
    if(pid < 0) return fz_num(-1);
    int code = proc_wait(pid);
    return fz_num(code);
}

/* run_linux_args(path, argv0, argstr): spawn a Linux ELF with argv =
 * [argv0, tokens of argstr...], wait, return exit code (-1 if refused).
 * Output goes to the console (VT behind the GUI window). */
BI(run_linux_args){
    (void)n;
    need_str(a[0], "run_linux_args()");
    need_str(a[1], "run_linux_args()");
    need_str(a[2], "run_linux_args()");
    const char *path = a[0].s;
    char fullpath[96];
    if(!strchr(path, '/') && fz_file){
        const char *sl = strrchr(fz_file, '/');
        if(sl){
            size_t dl = (size_t)(sl - fz_file) + 1;
            if(dl + strlen(path) + 1 < sizeof fullpath){
                memcpy(fullpath, fz_file, dl);
                strcpy(fullpath + dl, path);
                path = fullpath;
            }
        }
    }
    static char tokbuf[8][64];
    static char *argv[10];
    const char *argv0 = a[1].s;
    if(!argv0[0]){
        const char *sl = strrchr(path, '/');
        argv0 = sl ? sl + 1 : path;
    }
    int na = 0;
    argv[na++] = (char *)argv0;
    const char *s = a[2].s;
    int ti = 0;
    while(*s && na < 9 && ti < 8){
        while(*s == ' ') s++;
        if(!*s) break;
        int k = 0;
        while(*s && *s != ' ' && k < 63) tokbuf[ti][k++] = *s++;
        tokbuf[ti][k] = 0;
        argv[na++] = tokbuf[ti++];
    }
    argv[na] = NULL;
    int pid = elf_spawn_linux(path, na, argv);
    if(pid < 0) return fz_num(-1);
    return fz_num(proc_wait(pid));
}

BI(run_linux){
    UNUSED_ARGS;
    need_str(a[0], "run_linux()");
    return run_linux_common(a, n, 0);
}

BI(run_linux0){
    UNUSED_ARGS;
    if(n < 2) return fz_num(-1);
    need_str(a[0], "run_linux0()");
    need_str(a[1], "run_linux0()");
    return run_linux_common(a, n, 1);
}

BI(sleep_ms){
    UNUSED_ARGS;
    double ms = fz_numof(a[0]);
    if(ms < 0) ms = 0;
    snd_pump();
    if(fz_task_cur) fz_task_sleep((u32)ms);    /* in a window: the desktop runs meanwhile */
    else timer_sleep((u64)ms);
    return fz_num(0);
}
/* shell_run(cmd): run one text-shell command line and return everything it
 * printed (raw, escapes included - a terminal widget feeds this straight to
 * its VT parser). Gated by the package scanner behind the "system"
 * permission. Output is truncated at 8 KiB. Commands that need the whole
 * screen (the text shell's own set, like term.c's) answer "". */
static char sr_buf[8192];
static int sr_n;
static void sr_sink(char c){ if(sr_n < (int)sizeof sr_buf - 1) sr_buf[sr_n++] = c; }
BI(shell_run){
    UNUSED_ARGS;
    need_str(a[0], "shell_run()");
    const char *cmds[] = { "gui", "listen", "login", "passwd", "adduser", "screen", "record",
                           "userdemo", "memtest", "run", "fuss", "hussertest", 0 };
    const char *s = a[0].s;
    for(int i = 0; cmds[i]; i++){
        int L = (int)strlen(cmds[i]);
        if(!strncmp(s, cmds[i], (u32)L) && (s[L] == 0 || s[L] == ' ' || s[L] == '\t'))
            return fz_strv(fz_strdup(""));
    }
    static char line[256];
    int ln = 0;
    while(s[ln] && ln < (int)sizeof line - 1){ line[ln] = s[ln]; ln++; }
    line[ln] = 0;
    sr_n = 0;
    console_capture(sr_sink);
    shell_exec(line);
    console_capture(0);
    sr_buf[sr_n] = 0;
    return fz_strv(fz_strdup(sr_buf));
}
/* env("PHONE"): "1" on the phone. env("CLICK_X") / env("CLICK_Y"): where the click that
 * poll_click() last returned was, inside the app. Older systems answer "" to all of them,
 * so an app that asks first keeps working there. */
BI(env){
    UNUSED_ARGS;
    need_str(a[0], "env()");
#ifdef PHONE
    if(!strcmp(a[0].s, "PHONE")) return fz_strv("1");
#endif
    if(fz_task_cur){
        if(!strcmp(a[0].s, "CLICK_X")) return fz_num((double)fz_task_click_x());
        if(!strcmp(a[0].s, "CLICK_Y")) return fz_num((double)fz_task_click_y());
    } else {
        cons_mouse_update();
        if(!strcmp(a[0].s, "CLICK_X")) return fz_num((double)cons_click_x);
        if(!strcmp(a[0].s, "CLICK_Y")) return fz_num((double)cons_click_y);
    }
    return fz_strv("");
}

/* ----- files (FAT32 root, read-only) ----- */
BI(read_file){
    UNUSED_ARGS;
    need_str(a[0], "read_file()");
    char *text; u32 len;
    if(fz_read_fat(a[0].s, &text, &len) != 0) fz_die("cannot read file '%s'", a[0].s);
    char *copy = fz_strdup(text);
    kfree(text);
    return fz_strv(copy);
}

BI(file_exists){
    UNUSED_ARGS;
    need_str(a[0], "file_exists()");
    char canon[80];
    if(!fz_canon_path(a[0].s, canon, sizeof canon)) return fz_bool(0);
    u32 size = 0;
    return fz_bool(fat32_read_path(canon, NULL, 0, &size) == 0);
}

static void files_cb(const char *name, int is_dir, u32 size){
    (void)size;
    if(!is_dir) fz_arr_push(files_acc, fz_strv(fz_strdup(name)));
}
BI(files){
    UNUSED_ARGS;
    Arr *acc = fz_arr_new();      /* kept on the C stack: it is a GC root while listing */
    files_acc = acc;
    fat32_list_root(files_cb);
    return fz_arrv(acc);
}
BI(write_file){
    UNUSED_ARGS;
    need_str(a[0], "write_file()");
    char canon[16];
    if(!fz_canon_path(a[0].s, canon, sizeof canon))
        fz_die("write_file: '%s' must be a valid path of 8.3 names ", a[0].s);
    if(!auth_may(canon, 1)) fz_die("write_file: permission denied for '%s'", canon);
    char *text = fz_tostr(a[1]);
    if(fat32_write_path(canon, text, (u32)strlen(text)) != 0)
        fz_die("write_file: cannot write '%s' (disk full or write error)", a[0].s);
    auth_claim(canon);
    return fz_bool(1);
}
BI(delete_file){
    UNUSED_ARGS;
    need_str(a[0], "delete_file()");
    char canon[16];
    if(!fz_canon_path(a[0].s, canon, sizeof canon)) return fz_bool(0);
    if(!auth_may(canon, 1)) return fz_bool(0);
    return fz_bool(fat32_delete_path(canon) == 0);
}
BI(mkdir_p){
    UNUSED_ARGS;
    fz_die("mkdir_p: subdirectories are not supported (only the disk root)");
    return fz_num(0);
}
BI(write_ppm){
    UNUSED_ARGS;
    need_str(a[0], "write_ppm()");
    char canon[16];
    if(!fz_canon_path(a[0].s, canon, sizeof canon))
        fz_die("write_ppm: name '%s' must be a valid path of 8.3 names", a[0].s);
    if(a[3].t != V_ARR) fz_die("write_ppm expects an array of 0xRRGGBB ints");
    int W = (int)fz_numof(a[1]), H = (int)fz_numof(a[2]);
    if(W < 0 || H < 0) fz_die("write_ppm: negative dimensions");
    if(a[3].a->len < W * H) fz_die("write_ppm: pixels array too small");
    char header[32];
    int hl = 0;
    {
        Sb hb = { NULL, 0, 0 };
        fz_sb_adds(&hb, "P6\n");
        char num[12];
        int k = 0; unsigned v = (unsigned)W;
        do { num[k++] = (char)('0' + v % 10); v /= 10; } while(v);
        while(k) fz_sb_addc(&hb, num[--k]);
        fz_sb_addc(&hb, ' ');
        k = 0; v = (unsigned)H;
        do { num[k++] = (char)('0' + v % 10); v /= 10; } while(v);
        while(k) fz_sb_addc(&hb, num[--k]);
        fz_sb_adds(&hb, "\n255\n");
        hl = hb.len;
        if(hl > (int)sizeof header) fz_die("write_ppm: header too long");
        memcpy(header, hb.b, (size_t)hl);
    }
    u32 total = (u32)hl + (u32)W * (u32)H * 3;
    u8 *img = fz_alloc(total);
    memcpy(img, header, (size_t)hl);
    for(int i = 0; i < W * H; i++){
        u32 c = (u32)(long long)fz_numof(a[3].a->items[i]);
        u8 *px = img + hl + i * 3;
        px[0] = (u8)(c >> 16); px[1] = (u8)(c >> 8); px[2] = (u8)c;
    }
    if(!auth_may(canon, 1)) fz_die("write_ppm: permission denied for '%s'", canon);
    int rc = fat32_write_path(canon, img, total);
    if(rc != 0) fz_die("write_ppm: cannot write '%s' (disk full or write error)", a[0].s);
    auth_claim(canon);
    return fz_bool(1);
}

/* ----- framebuffer ----- */
static void need_fb(void){
    if(!fb_ready()) fz_die("no framebuffer (graphics mode not available)");
}
BI(fb_width){ UNUSED_ARGS; need_fb(); return fz_num(fb_width()); }
BI(fb_height){ UNUSED_ARGS; need_fb(); return fz_num(fb_height()); }
BI(fb_clear){
    UNUSED_ARGS; need_fb();
    fb_clear((u32)(long long)fz_numof(a[0]));
    return fz_num(0);
}
BI(fb_rect){
    UNUSED_ARGS; need_fb();
    /* x and y may be off the left or top of the screen (negative); a rectangle with no size draws nothing */
    double rw = fz_numof(a[2]), rh = fz_numof(a[3]);
    if(!(rw >= 1) || !(rh >= 1)) return fz_num(0);
    if(rw > 16384) rw = 16384;
    if(rh > 16384) rh = 16384;
    double rx = fz_numof(a[0]), ry = fz_numof(a[1]);
    if(rx < -16384) rx = -16384;
    if(ry < -16384) ry = -16384;
    if(rx > 16384) rx = 16384;
    if(ry > 16384) ry = 16384;
    fb_fill_rect((u32)(i32)rx, (u32)(i32)ry, (u32)rw, (u32)rh, (u32)(long long)fz_numof(a[4]));
    return fz_num(0);
}
BI(fb_text){
    UNUSED_ARGS; need_fb();
    char *s = fz_tostr(a[2]);
    fb_draw_text((u32)fz_numof(a[0]), (u32)fz_numof(a[1]), s,
                 (u32)(long long)fz_numof(a[3]), (u32)(long long)fz_numof(a[4]));
    return fz_num(0);
}
/* fb_image(path, x, y, w, h, bg): decode a picture file (PNG/JPEG/BMP/GIF/
 * WebP/SVG via img_decode), scale-to-fit into w*h, alpha-blend over bg and
 * blit with per-row runs. A bare name resolves next to the running app file.
 * Any failure draws nothing. */
BI(fb_image){
    (void)n; need_fb();
    need_str(a[0], "fb_image()");
    const char *path = a[0].s;
    char fullpath[96];
    if(!strchr(path, '/') && fz_file){
        const char *sl = strrchr(fz_file, '/');
        if(sl){
            size_t dl = (size_t)(sl - fz_file) + 1;
            if(dl + strlen(path) + 1 < sizeof fullpath){
                memcpy(fullpath, fz_file, dl);
                strcpy(fullpath + dl, path);
                path = fullpath;
            }
        }
    }
    u32 w = (u32)fz_numof(a[3]), h = (u32)fz_numof(a[4]);
    u32 bg = (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu;
    if(!w || !h || w > 4096 || h > 4096) return fz_num(0);
    u32 sz = 0;
    if(fat32_read_path(path, NULL, 0, &sz) != 0 || !sz || sz > 8u * 1024 * 1024) return fz_num(0);
    u8 *data = kmalloc(sz);
    if(!data) return fz_num(0);
    if(fat32_read_path(path, data, sz, &sz) != 0){ kfree(data); return fz_num(0); }
    u32 *px = NULL, iw = 0, ih = 0, fw = 0, fh = 0;
    const char *err = img_decode(data, sz, w, h, &px, &iw, &ih, &fw, &fh);
    kfree(data);
    if(err || !px) return fz_num(0);
    if(iw != w || ih != h){
        u32 *dst = kmalloc((size_t)w * h * 4);
        if(!dst){ kfree(px); return fz_num(0); }
        img_scale(px, iw, ih, dst, w, h, 1, bg);
        kfree(px);
        px = dst; iw = w; ih = h;
    }
    i32 dx = (i32)fz_numof(a[1]), dy = (i32)fz_numof(a[2]);
    for(u32 row = 0; row < ih; row++){
        i32 yy = dy + (i32)row;
        if(yy < 0 || yy >= (i32)fb_height()) continue;
        u32 run_col = 0xFFFFFFFFu;
        i32 run_x = 0;
        for(u32 col = 0; col < iw; col++){
            u32 p = px[row * iw + col];
            u32 alpha255 = 255 - (p >> 24);        /* TT = 255 - alpha */
            u32 c;
            if(alpha255 >= 255) c = p & 0xFFFFFFu;
            else if(alpha255 == 0) c = bg;
            else{
                u32 r = (((p >> 16) & 255) * alpha255 + ((bg >> 16) & 255) * (255 - alpha255)) / 255;
                u32 g = (((p >> 8) & 255) * alpha255 + ((bg >> 8) & 255) * (255 - alpha255)) / 255;
                u32 b = ((p & 255) * alpha255 + (bg & 255) * (255 - alpha255)) / 255;
                c = (r << 16) | (g << 8) | b;
            }
            if(col == 0){ run_col = c; run_x = 0; }
            else if(c != run_col){
                fb_fill_rect((u32)(dx + run_x), (u32)yy, (u32)((i32)col - run_x), 1, run_col);
                run_col = c; run_x = (i32)col;
            }
        }
        fb_fill_rect((u32)(dx + run_x), (u32)yy, (u32)((i32)iw - run_x), 1, run_col);
    }
    kfree(px);
    return fz_num(0);
}
/* img_gray(path): decode a picture file (PNG/JPEG/BMP/GIF/WebP/SVG via img_decode,
 * first frame for GIF) to grayscale. Returns [width, height, bytes] with one gray
 * byte per pixel (row-major), or [0, 0, empty] when the file cannot be read/decoded.
 * A bare name resolves next to the running app file, like fb_image. */
BI(img_gray){
    (void)n;
    need_str(a[0], "img_gray()");
    const char *path = a[0].s;
    char fullpath[96];
    if(!strchr(path, '/') && fz_file){
        const char *sl = strrchr(fz_file, '/');
        if(sl){
            size_t dl = (size_t)(sl - fz_file) + 1;
            if(dl + strlen(path) + 1 < sizeof fullpath){
                memcpy(fullpath, fz_file, dl);
                strcpy(fullpath + dl, path);
                path = fullpath;
            }
        }
    }
    u32 sz = 0;
    Bytes *b = fz_alloc(sizeof(Bytes));
    b->cap = 1; b->len = 0; b->data = fz_alloc(1);
    Val empty = fz_bytesv(b);
    /* app-relative miss: fall back to the FAT root (user pictures live
       there, bundled assets live next to the app) */
    if(path != a[0].s && fat32_read_path(path, NULL, 0, &sz) != 0) path = a[0].s;
    if(fat32_read_path(path, NULL, 0, &sz) != 0 || !sz || sz > 8u * 1024 * 1024){
        Arr *out = fz_arr_new();
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0)); fz_arr_push(out, empty);
        return fz_arrv(out);
    }
    u8 *data = kmalloc(sz);
    if(!data){
        Arr *out = fz_arr_new();
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0)); fz_arr_push(out, empty);
        return fz_arrv(out);
    }
    if(fat32_read_path(path, data, sz, &sz) != 0){ kfree(data); fz_die("img_gray: cannot read '%s'", a[0].s); }
    u32 *px = NULL, iw = 0, ih = 0, fw = 0, fh = 0;
    /* a huge "want" so JPEGs are not scaled down: we want every pixel */
    const char *err = img_decode(data, sz, 0x3fffffffu, 0x3fffffffu, &px, &iw, &ih, &fw, &fh);
    kfree(data);
    if(err || !px || !iw || !ih){
        Arr *out = fz_arr_new();
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0)); fz_arr_push(out, empty);
        return fz_arrv(out);
    }
    Bytes *g = fz_alloc(sizeof(Bytes));
    g->cap = g->len = (int)(iw * ih);
    g->data = fz_alloc((size_t)g->cap);
    for(u32 i = 0; i < iw * ih; i++){
        u32 p = px[i];
        u32 r = (p >> 16) & 255, gg = (p >> 8) & 255, bb = p & 255;
        u32 tt = (p >> 24) & 255;              /* 255 = fully transparent picture pixel */
        if(tt){ r = (r * (255 - tt) + 255 * tt) / 255; gg = (gg * (255 - tt) + 255 * tt) / 255; bb = (bb * (255 - tt) + 255 * tt) / 255; }
        g->data[i] = (unsigned char)((r * 77 + gg * 150 + bb * 29) >> 8);
    }
    kfree(px);
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_num((double)iw));
    fz_arr_push(out, fz_num((double)ih));
    fz_arr_push(out, fz_bytesv(g));
    return fz_arrv(out);
}

/* cam_gray(): capture one grayscale frame from the USB (UVC) camera, like
 * img_gray but from the camera instead of a file. Returns [width, height,
 * bytes], or [0, 0, empty] when no camera is present or capture fails. */
BI(cam_gray){
    UNUSED_ARGS;
    Bytes *b = fz_alloc(sizeof(Bytes));
    b->cap = 1; b->len = 0; b->data = fz_alloc(1);
    Val empty = fz_bytesv(b);
    if(!uvc_present()){
        Arr *out = fz_arr_new();
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0)); fz_arr_push(out, empty);
        return fz_arrv(out);
    }
    u8 *gray = NULL;
    u32 w = 0, h = 0;
    if(uvc_capture_gray(&gray, &w, &h) != 0 || !gray || !w || !h){
        Arr *out = fz_arr_new();
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0)); fz_arr_push(out, empty);
        return fz_arrv(out);
    }
    Bytes *g = fz_alloc(sizeof(Bytes));
    g->cap = g->len = (int)(w * h);
    g->data = fz_alloc((size_t)g->cap);
    memcpy(g->data, gray, (size_t)w * h);
    kfree(gray);
    Arr *out = fz_arr_new();
    fz_arr_push(out, fz_num((double)w));
    fz_arr_push(out, fz_num((double)h));
    fz_arr_push(out, fz_bytesv(g));
    return fz_arrv(out);
}

/* cam_start() / cam_stop(): persistent UVC streaming session for live
 * preview. cam_start returns 1 when streaming, 0 with no camera. */
BI(cam_start){
    UNUSED_ARGS;
    return fz_num(uvc_present() && uvc_stream_start() == 0 ? 1 : 0);
}
BI(cam_stop){
    UNUSED_ARGS;
    uvc_stream_stop();
    return fz_num(0);
}
/* cam_frame(): next streamed frame as [w, h, rgb, gray, fmt] (fmt 1=MJPEG,
 * 2=YUYV), auto-starting the session if needed; [0,0,empty,empty,0] when
 * there is no camera or the grab fails. rgb is w*h*3, gray w*h. */
BI(cam_frame){
    UNUSED_ARGS;
    Bytes *e1 = fz_alloc(sizeof(Bytes)); e1->cap = 1; e1->len = 0; e1->data = fz_alloc(1);
    Bytes *e2 = fz_alloc(sizeof(Bytes)); e2->cap = 1; e2->len = 0; e2->data = fz_alloc(1);
    Arr *out = fz_arr_new();
    if(!uvc_present()){
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0));
        fz_arr_push(out, fz_bytesv(e1)); fz_arr_push(out, fz_bytesv(e2));
        fz_arr_push(out, fz_num(0));
        return fz_arrv(out);
    }
    u8 *rgb = NULL, *gray = NULL;
    u32 w = 0, h = 0; int fmt = 0;
    if(uvc_stream_frame(&rgb, &gray, &w, &h, &fmt) != 0 || !rgb || !gray || !w || !h){
        fz_arr_push(out, fz_num(0)); fz_arr_push(out, fz_num(0));
        fz_arr_push(out, fz_bytesv(e1)); fz_arr_push(out, fz_bytesv(e2));
        fz_arr_push(out, fz_num(0));
        return fz_arrv(out);
    }
    Bytes *rb = fz_alloc(sizeof(Bytes));
    rb->cap = rb->len = (int)(w * h * 3);
    rb->data = fz_alloc((size_t)rb->cap);
    memcpy(rb->data, rgb, (size_t)w * h * 3);
    kfree(rgb);
    Bytes *gb = fz_alloc(sizeof(Bytes));
    gb->cap = gb->len = (int)(w * h);
    gb->data = fz_alloc((size_t)gb->cap);
    memcpy(gb->data, gray, (size_t)w * h);
    kfree(gray);
    fz_arr_push(out, fz_num((double)w));
    fz_arr_push(out, fz_num((double)h));
    fz_arr_push(out, fz_bytesv(rb));
    fz_arr_push(out, fz_bytesv(gb));
    fz_arr_push(out, fz_num((double)fmt));
    return fz_arrv(out);
}

/* qr_decode(gray, w, h, x, y, cw, ch): find and decode a QR code in a grayscale
 * image (one byte per pixel, w*h, as from img_gray), searching only the crop
 * rectangle (expanded by a small margin). Returns the payload text, or "" when
 * nothing decodes. Uses the vendored quirc decoder. */
BI(qr_decode){
    (void)n;
    if(a[0].t != V_BYTES) fz_die("qr_decode() expects a bytes image");
    Bytes *g = a[0].by;
    int W = (int)fz_numof(a[1]), H = (int)fz_numof(a[2]);
    int X = (int)fz_numof(a[3]), Y = (int)fz_numof(a[4]);
    int CW = (int)fz_numof(a[5]), CH = (int)fz_numof(a[6]);
    Val none = fz_strv(fz_strdup(""));
    if(W <= 0 || H <= 0 || !g->data || g->len < W * H) return none;
    if(X < 0) X = 0;
    if(Y < 0) Y = 0;
    if(X >= W || Y >= H) return none;
    if(CW <= 0 || CW > W - X) CW = W - X;
    if(CH <= 0 || CH > H - Y) CH = H - Y;
    if(CW < 8 || CH < 8) return none;
    /* quirc wants a quiet zone around finder patterns: grow the crop a little */
    int pad = 8;
    if(X > pad) X -= pad; else if(X > 0) X = 0;
    if(Y > pad) Y -= pad; else if(Y > 0) Y = 0;
    if(X + CW + pad < W) CW += pad; else CW = W - X;
    if(Y + CH + pad < H) CH += pad; else CH = H - Y;
    struct quirc *q = quirc_new();
    if(!q) return none;
    if(quirc_resize(q, CW, CH) < 0){ quirc_destroy(q); return none; }
    int bw = 0, bh = 0;
    uint8_t *dst = quirc_begin(q, &bw, &bh);
    if(!dst || bw != CW || bh != CH){ quirc_destroy(q); return none; }
    for(int r = 0; r < CH; r++)
        memcpy(dst + (size_t)r * CW, g->data + (size_t)(Y + r) * W + X, (size_t)CW);
    quirc_end(q);
    char *res = NULL;
    int nc = quirc_count(q);
    for(int i = 0; i < nc && !res; i++){
        struct quirc_code code; struct quirc_data data;
        quirc_extract(q, i, &code);
        if(quirc_decode(&code, &data) == QUIRC_SUCCESS && data.payload_len > 0){
            res = fz_alloc((size_t)data.payload_len + 1);
            memcpy(res, data.payload, data.payload_len);
            res[data.payload_len] = 0;
        }
    }
    quirc_destroy(q);
    return res ? fz_strv(res) : none;
}

/* fb_blit_gray(gray, w, h, x, y, dw, dh): draw a grayscale byte image (as from
 * img_gray), nearest-neighbour scaled to dw x dh at (x, y), with per-row runs. */
BI(fb_blit_gray){
    (void)n; need_fb();
    if(a[0].t != V_BYTES) fz_die("fb_blit_gray() expects a bytes image");
    Bytes *g = a[0].by;
    int iw = (int)fz_numof(a[1]), ih = (int)fz_numof(a[2]);
    int dx = (int)fz_numof(a[3]), dy = (int)fz_numof(a[4]);
    int dw = (int)fz_numof(a[5]), dh = (int)fz_numof(a[6]);
    if(!g->data || iw <= 0 || ih <= 0 || dw <= 0 || dh <= 0 || g->len < iw * ih) return fz_num(0);
    int fw = (int)fb_width(), fh = (int)fb_height();
    for(int row = 0; row < dh; row++){
        int yy = dy + row;
        if(yy < 0 || yy >= fh) continue;
        int sy = (int)((long long)row * ih / dh);
        if(sy >= ih) sy = ih - 1;
        const unsigned char *srow = g->data + (size_t)sy * iw;
        int run_v = -1, run_x = 0;
        for(int col = 0; col <= dw; col++){
            int v = -1;
            if(col < dw){
                int xx = dx + col;
                if(xx >= 0 && xx < fw){
                    int sx = (int)((long long)col * iw / dw);
                    if(sx >= iw) sx = iw - 1;
                    v = srow[sx];
                }
            }
            if(v != run_v){
                if(run_v >= 0){
                    u32 c = (u32)run_v << 16 | (u32)run_v << 8 | (u32)run_v;
                    fb_fill_rect((u32)(dx + run_x), (u32)yy, (u32)(col - run_x), 1, c);
                }
                run_v = v; run_x = col;
            }
        }
    }
    return fz_num(0);
}

/* fb_blit_rgb(rgb, w, h, x, y, dw, dh): like fb_blit_gray but for packed
 * R,G,B triples (3 bytes per pixel, as from cam_frame), nearest-neighbour
 * scaled to dw x dh at (x, y), with per-row runs. */
BI(fb_blit_rgb){
    (void)n; need_fb();
    if(a[0].t != V_BYTES) fz_die("fb_blit_rgb() expects a bytes image");
    Bytes *g = a[0].by;
    int iw = (int)fz_numof(a[1]), ih = (int)fz_numof(a[2]);
    int dx = (int)fz_numof(a[3]), dy = (int)fz_numof(a[4]);
    int dw = (int)fz_numof(a[5]), dh = (int)fz_numof(a[6]);
    if(!g->data || iw <= 0 || ih <= 0 || dw <= 0 || dh <= 0 || g->len < iw * ih * 3) return fz_num(0);
    int fw = (int)fb_width(), fh = (int)fb_height();
    for(int row = 0; row < dh; row++){
        int yy = dy + row;
        if(yy < 0 || yy >= fh) continue;
        int sy = (int)((long long)row * ih / dh);
        if(sy >= ih) sy = ih - 1;
        const unsigned char *srow = g->data + (size_t)sy * iw * 3;
        int run_v = -1, run_x = 0;
        for(int col = 0; col <= dw; col++){
            int v = -1;
            if(col < dw){
                int xx = dx + col;
                if(xx >= 0 && xx < fw){
                    int sx = (int)((long long)col * iw / dw);
                    if(sx >= iw) sx = iw - 1;
                    const unsigned char *p = srow + (size_t)sx * 3;
                    v = ((int)p[0] << 16) | ((int)p[1] << 8) | (int)p[2];
                }
            }
            if(v != run_v){
                if(run_v >= 0)
                    fb_fill_rect((u32)(dx + run_x), (u32)yy, (u32)(col - run_x), 1, (u32)run_v);
                run_v = v; run_x = col;
            }
        }
    }
    return fz_num(0);
}

BI(fb_present){
    UNUSED_ARGS; need_fb();
    snd_pump();
    if(fz_task_cur) fz_task_present();          /* in a window: the frame goes to the window */
    else fb_swap();
    return fz_num(0);
}
/* ----- curves (anti-aliased, through the kernel mui painters) ----- */
static void curve_stamp(double x, double y, int thick, u32 color){
    if(thick <= 1) fb_putpixel((u32)x, (u32)y, color);
    else ui_disc((int)x, (int)y, thick / 2, color);
}
BI(fb_line){
    UNUSED_ARGS; need_fb();
    ui_line((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), (int)fz_numof(a[3]), 1,
            (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(fb_disc){
    UNUSED_ARGS; need_fb();
    ui_disc((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]),
            (u32)(long long)fz_numof(a[3]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(fb_ring){
    UNUSED_ARGS; need_fb();
    int th = (int)fz_numof(a[3]); if(th < 1) th = 1;
    ui_ring((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), th,
            (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(fb_rrect){
    UNUSED_ARGS; need_fb();
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x < 0 || y < 0) return fz_num(0);
    ui_rrect((u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]), (u32)fz_numof(a[4]),
             (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(fb_arc){
    UNUSED_ARGS; need_fb();
    double cx = fz_numof(a[0]), cy = fz_numof(a[1]), rx = fz_numof(a[2]), ry = fz_numof(a[3]);
    double a0 = fz_numof(a[4]) * 0.017453292519943295, a1 = fz_numof(a[5]) * 0.017453292519943295;
    u32 color = (u32)(long long)fz_numof(a[6]) & 0xFFFFFFu;
    int thick = (int)fz_numof(a[7]); if(thick < 1) thick = 1;
    double sweep = a1 - a0;
    int steps = (int)(sweep < 0 ? -sweep : sweep) * 2;
    if(steps < 8) steps = 8;
    if(steps > 720) steps = 720;
    for(int i = 0; i <= steps; i++){
        double t = a0 + sweep * (double)i / (double)steps;
        curve_stamp(cx + rx * kcos(t), cy + ry * ksin(t), thick, color);
    }
    return fz_num(0);
}
BI(fb_bezier){
    UNUSED_ARGS; need_fb();
    double x0 = fz_numof(a[0]), y0 = fz_numof(a[1]), c0x = fz_numof(a[2]), c0y = fz_numof(a[3]);
    double c1x = fz_numof(a[4]), c1y = fz_numof(a[5]), x1 = fz_numof(a[6]), y1 = fz_numof(a[7]);
    u32 color = (u32)(long long)fz_numof(a[8]) & 0xFFFFFFu;
    int thick = (int)fz_numof(a[9]); if(thick < 1) thick = 1;
    for(int i = 0; i <= 160; i++){
        double t = (double)i / 160.0, u = 1.0 - t;
        double x = u*u*u*x0 + 3*u*u*t*c0x + 3*u*t*t*c1x + t*t*t*x1;
        double y = u*u*u*y0 + 3*u*u*t*c0y + 3*u*t*t*c1y + t*t*t*y1;
        curve_stamp(x, y, thick, color);
    }
    return fz_num(0);
}
/* ----- 1.10 free-draw helpers (thin wrappers over the mui/fb painters) ----- */
BI(fb_grad){
    UNUSED_ARGS; need_fb();
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x < 0 || y < 0) return fz_num(0);
    rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
    u32 rad = n > 6 ? (u32)fz_numof(a[6]) : 0;
    mui_grad_rect(r, rad, (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu, (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(fb_rrect_b){
    UNUSED_ARGS; need_fb();
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x < 0 || y < 0) return fz_num(0);
    rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
    mui_rrect_b(r, (u32)fz_numof(a[4]), (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu, (int)fz_numof(a[6]));
    return fz_num(0);
}
BI(fb_shadow){
    UNUSED_ARGS; need_fb();
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x < 0 || y < 0) return fz_num(0);
    rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
    mui_shadow_rect(r, (u32)fz_numof(a[4]), (int)fz_numof(a[5]), (u32)fz_numof(a[6]));
    return fz_num(0);
}
BI(fb_alpha_rect){
    UNUSED_ARGS; need_fb();
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x < 0 || y < 0) return fz_num(0);
    fb_blend_rect((u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]),
                  (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu, (u32)fz_numof(a[5]));
    return fz_num(0);
}
/* Fuss-level clip stack (max 8): fb_clip pushes the intersection with the current
 * clip, fb_clip_end pops and restores the previous one (or the base clip). */
static int fb_clip_n;
static int fb_clip_x[8], fb_clip_y[8], fb_clip_w[8], fb_clip_h[8];
static int fb_clip_inited;
static void fb_clip_apply(void){
    if(fb_clip_n <= 0){ fb_clear_clip(); return; }
    int i = fb_clip_n - 1;
    fb_set_clip((u32)fb_clip_x[i], (u32)fb_clip_y[i], (u32)fb_clip_w[i], (u32)fb_clip_h[i]);
}
BI(fb_clip){
    UNUSED_ARGS; need_fb();
    (void)fb_clip_inited; fb_clip_inited = 1;
    if(fb_clip_n >= 8) return fz_num(0);
    int x0 = fb_clip_n ? fb_clip_x[fb_clip_n - 1] : 0;
    int y0 = fb_clip_n ? fb_clip_y[fb_clip_n - 1] : 0;
    int x1 = fb_clip_n ? fb_clip_x[fb_clip_n - 1] + fb_clip_w[fb_clip_n - 1] : (int)fb_width();
    int y1 = fb_clip_n ? fb_clip_y[fb_clip_n - 1] + fb_clip_h[fb_clip_n - 1] : (int)fb_height();
    int nx = (int)fz_numof(a[0]), ny = (int)fz_numof(a[1]), nw = (int)fz_numof(a[2]), nh = (int)fz_numof(a[3]);
    if(nx < x0) nx = x0; if(ny < y0) ny = y0;
    if(nx + nw > x1) nw = x1 - nx; if(ny + nh > y1) nh = y1 - ny;
    if(nw < 0) nw = 0; if(nh < 0) nh = 0;
    fb_clip_x[fb_clip_n] = nx; fb_clip_y[fb_clip_n] = ny;
    fb_clip_w[fb_clip_n] = nw; fb_clip_h[fb_clip_n] = nh;
    fb_clip_n++;
    fb_clip_apply();
    return fz_num(0);
}
BI(fb_clip_end){
    UNUSED_ARGS; need_fb();
    if(fb_clip_n > 0) fb_clip_n--;
    fb_clip_apply();
    return fz_num(0);
}
/* key_down(key): 1 while that key is held, else 0. key is a character ("w", or its code) or an arrow
 * (129 up, 130 down, 131 left, 132 right). It only knows about a PS/2 keyboard (a USB or injected
 * key is seen as a press by poll_key() but never as "held"), so a game should use both. */
BI(key_down){
    UNUSED_ARGS;
    int c = 0;
    if(a[0].t == V_STR) c = a[0].s[0] ? (u8)a[0].s[0] : 0;
    else c = (int)fz_numof(a[0]);
    return fz_num(fz_task_key_down(c));
}
/* rgb(r, g, b): the colour number 0xRRGGBB; each part is held to 0..255 */
static int clamp255(double v){ return v < 0 ? 0 : v > 255 ? 255 : (int)v; }
BI(rgb){
    UNUSED_ARGS;
    return fz_num((double)((clamp255(fz_numof(a[0])) << 16) | (clamp255(fz_numof(a[1])) << 8) | clamp255(fz_numof(a[2]))));
}
/* clamp(v, lo, hi) */
BI(clamp){
    UNUSED_ARGS;
    double v = fz_numof(a[0]), lo = fz_numof(a[1]), hi = fz_numof(a[2]);
    return fz_num(v < lo ? lo : v > hi ? hi : v);
}
/* Non-blocking key read for full-screen apps: a key code, or -1 when none is waiting. */
BI(poll_key){
    UNUSED_ARGS;
    if(fz_task_cur) return fz_num((double)fz_task_key());
    if(serial_has_input()) return fz_num((double)serial_getc());
    if(keyboard_has_input()) return fz_num((double)keyboard_getchar());
    proc_yield();
    return fz_num(-1);
}
/* Pointer state inside the window (canvas pixels), for games: mouse_x(),
 * mouse_y(), mouse_down() (left button held) and mouse_rdown() (right). */
BI(mouse_x){ UNUSED_ARGS; if(fz_task_cur){ int x, y, d; fz_task_mouse_state(&x, &y, &d); return fz_num((double)x); } cons_mouse_update(); return fz_num((double)cons_mx); }
BI(mouse_y){ UNUSED_ARGS; if(fz_task_cur){ int x, y, d; fz_task_mouse_state(&x, &y, &d); return fz_num((double)y); } cons_mouse_update(); return fz_num((double)cons_my); }
BI(mouse_down){ UNUSED_ARGS; if(fz_task_cur){ int x, y, d; fz_task_mouse_state(&x, &y, &d); return fz_num((double)(d & 1)); } cons_mouse_update(); return fz_num((double)(cons_held & 1)); }
BI(mouse_rdown){ UNUSED_ARGS; if(fz_task_cur){ int x, y, d; fz_task_mouse_state(&x, &y, &d); return fz_num((double)((d >> 1) & 1)); } cons_mouse_update(); return fz_num((double)((cons_held >> 1) & 1)); }
/* shift_down(): 1 while either Shift key is held (sprint in games) */
BI(shift_down){
    UNUSED_ARGS;
    return fz_num((double)keyboard_shift_down());
}
/* cursor_hide(on): hide the pointer over this window (games capture the
 * mouse while playing, show it again in menus). No-op full-screen. */
BI(cursor_hide){
    UNUSED_ARGS;
    fz_task_set_hide_cursor(fz_numof(a[0]) != 0);
    return fz_num(0);
}

/* Non-blocking mouse click poll: 1 if a button went down since the last call,
 * else 0. Lets full-screen apps offer a reliable mouse exit. */
BI(poll_click){
    UNUSED_ARGS;
    if(fz_task_cur) return fz_num((double)fz_task_click());
    cons_mouse_update();               /* latches left presses even if let go already */
    if(cons_click_pending){ cons_click_pending = 0; return fz_num(1); }
    return fz_num(0);
}

/* ----- Markdown (the same engine as Notes and Browser) ----- */
/* md_html(text): the HTML for a Markdown text. */
BI(md_html){
    UNUSED_ARGS;
    need_str(a[0], "md_html()");
    u32 hlen = 0;
    char *h = md_to_html(a[0].s, (u32)strlen(a[0].s), &hlen);
    if(!h) fz_die("md_html: out of memory");
    char *r = fz_strdup(h);
    kfree(h);
    return fz_strv(r);
}
static void fz_md_text(void *ctx, int x, int y, const char *s, u32 color, int scale, int bold){
    (void)ctx;
    if(x < 0 || y < 0) return;
    ui_text((u32)x, (u32)y, s, color, (u32)scale);
    if(bold) ui_text((u32)x + 1, (u32)y, s, color, (u32)scale);
}
static void fz_md_rect(void *ctx, int x, int y, int w, int h, u32 color){
    (void)ctx;
    if(x < 0 || y < 0 || w <= 0 || h <= 0) return;
    fb_fill_rect((u32)x, (u32)y, (u32)w, (u32)h, color);
}
static u32 fz_mix(u32 a, u32 b, u32 t){       /* t/256 of a over b */
    u32 r = ((((a >> 16) & 255) * t) + (((b >> 16) & 255) * (256 - t))) >> 8;
    u32 g = ((((a >> 8) & 255) * t) + (((b >> 8) & 255) * (256 - t))) >> 8;
    u32 c = (((a & 255) * t) + ((b & 255) * (256 - t))) >> 8;
    return (r << 16) | (g << 8) | c;
}
/* md_draw(x, y, width, text, fg, bg): draws Markdown into the screen's back buffer (call
   fb_present() to show it). bg is the colour behind it (for code boxes and rules); y may be
   negative to scroll. Returns the height the text takes. */
BI(md_draw){
    UNUSED_ARGS; need_fb();
    need_str(a[3], "md_draw()");
    u32 fg = (u32)(long long)fz_numof(a[4]), bg = (u32)(long long)fz_numof(a[5]);
    md_draw_t d = {
        .ctx = 0, .text = fz_md_text, .rect = fz_md_rect, .scale = fb_width() >= 1280 ? 2 : 1,
        .fg = fg, .dim = fz_mix(fg, bg, 150), .accent = 0x4CC2FF, .code_fg = fz_mix(0xE6C07B, fg, 128),
        .code_bg = fz_mix(fg, bg, 24), .rule = fz_mix(fg, bg, 60), .quote = 0x4CC2FF,
        .clip_top = 0, .clip_bottom = (int)fb_height(),
    };
    int h = md_draw(a[3].s, (u32)strlen(a[3].s), (int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), &d);
    return fz_num(h);
}

static const BDef BUILTINS[] = {
    { "len", 1, bi_len }, { "push", 2, bi_push }, { "pop", 1, bi_pop }, { "type", 1, bi_type },
    { "bytes", 1, bi_bytes },
    { "pack_u8", 3, bi_pack_u8 }, { "pack_i8", 3, bi_pack_i8 },
    { "pack_u16", 3, bi_pack_u16 }, { "pack_i16", 3, bi_pack_i16 },
    { "pack_u32", 3, bi_pack_u32 }, { "pack_i32", 3, bi_pack_i32 },
    { "pack_f32", 3, bi_pack_f32 }, { "pack_f64", 3, bi_pack_f64 },
    { "unpack_u8", 2, bi_unpack_u8 }, { "unpack_i8", 2, bi_unpack_i8 },
    { "unpack_u16", 2, bi_unpack_u16 }, { "unpack_i16", 2, bi_unpack_i16 },
    { "unpack_u32", 2, bi_unpack_u32 }, { "unpack_i32", 2, bi_unpack_i32 },
    { "unpack_f32", 2, bi_unpack_f32 }, { "unpack_f64", 2, bi_unpack_f64 },
    { "pack_bytes", 3, bi_pack_bytes }, { "pack_str", 3, bi_pack_str },
    { "pack_data", 4, bi_pack_data },
    { "unpack_bytes", 3, bi_unpack_bytes }, { "unpack_str", 3, bi_unpack_str },
    { "keys", 1, bi_keys }, { "values", 1, bi_values }, { "has_key", 2, bi_has_key },
    { "abs", 1, bi_abs }, { "min", 2, bi_min }, { "max", 2, bi_max },
    { "floor", 1, bi_floor }, { "ceil", 1, bi_ceil }, { "sqrt", 1, bi_sqrt },
    { "pow", 2, bi_pow }, { "sin", 1, bi_sin }, { "cos", 1, bi_cos }, { "tan", 1, bi_tan },
    { "atan2", 2, bi_atan2 }, { "atan", 1, bi_atan }, { "asin", 1, bi_asin },
    { "acos", 1, bi_acos }, { "ln", 1, bi_ln }, { "log10", 1, bi_log10 },
    { "exp", 1, bi_exp }, { "band", 2, bi_band }, { "bor", 2, bi_bor },
    { "bxor", 2, bi_bxor }, { "bnot", 1, bi_bnot }, { "shl", 2, bi_shl }, { "shr", 2, bi_shr },
    { "num", 1, bi_num }, { "str", 1, bi_str }, { "bool", 1, bi_bool },
    { "rand", 0, bi_rand }, { "rand_seed", 1, bi_rand_seed }, { "randbelow", 1, bi_randbelow },
    { "upper", 1, bi_upper }, { "lower", 1, bi_lower }, { "contains", 2, bi_contains },
    { "substr", -1, bi_substr }, { "split", 2, bi_split }, { "join", 2, bi_join },
    { "char_code_at", 2, bi_char_code_at }, { "range", 2, bi_range },
    { "input", 0, bi_input }, { "ticks", 0, bi_ticks }, { "time", 0, bi_time },
    { "sleep_ms", 1, bi_sleep_ms }, { "env", 1, bi_env },
    { "shell_run", 1, bi_shell_run },
    { "run_linux", -1, bi_run_linux }, { "run_linux0", -1, bi_run_linux0 },
    { "run_linux_args", 3, bi_run_linux_args },
    { "read_file", 1, bi_read_file }, { "file_exists", 1, bi_file_exists }, { "files", 0, bi_files },
    { "write_file", 2, bi_write_file }, { "delete_file", 1, bi_delete_file },
    { "mkdir_p", 1, bi_mkdir_p }, { "write_ppm", 4, bi_write_ppm },
    { "fb_width", 0, bi_fb_width }, { "fb_height", 0, bi_fb_height },
    { "fb_clear", 1, bi_fb_clear }, { "fb_rect", 5, bi_fb_rect },
    { "fb_text", 5, bi_fb_text }, { "fb_present", 0, bi_fb_present },
    { "fb_image", 6, bi_fb_image },
    { "img_gray", 1, bi_img_gray },
    { "cam_gray", 0, bi_cam_gray },
    { "cam_start", 0, bi_cam_start }, { "cam_stop", 0, bi_cam_stop },
    { "cam_frame", 0, bi_cam_frame },
    { "qr_decode", 7, bi_qr_decode },
    { "fb_blit_gray", 7, bi_fb_blit_gray },
    { "fb_blit_rgb", 7, bi_fb_blit_rgb },
    { "fb_line", 5, bi_fb_line }, { "fb_disc", 4, bi_fb_disc },
    { "fb_ring", 5, bi_fb_ring }, { "fb_rrect", 6, bi_fb_rrect },
    { "fb_arc", 8, bi_fb_arc }, { "fb_bezier", 10, bi_fb_bezier },
    { "fb_grad", -1, bi_fb_grad }, { "fb_rrect_b", 7, bi_fb_rrect_b },
    { "fb_shadow", 7, bi_fb_shadow }, { "fb_clip", 4, bi_fb_clip },
    { "fb_clip_end", 0, bi_fb_clip_end }, { "fb_alpha_rect", 6, bi_fb_alpha_rect },
    { "poll_key", 0, bi_poll_key }, { "poll_click", 0, bi_poll_click },
    { "mouse_x", 0, bi_mouse_x }, { "mouse_y", 0, bi_mouse_y },
    { "mouse_down", 0, bi_mouse_down }, { "mouse_rdown", 0, bi_mouse_rdown },
    { "shift_down", 0, bi_shift_down },
    { "cursor_hide", 1, bi_cursor_hide },
    { "key_down", 1, bi_key_down }, { "rgb", 3, bi_rgb }, { "clamp", 3, bi_clamp },
    { "md_html", 1, bi_md_html }, { "md_draw", 6, bi_md_draw },
};

#define NMAIN ((int)(sizeof BUILTINS / sizeof BUILTINS[0]))
int fz_builtin_find(const char *name){
    for(int i = 0; i < NMAIN; i++)
        if(!strcmp(BUILTINS[i].name, name)) return i;
    for(int i = 0; i < r3d_ndefs; i++)
        if(!strcmp(r3d_defs[i].name, name)) return NMAIN + i;
    for(int i = 0; i < snd_ndefs; i++)
        if(!strcmp(snd_defs[i].name, name)) return NMAIN + r3d_ndefs + i;
    for(int i = 0; i < fnet_ndefs; i++)
        if(!strcmp(fnet_defs[i].name, name)) return NMAIN + r3d_ndefs + snd_ndefs + i;
    for(int i = 0; i < ui_ndefs; i++)
        if(!strcmp(ui_defs[i].name, name)) return NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + i;
    for(int i = 0; i < m3d_ndefs; i++)
        if(!strcmp(m3d_defs[i].name, name)) return NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs + i;
    for(int i = 0; i < mesh_ndefs; i++)
        if(!strcmp(mesh_defs[i].name, name)) return NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs + m3d_ndefs + i;
    for(int i = 0; i < aw_ndefs; i++)
        if(!strcmp(aw_defs[i].name, name)) return NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs + m3d_ndefs + mesh_ndefs + i;
    return -1;
}

static const BDef *bdef(int id){
    if(id < NMAIN) return &BUILTINS[id];
    if(id < NMAIN + r3d_ndefs) return &r3d_defs[id - NMAIN];
    if(id < NMAIN + r3d_ndefs + snd_ndefs) return &snd_defs[id - NMAIN - r3d_ndefs];
    if(id < NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs) return &fnet_defs[id - NMAIN - r3d_ndefs - snd_ndefs];
    if(id < NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs) return &ui_defs[id - NMAIN - r3d_ndefs - snd_ndefs - fnet_ndefs];
    if(id < NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs + m3d_ndefs) return &m3d_defs[id - NMAIN - r3d_ndefs - snd_ndefs - fnet_ndefs - ui_ndefs];
    if(id < NMAIN + r3d_ndefs + snd_ndefs + fnet_ndefs + ui_ndefs + m3d_ndefs + mesh_ndefs) return &mesh_defs[id - NMAIN - r3d_ndefs - snd_ndefs - fnet_ndefs - ui_ndefs - m3d_ndefs];
    return &aw_defs[id - NMAIN - r3d_ndefs - snd_ndefs - fnet_ndefs - ui_ndefs - m3d_ndefs - mesh_ndefs];
}
void fz_release_resources(void *owner){ r3d_release(owner); snd_release(owner); fnet_release(owner); ui_release(owner); m3d_release(owner); mesh_release(owner); aw_release(owner); sysdlg_done(owner); }
int fz_builtin_argc(int id){ return bdef(id)->argc; }

Val fz_builtin_call(int id, Val *args, int nargs){
    return bdef(id)->fn(args, nargs);
}
