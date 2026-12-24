/* task.c — Fuss programs running in windows.
 *
 * A windowed program runs on a C stack of its own (a coroutine), with its own interpreter
 * state, heap and value stack. The desktop gives it a slice of time each tick
 * (fuss_task_run): the program's state is swapped into the interpreter's globals, drawing
 * is pointed at the window's canvas (fb_target), and the program runs until it presents a
 * frame, sleeps, waits for a key, or has used its slice. Then everything is swapped back
 * and the desktop carries on. So several programs and the desktop all keep running, and a
 * program that never yields cannot freeze the screen (loops and calls count steps).
 *
 * Kernel code is not preempted, so nothing else touches the interpreter meanwhile. */
#include "fuss_int.h"
#include "amdroid/fuss.h"
#include "amdroid/heap.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"
#include "amdroid/keyboard.h"
#include "amdroid/sched.h"
#include <string.h>

#define TASK_CSTACK   (256u * 1024u)   /* C stack */
#define TASK_VALS     (16u * 1024u)    /* value stack: call frames */
#define TASK_DEPTH    200              /* Fuss calls deep */
int fz_task_arena_mb = 90;             /* Settings: Developer options (prefs.arena_mb); arena_init falls back by halving toward 2 MiB if the kernel heap is full */
#define TASK_ARENA    ((u32)(fz_task_arena_mb >= 2 && fz_task_arena_mb <= 90 ? fz_task_arena_mb : 90) << 20)
#define SLICE_MS      4                /* a slice, when the program does not yield by itself */
#define KEYQ          64
#define CLICKQ        16

enum { T_NEW, T_RUNNING, T_DONE };

struct fz_task {
    fz_state_t st;
    void *sp;                    /* its stack pointer while switched out */
    char *cstack;
    Val *vals;
    u32 *canvas; u32 w, h;
    char path[64];
    int state, code;
    char err[120];
    u64 wake;                    /* ticks: do not run before this */
    int frame;                   /* presented a frame since the last fuss_task_frame() */
    int keys[KEYQ]; int kh, kt;
    int kback;                        /* one key pushed back (the ui scroll drain) */
    int cx[CLICKQ], cy[CLICKQ]; int ch, ct;
    int lastx, lasty;
    int mx, my, mdown;                  /* the pointer right now, in canvas coords (x < 0: away) */
    int hide_cursor;                    /* the program asked to hide the pointer (cursor_hide) */
    u64 key_at;                  /* ticks of the last key this window was given (it has the focus if recent) */
};

struct fz_task *fz_task_cur;
int fz_task_steps;

static fz_state_t outer;         /* the interpreter as it was before a task was switched in */
static void *outer_sp;
static u64 slice_tsc, tsc_per_ms;
static u64 cal_tick, cal_tsc;

/* ---- the stack switch (callee-saved registers, then the stack pointer) ---- */
void fz_coro_switch(void **save_sp, void *new_sp);
__asm__(
".text\n"
".globl fz_coro_switch\n"
"fz_coro_switch:\n"
"\tpushq %rbp\n\tpushq %rbx\n\tpushq %r12\n\tpushq %r13\n\tpushq %r14\n\tpushq %r15\n"
"\tmovq %rsp, (%rdi)\n"
"\tmovq %rsi, %rsp\n"
"\tpopq %r15\n\tpopq %r14\n\tpopq %r13\n\tpopq %r12\n\tpopq %rbx\n\tpopq %rbp\n"
"\tret\n"
".previous\n");

/* back to the desktop; returns when the desktop runs this task again */
static void yield(void){
    struct fz_task *t = fz_task_cur;
    fz_coro_switch(&t->sp, outer_sp);
}

const char *fz_task_prog_path(void){
    return fz_task_cur ? fz_task_cur->path : "";
}

static void entry(void){
    struct fz_task *t = fz_task_cur;
    int code = fuss_run_file(t->path);
    t->code = code;
    t->state = T_DONE;
    for(;;) yield();                     /* never resumed again */
}

/* ---- the program's side (called from the builtins and the evaluator) ---- */
void fz_task_check(void){
    fz_task_steps = 0;
    snd_pump();
    u64 now = sched_tsc();
    if(tsc_per_ms ? now - slice_tsc >= SLICE_MS * tsc_per_ms : 0){ yield(); return; }
    if(!tsc_per_ms && timer_ticks() != cal_tick) yield();   /* not calibrated yet: a tick at most */
}
void fz_task_present(void){ fz_task_cur->frame = 1; yield(); }
void fz_task_sleep(u32 ms){
    struct fz_task *t = fz_task_cur;
    t->wake = timer_ticks() + (ms + 9) / 10;
    yield();
}
void fz_task_wait(void){ fz_task_cur->wake = timer_ticks() + 1; yield(); }
int fz_task_key(void){
    struct fz_task *t = fz_task_cur;
    if(t->kback >= 0){ int k = t->kback; t->kback = -1; return k; }
    if(t->kh == t->kt) return -1;
    int k = t->keys[t->kh];
    t->kh = (t->kh + 1) % KEYQ;
    return k;
}
void fz_task_key_unget(int c){
    struct fz_task *t = fz_task_cur;
    if(t && t->kback < 0) t->kback = c;
}
int fz_task_click(void){
    struct fz_task *t = fz_task_cur;
    if(t->ch == t->ct) return 0;
    t->lastx = t->cx[t->ch]; t->lasty = t->cy[t->ch];
    t->ch = (t->ch + 1) % CLICKQ;
    return 1;
}
/* key_down(): held right now, and only while this window is the one being typed into */
int fz_task_key_down(int c){
    if(!keyboard_down(c)) return 0;
    if(fz_task_cur && timer_ticks() - fz_task_cur->key_at > 150) return 0;
    return 1;
}
int fz_task_click_x(void){ return fz_task_cur ? fz_task_cur->lastx : -1; }
int fz_task_click_y(void){ return fz_task_cur ? fz_task_cur->lasty : -1; }
void fz_task_error(const char *msg){
    struct fz_task *t = fz_task_cur;
    if(!t || t->err[0]) return;
    u32 n = 0;
    while(msg[n] && n < sizeof t->err - 1){ t->err[n] = msg[n]; n++; }
    t->err[n] = 0;
}

/* ---- the desktop's side ---- */
fz_task_t *fuss_task_new(const char *path, u32 *canvas, u32 w, u32 h){
    fz_task_t *t = kcalloc(1, sizeof *t);
    if(!t) return 0;
    t->cstack = kmalloc(TASK_CSTACK);
    t->vals = kmalloc(TASK_VALS * sizeof(Val));
    if(!t->cstack || !t->vals){ fuss_task_free(t); return 0; }
    u32 n = 0;
    while(path[n] && n < sizeof t->path - 1){ t->path[n] = path[n]; n++; }
    t->path[n] = 0;
    t->canvas = canvas; t->w = w; t->h = h;
    t->kback = -1; t->mx = -1;
    /* a fresh interpreter: its own value stack, C stack top and a small heap */
    t->st.stack = t->vals;
    t->st.stack_cap = TASK_VALS;
    t->st.max_depth = TASK_DEPTH;
    t->st.cstack_top = t->cstack + TASK_CSTACK;
    t->st.arena_want = TASK_ARENA;
    /* the first switch "returns" into entry() */
    u64 *sp = (u64 *)(((unsigned long)(t->cstack + TASK_CSTACK)) & ~15ul);
    *--sp = 0;                           /* entry's (absent) return address: keeps the ABI alignment */
    *--sp = (u64)(unsigned long)entry;
    for(int i = 0; i < 6; i++) *--sp = 0;   /* rbp rbx r12..r15 */
    t->sp = sp;
    t->state = T_NEW;
    return t;
}

int fuss_task_run(fz_task_t *t){
    if(!t || t->state == T_DONE) return 1;
    u64 now = timer_ticks();
    if(now < t->wake) return 0;
    /* learn the TSC rate from the timer, once */
    if(!tsc_per_ms){
        if(!cal_tick){ cal_tick = now; cal_tsc = sched_tsc(); }
        else if(now - cal_tick >= 20) tsc_per_ms = (sched_tsc() - cal_tsc) / ((now - cal_tick) * 10);
    }
    fz_state_save(&outer);
    fz_state_load(&t->st);
    fz_task_cur = t;
    fz_task_steps = 0;
    t->state = T_RUNNING;
    if(!tsc_per_ms) cal_tick = now;      /* the "one tick at most" rule counts from here */
    slice_tsc = sched_tsc();
    fb_target(t->canvas, t->w, t->h);
    fz_coro_switch(&outer_sp, t->sp);
    fb_target_screen();
    fz_task_cur = 0;
    fz_state_save(&t->st);
    fz_state_load(&outer);
    return t->state == T_DONE;
}

/* The desktop resized the window: retarget the program at the new canvas. Safe between
 * slices (the program is switched out then); the next fuss_task_run points fb_target at
 * the new buffer, so fb_width()/fb_height() report the new size to programs that ask
 * per frame. Killing the old buffer is the caller's job, after this. */
void fuss_task_resize(fz_task_t *t, u32 *canvas, u32 w, u32 h){
    if(!t || !canvas || !w || !h) return;
    t->canvas = canvas; t->w = w; t->h = h;
}

int fuss_task_frame(fz_task_t *t){ int f = t->frame; t->frame = 0; return f; }
int fuss_task_done(fz_task_t *t){ return !t || t->state == T_DONE; }
int fuss_task_code(fz_task_t *t){ return t ? t->code : 0; }
const char *fuss_task_error(fz_task_t *t){ return t ? t->err : ""; }

void fuss_task_key(fz_task_t *t, int c){
    int nt = (t->kt + 1) % KEYQ;
    if(nt == t->kh) return;              /* full: drop it */
    t->keys[t->kt] = c; t->kt = nt;
    t->key_at = timer_ticks();
    t->wake = 0;                         /* a waiting program wakes up */
}
void fuss_task_click(fz_task_t *t, int x, int y){
    int nt = (t->ct + 1) % CLICKQ;
    if(nt == t->ch) return;
    t->cx[t->ct] = x; t->cy[t->ct] = y; t->ct = nt;
}
/* the desktop feeds the pointer state every tick (hover for ui.* widgets) */
void fuss_task_mouse(fz_task_t *t, int x, int y, int down){
    t->mx = x; t->my = y; t->mdown = down & 3;   /* button bits: 1 left, 2 right */
}
/* the program's side, used by the ui.* builtins */
int fuss_task_hide_cursor(fz_task_t *t){ return t ? t->hide_cursor : 0; }
void fz_task_set_hide_cursor(int on){
    struct fz_task *t = fz_task_cur;
    if(t) t->hide_cursor = on ? 1 : 0;
}
void fz_task_mouse_state(int *x, int *y, int *down){
    struct fz_task *t = fz_task_cur;
    *x = t ? t->mx : -1; *y = t ? t->my : -1; *down = t ? t->mdown : 0;
}

void fuss_task_free(fz_task_t *t){
    if(!t) return;
    fz_release_resources(t);
    fz_gc_release(&t->st);
    /* the compile-time tables; the program's syntax tree stays (it is small) */
    if(t->st.declared) kfree((void *)t->st.declared);
    if(t->st.visited) kfree((void *)t->st.visited);
    if(t->st.fns) kfree(t->st.fns);
    if(t->st.gnames) kfree((void *)t->st.gnames);
    if(t->st.glob) kfree(t->st.glob);
    if(t->cstack) kfree(t->cstack);
    if(t->vals) kfree(t->vals);
    kfree(t);
}
