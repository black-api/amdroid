/* Where the desktop's bars are, and the room that is left for everything else.
 *
 * The Dynamic Island can be dropped on any screen edge; the taskbar goes to the same edge.
 * Windows, icons, widgets, the dock and the menus all ask for the free area here. When the
 * edge changes, the area eases from the old one to the new one, so they glide together. */
#include "gui_internal.h"
#include "amdroid/fb.h"

#ifndef PHONE
#define MOVE_TICKS 28                    /* 280 ms */

static int scr_w, scr_h;
static int edge = -1;                    /* the edge in use; -1: not set up yet */
static rect_t from;                      /* the free area when the move began */
static u64 began = 0;
static int t = 255;                      /* how far the move has got, eased: 0..255 */

int lay_strip_h(void){ int v = ui_prefs.strip_h; return (v >= 40 && v <= 80) ? v : LAY_STRIP_H; }
int lay_strip_w(void){ int v = ui_prefs.strip_w; return (v >= 40 && v <= 80) ? v : LAY_STRIP_W; }

static rect_t area_for(int e){
    u32 w = (u32)scr_w, h = (u32)scr_h;
    u32 sh = (u32)lay_strip_h(), sw2 = (u32)lay_strip_w();
    switch(e){
        case EDGE_TOP:    return (rect_t){ 0, sh, w, h - sh };
        case EDGE_BOTTOM: return (rect_t){ 0, 0, w, h - sh };
        case EDGE_LEFT:   return (rect_t){ sw2, 0, w - sw2, h };
        case EDGE_RIGHT:  return (rect_t){ 0, 0, w - sw2, h };
        default:          return (rect_t){ 0, 72, w, h - 72 - 80 };   /* island on top, bar below */
    }
}

int lay_edge(void){ return edge < 0 ? EDGE_NONE : edge; }
rect_t lay_work_to(void){ return area_for(lay_edge()); }
/* The one shared curve (Settings: Appearance). The island pill rounds with
 * it, and a maximized window takes the same radius on the island side, so
 * window and island curve as one shape (windows.c win_curve_now). */
int lay_curve_radius(void){ int v = ui_prefs.curve_rad; return (v >= 8 && v <= 32) ? v : LAY_STRIP_H / 2; }
int lay_t(void){ return t; }
int lay_moving(void){ return t < 255; }

int lay_mix(int a, int b){ return a + (b - a) * t / 255; }
rect_t lay_mix_rect(rect_t a, rect_t b){
    if(t >= 255) return b;
    return (rect_t){ (u32)lay_mix((int)a.x, (int)b.x), (u32)lay_mix((int)a.y, (int)b.y),
                     (u32)lay_mix((int)a.w, (int)b.w), (u32)lay_mix((int)a.h, (int)b.h) };
}

rect_t lay_work(void){ return lay_mix_rect(from, lay_work_to()); }

void lay_init(u32 sw, u32 sh){
    scr_w = (int)sw; scr_h = (int)sh;
    edge = -1; t = 255;                  /* the saved edge is taken on without a move */
}

/* Every turn: notices a new edge and moves the free area along. */
void lay_tick(u64 now){
    int want = ui_prefs.isl_dock;
    if(edge < 0){
        edge = want;
        from = area_for(edge);
        win_relayout(0);
        return;
    }
    if(want != edge){
        from = lay_work();               /* part way through a move: go on from where it is */
        tb_relayout_begin();
        desk_relayout_begin();
        edge = want;
        began = now;
        t = ui_anim_on ? 0 : 255;
        win_relayout(1);
        gui_damage_all();
    } else if(t < 255){
        int d = (int)((now - began) * 255 / MOVE_TICKS);
        t = d >= 255 ? 255 : ui_ease(d);
        win_relayout_step();
        gui_damage_all();
    }
}
#else
/* The phone has no docked bars: the whole screen is free and nothing ever moves. */
static u32 scr_w, scr_h;
void lay_init(u32 sw, u32 sh){ scr_w = sw; scr_h = sh; }
void lay_tick(u64 now){ (void)now; }
int lay_edge(void){ return EDGE_NONE; }
int lay_strip_h(void){ return LAY_STRIP_H; }
int lay_strip_w(void){ return LAY_STRIP_W; }
int lay_curve_radius(void){ return 16; }
rect_t lay_work(void){ return (rect_t){ 0, 0, scr_w ? scr_w : fb_width(), scr_h ? scr_h : fb_height() }; }
rect_t lay_work_to(void){ return lay_work(); }
int lay_t(void){ return 255; }
int lay_moving(void){ return 0; }
int lay_mix(int a, int b){ (void)a; return b; }
rect_t lay_mix_rect(rect_t a, rect_t b){ (void)a; return b; }
#endif
