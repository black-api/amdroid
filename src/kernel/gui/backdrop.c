/* The frozen background behind the phone's overlays: the Tools folder, the app list, Open
 * apps, an app being swiped away and the notification panel. What is behind them is drawn
 * once when one of them appears, blurred and darkened, and kept; while it is up nothing
 * underneath is drawn again, and each frame only copies (or cross-fades) these pictures. */
#include "gui_internal.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include <string.h>

#ifdef PHONE
#define BLUR_RADIUS 7                      /* at the blur's quarter size */

static u32 *sharp = NULL, *soft = NULL;    /* the screen as it was, and blurred and darkened */
static int scene = BD_NONE;                /* what they are pictures of */
static int failed = 0;

static void build(int what, u64 now){
    u32 w = fb_width(), h = fb_height();
    if(!sharp){
        int save = heap_owner; heap_owner = 0;
        sharp = kmalloc(w * h * 4);
        soft = kmalloc(w * h * 4);
        heap_owner = save;
        if(!sharp || !soft){ failed = 1; return; }       /* no memory: the plain backgrounds stay */
    }
    fb_target(sharp, w, h);
    wall_draw();
    if(what == BD_HOME){
        ph_draw_home(-1);
        ph_draw_status();
        ph_draw_dock();
    } else {                                             /* an app, under the notification panel */
        win_draw_all(now, 0);
        ph_draw_status();
        ph_draw_app_bar(what);
    }
    fb_target_screen();
    memcpy(soft, sharp, (size_t)w * h * 4);
    if(!glass_blur_picture(soft, BLUR_RADIUS)){ failed = 1; return; }
    for(u32 i = 0; i < w * h; i++) soft[i] = (soft[i] >> 1) & 0x7F7F7F;     /* half as bright */
    scene = what;
}

/* Every turn, before drawing: take the picture when an overlay appears, drop it when all are gone. */
void bd_tick(u64 now){
    int want = ph_scene();
    if(failed || want == scene) return;
    scene = BD_NONE;
    if(want != BD_NONE) build(want, now);
    gui_damage_all();
}

int bd_ready(void){ return scene != BD_NONE; }
int bd_panel(void){ return pn_which() && ph_plain() && bd_ready(); }

/* Rows [y0, y1) of the background; t: 0 as it was .. 256 fully blurred and dark. */
void bd_draw(int y0, int y1, int t){
    if(!bd_ready() || y1 <= y0) return;
    fb_blit_fade(sharp, soft, (u32)y0, (u32)(y1 - y0), t < 0 ? 0 : t > 256 ? 256 : (u32)t);
}
#else
/* The desktop's version: while the Start menu or a panel is open, everything behind it is
 * one frozen picture, blurred and darkened, that fades in. The island and taskbar stay
 * sharp on top. */
#define BLUR_RADIUS 5
#define FADE_TICKS 14

static u32 *sharp = NULL, *soft = NULL;
static int up = 0, failed = 0, faded = 0;
static u64 began = 0;

int bd_desk_ready(void){ return up; }

static void build(u64 now){
    u32 w = fb_width(), h = fb_height();
    if(!sharp){
        int save = heap_owner; heap_owner = 0;
        sharp = kmalloc(w * h * 4);
        soft = kmalloc(w * h * 4);
        heap_owner = save;
        if(!sharp || !soft){ failed = 1; return; }       /* no memory: no blur */
    }
    fb_target(sharp, w, h);
    wall_draw();
    desk_draw_plain();
    wid_draw();
    win_draw_all(now, 0);
    dk_draw();
    fb_target_screen();
    memcpy(soft, sharp, (size_t)w * h * 4);
    if(!glass_blur_picture(soft, BLUR_RADIUS)){ failed = 1; return; }
    for(u32 i = 0; i < w * h; i++)                       /* a little over half as bright */
        soft[i] = ((soft[i] >> 1) & 0x7F7F7F) + ((soft[i] >> 3) & 0x1F1F1F);
    up = 1;
}

/* Every turn, before drawing. want: a menu or panel is open. */
void bd_desk_tick(int want, u64 now){
    if(failed) return;
    if(!want){
        if(up){ up = 0; gui_damage_all(); }
        return;
    }
    if(!up){
        build(now);
        began = now;
        faded = 0;
        gui_damage_all();
    } else if(!faded){
        gui_damage_all();
        if(now - began >= FADE_TICKS) faded = 1;
    }
}

void bd_desk_draw(u64 now){
    u32 t = !ui_anim_on || now - began >= FADE_TICKS ? 256 : (u32)((now - began) * 256 / FADE_TICKS);
    fb_blit_fade(sharp, soft, 0, fb_height(), t);
}
#endif
