/* phone.c — the phone shell used by the touch build.
 *
 * A phone is portrait, has no title bars, and starts on an app grid rather than a
 * desktop. This module draws the shell: the status bar, the home pages, the dock, the
 * app drawer, the open-apps overview and the gesture strip at the bottom. It also owns
 * the gestures:
 *
 *   swipe up from the strip, on an app      go home
 *   ...and hold before letting go           the open-apps overview
 *   swipe up from the strip, on home        the app drawer (every app, A to Z)
 *   swipe in from the left edge, in an app  back
 *   swipe down from the status bar          notifications
 *   sideways on home                        the next page of apps
 *
 * Nothing on the status bar is invented: the clock comes from the real-time clock, the
 * network icon from the driver that claimed a card, the battery from what the firmware
 * describes, and the call pill from the telephony service. The dock reads the app in
 * each slot from the saved settings and draws that app's own icon, so the icon and what
 * it opens cannot disagree.
 *
 * The windows and apps themselves are the same ones the desktop uses, resized to fill
 * the screen; an app with nochrome set (the Phone app) is given the whole screen and
 * draws its own bars.
 */
#ifdef PHONE
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/net.h"
#include "amdroid/acpi.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "amdroid/tel.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include "gui_internal.h"

#define STATUS_H  40
#define NAV_H     16
#define GRID_Y    76
#define GRID_COLS 3
#define CELL_W    190
#define CELL_H    122
#define DOCK_H    72

enum { PH_NONE = -1, PH_BACK = -2, PH_NOTIF = -3, PH_KBD = -4 };
static int recents = 0;                              /* the swipe-up app overview */
static u32 sw = 0, sh = 0;
static int scroll = 0, scroll_max = 0;
static int scroll_tgt = 0;
static int px = -1, py = -1, pending = PH_NONE, swiping = 0, recent_press_app = -1;
static int home_dirty = 1;
static int locked = 0;                               /* lock screen up: swipe up to unlock */
static int drawer = 0;                               /* the app drawer (every app) is up */
static int dr_scroll = 0, dr_max = 0;
static u64 press_at = 0;                             /* when the finger went down, for swipe-and-hold */
#define HOLD_TICKS 38                                /* ~380 ms: a swipe held this long means "overview" */
int ph_locked(void){ return locked || lk_setup_active() || lk_auth_active(); }
void ph_lock_now(void){ locked = 1; lk_cover(); recents = 0; drawer = 0; home_dirty = 1; gui_damage_all(); }

void ph_init(u32 w, u32 h){
    sw = w; sh = h; scroll = scroll_tgt = 0; home_dirty = 1; recents = 0; drawer = 0;
    lk_init(w, h);
    locked = !lk_setup_active() && lk_method() != 0;      /* a phone with a PIN, pattern or password boots locked */
}
int ph_recents_active(void){ return recents; }
int ph_drawer_active(void){ return drawer; }
/* An app that draws its own bars has no shell title bar above it, and so no back arrow
 * or keyboard button of the shell's either. */
static int app_has_chrome(int a){ return a >= 0 && a < UI_MAX_APPS && ui_apps[a] && !ui_apps[a]->nochrome; }

/* The open apps as big portrait cards in a horizontal carousel: the current card is centred,
 * its neighbours peek at the edges, and a sideways swipe moves between them. */
static int rec_cur = 0;                              /* which open app (0-based) is centred */
static int rec_scroll = 0, rec_tgt = 0, rec_from = 0;/* horizontal carousel scroll (px): eased from rec_from to rec_tgt */
static int rec_anim = 0;                             /* 0..256 open progress, for the slide-up on open */
static u64 rec_t0 = 0, rec_open_t0 = 0;              /* animation start ticks (time-based, refresh-independent) */
static int rec_opening = 0;                          /* waiting for the first frame to warm previews before the slide clock starts */
#define REC_SCROLL_DUR 22                            /* carousel glide: ~220 ms at the 100 Hz tick */
#define REC_OPEN_DUR   24                            /* slide-up on open: ~240 ms */
static int recent_count(void){
    int n = 0; for(int a = 0; a < UI_MAX_APPS; a++) if(ui_apps[a] && win_is_open(a)) n++; return n;
}
static int recent_app_k(int k){                      /* the app index of the k-th open app, or -1 */
    for(int a = 0, i = 0; a < UI_MAX_APPS; a++){ if(!ui_apps[a] || !win_is_open(a)) continue; if(i++ == k) return a; }
    return -1;
}
static int rec_cardw(void){ int w = (int)sw * 76 / 100; return w < 240 ? 240 : w; }
static int rec_top(void){ return STATUS_H + 60; }
static int rec_cardh(void){ int h = (int)sh - rec_top() - 56; return h < 160 ? 160 : h; }
static int rec_step(void){ return rec_cardw() + 20; }
static int card_x(int k){ return (int)sw / 2 - rec_cardw() / 2 + k * rec_step() - rec_scroll; }  /* signed */
static rect_t recent_card(int k){ return (rect_t){ (u32)card_x(k), (u32)rec_top(), (u32)rec_cardw(), (u32)rec_cardh() }; }
static int recent_at(int x, int y){
    int n = recent_count(), top = rec_top(), ch = rec_cardh(), cw = rec_cardw();
    if(y < top || y >= top + ch) return -1;
    for(int k = 0; k < n; k++){ int cx = card_x(k); if(x >= cx && x < cx + cw) return recent_app_k(k); }
    return -1;
}

/* Per-app preview cache. Each open app is rendered once per overview session (keyed by rec_gen)
 * into a buffer at the card-preview size, then just blitted every animation frame — so the
 * carousel and the slide-up stay smooth without re-rendering a live app each frame. The app is
 * drawn off-screen via fb_target; buffers are kernel-owned (allocated with heap_owner 0, before
 * ui_app_enter) so closing an app never frees them. */
static u32 *shot = 0;
static u32  shot_cap = 0;                 /* scratch for the full-size app render (pixels) */
static u32 *tcache[UI_MAX_APPS];          /* the downscaled preview, per app */
static u32  tcw[UI_MAX_APPS], tch[UI_MAX_APPS];
static int  tgen[UI_MAX_APPS];            /* which overview session the cached preview belongs to */
static int  rec_gen = 1;                  /* bumped each time the overview opens, to refresh previews */

static void ensure_thumb(int a, u32 pw, u32 ph){
    if(a < 0 || a >= UI_MAX_APPS || !pw || !ph) return;
    if(tcache[a] && tcw[a] == pw && tch[a] == ph && tgen[a] == rec_gen) return;    /* still valid */
    if(!ui_apps[a] || !ui_apps[a]->draw) return;
    rect_t b = win_body(a);
    u32 bw = b.w, bh = b.h;
    if(!bw || !bh) return;
    if(bw * bh > shot_cap){ shot = kmalloc(bw * bh * 4); shot_cap = shot ? bw * bh : 0; }
    if(!shot) return;
    if(!tcache[a] || tcw[a] * tch[a] < pw * ph){ tcache[a] = kmalloc(pw * ph * 4); }
    if(!tcache[a]){ tcw[a] = tch[a] = 0; return; }
    tcw[a] = pw; tch[a] = ph; tgen[a] = rec_gen;

    for(u32 i = 0; i < bw * bh; i++) shot[i] = 0x141B22;
    fb_target(shot, bw, bh);
    fb_set_clip(0, 0, bw, bh);
    ui_app_enter(a);
    ui_apps[a]->draw((rect_t){ 0, 0, bw, bh }, 0);
    ui_app_leave();
    fb_clear_clip();
    fb_target_screen();

    for(u32 i = 0; i < pw * ph; i++) tcache[a][i] = 0x141B22;
    fb_target(tcache[a], pw, ph);
    fb_set_clip(0, 0, pw, ph);
    u32 full_dh = pw * bh / bw;                             /* fit to width, show the top rows */
    if(full_dh <= ph) fb_blit_over_scaled(0, 0, pw, full_dh, bw, bh, shot);
    else { u32 srows = ph * bw / pw; if(!srows) srows = 1; else if(srows > bh) srows = bh;
           fb_blit_over_scaled(0, 0, pw, ph, bw, srows, shot); }
    fb_clear_clip();
    fb_target_screen();
}

/* Blit the cached preview of app a into dst (dst.x may be negative for a left-peeking card). */
static void draw_thumb(int a, rect_t dst){
    ensure_thumb(a, dst.w, dst.h);
    if(a >= 0 && a < UI_MAX_APPS && tcache[a] && tgen[a] == rec_gen && tcw[a] == dst.w && tch[a] == dst.h)
        fb_blit_over((i32)dst.x, (i32)dst.y, dst.w, dst.h, tcache[a]);
}

void ph_draw_recents(void){
    if(!recents) return;
    int n = recent_count();
    if(rec_cur < 0) rec_cur = 0;
    if(rec_cur > n - 1) rec_cur = n > 0 ? n - 1 : 0;

    /* background: the frosted Glass look when Glass is on, otherwise a solid dark sheet */
    if(!ui_glass_panel(0, STATUS_H, sw, sh - STATUS_H, 0))
        ui_fill((rect_t){ 0, STATUS_H, sw, sh - STATUS_H }, 0x0B1219);
    ui_text((sw - ui_text_w("Open apps", 2)) / 2, STATUS_H + 22, "Open apps", C_TEXT, 2);

    if(!n){ ui_text((sw - ui_text_w("No open apps", 2)) / 2, sh / 2, "No open apps", C_MUTED, 2); return; }

    int cw = rec_cardw(), ch = rec_cardh();
    int top = rec_top() + (256 - rec_anim) * 120 / 256;        /* cards slide up into place on open */
    for(int k = 0; k < n; k++){
        int cx = card_x(k);
        if(cx + cw <= 2 || cx >= (int)sw - 2) continue;            /* fully off screen */
        int a = recent_app_k(k), center = (k == rec_cur);
        u32 body = center ? 0x273440 : 0x1A2430;
        int vx0 = cx < 0 ? 0 : cx, vx1 = cx + cw > (int)sw ? (int)sw : cx + cw;
        /* card body: rounded when fully on screen, a clamped fill when it peeks off the left edge */
        if(cx >= 0 && cx + cw <= (int)sw){
            ui_rrect((u32)(cx + 3), (u32)(top + 5), (u32)cw, (u32)ch, 18, C_SHADOW);
            ui_rrect((u32)cx, (u32)top, (u32)cw, (u32)ch, 18, body);
        } else {
            fb_fill_rect((u32)vx0, (u32)top, (u32)(vx1 - vx0), (u32)ch, body);
        }
        /* the live preview, clipped to the visible part of the card */
        fb_set_clip((u32)vx0, (u32)(top + 40), (u32)(vx1 - vx0), (u32)(ch - 48));
        draw_thumb(a, (rect_t){ (u32)(cx + 8), (u32)(top + 40), (u32)(cw - 16), (u32)(ch - 48) });
        fb_clear_clip();
        /* header + accent edge (only when the card's left edge is on screen) */
        if(cx >= 0){
            if(center) ui_fill((rect_t){ (u32)cx, (u32)top, (u32)cw, 3 }, ui_accent());
            ui_icon_scaled(ui_apps[a]->icon, (u32)(cx + 12), (u32)(top + 8), 24, ui_accent());
            ui_text((u32)(cx + 44), (u32)(top + 11), ui_apps[a]->name, center ? C_TEXT : C_MUTED, 2);
        }
    }
    /* page dots + hint */
    int dotw = n * 14, dy = (int)sh - 34;
    for(int k = 0; k < n; k++)
        ui_rrect((u32)((int)sw / 2 - dotw / 2 + k * 14), (u32)dy, k == rec_cur ? 12 : 6, 6, 3,
                 k == rec_cur ? ui_accent() : 0x44525B);
    const char *hint = "tap to open   -   swipe up to close";
    ui_text((sw - ui_text_w(hint, 1)) / 2, (u32)(sh - 18), hint, C_MUTED, 1);

    /* previews are now cached: start the slide-up clock so the whole 240 ms plays from the bottom */
    if(rec_opening){ rec_open_t0 = timer_ticks(); rec_opening = 0; }
}

/* Which apps show on the home grid: normal apps always; dev apps only in Developer Mode; Terminal
 * (root) only when rooted + unlocked; the Settings-moved ones (Network, About) never. */
static int app_home_visible(int a){
    if(a < 0 || a >= ui_app_count() || !ui_apps[a]) return 0;
    switch(ui_apps[a]->home){
        case UI_HOME_NORMAL: return 1;
        case UI_HOME_DEV:    return ui_prefs.dev_mode;
        case UI_HOME_ROOT:   return ui_prefs.dev_mode && ui_prefs.dev_root && ui_prefs.dev_unlock;
        default:             return 0;            /* UI_HOME_HIDDEN */
    }
}
static int ph_nhome(void){ int n = 0; for(int a = 0; a < ui_app_count(); a++) if(app_home_visible(a)) n++; return n; }
static int ph_homeapp(int k){ for(int a = 0, i = 0; a < ui_app_count(); a++){ if(!app_home_visible(a)) continue; if(i++ == k) return a; } return -1; }
/* Changes when the home screen would look different, so the glass backdrop behind the
 * dock is built again (which page is showing, how many apps are on it). */
u32 ph_home_sig(void){ return (u32)ph_nhome() * 131u + (u32)scroll * 7u + (u32)ui_accent_index(); }

/* The home screen is horizontal pages of GRID_COLS x N icons. scroll / scroll_tgt are the pixel
 * offset of the pages: page p sits at x = p * sw - scroll, and a sideways swipe moves one page. */
static int per_page(void){
    int r = ((int)sh - GRID_Y - DOCK_H - NAV_H - 24) / CELL_H; if(r < 1) r = 1;
    return r * GRID_COLS;
}
static int pages(void){ int pp = per_page(), n = ph_nhome(); int p = (n + pp - 1) / pp; return p < 1 ? 1 : p; }
static void clamp_scroll(void){
    scroll_max = (pages() - 1) * (int)sw;
    if(scroll_tgt < 0) scroll_tgt = 0;
    if(scroll_tgt > scroll_max) scroll_tgt = scroll_max;
    if(scroll < 0) scroll = 0;
    if(scroll > scroll_max) scroll = scroll_max;
}

static int cell_x(int i){                           /* signed: a cell of another page is off screen */
    int pp = per_page(), pg = i / pp, col = (i % pp) % GRID_COLS;
    return col * ((int)sw / GRID_COLS) + pg * (int)sw - scroll;
}
static rect_t grid_cell(int i){
    int pp = per_page(), row = (i % pp) / GRID_COLS;
    int w = (int)sw / GRID_COLS;
    return (rect_t){ (u32)cell_x(i), (u32)(GRID_Y + row * CELL_H), (u32)w, CELL_H };
}
static int cell_visible(int i){ int x = cell_x(i), w = (int)sw / GRID_COLS; return x > -w && x < (int)sw; }
static rect_t dock_rect(void){ return (rect_t){ 16, sh - DOCK_H - NAV_H - 8, sw - 32, DOCK_H }; }
static rect_t dock_icon(int i, int n){
    rect_t d = dock_rect();
    int step = n > 0 ? (int)d.w / n : (int)d.w, size = 48;
    return (rect_t){ d.x + (u32)(i * step + (step - size) / 2), d.y + 12, size, size };
}
/* The dock holds app indices, not icons: slot i shows ui_apps[ph_dock[i]]->icon and opens
 * that same app. Empty slots are skipped, so a dock of three is centred like a dock of four. */
static int dock_count(void){
    int n = 0;
    for(int i = 0; i < UI_PH_DOCK; i++){
        int a = ui_prefs.ph_dock[i];
        if(a >= 0 && a < ui_app_count() && ui_apps[a]) n++;
    }
    return n;
}
static int dock_app(int slot){
    int n = 0;
    for(int i = 0; i < UI_PH_DOCK; i++){
        int a = ui_prefs.ph_dock[i];
        if(a < 0 || a >= ui_app_count() || !ui_apps[a]) continue;
        if(n++ == slot) return a;
    }
    return -1;
}
static rect_t back_btn(void){ return (rect_t){ 56, 44, 56, 48 }; }
/* The keyboard toggle sits at the right end of the app bar with the same margin the
 * back arrow has on the left, and nothing is drawn beside it: the app's name is already
 * in the middle of the bar, so an icon of it in the corner only crowded the edge. */
static rect_t kbd_btn(void){ return (rect_t){ sw - 72, STATUS_H + 8, 56, 40 }; }

/* ---- the app drawer: every app the home screen may show, A to Z ---- */
static int dr_cols(void){ return sw >= 560 ? 4 : 3; }
static int dr_top(void){ return STATUS_H + 72; }
static int dr_cellw(void){ return (int)sw / dr_cols(); }
static int dr_cellh(void){ return 116; }
static int dr_count(void){ return ph_nhome(); }
/* the apps in the drawer, sorted by name (the home grid keeps the registry's order) */
static int dr_app(int k){
    int n = dr_count();
    if(k < 0 || k >= n) return -1;
    /* selection sort by name, done by counting how many names come before each app */
    for(int i = 0; i < n; i++){
        int a = ph_homeapp(i), before = 0;
        for(int j = 0; j < n; j++){
            if(j == i) continue;
            int b = ph_homeapp(j);
            const char *x = ui_apps[a]->name, *y = ui_apps[b]->name;
            int cmp = 0;
            for(int c = 0; !cmp; c++){
                char cx = x[c], cy = y[c];
                if(cx >= 'A' && cx <= 'Z') cx = (char)(cx + 32);
                if(cy >= 'A' && cy <= 'Z') cy = (char)(cy + 32);
                if(cx != cy) cmp = cx < cy ? -1 : 1;
                else if(!cx) break;
            }
            if(cmp > 0 || (cmp == 0 && j < i)) before++;
        }
        if(before == k) return a;
    }
    return -1;
}
static rect_t dr_cell(int k){
    int cols = dr_cols(), cw = dr_cellw(), ch = dr_cellh();
    return (rect_t){ (u32)((k % cols) * cw), (u32)(dr_top() + (k / cols) * ch - dr_scroll),
                     (u32)cw, (u32)ch };
}
static int dr_at(int x, int y){
    if(y < dr_top() - 10) return -1;
    for(int k = 0; k < dr_count(); k++){
        rect_t c = dr_cell(k);
        if(ui_contains(c, x, y)) return dr_app(k);
    }
    return -1;
}

/* ---- hit testing: app index, or one of the shell actions ---- */
int ph_hit(int x, int y){
    int top = win_top_app();
    if(app_has_chrome(top)){
        if(ui_contains(back_btn(), x, y)) return PH_BACK;
        if(ui_contains(kbd_btn(), x, y)) return PH_KBD;
    }
    if(y < STATUS_H) return PH_NOTIF;
    int n = dock_count();
    for(int i = 0; i < n; i++){
        if(!ui_contains(dock_icon(i, n), x, y)) continue;
        int a = dock_app(i);
        if(a >= 0) return a;
    }
    /* Only the icon tile and its label are tappable; the rest of a grid cell is blank. */
    int nh = ph_nhome();
    for(int k = 0; k < nh; k++){
        if(!cell_visible(k)) continue;
        rect_t c = grid_cell(k);
        int size = 64;
        u32 ix = c.x + (c.w - size) / 2, iy = c.y + 10;
        rect_t tile = { ix, iy, size, size };
        rect_t label = { c.x, iy + size + 6, c.w, 28 };
        if(ui_contains(tile, x, y) || ui_contains(label, x, y)) return ph_homeapp(k);
    }
    return PH_NONE;
}

/* Returns 1 when the press belongs to the shell. The action is taken on release,
 * so a swipe that starts on an icon never launches it. */
int ph_press(int x, int y, u64 now, int top_app){
    (void)now;
    if(ph_locked()) return 1;
    if(drawer) return 1;                                     /* the drawer decides on release */
    int h = ph_hit(x, y);
    if(top_app >= 0) return h == PH_BACK || h == PH_KBD;     /* back and keyboard toggle belong to the shell */
    if(h == PH_BACK || h == PH_NOTIF || h >= 0) return 1;
    return y >= STATUS_H;                     /* empty home: consume it, nothing to do */
}

enum { PH_A_NONE = 0, PH_A_HOME, PH_A_NOTIF, PH_A_BACK, PH_A_SCROLL, PH_A_KBD };

/* Swipe up from the nav bar goes home; down from the status bar opens notifications;
 * swiping over the grid scrolls it. Returns the action to take. */
int ph_update(int x, int y, int down, u64 now, int top_app){
    (void)now;
    clamp_scroll();
    int action = PH_A_NONE;
    static u64 last_t = 0;
    if(down && px >= 0 && now - last_t > 80){ px = py = -1; pending = PH_NONE; }
    if(down) last_t = now;
    if(down && px < 0){
        px = x; py = y; swiping = 0; press_at = now;
        pending = ph_hit(x, y);
        recent_press_app = recents ? recent_at(x, y) : -1;
    }
    if(down && px >= 0){
        int d = (x > px ? x - px : px - x) + (y > py ? y - py : py - y);
        if(d > 8) swiping = 1;
    }
    if(ph_locked()){                             /* the lock screen and the first-boot setup own every touch */
        if(lk_setup_active() || lk_auth_active()){
            if(lk_input(x, y, down, now)){ locked = 0; home_dirty = 1; gui_damage_all(); action = PH_A_SCROLL; }
            if(!down){ px = py = -1; swiping = 0; pending = PH_NONE; }
            return action;
        }
        if(!down && px >= 0){                    /* the cover: swipe up to unlock, or to the PIN / pattern / password page */
            if(y - py < -80){
                if(lk_method() == 0){ locked = 0; home_dirty = 1; }
                else lk_begin_auth();
                gui_damage_all(); action = PH_A_SCROLL;
            }
            px = py = -1; swiping = 0; pending = PH_NONE;
        }
        return action;
    }
    if(!down && px >= 0){
        int dx = x - px, dy = y - py;
        int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        if(recents){
            if(recent_press_app >= 0 && dy < -60 && ady > adx){
                win_close_app(recent_press_app);            /* flick a card up: close it, stay in the overview */
                int m = recent_count();
                if(m == 0) recents = 0; else if(rec_cur > m - 1) rec_cur = m - 1;
                rec_from = rec_scroll; rec_tgt = rec_cur * rec_step(); rec_t0 = now;
            }
            else if(swiping && adx > 36 && adx >= ady){
                int m = recent_count();                     /* swipe sideways: next / previous card */
                rec_cur += dx < 0 ? 1 : -1;
                if(rec_cur < 0) rec_cur = 0; else if(rec_cur > m - 1) rec_cur = m - 1;
                rec_from = rec_scroll; rec_tgt = rec_cur * rec_step(); rec_t0 = now;   /* ph_tick glides it */
            }
            else if(dy > 60 && ady > adx) recents = 0;       /* swipe down: leave the overview */
            else if(!swiping){
                if(recent_press_app >= 0) win_focus(recent_press_app);   /* tap a card: open it */
                recents = 0;
            }
            action = PH_A_SCROLL; gui_damage_all();
        }
        else if(drawer){
            /* the app drawer: tap an app to open it, swipe down (or tap the top) to close */
            if(dy > 60 && ady > adx){ drawer = 0; home_dirty = 1; action = PH_A_SCROLL; gui_damage_all(); }
            else if(swiping && ady > 20){
                dr_scroll -= dy;                    /* drag the grid */
                if(dr_scroll < 0) dr_scroll = 0;
                if(dr_scroll > dr_max) dr_scroll = dr_max;
                action = PH_A_SCROLL; gui_damage_all();
            }
            else if(!swiping){
                int a = dr_at(x, y);
                if(a >= 0){ drawer = 0; home_dirty = 1; action = a + 100; }
                else if(y < dr_top() - 20){ drawer = 0; home_dirty = 1; action = PH_A_SCROLL; }
                gui_damage_all();
            }
        }
        else if(top_app >= 0 && px < 28 && dx > 70 && adx > ady * 2) action = PH_A_BACK;   /* edge swipe: back */
        else if(py >= (int)sh - NAV_H - 34 && dy < -50){
            /* Up from the gesture strip. Letting go at once means "go home" (or, on home,
             * "show me every app"); holding on before letting go opens the overview, which
             * is how a phone tells the two apart. */
            int held_on = (now - press_at) >= HOLD_TICKS;
            if(held_on){
                recents = 1; rec_cur = 0;
                rec_scroll = rec_from = rec_tgt = 0;
                rec_anim = ui_anim_on ? 0 : 256;        /* slide starts at the bottom */
                rec_opening = ui_anim_on;               /* the slide clock starts after the first frame warms the previews */
                rec_t0 = rec_open_t0 = now;
                rec_gen++;                              /* refresh every preview for this session */
                drawer = 0;
            } else if(top_app >= 0){
                action = PH_A_HOME;
            } else {
                drawer = 1; dr_scroll = 0;
            }
            if(action == PH_A_NONE) action = PH_A_SCROLL;
            home_dirty = 1;
            gui_damage_all();
        }
        else if(py < STATUS_H + 20 && dy > 50) action = PH_A_NOTIF;
        else if(pending == PH_NOTIF && !swiping && px < 110){        /* tap the clock: lock the phone */
            locked = 1; lk_cover(); recents = 0; home_dirty = 1; gui_damage_all(); action = PH_A_SCROLL;
        }
        else if(pending == PH_BACK && !swiping) action = PH_A_BACK;
        else if(pending == PH_KBD && !swiping && top_app >= 0) action = PH_A_KBD;
        else if(top_app < 0 && swiping && dy < -70 && ady > adx * 2 && py > STATUS_H + 40){
            drawer = 1; dr_scroll = 0;              /* swipe up over the home screen: every app */
            home_dirty = 1; action = PH_A_SCROLL; gui_damage_all();
        }
        else if(top_app < 0 && swiping && adx > 40 && adx > ady && py > STATUS_H + 24 && py < (int)sh - DOCK_H){
            int pg = (scroll_tgt + (int)sw / 2) / (int)sw;        /* sideways swipe: next / previous home page */
            pg += dx < 0 ? 1 : -1;
            scroll_tgt = pg * (int)sw; clamp_scroll(); action = PH_A_SCROLL;
        }
        else if(!swiping && pending >= 0 && py >= STATUS_H && top_app < 0){
            action = pending + 100;             /* 100 + the app index */
        }
        px = py = -1; swiping = 0; pending = PH_NONE;
    }
    return action;
}

void ph_tick(void){
    clamp_scroll();
    /* A call screen shows a running clock and two live audio meters, and the status bar
     * shows the same clock, so the screen has to be repainted without anyone touching it.
     * Ten times a second is enough for both and costs little. */
    if(phone_call_wants_screen()){
        static u64 last_call_frame = 0;
        u64 now = timer_ticks();
        if(now - last_call_frame >= 10){ last_call_frame = now; gui_damage_all(); }
        if(osk_visible()) osk_show(0);           /* nothing on a call screen is typed into */
    }
    if(scroll != scroll_tgt){
        int d = scroll_tgt - scroll, ad = d < 0 ? -d : d;
        int step = ad / 4; if(step < 24) step = 24; if(step > ad) step = ad;     /* ease out, never overshoot */
        scroll += d < 0 ? -step : step;
        home_dirty = 1;
    }
    /* the app overview: time-based ease-out, so it looks the same at any refresh rate */
    if(recents){
        if(!ui_anim_on){
            if(rec_scroll != rec_tgt){ rec_scroll = rec_tgt; home_dirty = 1; }
            if(rec_anim != 256){ rec_anim = 256; home_dirty = 1; }
        } else {
            u64 now = timer_ticks();
            if(rec_scroll != rec_tgt){
                u64 el = now >= rec_t0 ? now - rec_t0 : REC_SCROLL_DUR;
                if(el >= REC_SCROLL_DUR) rec_scroll = rec_tgt;
                else rec_scroll = rec_from + (rec_tgt - rec_from) * ui_ease((int)(el * 255 / REC_SCROLL_DUR)) / 255;
                home_dirty = 1;
            }
            if(rec_anim < 256){
                if(rec_opening){ home_dirty = 1; }   /* first frame still warming previews; hold at the bottom */
                else {
                    u64 el = now >= rec_open_t0 ? now - rec_open_t0 : REC_OPEN_DUR;
                    rec_anim = el >= REC_OPEN_DUR ? 256 : ui_ease((int)(el * 255 / REC_OPEN_DUR)) * 256 / 255;
                    home_dirty = 1;
                }
            }
        }
    } else if(rec_anim){ rec_anim = 0; }
}

void ph_damage(void){ if(home_dirty){ gui_damage_all(); home_dirty = 0; } }

static void icon_tile(int a, rect_t c, int selected){
    if(c.y + c.h < GRID_Y || c.y > (int)sh - DOCK_H) return;
    if(selected) ui_rrect(c.x + 6, c.y + 4, c.w - 12, c.h - 8, 14, 0x2C373F);
    int size = 64;
    u32 ix = c.x + (c.w - size) / 2, iy = c.y + 10;
    ui_rrect(ix + 1, iy + 2, size, size, 14, C_SHADOW);
    ui_rrect(ix, iy, size, size, 14, 0x253139);
    ui_rrect(ix + 1, iy + 1, size - 2, size - 2, 13, 0x1F2A31);
    ui_icon_scaled(ui_apps[a]->icon, ix + (size - 44) / 2, iy + (size - 44) / 2, 44, ui_accent());
    char name[16];
    ui_copy(name, ui_apps[a]->name, sizeof name);
    if(ui_len(name) > 14){ name[12] = '.'; name[13] = '.'; name[14] = 0; }
    u32 tw = ui_text_w(name, 1);
    ui_text(c.x + (c.w - tw) / 2 + 1, iy + size + 12 + 1, name, 0, 1);
    ui_text(c.x + (c.w - tw) / 2, iy + size + 12, name, C_TEXT, 1);
}

void ph_draw_home(int sel){
    int nh = ph_nhome();
    for(int k = 0; k < nh; k++){ if(!cell_visible(k)) continue; int a = ph_homeapp(k); icon_tile(a, grid_cell(k), a == sel); }
    int np = pages();
    if(np > 1){                                  /* page dots above the dock */
        int cur = (scroll + (int)sw / 2) / (int)sw, gap = 18, y = (int)sh - DOCK_H - NAV_H - 14;
        int x0 = (int)sw / 2 - (np * gap) / 2 + gap / 2;
        for(int i = 0; i < np; i++) ui_rrect((u32)(x0 + i * gap - 4), (u32)y, 8, 8, 4, i == cur ? C_TEXT : 0x44525B);
    }
}

void ph_draw_dock(void){
    rect_t d = dock_rect();
    int n = dock_count();
    if(!ui_glass_panel(d.x, d.y, d.w, d.h, 24)){
        ui_rrect(d.x + 1, d.y + 2, d.w, d.h, 24, C_SHADOW);
        ui_rrect(d.x, d.y, d.w, d.h, 24, 0x2A343C);
        ui_rrect(d.x + 1, d.y + 1, d.w - 2, d.h - 2, 23, 0x1B242A);
    }
    for(int i = 0; i < n; i++){
        int a = dock_app(i);
        if(a < 0) continue;
        rect_t t = dock_icon(i, n);
        ui_icon_scaled(ui_apps[a]->icon, t.x, t.y, t.w, ui_accent());
        if(win_is_open(a)) ui_disc((int)(t.x + t.w / 2), (int)(t.y + t.w + 8), 2, ui_accent());
    }
    ph_draw_nav();
}

/* The gesture strip: swipe up from here to go home, or hold to see the open apps. */
void ph_draw_nav(void){
    ui_rrect(sw / 2 - 48, sh - 11, 96, 5, 2, 0x8FA6B3);
}

/* ---- the app drawer ---- */
void ph_draw_drawer(void){
    if(!drawer) return;
    int n = dr_count();
    if(!ui_glass_panel(0, STATUS_H, sw, sh - STATUS_H, 0))
        ui_fill((rect_t){ 0, STATUS_H, sw, sh - STATUS_H }, 0x0B1219);
    ui_text(24, STATUS_H + 22, "All apps", C_TEXT, 3);
    {
        char cnt[16], line[32];
        ui_num((u32)n, cnt);
        ui_copy(line, cnt, sizeof line);
        ui_cat(line, n == 1 ? " app" : " apps");
        ui_text(sw - 24 - ui_text_w(line, 1), STATUS_H + 34, line, C_MUTED, 1);
    }
    int rows = (n + dr_cols() - 1) / dr_cols();
    int content = rows * dr_cellh();
    int view = (int)sh - dr_top() - 24;
    dr_max = content > view ? content - view : 0;
    if(dr_scroll > dr_max) dr_scroll = dr_max;
    fb_set_clip(0, (u32)dr_top() - 8, sw, sh - (u32)dr_top() + 8);
    for(int k = 0; k < n; k++){
        rect_t c = dr_cell(k);
        if((int)c.y + (int)c.h < dr_top() - 8 || (int)c.y > (int)sh) continue;
        int a = dr_app(k);
        if(a < 0) continue;
        u32 size = 60;
        u32 ix = c.x + (c.w - size) / 2, iy = c.y + 6;
        ui_rrect(ix, iy, size, size, 16, 0x1E2831);
        ui_icon_scaled(ui_apps[a]->icon, ix + (size - 40) / 2, iy + (size - 40) / 2, 40, ui_accent());
        char name[16];
        ui_copy(name, ui_apps[a]->name, sizeof name);
        if(ui_len(name) > 12){ name[10] = '.'; name[11] = '.'; name[12] = 0; }
        u32 tw = ui_text_w(name, 1);
        ui_text(c.x + (c.w - tw) / 2, iy + size + 10, name, C_TEXT, 1);
    }
    fb_clear_clip();
    ui_text((sw - ui_text_w("swipe down to close", 1)) / 2, sh - 26, "swipe down to close", C_DIM, 1);
    ph_draw_nav();
}

void ph_draw_status(void){
    const tel_call_t *call = tel_call();
    int in_call = call->state == TEL_ACTIVE;
    ui_fill((rect_t){ 0, 0, sw, STATUS_H }, in_call ? 0x0E2419 : 0x11181D);

    char clk[8] = "";
    ui_clock(clk);
    ui_text(16, 10, clk, C_TEXT, 2);
    u32 after_clock = 16 + ui_text_w(clk, 2) + 14;

    /* A call in progress: how long it has run, in the middle of the bar. Tapping it goes
     * back to the call (the call screen is what the shell draws while one is up anyway). */
    if(in_call){
        char d[16];
        mui_duration(d, tel_duration_s());
        u32 tw = ui_text_w(d, 2);
        ui_icon_scaled(UI_ICO_PHONE, sw / 2 - tw / 2 - 28, 9, 22, C_GOOD);
        ui_text(sw / 2 - tw / 2 + 2, 10, d, C_GOOD, 2);
        (void)after_clock;
    } else if(tel_log_missed() > 0){
        /* missed calls, as a count next to the clock */
        char nb[8];
        ui_num((u32)tel_log_missed(), nb);
        u32 w = ui_text_w(nb, 1) + 12;
        ui_icon_scaled(UI_ICO_CALL_MISSED, after_clock, 9, 20, C_WARN);
        ui_rrect(after_clock + 24, 10, w, 18, 9, C_WARN);
        ui_text(after_clock + 30, 11, nb, 0x11181D, 1);
    }

    /* The right-hand icons, right to left, and only when there is something to show.
     * The battery is an outline: the charge level is not readable on this hardware, so
     * no percentage is invented for it. */
    int x = (int)sw - 34;
    if(acpi_battery_present()){ ui_icon_scaled(UI_ICO_BATTERY, (u32)x, 8, 24, C_MUTED); x -= 30; }
    ui_icon_scaled(UI_ICO_ETH, (u32)x, 8, 24, net_up() ? C_GOOD : C_DIM);
    x -= 30;
    if(ui_prefs.volume == 0){ ui_icon_scaled(UI_ICO_SPEAKER, (u32)x, 8, 24, C_WARN); x -= 30; }
    if(in_call && (tel_caps() & TEL_CAP_MIC)){
        ui_icon_scaled(call->mute ? UI_ICO_MIC_OFF : UI_ICO_MIC, (u32)x, 8, 24,
                       call->mute ? C_WARN : C_GOOD);
        x -= 30;
    }
    ui_fill((rect_t){ 0, STATUS_H, sw, 1 }, C_SEP);
}

void ph_draw_lock(void){
    if(lk_setup_active() || lk_auth_active()){ lk_draw(); return; }     /* setup wizard / PIN, pattern, password page */
    wall_draw();
    char clk[8] = "";
    ui_clock(clk);
    u32 tw = ui_text_w(clk, 6);
    ui_text((sw - tw) / 2 + 2, sh / 4 + 2, clk, 0, 6);
    ui_text((sw - tw) / 2, sh / 4, clk, C_TEXT, 6);
    const char *hint = lk_method_hint();
    u32 hw = ui_text_w(hint, 2);
    ui_text((sw - hw) / 2, sh - 120, hint, C_TEXT, 2);
    /* missed calls while it was locked, so you know before unlocking */
    if(tel_log_missed() > 0){
        char nb[8], line[40];
        ui_num((u32)tel_log_missed(), nb);
        ui_copy(line, nb, sizeof line);
        ui_cat(line, tel_log_missed() == 1 ? " missed call" : " missed calls");
        ui_icon_scaled(UI_ICO_CALL_MISSED, (sw - ui_text_w(line, 2)) / 2 - 34, sh - 184, 26, C_WARN);
        ui_text((sw - ui_text_w(line, 2)) / 2, sh - 180, line, C_WARN, 2);
    }
    ph_draw_nav();
}

void ph_draw_app_bar(int a){
    if(!app_has_chrome(a)){ ph_draw_nav(); return; }   /* the app fills the screen itself */
    ui_fill((rect_t){ 0, STATUS_H, sw, 56 }, 0x151D23);
    ui_fill((rect_t){ 0, STATUS_H + 56, sw, 1 }, C_SEP);
    if(a >= 0){
        /* back: a chevron made of two thick segments */
        ui_line(back_btn().x + 26, back_btn().y + 14, back_btn().x + 14, back_btn().y + 22, 3, C_TEXT);
        ui_line(back_btn().x + 14, back_btn().y + 22, back_btn().x + 26, back_btn().y + 30, 3, C_TEXT);
        u32 tw = ui_text_w(ui_apps[a]->name, 2);
        ui_text((sw - tw) / 2, STATUS_H + 12, ui_apps[a]->name, C_TEXT, 2);
        rect_t kb = kbd_btn();
        int kon = osk_visible();
        ui_rrect(kb.x, kb.y, kb.w, kb.h, 10, kon ? ui_accent() : 0x24303A);
        u32 lw = ui_text_w("KBD", 1);
        ui_text(kb.x + (kb.w - lw) / 2, kb.y + (kb.h - FONT_H) / 2, "KBD",
                kon ? 0x0B1014 : C_MUTED, 1);
    }
    ph_draw_nav();
}
#endif
