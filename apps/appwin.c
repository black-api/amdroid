/* appwin.c — installed apps (.adp Fuss programs) in windows.
 *
 * Four window slots sit after the built-in apps in ui_apps (UI_FIRST_WIN ..). They are not
 * on the desktop or in the dock; a slot shows up on the taskbar while its app runs. Each
 * runs its program as a task (fuss/task.c) that draws into a canvas. When the window
 * changes size (maximize, restore, snap, grip resize, fullscreen) the canvas is
 * reallocated at the new body size and the task retargeted (fuss_task_resize), so the
 * program fills its window instead of being letterboxed; programs that ask
 * fb_width()/fb_height() per frame (Mousepad does) adapt at once. Large jumps resize
 * immediately; small grip-drag steps wait until the size settles for a few ticks so a
 * drag does not churn the heap. Only if the new canvas cannot be allocated does the old
 * scaled-to-fit drawing remain, as a fallback. Keys and clicks go to the app while its
 * window is in front. When the program ends (Esc in most apps), the window closes; an
 * error is shown as a notification. */
#include "amdroid/ui.h"
#include "amdroid/fuss.h"
#include "amdroid/pkg.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"
#include "amdroid/heap.h"

extern void win_open_app(int a, u64 now);
extern void win_focus(int a);
extern rect_t win_body(int a);
extern int  win_is_open(int a);

typedef struct {
    char name[PKG_NAME_MAX];
    char id[PKG_ID_MAX];
    char path[64];
    fz_task_t *task;
    u32 *canvas; u32 w, h;
    int hide_cursor;                  /* the program called cursor_hide (see gui.c) */
    rect_t shown;                /* where the canvas was drawn last, for mapping clicks */
    u32 pend_w, pend_h; u64 pend_at;    /* a small resize waiting for the size to settle */
} slot_t;

static slot_t slots[UI_NWIN];

static int slot_index(int k){ return UI_FIRST_WIN + k; }

/* 1 when window a is a Fuss-app slot whose program hid the cursor (gui.c). */
int appwin_hide_cursor(int a){
    int k = a - UI_FIRST_WIN;
    if(k < 0 || k >= UI_NWIN) return 0;
    return slots[k].task ? slots[k].hide_cursor : 0;
}

static void w_open(int k){
    slot_t *s = &slots[k];
    rect_t b = win_body(slot_index(k));
    s->w = b.w ? b.w : 640; s->h = b.h ? b.h : 480;
    s->canvas = kcalloc((size_t)s->w * s->h, 4);     /* black until the first frame */
    s->task = s->canvas ? fuss_task_new(s->path, s->canvas, s->w, s->h) : 0;
    if(!s->task) ui_notify(-1, "Not enough memory", s->name);
}

/* The window body is now bw x bh. Reallocate the canvas at that size (keeping the
 * overlapping pixels, so the picture does not blank for a frame) and point the task at
 * it. Returns 1 when the canvas now matches bw x bh. */
static int w_realloc_canvas(int k, u32 bw, u32 bh){
    slot_t *s = &slots[k];
    if(!bw || !bh) return 0;
    if(s->canvas && s->w == bw && s->h == bh) return 1;
    u32 *nc = kcalloc((size_t)bw * bh, 4);     /* black where the old picture does not reach */
    if(!nc) return 0;                          /* keep the old canvas: scaled fallback in w_draw */
    if(s->canvas){
        u32 cw = s->w < bw ? s->w : bw, ch = s->h < bh ? s->h : bh;
        for(u32 y = 0; y < ch; y++)
            for(u32 x = 0; x < cw; x++)
                nc[y * bw + x] = s->canvas[y * s->w + x];
    }
    if(s->canvas) kfree(s->canvas);
    s->canvas = nc; s->w = bw; s->h = bh;
    s->pend_w = s->pend_h = 0;
    if(s->task) fuss_task_resize(s->task, nc, bw, bh);
    return 1;
}

/* Resize the canvas to body b when the window has changed size. Big jumps (maximize,
 * restore, snap, fullscreen) go now; small steps (grip drag) wait until the requested
 * size has stood still for a few ticks. */
static void w_resize_if_needed(int k, rect_t b){
    slot_t *s = &slots[k];
    if(!s->task || !b.w || !b.h) return;
    if(b.w == s->w && b.h == s->h){ s->pend_w = s->pend_h = 0; s->shown = b; return; }
    int dw = (int)b.w - (int)s->w, dh = (int)b.h - (int)s->h;
    if(dw < 0) dw = -dw;
    if(dh < 0) dh = -dh;
    if(dw > 24 || dh > 24){
        if(w_realloc_canvas(k, b.w, b.h)) s->shown = b;
        return;
    }
    u64 now = timer_ticks();
    if(b.w != s->pend_w || b.h != s->pend_h){ s->pend_w = b.w; s->pend_h = b.h; s->pend_at = now; return; }
    if(now - s->pend_at >= 3 && w_realloc_canvas(k, b.w, b.h)) s->shown = b;
}

static void w_close(int k){
    slot_t *s = &slots[k];
    if(s->task){ fuss_task_free(s->task); s->task = 0; }
    if(s->canvas){ kfree(s->canvas); s->canvas = 0; }
    s->id[0] = 0;
}

static void w_draw(int k, rect_t b){
    slot_t *s = &slots[k];
    w_resize_if_needed(k, b);
    if(!s->canvas){ ui_fill(b, 0); return; }
    if(b.w == s->w && b.h == s->h){
        fb_blit_over((i32)b.x, (i32)b.y, s->w, s->h, s->canvas);
        s->shown = b;
        return;
    }
    /* scaled to fit, keeping the shape; black bars around it */
    u32 dw = b.w, dh = (u32)((u64)s->h * b.w / s->w);
    if(dh > b.h){ dh = b.h; dw = (u32)((u64)s->w * b.h / s->h); }
    if(!dw) dw = 1;
    if(!dh) dh = 1;
    u32 x = b.x + (b.w - dw) / 2, y = b.y + (b.h - dh) / 2;
    u32 bg = s->canvas[0] & 0xFFFFFF;           /* the bars take the app's own background */
    if(dh < b.h){ ui_fill((rect_t){ b.x, b.y, b.w, y - b.y }, bg); ui_fill((rect_t){ b.x, y + dh, b.w, b.y + b.h - y - dh }, bg); }
    if(dw < b.w){ ui_fill((rect_t){ b.x, y, x - b.x, dh }, bg); ui_fill((rect_t){ x + dw, y, b.x + b.w - x - dw, dh }, bg); }
    fb_blit_over_scaled((i32)x, (i32)y, dw, dh, s->w, s->h, s->canvas);
    s->shown = (rect_t){ x, y, dw, dh };
}

static void w_tick(int k){
    slot_t *s = &slots[k];
    if(!s->task) return;
    /* the window may have been maximized/resized since the last slice: retarget the
     * canvas before the program runs, so this very frame is drawn at the new size */
    w_resize_if_needed(k, win_body(slot_index(k)));
    /* the pointer, mapped into canvas coords, for hover/drag (the ui.* widgets) */
    {
        int x = ui_mouse_x(), y = ui_mouse_y(), cx = -1, cy = -1;
        if(s->shown.w && s->shown.h && ui_contains(s->shown, x, y)){
            cx = (int)((u64)(u32)(x - (int)s->shown.x) * s->w / s->shown.w);
            cy = (int)((u64)(u32)(y - (int)s->shown.y) * s->h / s->shown.h);
        }
        fuss_task_mouse(s->task, cx, cy, ui_mouse_held());
    }
    int done = fuss_task_run(s->task);
    s->hide_cursor = fuss_task_hide_cursor(s->task);   /* the game captured the mouse? */
    if(fuss_task_frame(s->task)) ui_redraw();
    if(done){
        if(fuss_task_code(s->task) != 0){
            const char *e = fuss_task_error(s->task);
            ui_notify(-1, s->name, e && e[0] ? e : "The app stopped with an error");
        }
        ui_app_close(slot_index(k));            /* the program ended: so does its window */
    }
}

static int w_key(int k, int c){
    slot_t *s = &slots[k];
    if(s->task) fuss_task_key(s->task, c);
    return 1;                                    /* Esc too: the app decides when to quit */
}

/* the wheel, or a finger dragged up and down: keys 150 (back) and 151 (on) */
static void w_scroll(int k, int dz){
    slot_t *s = &slots[k];
    if(!s->task) return;
    for(int i = 0; i < (dz < 0 ? -dz : dz) && i < 8; i++) fuss_task_key(s->task, dz > 0 ? 151 : 150);
}

static void w_click(int k, rect_t b, int x, int y){
    (void)b;
    slot_t *s = &slots[k];
    if(!s->task || !s->shown.w || !s->shown.h) return;
    if(!ui_contains(s->shown, x, y)) return;
    int cx = (int)((u64)(u32)(x - (int)s->shown.x) * s->w / s->shown.w);
    int cy = (int)((u64)(u32)(y - (int)s->shown.y) * s->h / s->shown.h);
    fuss_task_click(s->task, cx, cy);
}

/* one set of callbacks per slot */
#define SLOT(k) \
    static void open##k(void){ w_open(k); } \
    static void close##k(void){ w_close(k); } \
    static void draw##k(rect_t b, int f){ (void)f; w_draw(k, b); } \
    static int  key##k(int c){ return w_key(k, c); } \
    static void click##k(rect_t b, int x, int y){ w_click(k, b, x, y); } \
    static void tick##k(void){ w_tick(k); } \
    static void scroll##k(rect_t b, int x, int y, int dz){ (void)b; (void)x; (void)y; w_scroll(k, dz); }
SLOT(0) SLOT(1) SLOT(2) SLOT(3)

#define APP(k) { .name = slots[k].name, .icon = UI_ICO_STORE, .open = open##k, .close = close##k, \
                 .draw = draw##k, .key = key##k, .click = click##k, .tick = tick##k, .scroll = scroll##k }
app_t app_win[UI_NWIN] = { APP(0), APP(1), APP(2), APP(3) };

void appwin_close(const char *id){
    for(int k = 0; k < UI_NWIN; k++)
        if(slots[k].id[0] && ui_streq(slots[k].id, id) && win_is_open(slot_index(k))) ui_app_close(slot_index(k));
}

/* Opens an installed app in a window (or brings its window to the front). 0 on success. */
int appwin_launch(const char *id){
    for(int k = 0; k < UI_NWIN; k++)
        if(slots[k].id[0] && ui_streq(slots[k].id, id) && win_is_open(slot_index(k))){
            win_focus(slot_index(k));
            return 0;
        }
    int k = -1;
    for(int i = 0; i < UI_NWIN; i++) if(!win_is_open(slot_index(i))){ k = i; break; }
    if(k < 0){ ui_notify(-1, "Too many apps open", "Close one of the app windows first"); return -1; }
    slot_t *s = &slots[k];
    if(pkg_entry_path(id, s->path, sizeof s->path) != 0) return -1;
    ui_copy(s->id, id, sizeof s->id);
    /* the name and icon from the installed package */
    ui_copy(s->name, id, sizeof s->name);
    app_win[k].icon = UI_ICO_STORE;
    static pkg_meta_t list[PKG_MAX_APPS];
    int n = pkg_list(list, PKG_MAX_APPS);
    for(int i = 0; i < n; i++)
        if(ui_streq(list[i].id, id)){
            if(list[i].name[0]) ui_copy(s->name, list[i].name, sizeof s->name);
            if(list[i].icon >= 0 && list[i].icon <= UI_ICO_CC) app_win[k].icon = list[i].icon;
        }
    win_open_app(slot_index(k), timer_ticks());
    return 0;
}
