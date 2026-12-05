/* appwin.c — installed apps (.adp Fuss programs) in windows.
 *
 * Four window slots sit after the built-in apps in ui_apps (UI_FIRST_WIN ..). They are not
 * on the desktop or in the dock; a slot shows up on the taskbar while its app runs. Each
 * runs its program as a task (fuss/task.c) that draws into a canvas the size the window
 * had when it opened; the canvas is shown scaled to fit when the window is resized or
 * maximized. Keys and clicks go to the app while its window is in front. When the
 * program ends (Esc in most apps), the window closes; an error is shown as a notification. */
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
    rect_t shown;                /* where the canvas was drawn last, for mapping clicks */
} slot_t;

static slot_t slots[UI_NWIN];

static int slot_index(int k){ return UI_FIRST_WIN + k; }

static void w_open(int k){
    slot_t *s = &slots[k];
    rect_t b = win_body(slot_index(k));
    s->w = b.w ? b.w : 640; s->h = b.h ? b.h : 480;
    s->canvas = kcalloc((size_t)s->w * s->h, 4);     /* black until the first frame */
    s->task = s->canvas ? fuss_task_new(s->path, s->canvas, s->w, s->h) : 0;
    if(!s->task) ui_notify(-1, "Not enough memory", s->name);
}

static void w_close(int k){
    slot_t *s = &slots[k];
    if(s->task){ fuss_task_free(s->task); s->task = 0; }
    if(s->canvas){ kfree(s->canvas); s->canvas = 0; }
    s->id[0] = 0;
}

static void w_draw(int k, rect_t b){
    slot_t *s = &slots[k];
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
    int done = fuss_task_run(s->task);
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
