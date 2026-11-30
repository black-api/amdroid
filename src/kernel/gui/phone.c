/* phone.c — the phone shell used by the touch build.
 *
 * A phone is portrait, has no title bars, and starts on an app grid rather than a
 * desktop. This module draws that home screen (status bar, app grid, dock, gesture
 * bar) and the small amount of input that belongs to the shell: launching an app,
 * going home with a swipe up from the bottom, pulling notifications down from the
 * top, and the back arrow in an app. The windows and apps themselves are the same
 * ones the desktop uses, resized to fill the screen.
 */
#ifdef PHONE
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/net.h"
#include "amdroid/acpi.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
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
int ph_locked(void){ return locked || lk_setup_active(); }

void ph_init(u32 w, u32 h){
    sw = w; sh = h; scroll = scroll_tgt = 0; home_dirty = 1; recents = 0;
    lk_init(w, h);
    locked = !lk_setup_active() && lk_method() != 0;      /* a phone with a PIN, pattern or password boots locked */
}
int ph_recents_active(void){ return recents; }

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
    int step = (int)d.w / n, size = 48;
    return (rect_t){ d.x + (u32)(i * step + (step - size) / 2), d.y + 12, size, size };
}
static rect_t back_btn(void){ return (rect_t){ 56, 44, 56, 48 }; }
static rect_t kbd_btn(void){ return (rect_t){ sw - 100, STATUS_H + 4, 52, 48 }; }

/* ---- hit testing: app index, or one of the shell actions ---- */
int ph_hit(int x, int y){
    if(back_btn().x && ui_contains(back_btn(), x, y)) return PH_BACK;
    if(ui_contains(kbd_btn(), x, y)) return PH_KBD;
    if(y < STATUS_H) return PH_NOTIF;
    int n = ui_app_count() < 5 ? ui_app_count() : 5;
    for(int i = 0; i < n; i++) if(ui_contains(dock_icon(i, n), x, y)) return i;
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
    if(down && px < 0){ px = x; py = y; swiping = 0; pending = ph_hit(x, y); recent_press_app = recents ? recent_at(x, y) : -1; }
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
        else if(top_app >= 0 && px < 28 && dx > 70 && adx > ady * 2) action = PH_A_BACK;   /* edge swipe: back */
        else if(py >= (int)sh - NAV_H - 28 && dy < -50){
            recents = 1; rec_cur = 0;               /* swipe up from the pill: open the app overview */
            rec_scroll = rec_from = rec_tgt = 0;
            rec_anim = ui_anim_on ? 0 : 256;        /* slide starts at the bottom */
            rec_opening = ui_anim_on;               /* the slide clock starts after the first frame warms the previews */
            rec_t0 = rec_open_t0 = now;
            rec_gen++;                              /* refresh every preview for this session */
            action = PH_A_SCROLL; gui_damage_all();
        }
        else if(py < STATUS_H + 20 && dy > 50) action = PH_A_NOTIF;
        else if(pending == PH_NOTIF && !swiping && px < 110){        /* tap the clock: lock the phone */
            locked = 1; lk_cover(); recents = 0; home_dirty = 1; gui_damage_all(); action = PH_A_SCROLL;
        }
        else if(pending == PH_BACK && !swiping) action = PH_A_BACK;
        else if(pending == PH_KBD && !swiping && top_app >= 0) action = PH_A_KBD;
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
    int n = ui_app_count() < 5 ? ui_app_count() : 5;
    ui_rrect(d.x + 1, d.y + 2, d.w, d.h, 24, C_SHADOW);
    ui_rrect(d.x, d.y, d.w, d.h, 24, 0x2A343C);
    ui_rrect(d.x + 1, d.y + 1, d.w - 2, d.h - 2, 23, 0x1B242A);
    static const int which[5] = { UI_ICO_BROWSER, UI_ICO_FILES, UI_ICO_NOTES, UI_ICO_SETTINGS, UI_ICO_STORE };
    for(int i = 0; i < n; i++){
        rect_t t = dock_icon(i, n);
        ui_icon_scaled(which[i], t.x, t.y, t.w, ui_accent());
    }
    /* the gesture pill: swipe up from here to go home */
    ui_rrect(sw / 2 - 36, sh - 10, 72, 4, 2, 0x77909E);
}

void ph_draw_status(void){
    ui_fill((rect_t){ 0, 0, sw, STATUS_H }, 0x11181D);
    char clk[8] = "";
    ui_clock(clk);
    ui_text(16, 10, clk, C_TEXT, 2);
    /* Ethernet link icon: drawn from the NIC the drivers actually claimed (net_up).
       No card has been claimed yet? Draw it dim — there is no network to show. */
    {
        int bx = (int)sw - 120, by = 10;
        u32 col = net_up() ? C_GOOD : C_DIM;
        /* connector body with eight pins */
        ui_rrect((u32)bx, (u32)by + 5, 22, 16, 3, col);
        for(int i = 0; i < 4; i++){
            ui_fill((rect_t){ (u32)(bx + 3 + i * 5), (u32)(by + 8), 2, 6 }, 0x11181D);
        }
        /* the cable running up-right from the plug */
        ui_line(bx + 22, by + 13, bx + 29, by + 13, 2, col);
        ui_line(bx + 29, by + 13, bx + 29, by + 4, 2, col);
    }
    /* battery: drawn only when the firmware describes one (the charge level is not read yet, so
       the cell is an outline with a dim fill, never a made-up percentage) */
    if(acpi_battery_present()){
        int bx = (int)sw - 172, by = 14;
        ui_rrect((u32)bx, (u32)by, 28, 14, 3, C_MUTED);
        ui_rrect((u32)bx + 2, (u32)by + 2, 24, 10, 2, 0x11181D);
        ui_fill((rect_t){ (u32)bx + 4, (u32)by + 4, 10, 6 }, C_DIM);
        ui_fill((rect_t){ (u32)bx + 28, (u32)by + 4, 3, 6 }, C_MUTED);
    }
    ui_text(sw - 40, 10, "am", ui_accent(), 2);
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
    ui_rrect(sw / 2 - 36, sh - 10, 72, 4, 2, 0x77909E);
}

void ph_draw_app_bar(int a){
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
        ui_rrect(kb.x + 2, kb.y + 10, kb.w - 4, kb.h - 20, 6, kon ? ui_accent() : 0x24303A);
        ui_text(kb.x + 8, kb.y + 14, "KBD", kon ? 0x0B1014 : C_MUTED, 1);
        ui_icon(ui_apps[a]->icon, sw - 44, STATUS_H + 10, C_MUTED);
    }
    ui_rrect(sw / 2 - 36, sh - 6, 72, 4, 2, 0x77909E);
}
#endif
