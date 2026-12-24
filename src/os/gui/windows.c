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

static void zpush(int a);               /* defined below with the stacking helpers */

static rect_t saved[UI_MAX_APPS];       /* the size before maximizing or snapping */
static int is_max[UI_MAX_APPS];         /* 0 normal, 1 maximized, 2 snapped to a half */
static int is_fs[UI_MAX_APPS];          /* fullscreen: fills the screen, title bar auto-hides */
static rect_t fs_saved[UI_MAX_APPS];    /* the rect before fullscreen */
static int fs_wasmax[UI_MAX_APPS];
static int fs_barv[UI_MAX_APPS];        /* title-bar slide: 0 hidden .. 255 shown */
static u64 fs_hover[UI_MAX_APPS];       /* when the pointer reached the top edge */
static u64 fs_hold[UI_MAX_APPS];        /* the bar stays until this tick */

/* Dynamic window curve, per corner (0 TL, 1 TR, 2 BL, 3 BR): a floating window
 * curves on every corner (16px). A maximized window fills the work area against
 * the island bar, so the corners on the island side take the island's own curve
 * radius — window and island fit in one curving shape. Corners on a side that
 * sits flush against the screen edge go square; corners facing open desktop
 * (e.g. the bottom of a maximized window in the EDGE_NONE layout, floating
 * between the island and the taskbar) keep the island curve on every corner.
 * A snapped window keeps the island curve on its outer corners and goes square
 * on the seam side, flush with its neighbour. Radii animate ~180ms. */
static rect_t work_area(void);
enum { RC_TL, RC_TR, RC_BL, RC_BR };
static int rad_from[UI_MAX_APPS][4], rad_last[UI_MAX_APPS][4];
static u64 rad_t0[UI_MAX_APPS];
static unsigned char rad_seen[UI_MAX_APPS];
static int rad_interp(int from, int target, u64 now, u64 t0){
    u64 t = now - t0;
    if(t >= 18) return target;
    int e = ui_ease((int)(t * 255 / 18));
    return from + (target - from) * e / 255;
}
static int win_merge_edge(void);   /* defined below with the merged-surface helpers */
static void win_curve_target(int a, int r[4]){
    r[0] = r[1] = r[2] = r[3] = 16;
    if(is_fs[a]) return;
    if(is_max[a] == 0) return;                       /* floating: 16 everywhere */
    int isl = lay_curve_radius();
    rect_t wa = work_area(), q = rects[a];
    int top_wa = (int)q.y == (int)wa.y;
    int bot_wa = (int)(q.y + q.h) == (int)(wa.y + wa.h);
    int lef_wa = (int)q.x == (int)wa.x;
    int rig_wa = (int)(q.x + q.w) == (int)(wa.x + wa.w);
    int scr_t = q.y == 0, scr_b = (int)(q.y + q.h) == scr_h;
    int scr_l = q.x == 0, scr_r = (int)(q.x + q.w) == scr_w;
    switch(isl_dragging() ? win_merge_edge() : lay_edge()){   /* mid-drag the curve follows the carried pill */
        case EDGE_TOP:    /* island along the top, far side is the screen bottom */
            r[RC_TL] = r[RC_TR] = top_wa ? isl : 16;
            r[RC_BL] = r[RC_BR] = scr_b ? 0 : isl;
            break;
        case EDGE_BOTTOM:
            r[RC_BL] = r[RC_BR] = bot_wa ? isl : 16;
            r[RC_TL] = r[RC_TR] = scr_t ? 0 : isl;
            break;
        case EDGE_LEFT:
            r[RC_TL] = r[RC_BL] = lef_wa ? isl : 16;
            r[RC_TR] = r[RC_BR] = scr_r ? 0 : isl;
            break;
        case EDGE_RIGHT:
            r[RC_TR] = r[RC_BR] = rig_wa ? isl : 16;
            r[RC_TL] = r[RC_BL] = scr_l ? 0 : isl;
            break;
        default:          /* EDGE_NONE: island floats top-centre, taskbar below;
                           * the window touches neither, so it curves all over */
            r[0] = r[1] = r[2] = r[3] = isl;
            break;
    }
    if(is_max[a] == 2){                              /* snapped: square on the seam */
        if(lef_wa && !rig_wa){ r[RC_TR] = 0; r[RC_BR] = 0; }
        if(rig_wa && !lef_wa){ r[RC_TL] = 0; r[RC_BL] = 0; }
    }
}
/* Merged maximized window: the surface extends past the work-area edge all the
 * way to the screen edge on the island side, behind the island bar/pill (which
 * is drawn after the windows). There is no slate strip left between window and
 * island: the window's own surface bends up around the pill, the pill bulges
 * down into the window, and the two read as one shape. Title bar, buttons and
 * body stay where the work area put them; only the surface grows. */
static int win_merged(int a){
#ifndef PHONE
    return a >= 0 && a < UI_MAX_APPS && is_max[a] == 1 && !is_fs[a];
#else
    (void)a;
    return 0;
#endif
}
/* The screen edge nearest a rect's centre: where the merge bends toward. */
static int win_nearest_edge(rect_t b){
    if(!b.w || !b.h) return EDGE_TOP;
    int cx = (int)(b.x + b.w / 2), cy = (int)(b.y + b.h / 2);
    int best = EDGE_TOP, bd = cy;
    if(scr_h - cy < bd){ bd = scr_h - cy; best = EDGE_BOTTOM; }
    if(cx < bd){ bd = cx; best = EDGE_LEFT; }
    if(scr_w - cx < bd) best = EDGE_RIGHT;
    return best;
}
/* Which screen edge the merged surface reaches: while the island is carried
 * under the pointer, the edge nearest the pill right now — the window morphs
 * live mid-drag, flipping sides as the pill crosses the midlines, instead of
 * only bending once the drop docks it. Otherwise the docked edge, or — when
 * the island floats free (EDGE_NONE) — the edge nearest its box. */
static int win_merge_edge(void){
    if(isl_dragging()) return win_nearest_edge(isl_box());
    int e = lay_edge();
    if(e != EDGE_NONE) return e;
    return win_nearest_edge(isl_box());
}
static rect_t win_expand_merged_edge(rect_t r, int e){
    switch(e){
        case EDGE_BOTTOM: r.h += (u32)scr_h - (r.y + r.h); break;
        case EDGE_LEFT:   r.w += r.x; r.x = 0; break;
        case EDGE_RIGHT:  r.w += (u32)scr_w - (r.x + r.w); break;
        default:          r.h += r.y; r.y = 0; break;   /* TOP / NONE: up behind the island */
    }
    return r;
}
static rect_t win_expand_merged(rect_t r){ return win_expand_merged_edge(r, win_merge_edge()); }
static rect_t win_surface_rect(int a, rect_t r){
    return win_merged(a) ? win_expand_merged(r) : r;
}
static void win_curve_now(int a, int r[4]){
    int want[4];
    win_curve_target(a, want);
    u64 now = timer_ticks();
    if(!rad_seen[a]){
        rad_seen[a] = 1; rad_t0[a] = now;
        for(int i = 0; i < 4; i++){ rad_last[a][i] = want[i]; rad_from[a][i] = want[i]; }
    }
    int changed = 0;
    for(int i = 0; i < 4; i++) if(rad_last[a][i] != want[i]) changed = 1;
    if(changed){
        for(int i = 0; i < 4; i++){
            rad_from[a][i] = rad_interp(rad_from[a][i], rad_last[a][i], now, rad_t0[a]);
            rad_last[a][i] = want[i];
        }
        rad_t0[a] = now;
    }
    for(int i = 0; i < 4; i++) r[i] = rad_interp(rad_from[a][i], want[i], now, rad_t0[a]);
}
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

/* Fills the screen (or the whole work area): true fullscreen, maximized, or a
 * nochrome app on the phone build. The island reads this to get out of the way
 * of a video/feed app — see isl_fs_suppressed() in island.c. */
int  win_is_screen_filling(int a){
    if(a < 0 || a >= UI_MAX_APPS) return 0;
    if(is_fs[a] || is_max[a] == 1) return 1;
#ifdef PHONE
    if(ui_apps[a] && ui_apps[a]->nochrome) return 1;
#endif
    return 0;
}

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
    if(is_fs[a]) return (rect_t){ 0, 0, (u32)scr_w, (u32)scr_h };
    return (rect_t){ r.x + UI_PAD, r.y + UI_TITLE_H + 12, r.w - 2 * UI_PAD, r.h - UI_TITLE_H - 12 - UI_PAD };
#endif
}
rect_t win_close_button(int a){
    rect_t r = rects[a];
    if(is_fs[a]) return (rect_t){ (u32)(scr_w - 44), (u32)(win_fs_bar_top(a) + 6), 36, 36 };
    return (rect_t){ r.x + r.w - 44, r.y + 6, 36, 36 };
}
rect_t win_max_button(int a){
    rect_t r = rects[a];
    if(is_fs[a]) return (rect_t){ (u32)(scr_w - 84), (u32)(win_fs_bar_top(a) + 6), 36, 36 };
    return (rect_t){ r.x + r.w - 84, r.y + 6, 36, 36 };
}
rect_t win_min_button(int a){
    rect_t r = rects[a];
    if(is_fs[a]) return (rect_t){ (u32)(scr_w - 124), (u32)(win_fs_bar_top(a) + 6), 36, 36 };
    return (rect_t){ r.x + r.w - 124, r.y + 6, 36, 36 };
}

void win_toggle_max(int a){
    if(is_fs[a]) return;    /* the maximize button exits fullscreen instead (gui.c) */
    if(is_max[a]){ rects[a] = saved[a]; is_max[a] = 0; return; }
    saved[a] = rects[a];
    rects[a] = work_area();
    is_max[a] = 1;
}

static rect_t snap_rect(int zone);

int win_is_fullscreen(int a){ return a >= 0 && a < UI_MAX_APPS && is_fs[a]; }
int win_fs_bar_top(int a){
    if(a < 0 || a >= UI_MAX_APPS || !is_fs[a]) return a >= 0 && a < UI_MAX_APPS ? (int)rects[a].y : 0;
    return -((255 - fs_barv[a]) * UI_TITLE_H) / 255;
}
/* Fullscreen title bar: pointer held at the very top for 0.5 s slides it in;
 * it stays 3 s after the pointer leaves the bar and the top edge, then slides away. */
static void fs_update_bar(int a){
    u64 now = timer_ticks();
    int in_top = ptr_x >= 0 && ptr_y >= 0 && ptr_y < 8;
    int in_bar = ptr_y >= 0 && ptr_y < UI_TITLE_H + 10;
    if(in_top){
        if(!fs_hover[a]) fs_hover[a] = now;
        if(now - fs_hover[a] >= 50) fs_hold[a] = now + 300;
    } else fs_hover[a] = 0;
    if(in_bar && fs_barv[a] > 200) fs_hold[a] = now + 300;
    int target = now < fs_hold[a] ? 255 : 0;
    if(fs_barv[a] < target){ fs_barv[a] += 18; if(fs_barv[a] > target) fs_barv[a] = target; }
    else if(fs_barv[a] > target){ fs_barv[a] -= 18; if(fs_barv[a] < target) fs_barv[a] = target; }
}
void win_toggle_fullscreen(int a){
    if(a < 0 || a >= UI_MAX_APPS || !is_open[a]) return;
#ifdef PHONE
    return;    /* phone apps already fill the screen */
#else
    if(is_fs[a]){
        rects[a] = fs_saved[a];
        is_max[a] = fs_wasmax[a];
        is_fs[a] = 0;
        fs_barv[a] = 0; fs_hover[a] = 0; fs_hold[a] = 0;
    } else {
        fs_saved[a] = rects[a];
        fs_wasmax[a] = is_max[a];
        rects[a] = (rect_t){ 0, 0, (u32)scr_w, (u32)scr_h };
        is_max[a] = 0;
        is_fs[a] = 1;
        fs_barv[a] = 0; fs_hover[a] = 0; fs_hold[a] = 0;
    }
    zpush(a);
    gui_damage_all();   /* leaving/entering fullscreen: repaint everything, corners included */
#endif
}

/* zone 1 = left half, 2 = right half, 3 = the whole work area */
void win_snap(int a, int zone){
    if(is_fs[a] || zone < 1 || zone > 3) return;
    if(!is_max[a]) saved[a] = rects[a];
    rects[a] = snap_rect(zone);
    is_max[a] = zone == 3 ? 1 : 2;
}

/* Starting to drag a maximized or snapped window gives it back its old size under the pointer.
 * Returns the new horizontal grab offset. */
int win_unsnap_for_drag(int a, int mx){
    if(is_fs[a]) return mx - (int)rects[a].x;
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

void ui_open_named(const char *name){
    if(!name) return;
    for(int i = 0; i < ui_app_count(); i++)
        if(ui_apps[i] && ui_streq(ui_apps[i]->name, name)){ win_open_app(i, timer_ticks()); return; }
}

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
    int was_fs = is_fs[a];
    start_ghost(a, 24);
    remembered[a] = is_fs[a] ? fs_saved[a] : (is_max[a] ? saved[a] : rects[a]);
    has_mem[a] = 1;
    is_fs[a] = 0; fs_barv[a] = 0; fs_hover[a] = 0; fs_hold[a] = 0;
    is_open[a] = 0;
    is_min[a] = 0;
    zremove(a);
    if(was_fs) gui_damage_all();   /* a fullscreen close leaves the top corners to repaint */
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
    if(is_fs[a]) return;    /* fullscreen has no resize */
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
    if(is_fs[a]) return;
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
        if(is_fs[a]){ bt.x = (u32)(scr_w - 124 + k * 40); bt.y = (u32)(win_fs_bar_top(a) + 6); }
        if(ui_contains(bt, ptr_x, ptr_y)) return k;
    }
    return -1;
#endif
}

static void chrome(int a, rect_t r, int focused, int with_body){
    /* the hit test must cover the merged surface too: past the window rect, to
     * the screen edge behind the island. Testing only r (+ shadow) made damage
     * boxes purely in that strip skip this window entirely, so whatever was in
     * the back buffer there (a ghost cursor) was presented back unchanged. */
    rect_t sr0 = win_surface_rect(a, r);
    int hx = (int)(sr0.x < r.x ? sr0.x : r.x), hy = (int)(sr0.y < r.y ? sr0.y : r.y);
    int hx1 = (int)sr0.x + (int)sr0.w, hy1 = (int)sr0.y + (int)sr0.h;
    int rx1 = (int)r.x + (int)r.w + SHADOW_X, ry1 = (int)r.y + (int)r.h + SHADOW_Y;
    if(hx1 < rx1) hx1 = rx1;
    if(hy1 < ry1) hy1 = ry1;
    if(!fb_clip_hits(hx, hy, hx1 - hx, hy1 - hy)) return;
    int hot_k = with_body ? hot_button(a, r) : -1;
#ifndef PHONE
    if(is_fs[a]){
        /* Fullscreen: the app fills the screen; the title bar slides in only
         * when the pointer rests at the top (fs_update_bar), with the usual
         * minimize / exit-fullscreen / close buttons on it. */
        fs_update_bar(a);
        const app_t *fapp = ui_apps[a];
        if(with_body && fapp && fapp->draw){
            fb_set_clip(0, 0, (u32)scr_w, (u32)scr_h);
            ui_app_enter(a);
            fapp->draw((rect_t){ 0, 0, (u32)scr_w, (u32)scr_h }, focused);
            ui_app_leave();
            fb_clear_clip();
        }
        if(fs_barv[a] > 0){
            int bt3 = win_fs_bar_top(a);
            int y0 = bt3 < 0 ? 0 : bt3;
            fb_set_clip(0, (u32)y0, (u32)scr_w, (u32)(UI_TITLE_H + bt3 - y0));
            ui_rrect(0, (u32)bt3, (u32)scr_w, UI_TITLE_H, 0, C_WIN);
            ui_fill((rect_t){ 0, (u32)(bt3 + UI_TITLE_H - 1), (u32)scr_w, 1 }, C_SEP);
            ui_icon(fapp->icon, 14, (u32)(bt3 + (UI_TITLE_H - 32) / 2), focused ? ui_accent() : C_MUTED);
            ui_text(56, (u32)(bt3 + (UI_TITLE_H - UI_CH) / 2), fapp->name, focused ? C_TEXT : C_MUTED, UI_SCALE);
            for(int k = 0; k < 3; k++){
                rect_t bt = { (u32)(scr_w - 124 + k * 40), (u32)(bt3 + 6), 36, 36 };
                int hot = k == hot_k;
                if(hot) ui_rrect(bt.x, bt.y, bt.w, bt.h, 8, k == 2 ? 0xC42B1C : C_HOVER);
                u32 gc = hot ? C_TEXT : C_MUTED;
                int cx = (int)bt.x + 18, cy = bt3 + 24;
                if(k == 0){
                    ui_fill((rect_t){ (u32)(cx - 7), (u32)(cy + 3), 14, 2 }, gc);
                } else if(k == 1){
                    /* exit fullscreen: four corners pointing in */
                    ui_fill((rect_t){ (u32)(cx - 8), (u32)(cy - 8), 7, 2 }, gc);
                    ui_fill((rect_t){ (u32)(cx - 8), (u32)(cy - 8), 2, 7 }, gc);
                    ui_fill((rect_t){ (u32)(cx + 2), (u32)(cy - 8), 7, 2 }, gc);
                    ui_fill((rect_t){ (u32)(cx + 7), (u32)(cy - 8), 2, 7 }, gc);
                    ui_fill((rect_t){ (u32)(cx - 8), (u32)(cy + 7), 7, 2 }, gc);
                    ui_fill((rect_t){ (u32)(cx - 8), (u32)(cy + 2), 2, 7 }, gc);
                    ui_fill((rect_t){ (u32)(cx + 2), (u32)(cy + 7), 7, 2 }, gc);
                    ui_fill((rect_t){ (u32)(cx + 7), (u32)(cy + 2), 2, 7 }, gc);
                } else {
                    for(int d = -6; d <= 6; d++){
                        ui_fill((rect_t){ (u32)(cx + d - 1), (u32)(cy + d - 1), 3, 3 }, gc);
                        ui_fill((rect_t){ (u32)(cx + d - 1), (u32)(cy - d - 1), 3, 3 }, gc);
                    }
                }
            }
            fb_clear_clip();
        }
        return;
    }
#endif
    /* An app that fills the screen itself gets no surface and no shadow under it: it would
     * only be painted over, and the shadow would reach into the gesture strip. */
    int bare = ui_apps[a] && ui_apps[a]->nochrome;
#ifndef PHONE
    bare = 0;
#endif
    if(!bare){
        int rad[4];
        win_curve_now(a, rad);     /* dynamic curve: island side curves with the island */
        rect_t sr = sr0;   /* merged: surface reaches the screen edge behind the island */
        /* No shadow and no glass edge: the app boundary is only the black
         * 1px line below. (The old shadow + glass edge read as a thick glossy
         * band around the window, widest on the right and bottom.) */
#ifdef PHONE
        /* Glass is for something floating over what is behind it. A phone app fills the
         * screen, so there is nothing behind it but the home screen, and making it
         * see-through only leaves the app's own text sitting on a ghost of the app grid.
         * The dock, the app drawer and the overview still use glass, because those really
         * do float. */
        ui_rrect_4(sr.x, sr.y, sr.w, sr.h, (u32)rad[0], (u32)rad[1], (u32)rad[2], (u32)rad[3], C_WIN);
        if(!win_merged(a)) ui_rrect(r.x, r.y, r.w, 1, 0, C_WIN_EDGE);   /* merged: no seam line where surface meets the title bar */
#else
        /* Flat surface, boundary is one black line: a black rounded rect with
         * the surface inset by a pixel (per-corner radii follow the curve). */
        ui_rrect_4(sr.x, sr.y, sr.w, sr.h, (u32)rad[0], (u32)rad[1], (u32)rad[2], (u32)rad[3], 0x000000);
        if(sr.w > 2 && sr.h > 2)
            ui_rrect_4(sr.x + 1, sr.y + 1, sr.w - 2, sr.h - 2,
                       rad[0] > 0 ? (u32)rad[0] - 1 : 0, rad[1] > 0 ? (u32)rad[1] - 1 : 0,
                       rad[2] > 0 ? (u32)rad[2] - 1 : 0, rad[3] > 0 ? (u32)rad[3] - 1 : 0, C_WIN);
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
#else
void win_relayout(int animate){ (void)animate; }   /* no island/taskbar edges to move to */
void win_relayout_step(void){}
#endif

/* What was last drawn of each window; a difference from now means it must be redrawn,
 * both where it was and where it is. */
typedef struct { int vis; rect_t r; int focused, maxed, hot, z, fsbar, merged, medge, rad[4]; } shown_t;
/* rt/rb are in the compared state so a window whose corner radius is still animating
 * (maximize easing 16 -> island radius) is damaged as a whole each tick until the
 * radius settles; app frames alone only damage the body, which left the corners
 * frozen at the radius they had on the toggle frame. */
static shown_t shown[UI_MAX_APPS];
static struct { int on; rect_t r; } ghost_shown[UI_MAX_APPS];
static int snap_shown = 0;

static void damage_rect(rect_t r){ gui_damage((int)r.x, (int)r.y, (int)r.w + SHADOW_X, (int)r.h + SHADOW_Y); }
/* damage for a shown rect that may have been merged into the island strip:
 * the surface reached the screen edge, so that whole strip must repaint
 * (desktop/bar on unmerge, pill over the surface on merge). The expansion
 * uses the edge the rect was ACTUALLY drawn merged to (medge of that shown
 * state): when the merge flips sides mid-drag, the old edge's strip must
 * repaint as desktop again, not be re-expanded toward the new edge. */
static void damage_shown(int a, rect_t r, int merged, int medge){
    (void)a;
    if(merged){
        rect_t sr = win_expand_merged_edge(r, medge);
        if(sr.x != r.x || sr.y != r.y || sr.w != r.w || sr.h != r.h) damage_rect(sr);
    }
    damage_rect(r);
}

void win_damage(u64 now){
    int top = win_top_app();
    for(int a = 0; a < UI_MAX_APPS; a++){
        shown_t s = { 0 }, *o = &shown[a];
        if(ui_apps[a] && is_open[a] && !is_min[a]){
            s.vis = 1;
            s.r = drawn_rect(a, now);
            s.focused = a == top;
            s.maxed = is_max[a] == 1;
            s.fsbar = is_fs[a] ? fs_barv[a] : 0;
            s.hot = hot_button(a, s.r);
            s.merged = win_merged(a);
            s.medge = s.merged ? win_merge_edge() : EDGE_NONE;
            win_curve_now(a, s.rad);
            for(int i = 0; i < zn; i++) if(zord[i] == a) s.z = i;
        }
        int same = s.vis == o->vis && s.r.x == o->r.x && s.r.y == o->r.y && s.r.w == o->r.w && s.r.h == o->r.h &&
                   s.focused == o->focused && s.maxed == o->maxed && s.hot == o->hot && s.z == o->z && s.fsbar == o->fsbar &&
                   s.merged == o->merged && s.medge == o->medge &&
                   s.rad[0] == o->rad[0] && s.rad[1] == o->rad[1] && s.rad[2] == o->rad[2] && s.rad[3] == o->rad[3];
        if(!same){
            if(o->vis) damage_shown(a, o->r, o->merged, o->medge);
            if(s.vis) damage_shown(a, s.r, s.merged, s.medge);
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
            /* a maximized ghost is drawn with its merged surface extension (glass
             * over the island strip): damage must cover that extension too, or the
             * strip stays painted with the dead window's surface forever. */
            if(ghost_shown[a].on) damage_rect(is_max[a] == 1 ? win_expand_merged(ghost_shown[a].r) : ghost_shown[a].r);
            if(ghost[a].on) damage_rect(is_max[a] == 1 ? win_expand_merged(g) : g);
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
        rect_t r = win_surface_rect(a, drawn_rect(a, now));
        int rad[4];
        win_curve_now(a, rad);
        int rt = rad[0] > rad[1] ? rad[0] : rad[1];   /* conservative: the larger corner of each side */
        int rb = rad[2] > rad[3] ? rad[2] : rad[3];
        if(x0 >= (int)r.x && x1 <= (int)(r.x + r.w) && y0 >= (int)r.y + rt && y1 <= (int)(r.y + r.h) - rb) return i;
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

/* A maximized window merged into the island strip: its title buttons sit in
 * the strip, and the island/taskbar (drawn after win_draw_all) would paint
 * right over them. The owner wants _/max/x on top when maximized, so the
 * desktop redraws them (with a backing plate) after the island. Clicks are
 * routed the same way in gui.c on_press, ahead of the island gate. */
void win_draw_max_buttons(u64 now){
#ifdef PHONE
    (void)now;
#else
    int a = win_top_app();
    if(a < 0 || is_max[a] != 1 || is_fs[a] || !win_merged(a)) return;
    rect_t r = drawn_rect(a, now);
    rect_t all = { r.x + r.w - 124, r.y + 6, 124, 36 };
    if(!fb_clip_hits((int)all.x, (int)all.y, (int)all.w, (int)all.h)) return;
    int hot_k = hot_button(a, r);
    for(int k = 0; k < 3; k++){
        rect_t bt = { r.x + r.w - 124 + (u32)k * 40, r.y + 6, 36, 36 };
        int hot = k == hot_k;
        ui_rrect(bt.x, bt.y, bt.w, bt.h, 8, hot ? (k == 2 ? 0xC42B1C : C_HOVER) : C_WIN);
        u32 gc = hot ? C_TEXT : C_MUTED;
        u32 cx = bt.x + bt.w / 2, cy = bt.y + bt.h / 2;
        if(k == 0){
            ui_fill((rect_t){ cx - 7, cy + 3, 14, 2 }, gc);
        } else if(k == 1){
            /* maximized: the restore glyph (two overlapping squares) */
            ui_fill((rect_t){ cx - 4, cy - 7, 11, 2 }, gc); ui_fill((rect_t){ cx + 5, cy - 7, 2, 11 }, gc);
            rect_t q = { cx - 7, cy - 3, 11, 11 };
            ui_fill((rect_t){ q.x, q.y, q.w, 2 }, gc); ui_fill((rect_t){ q.x, q.y + q.h - 2, q.w, 2 }, gc);
            ui_fill((rect_t){ q.x, q.y, 2, q.h }, gc); ui_fill((rect_t){ q.x + q.w - 2, q.y, 2, q.h }, gc);
        } else {
            for(int d = -6; d <= 6; d++){
                ui_fill((rect_t){ (u32)((int)cx + d - 1), (u32)((int)cy + d - 1), 3, 3 }, gc);
                ui_fill((rect_t){ (u32)((int)cx + d - 1), (u32)((int)cy - d - 1), 3, 3 }, gc);
            }
        }
    }
#endif
}

/* For apps (the task manager). */
int  ui_app_is_open(int a){ return a >= 0 && a < UI_MAX_APPS && win_is_open(a); }
int  ui_app_is_front(int a){ return a >= 0 && win_top_app() == a; }
void ui_app_close(int a){ if(ui_app_is_open(a)) win_close_app(a); }
