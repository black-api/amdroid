/* Window manager: placement, stacking, focus, dragging and the chrome around each app. */
#include "gui_internal.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"

static rect_t rects[UI_MAX_APPS];
static int is_open[UI_MAX_APPS];
static int is_min[UI_MAX_APPS];
static u64 start[UI_MAX_APPS];          /* open animation start tick */
static int zord[UI_MAX_APPS], zn = 0;  /* bottom .. top */
static int cascade = 0;
static int scr_w = 0, scr_h = 0;

int win_drag_app = -1, win_drag_dx = 0, win_drag_dy = 0;
int win_snap_zone = 0;                  /* while dragging: 1 left half, 2 right half, 3 maximize */

static rect_t saved[UI_MAX_APPS];       /* the size before maximizing or snapping */
static int is_max[UI_MAX_APPS];         /* 0 normal, 1 maximized, 2 snapped to a half */
static rect_t remembered[UI_MAX_APPS];  /* where each app was when it was last closed */
static int has_mem[UI_MAX_APPS];
static int ptr_x = -1, ptr_y = -1;      /* the pointer, for hover on the title buttons */
static int dirty[UI_MAX_APPS];          /* the app has something new to show */
static int inited = 0;

void win_set_pointer(int x, int y){ ptr_x = x; ptr_y = y; }
void win_mark_dirty(int a){ if(a >= 0 && a < UI_MAX_APPS) dirty[a] = 1; }
/* part of the window changed (a video picture): only that box is drawn again */
static int dirty_part[UI_MAX_APPS];
static rect_t dirty_r[UI_MAX_APPS];
void win_mark_dirty_rect(int a, rect_t r){
    if(a < 0 || a >= UI_MAX_APPS || !r.w || !r.h) return;
    if(!dirty_part[a]){ dirty_r[a] = r; dirty_part[a] = 1; return; }
    rect_t o = dirty_r[a];
    u32 x0 = o.x < r.x ? o.x : r.x, y0 = o.y < r.y ? o.y : r.y;
    u32 x1 = o.x + o.w > r.x + r.w ? o.x + o.w : r.x + r.w, y1 = o.y + o.h > r.y + r.h ? o.y + o.h : r.y + r.h;
    dirty_r[a] = (rect_t){ x0, y0, x1 - x0, y1 - y0 };
}
int  win_is_max(int a){ return is_max[a]; }

/* The screen above the taskbar: what maximized and snapped windows fill. */
static rect_t work_area(void){
#ifdef PHONE
    /* On a phone an app fills the screen between the status bar and the gesture area the
     * nav pill lives in. */
    return (rect_t){ 0, PHONE_STATUS_H, (u32)scr_w, (u32)(scr_h - PHONE_STATUS_H - PHONE_NAV_H) };
#else
    /* What the island and the taskbar leave free. */
    return lay_work_to();
#endif
}

static int clampi_(int v, int lo, int hi){ return v < lo ? lo : (v > hi ? hi : v); }

#ifndef PHONE
/* A window moved, and shrunk if it has to be, to lie inside the free area. */
static rect_t fit_into(rect_t r, rect_t a){
    if(r.w > a.w) r.w = a.w;
    if(r.h > a.h) r.h = a.h;
    r.x = (u32)clampi_((int)r.x, (int)a.x, (int)(a.x + a.w - r.w));
    r.y = (u32)clampi_((int)r.y, (int)a.y, (int)(a.y + a.h - r.h));
    return r;
}
#endif

int win_at(int x, int y){
    for(int i = zn - 1; i >= 0; i--){
        int a = zord[i];
        if(is_open[a] && !is_min[a] && ui_contains(rects[a], x, y)) return a;
    }
    return -1;
}

int    win_is_open(int a){ return is_open[a]; }
int    win_is_min(int a){ return is_min[a]; }
rect_t win_rect_of(int a){ return rects[a]; }

rect_t win_body(int a){
    rect_t r = rects[a];
#ifdef PHONE
    /* An app that draws its own bars (the Phone app) gets the whole window; the others sit
     * under the shell's title bar with a margin, as a desktop window does. */
    if(a >= 0 && a < UI_MAX_APPS && ui_apps[a] && ui_apps[a]->nochrome) return r;
    return (rect_t){ r.x + 8, r.y + PHONE_BAR_H, r.w - 16, r.h - PHONE_BAR_H - 8 };
#else
    return (rect_t){ r.x + UI_PAD, r.y + UI_TITLE_H + 12, r.w - 2 * UI_PAD, r.h - UI_TITLE_H - 12 - UI_PAD };
#endif
}
rect_t win_close_button(int a){
    rect_t r = rects[a];
    return (rect_t){ r.x + r.w - 44, r.y + 6, 36, 36 };
}
rect_t win_max_button(int a){
    rect_t r = rects[a];
    return (rect_t){ r.x + r.w - 84, r.y + 6, 36, 36 };
}
rect_t win_min_button(int a){
    rect_t r = rects[a];
    return (rect_t){ r.x + r.w - 124, r.y + 6, 36, 36 };
}

void win_toggle_max(int a){
    if(is_max[a]){ rects[a] = saved[a]; is_max[a] = 0; return; }
    saved[a] = rects[a];
    rects[a] = work_area();
    is_max[a] = 1;
}

static rect_t snap_rect(int zone);

/* zone 1 = left half, 2 = right half, 3 = the whole work area */
void win_snap(int a, int zone){
    if(zone < 1 || zone > 3) return;
    if(!is_max[a]) saved[a] = rects[a];
    rects[a] = snap_rect(zone);
    is_max[a] = zone == 3 ? 1 : 2;
}

/* Starting to drag a maximized or snapped window gives it back its old size under the pointer.
 * Returns the new horizontal grab offset. */
int win_unsnap_for_drag(int a, int mx){
    if(!is_max[a]) return mx - (int)rects[a].x;
    rect_t old = saved[a];
    int x = mx - (int)old.w / 2;
    if(x < 0) x = 0;
    if(x > scr_w - (int)old.w) x = scr_w - (int)old.w;
    rects[a] = (rect_t){ (u32)x, rects[a].y, old.w, old.h };
    is_max[a] = 0;
    return mx - x;
}

static void zremove(int a){
    int j = 0;
    for(int i = 0; i < zn; i++) if(zord[i] != a) zord[j++] = zord[i];
    zn = j;
}
static void zpush(int a){
    zremove(a);
    zord[zn++] = a;
}
int win_top_app(void){
    for(int i = zn - 1; i >= 0; i--)
        if(is_open[zord[i]] && !is_min[zord[i]]) return zord[i];
    return -1;
}

/* A window size and place that depends on the screen; cascades a little. */
static void place(int a){
#ifdef PHONE
    u32 w = (u32)scr_w;                     /* a phone app is full screen */
#else
    u32 w = ui_portrait() ? (u32)scr_w : (u32)scr_w * 5 / 10;
    if(!ui_portrait()){ if(w < 720) w = 720; if(w > 980) w = 980; }
#endif
#ifdef PHONE
    rect_t area = work_area();
    rects[a] = area;                        /* full screen, no cascade */
    return;
#else
    u32 avail = (u32)scr_h - 48 - 2 * 12 - 24;      /* screen minus taskbar and margins */
    if(lay_edge() != EDGE_NONE) avail = work_area().h;
    u32 h = avail * 90 / 100;
    if(h < 560) h = avail < 560 ? avail : 560;
    if(h > 720) h = 720;
    u32 room = work_area().h;                        /* short screens (800x600): never under the taskbar */
    if(h > room) h = room;
    int off = cascade * 36;
    cascade = (cascade + 1) % 5;
    int x = (scr_w - (int)w) / 2 + off - 72;
    int y = ((int)avail - (int)h) / 2 + off - 24;
    /* below the Dynamic Island (top) and clear of the taskbar (bottom) */
    int ymin = 72, ymax = scr_h - 84 - (int)h;
    if(ymax < ymin) ymax = ymin;
    y = clampi_(y, ymin, ymax);
    rects[a] = (rect_t){ (u32)clampi_(x, 0, scr_w - (int)w), (u32)y, w, h };
    if(lay_edge() != EDGE_NONE) rects[a] = fit_into(rects[a], work_area());
#endif
}

/* Windows stay open while the user is away in the text shell. */
void win_init(u32 sw, u32 sh){
    scr_w = (int)sw; scr_h = (int)sh;
    if(inited) return;
    inited = 1;
    zn = 0;
    for(int a = 0; a < UI_MAX_APPS; a++){ is_open[a] = 0; is_min[a] = 0; }
}

/* A window that is closing or minimizing keeps sliding for a moment after it is gone. */
#define GHOST_TICKS 14
typedef struct { int on; int dy; u64 start; rect_t r; } ghost_t;
static ghost_t ghost[UI_MAX_APPS];

void win_open_app(int a, u64 now){
    if(a < 0 || a >= UI_MAX_APPS || !ui_apps[a]) return;
    ghost[a].on = 0;
    if(!is_open[a]){
        if(has_mem[a]) rects[a] = remembered[a];   /* where it was last time */
#ifndef PHONE
        if(has_mem[a] && lay_edge() != EDGE_NONE) rects[a] = fit_into(rects[a], work_area());
#endif
        else place(a);
        is_max[a] = 0;
        is_open[a] = 1;
        start[a] = now;
        if(ui_apps[a]->open){ ui_app_enter(a); ui_apps[a]->open(); ui_app_leave(); }
    }
    is_min[a] = 0;
    zpush(a);
}

static void start_ghost(int a, int dy){
    ghost[a].on = ui_anim_on;
    ghost[a].dy = dy;
    ghost[a].start = timer_ticks();
    ghost[a].r = rects[a];
}

void win_close_app(int a){
    if(!is_open[a]) return;
    start_ghost(a, 24);
    remembered[a] = is_max[a] ? saved[a] : rects[a];
    has_mem[a] = 1;
    is_open[a] = 0;
    is_min[a] = 0;
    zremove(a);
    if(ui_apps[a]->close){ ui_app_enter(a); ui_apps[a]->close(); ui_app_leave(); }
    if(win_drag_app == a) win_drag_app = -1;
}
void win_minimize(int a){
    if(is_min[a] || !is_open[a]) return;
    start_ghost(a, 140);
    is_min[a] = 1;
}
void win_focus(int a){
    if(is_open[a]){ is_min[a] = 0; zpush(a); }
}
void win_cycle_focus(void){
    int cnt = 0;
    for(int i = 0; i < zn; i++) if(is_open[zord[i]] && !is_min[zord[i]]) cnt++;
    if(cnt > 1) zpush(zord[0]);
}
void win_set_size(int a, int w, int h){
    if(w < WIN_MIN_W) w = WIN_MIN_W;
    if(h < WIN_MIN_H) h = WIN_MIN_H;
    if(w > scr_w) w = scr_w;
    /* nothing covers the taskbar strip: a window resized at the bottom stops above it */
    int bottom = scr_h - 60;
#ifndef PHONE
    if(lay_edge() != EDGE_NONE){
        rect_t wa = work_area();
        bottom = (int)(wa.y + wa.h);
        if((int)rects[a].x + w > (int)(wa.x + wa.w)) w = (int)(wa.x + wa.w) - (int)rects[a].x;
    }
#endif
    if((int)rects[a].y + h > bottom) h = bottom - (int)rects[a].y;
    rects[a].w = (u32)w;
    rects[a].h = (u32)h;
}

rect_t win_grip(int a){
    rect_t r = rects[a];
    return (rect_t){ r.x + r.w - 22, r.y + r.h - 22, 22, 22 };
}

void win_move(int a, int x, int y){
    /* the title bar stays grabbable and the window stops above the taskbar pill */
    if(x < -(int)rects[a].w + 60) x = -(int)rects[a].w + 60;
    if(x > scr_w - 60) x = scr_w - 60;
    int bottom = scr_h - 60, topmost = 0;
#ifndef PHONE
    if(lay_edge() != EDGE_NONE){                       /* a docked bar is not to be covered */
        rect_t wa = work_area();
        bottom = (int)(wa.y + wa.h);
        topmost = (int)wa.y;
        if(lay_edge() == EDGE_LEFT && x < (int)wa.x) x = (int)wa.x;
        if(lay_edge() == EDGE_RIGHT && x > (int)(wa.x + wa.w - rects[a].w)) x = (int)(wa.x + wa.w - rects[a].w);
    }
#endif
    if(y + (int)rects[a].h > bottom) y = bottom - (int)rects[a].h;
    if(y < topmost) y = topmost;
    rects[a].x = (u32)x;
    rects[a].y = (u32)y;
}

#define SHADOW_X 6
#define SHADOW_Y 10

/* The window frame: shadow, surface, title and close mark. The body is drawn only when
 * the app is shown (not for a closing ghost). */
/* The title button under the pointer: 0 minimize, 1 maximize, 2 close, or -1. Only for
 * the window the pointer is really on, not one covered there by another. */
static int hot_button(int a, rect_t r){
#ifdef PHONE
    (void)a; (void)r; return -1;
#else
    if(ptr_x < 0 || win_at(ptr_x, ptr_y) != a) return -1;
    for(int k = 0; k < 3; k++){
        rect_t bt = { r.x + r.w - 124 + (u32)k * 40, r.y + 6, 36, 36 };
        if(ui_contains(bt, ptr_x, ptr_y)) return k;
    }
    return -1;
#endif
}

static void chrome(int a, rect_t r, int focused, int with_body){
    if(!fb_clip_hits((i32)r.x, (i32)r.y, (i32)r.w + SHADOW_X, (i32)r.h + SHADOW_Y)) return;
    int hot_k = with_body ? hot_button(a, r) : -1;
    /* An app that fills the screen itself gets no surface and no shadow under it: it would
     * only be painted over, and the shadow would reach into the gesture strip. */
    int bare = ui_apps[a] && ui_apps[a]->nochrome;
#ifndef PHONE
    bare = 0;
#endif
    if(!bare){
        /* the shadow: only its right and bottom edges show past the window */
        fb_set_clip(r.x + r.w - 16, r.y, 16 + SHADOW_X, r.h + SHADOW_Y);
        ui_rrect(r.x + SHADOW_X, r.y + SHADOW_Y, r.w, r.h, 16, C_SHADOW);
        fb_set_clip(r.x, r.y + r.h - 16, r.w, 16 + SHADOW_Y);
        ui_rrect(r.x + SHADOW_X, r.y + SHADOW_Y, r.w, r.h, 16, C_SHADOW);
        fb_clear_clip();
#ifdef PHONE
        /* Glass is for something floating over what is behind it. A phone app fills the
         * screen, so there is nothing behind it but the home screen, and making it
         * see-through only leaves the app's own text sitting on a ghost of the app grid.
         * The dock, the app drawer and the overview still use glass, because those really
         * do float. */
        ui_rrect(r.x, r.y, r.w, r.h, 16, C_WIN);
        ui_rrect(r.x, r.y, r.w, 1, 0, C_WIN_EDGE);
#else
        if(!ui_glass_panel(r.x, r.y, r.w, r.h, 16)){
            ui_rrect(r.x, r.y, r.w, r.h, 16, C_WIN);
            ui_rrect(r.x, r.y, r.w, 1, 0, C_WIN_EDGE);
        }
#endif
    }

    const app_t *app = ui_apps[a];
#ifdef PHONE
    /* the status bar and the app bar (back arrow, name) are drawn by phone.c */
    (void)app; (void)focused;
#else
    ui_icon(app->icon, r.x + 14, r.y + (UI_TITLE_H - 32) / 2, focused ? ui_accent() : C_MUTED);
    ui_text(r.x + 56, r.y + (UI_TITLE_H - UI_CH) / 2, app->name,
            focused ? C_TEXT : C_MUTED, UI_SCALE);
    ui_fill((rect_t){ r.x + 1, r.y + UI_TITLE_H, r.w - 2, 1 }, C_SEP);
#endif
#ifndef PHONE
    /* minimize, maximize/restore and close, with hover */
    for(int k = 0; k < 3; k++){
        rect_t bt = { r.x + r.w - 124 + (u32)k * 40, r.y + 6, 36, 36 };
        int hot = k == hot_k;
        if(hot) ui_rrect(bt.x, bt.y, bt.w, bt.h, 8, k == 2 ? 0xC42B1C : C_HOVER);
        u32 gc = hot ? C_TEXT : C_MUTED;
        u32 cx = bt.x + bt.w / 2, cy = bt.y + bt.h / 2;
        if(k == 0){
            ui_fill((rect_t){ cx - 7, cy + 3, 14, 2 }, gc);
        } else if(k == 1){
            if(is_max[a] == 1){
                /* restore: two overlapping squares */
                ui_fill((rect_t){ cx - 4, cy - 7, 11, 2 }, gc); ui_fill((rect_t){ cx + 5, cy - 7, 2, 11 }, gc);
                rect_t q = { cx - 7, cy - 3, 11, 11 };
                ui_fill((rect_t){ q.x, q.y, q.w, 2 }, gc); ui_fill((rect_t){ q.x, q.y + q.h - 2, q.w, 2 }, gc);
                ui_fill((rect_t){ q.x, q.y, 2, q.h }, gc); ui_fill((rect_t){ q.x + q.w - 2, q.y, 2, q.h }, gc);
            } else {
                rect_t q = { cx - 7, cy - 7, 14, 14 };
                ui_fill((rect_t){ q.x, q.y, q.w, 2 }, gc); ui_fill((rect_t){ q.x, q.y + q.h - 2, q.w, 2 }, gc);
                ui_fill((rect_t){ q.x, q.y, 2, q.h }, gc); ui_fill((rect_t){ q.x + q.w - 2, q.y, 2, q.h }, gc);
            }
        } else {
            /* close: an X made of small squares along both diagonals */
            for(int d = -6; d <= 6; d++){
                ui_fill((rect_t){ (u32)((int)cx + d - 1), (u32)((int)cy + d - 1), 3, 3 }, gc);
                ui_fill((rect_t){ (u32)((int)cx + d - 1), (u32)((int)cy - d - 1), 3, 3 }, gc);
            }
        }
    }
#endif

    /* the resize corner */
#ifndef PHONE
    ui_fill((rect_t){ r.x + r.w - 8, r.y + r.h - 8, 3, 3 }, C_MUTED);
    ui_fill((rect_t){ r.x + r.w - 13, r.y + r.h - 8, 3, 3 }, C_MUTED);
    ui_fill((rect_t){ r.x + r.w - 8, r.y + r.h - 13, 3, 3 }, C_MUTED);
#endif
    if(with_body && app->draw){
        rect_t b = win_body(a);
        /* the app can only paint inside its body: nothing runs off the window */
        fb_set_clip(b.x, b.y, b.w, b.h);
        ui_app_enter(a);
        app->draw(b, focused);
        ui_app_leave();
        fb_clear_clip();
    }
}

/* How far down a window is pushed by its open, close or minimize animation. */
static int slide_offset(u64 now, u64 from, int ticks, int dy, int down){
    if(!ui_anim_on) return 0;
    int t = (int)((now - from) * 255 / (u64)ticks);
    if(t >= 255) return 0;
    int e = ui_ease(t);                 /* 0..255, rising */
    return down ? (e * dy) / 255 : ((255 - e) * dy) / 255;
}

/* Where window a is drawn at this moment: its place, lowered while it slides open. */
static rect_t drawn_rect(int a, u64 now){
    rect_t r = rects[a];
    if(ui_anim_on && now - start[a] < WIN_ANIM_TICKS)
        r.y += (u32)(((255 - ui_ease((int)((now - start[a]) * 255 / WIN_ANIM_TICKS))) * 48) / 255);
    return r;
}
static rect_t ghost_rect(int a, u64 now){
    rect_t r = ghost[a].r;
    r.y += (u32)slide_offset(now, ghost[a].start, GHOST_TICKS, ghost[a].dy, 1);
    return r;
}
static rect_t snap_rect(int zone){
    rect_t w = work_area();
    if(zone == 3 || ui_portrait()) return w;     /* on a phone the windows span the screen */
    return (rect_t){ zone == 1 ? w.x : w.x + w.w / 2, w.y, w.w / 2, w.h };
}

#ifndef PHONE
/* The island and taskbar are on a new edge: every window finds its place in the new free
 * area, and glides there with everything else. */
static rect_t move_from[UI_MAX_APPS], move_to[UI_MAX_APPS];
static int moving[UI_MAX_APPS];
void win_relayout(int animate){
    rect_t wa = work_area();
    for(int a = 0; a < UI_MAX_APPS; a++){
        if(has_mem[a]) remembered[a] = fit_into(remembered[a], wa);
        moving[a] = 0;
        if(!is_open[a]) continue;
        rect_t to;
        if(is_max[a] == 1) to = wa;
        else if(is_max[a] == 2) to = snap_rect((int)rects[a].x + (int)rects[a].w / 2 < scr_w / 2 ? 1 : 2);
        else to = fit_into(rects[a], wa);
        if(is_max[a]) saved[a] = fit_into(saved[a], wa);
        if(animate && ui_anim_on){ move_from[a] = rects[a]; move_to[a] = to; moving[a] = 1; }
        else rects[a] = to;
        dirty[a] = 1;
    }
}
void win_relayout_step(void){
    for(int a = 0; a < UI_MAX_APPS; a++){
        if(!moving[a]) continue;
        rects[a] = lay_mix_rect(move_from[a], move_to[a]);
        if(!lay_moving()) moving[a] = 0;
        dirty[a] = 1;
    }
}
#endif

/* What was last drawn of each window; a difference from now means it must be redrawn,
 * both where it was and where it is. */
typedef struct { int vis; rect_t r; int focused, maxed, hot, z; } shown_t;
static shown_t shown[UI_MAX_APPS];
static struct { int on; rect_t r; } ghost_shown[UI_MAX_APPS];
static int snap_shown = 0;

static void damage_rect(rect_t r){ gui_damage((int)r.x, (int)r.y, (int)r.w + SHADOW_X, (int)r.h + SHADOW_Y); }

void win_damage(u64 now){
    int top = win_top_app();
    for(int a = 0; a < UI_MAX_APPS; a++){
        shown_t s = { 0 }, *o = &shown[a];
        if(ui_apps[a] && is_open[a] && !is_min[a]){
            s.vis = 1;
            s.r = drawn_rect(a, now);
            s.focused = a == top;
            s.maxed = is_max[a] == 1;
            s.hot = hot_button(a, s.r);
            for(int i = 0; i < zn; i++) if(zord[i] == a) s.z = i;
        }
        int same = s.vis == o->vis && s.r.x == o->r.x && s.r.y == o->r.y && s.r.w == o->r.w && s.r.h == o->r.h &&
                   s.focused == o->focused && s.maxed == o->maxed && s.hot == o->hot && s.z == o->z;
        if(!same){
            if(o->vis) damage_rect(o->r);
            if(s.vis) damage_rect(s.r);
        } else if(s.vis && dirty[a]){
            rect_t b = win_body(a);                  /* only what the app draws */
            gui_damage((int)b.x, (int)b.y, (int)b.w, (int)b.h);
        } else if(s.vis && dirty_part[a]){
            rect_t b = win_body(a), r = dirty_r[a];  /* only the part that changed, inside the body */
            i64 x0 = r.x > b.x ? r.x : b.x, y0 = r.y > b.y ? r.y : b.y;
            i64 x1 = r.x + r.w < b.x + b.w ? r.x + r.w : b.x + b.w, y1 = r.y + r.h < b.y + b.h ? r.y + r.h : b.y + b.h;
            if(x1 > x0 && y1 > y0) gui_damage((int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
        }
        *o = s;
        dirty[a] = 0;
        dirty_part[a] = 0;

        /* a closing or minimizing window slides away for a moment */
        if(ghost[a].on && now - ghost[a].start >= GHOST_TICKS) ghost[a].on = 0;
        rect_t g = ghost[a].on ? ghost_rect(a, now) : (rect_t){ 0, 0, 0, 0 };
        if(ghost[a].on != ghost_shown[a].on || g.y != ghost_shown[a].r.y){
            if(ghost_shown[a].on) damage_rect(ghost_shown[a].r);
            if(ghost[a].on) damage_rect(g);
        }
        ghost_shown[a].on = ghost[a].on;
        ghost_shown[a].r = g;
    }
    if(win_snap_zone != snap_shown){
        if(snap_shown) damage_rect(snap_rect(snap_shown));
        if(win_snap_zone) damage_rect(snap_rect(win_snap_zone));
        snap_shown = win_snap_zone;
    }
}

/* The rounded corners of a window let what is behind show through; the rows between them
 * do not. */
int win_cover(int x0, int y0, int x1, int y1, u64 now){
    for(int i = zn - 1; i >= 0; i--){
        int a = zord[i];
        if(!is_open[a] || is_min[a]) continue;
        rect_t r = drawn_rect(a, now);
        if(x0 >= (int)r.x && x1 <= (int)(r.x + r.w) && y0 >= (int)r.y + 16 && y1 <= (int)(r.y + r.h) - 16) return i;
    }
    return -1;
}

void win_draw_all(u64 now, int from){
    int top = win_top_app();
    for(int i = from; i < zn; i++){
        int a = zord[i];
        if(!is_open[a] || is_min[a]) continue;
        chrome(a, drawn_rect(a, now), a == top, 1);
    }
    if(win_snap_zone){
        /* where the dragged window will land if it is let go here */
        rect_t p = snap_rect(win_snap_zone);
        p.x += 8; p.y += 8; p.w -= 16; p.h -= 16;
        u32 c = ui_accent();
        ui_fill((rect_t){ p.x, p.y, p.w, 3 }, c); ui_fill((rect_t){ p.x, p.y + p.h - 3, p.w, 3 }, c);
        ui_fill((rect_t){ p.x, p.y, 3, p.h }, c); ui_fill((rect_t){ p.x + p.w - 3, p.y, 3, p.h }, c);
    }
    for(int a = 0; a < UI_MAX_APPS; a++)
        if(ui_apps[a] && ghost[a].on) chrome(a, ghost_rect(a, now), 0, 0);
}

/* For apps (the task manager). */
int  ui_app_is_open(int a){ return a >= 0 && a < UI_MAX_APPS && win_is_open(a); }
int  ui_app_is_front(int a){ return a >= 0 && win_top_app() == a; }
void ui_app_close(int a){ if(ui_app_is_open(a)) win_close_app(a); }
