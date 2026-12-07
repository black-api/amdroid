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
#include "amdroid/logo.h"
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/net.h"
#include "amdroid/acpi.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "amdroid/tel.h"
#include "amdroid/dictation.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include "gui_internal.h"
#include "amdroid/appicon.h"
#include "amdroid/phwidgets.h"
#include "amdroid/pkg.h"
#include "amdroid/fat32.h"

#define STATUS_H  40
#define NAV_H     16
#define SEARCH_H  52
#define GRID_Y    (STATUS_H + SEARCH_H + 22)   /* the home grid starts under the search bar */
#define CELL_H    112
#define DOCK_H    80
#define HOME_ICO  68

enum { PH_NONE = -1, PH_BACK = -2, PH_NOTIF = -3, PH_KBD = -4, PH_SEARCH = -5, PH_FOLDER = -6, PH_MIC = -7, PH_WIDGET = -20 };
static int recents = 0;                              /* the swipe-up app overview */
static u32 sw = 0, sh = 0;
static int scroll = 0, scroll_max = 0;
static int scroll_tgt = 0;
static int px = -1, py = -1, pending = PH_NONE, swiping = 0, recent_press_app = -1;
static int home_dirty = 1;
static int locked = 0;                               /* lock screen up: swipe up to unlock */
static int drawer = 0;                               /* the app drawer (every app) is up */
static int dr_scroll = 0, dr_max = 0;
static int folder = 0;                               /* the Tools folder is open */
static char query[32];                               /* what is typed in the search field */
static u64 press_at = 0;                             /* when the finger went down, for swipe-and-hold */
#define HOLD_TICKS 25                                /* a swipe that rests this long means "overview" */

/* ---- gestures ----
 * Everything that can be swiped follows the finger while it is down, in both directions;
 * letting go decides (a flick wins, otherwise the nearer side) and the rest of the way is
 * animated. What is still moving can be caught again. */
enum { G_NONE, G_DONE, G_NOTIF, G_SHEET, G_PAGES, G_FOLDER, G_BACK, G_HOME, G_REC_H, G_REC_UP, G_REC_DOWN };
#define FLICK 25                                     /* pixels per tenth of a second */
static int gest = G_NONE;
static int g_from = 0, g_list = 0;                   /* where the thing was when the finger took it */
static int dr_pos = 0;                               /* how much of the app list is up, in pixels */
static int dr_v = 0, dr_acc = 0;                     /* the app list gliding: 1/64 px a tick */
static int folder_t = 0;                             /* 0 shut .. 256 open */
static int lock_off = 0;                             /* how far the lock screen is pushed up */
static int back_x = 0, back_y = 0;                   /* the back arrow pulled in from the left edge */
static int rec_lift = 0, rec_lift_to = 0, rec_lift_app = -1;     /* an open-apps card dragged up */
static int hg_app = -1, hg_end = 0;                  /* an app being swiped away; hg_end: 1 home, 2 back to full */
static rect_t hg_now, hg_to;                         /* its card */
static int bn_app = -1; static u64 bn_t0 = 0;        /* the icon an app just shrank into hops (bn_t0 = when it landed) */
static int bounce_off(int a);
#define BN_DUR 64                                    /* ticks (10 ms each) the hop lasts: a big hop, then a small one */
static u32 *hg_px = 0, hg_cap = 0;                   /* its picture, screen sized */
static int grab_y = 0;
/* what ph_update tells gui.c to do (100 + n: open app n) */
enum { PH_A_NONE = 0, PH_A_HOME, PH_A_NOTIF, PH_A_BACK, PH_A_SCROLL, PH_A_KBD, PH_A_PULL, PH_A_HOME_DONE };
/* ---- the menu that opens when an icon is held ---- */
#define LONG_PRESS 50                                /* ticks (10 ms each) held still */
#define HM_W       300
#define HM_HEAD    44
#define HM_ROW     52
enum { HM_OPEN = 1, HM_DOCK_ADD, HM_DOCK_REMOVE, HM_DOCK_FULL, HM_REMOVE, HM_YES, HM_NO };
static int hm_app = -1;                              /* whose menu is up */
static int hm_sure = 0;                              /* asking "Remove?" */
static int hm_hold = 0;                              /* the finger that opened it is still down */
static int hm_x = 0, hm_y = 0;                       /* where it was held */
static u32 dock_gen = 0;                             /* counts dock changes, for the glass behind it */
static void hm_close(void);
int ph_locked(void){ return locked || lk_setup_active() || lk_auth_active(); }

void ph_lock_now(void){
    locked = 1; lk_cover(); recents = 0; drawer = 0; folder = 0; query[0] = 0; hm_app = -1; hm_hold = 0;
    dr_pos = dr_v = folder_t = lock_off = back_x = 0; hg_app = -1; gest = G_NONE;
    home_dirty = 1; gui_damage_all();
}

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

    /* background: the home screen blurred; without the memory for that, glass or a dark sheet */
    if(bd_ready()) bd_draw(STATUS_H, (int)sh, 256);
    else if(!ui_glass_panel(0, STATUS_H, sw, sh - STATUS_H, 0))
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
        int top0 = top;
        if(a == rec_lift_app) top -= rec_lift;                    /* on its way off the top */
        int vx0 = cx < 0 ? 0 : cx, vx1 = cx + cw > (int)sw ? (int)sw : cx + cw;
        ui_rrect((u32)(cx + 3), (u32)(top + 5), (u32)cw, (u32)ch, 18, C_SHADOW);
        ui_rrect((u32)cx, (u32)top, (u32)cw, (u32)ch, 18, body);
        /* the live preview, clipped to the visible part of the card */
        int ct = top + 40 < STATUS_H ? STATUS_H : top + 40, cb = top + ch - 8;
        fb_set_clip((u32)vx0, (u32)ct, (u32)(vx1 - vx0), cb > ct ? (u32)(cb - ct) : 0);
        draw_thumb(a, (rect_t){ (u32)(cx + 8), (u32)(top + 40), (u32)(cw - 16), (u32)(ch - 48) });
        fb_clear_clip();
        {                                                          /* header + accent edge */
            if(center) ui_fill((rect_t){ (u32)cx, (u32)top, (u32)cw, 3 }, ui_accent());
            ui_icon_scaled(ui_apps[a]->icon, (u32)(cx + 12), (u32)(top + 8), 24, ui_accent());
            ui_text((u32)(cx + 44), (u32)(top + 11), ui_apps[a]->name, center ? C_TEXT : C_MUTED, 2);
        }
        top = top0;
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
/* Installed apps (.adp packages from the Store) follow the built-in ones: PH_PKG + k.
 * The list is read from the disk again only after an install or a removal. */
static pkg_meta_t pkgs[PKG_MAX_APPS];
static int npkgs = 0;
/* Installed apps in the dock: ph_dock[i] is DOCK_PKG and the id is in PHDOCK.CFG. */
#define DOCK_PKG  (-3)
#define DOCK_NONE (-2)                               /* emptied by hand: not filled again */
static char dock_ids[UI_PH_DOCK][PKG_ID_MAX];
static void dock_load(void){
    static int done = 0;
    if(done) return;
    done = 1;
    u32 n = 0;
    if(fat32_read_path("PHDOCK.CFG", dock_ids, sizeof dock_ids, &n) != 0 || n != sizeof dock_ids)
        for(int i = 0; i < UI_PH_DOCK; i++) dock_ids[i][0] = 0;
    for(int i = 0; i < UI_PH_DOCK; i++) dock_ids[i][PKG_ID_MAX - 1] = 0;
}
static void pkg_sync(void){
    static u32 seen = 0;
    if(seen == pkg_generation()) return;
    seen = pkg_generation();
    npkgs = pkg_list(pkgs, PKG_MAX_APPS);
    dock_load();
    home_dirty = 1;
}
const char *ph_pkg_id(int a){ return a >= PH_PKG && a - PH_PKG < npkgs ? pkgs[a - PH_PKG].id : 0; }
static const char *app_name(int a){
    if(a < PH_PKG) return ui_apps[a]->name;
    const pkg_meta_t *p = &pkgs[a - PH_PKG];
    return p->name[0] ? p->name : p->id;
}
/* a built-in app's own icon; an installed one has its package's drawing */
static void app_icon(int a, int x, int y, int size){
    if(a < PH_PKG){ ui_app_icon(ui_apps[a]->icon, x, y, size); return; }
    const pkg_meta_t *p = &pkgs[a - PH_PKG];
    ui_pkg_tile(app_name(a), p->art, pkg_color(p), x, y, size);
}
/* what is in dock slot i: an app number, or -1 */
static int dock_val(int i){
    int v = ui_prefs.ph_dock[i];
    if(v >= 0) return v < ui_app_count() && ui_apps[v] ? v : -1;
    if(v == DOCK_PKG){
        pkg_sync();
        for(int k = 0; k < npkgs; k++) if(dock_ids[i][0] && ui_streq(pkgs[k].id, dock_ids[i])) return PH_PKG + k;
    }
    return -1;
}
static int dock_slot_of(int a){
    for(int i = 0; i < UI_PH_DOCK; i++) if(dock_val(i) == a) return i;
    return -1;
}
static int dock_free(void){
    for(int i = 0; i < UI_PH_DOCK; i++) if(dock_val(i) < 0) return i;
    return -1;
}
static void dock_changed(void){
    dock_gen++;
    ui_prefs_changed();
    home_dirty = 1;
}
static void dock_add(int a){
    int i = dock_free();
    if(i < 0 || dock_slot_of(a) >= 0) return;
    if(a >= PH_PKG){
        ui_prefs.ph_dock[i] = DOCK_PKG;
        ui_copy(dock_ids[i], pkgs[a - PH_PKG].id, PKG_ID_MAX);
        fat32_write_path("PHDOCK.CFG", dock_ids, sizeof dock_ids);
    } else ui_prefs.ph_dock[i] = a;
    dock_changed();
}
static void dock_remove(int a){
    int i = dock_slot_of(a);
    if(i < 0) return;
    ui_prefs.ph_dock[i] = DOCK_NONE;
    dock_changed();
}

static int ph_nhome(void){
    pkg_sync();
    int n = npkgs;
    for(int a = 0; a < ui_app_count(); a++) if(app_home_visible(a)) n++;
    return n;
}
static int ph_homeapp(int k){
    int i = 0;
    for(int a = 0; a < ui_app_count(); a++){ if(!app_home_visible(a)) continue; if(i++ == k) return a; }
    return k >= i && k - i < npkgs ? PH_PKG + (k - i) : -1;
}

/* The home screen is horizontal pages of a grid. Widgets take several cells, the folder and
 * each app one; everything goes into the first place it fits, widgets first. scroll /
 * scroll_tgt are the pixel offset of the pages: page p sits at x = p * sw - scroll. */
enum { IT_PHAPP, IT_PHWIDGET, IT_PHFOLDER };
#define MAXIT   64
#define MAXCOLS 6
#define MAXROWS 8
typedef struct { u8 kind, id, page, col, row, w, h; } item_p;
static item_p it[MAXIT];
static int nit = 0, npage = 1;

static int cols(void){ return (int)sw >= 760 ? 6 : 4; }
static int rows(void){
    int r = ((int)sh - GRID_Y - DOCK_H - NAV_H - 24) / CELL_H;
    return r < 2 ? 2 : r > MAXROWS ? MAXROWS : r;
}
static int in_dock(int a){ return dock_slot_of(a) >= 0; }
/* the small tools live together in one folder */
static int in_folder(int a){
    int c = ui_apps[a]->icon;
    return c == UI_ICO_CALC || c == UI_ICO_CLOCK || c == UI_ICO_NOTES || c == UI_ICO_TERM || c == UI_ICO_TASKS;
}
static int folder_app(int k){
    for(int a = 0, i = 0; a < ui_app_count(); a++){
        if(!app_home_visible(a) || !in_folder(a) || in_dock(a)) continue;
        if(i++ == k) return a;
    }
    return -1;
}
static int folder_count(void){ int n = 0; while(folder_app(n) >= 0) n++; return n; }

static void place_item(u8 *used, int kind, int id, int w, int h){      /* used: pages x rows x cols */
    int nc = cols(), nr = rows();
    if(nit >= MAXIT) return;
    if(w > nc) w = nc;
    if(h > nr) h = nr;
    for(int pg = 0; pg < 8; pg++)
        for(int r = 0; r + h <= nr; r++)
            for(int c = 0; c + w <= nc; c++){
                int free_ = 1;
                for(int y = 0; y < h; y++) for(int x = 0; x < w; x++)
                    if(used[(pg * MAXROWS + r + y) * MAXCOLS + c + x]) free_ = 0;
                if(!free_) continue;
                for(int y = 0; y < h; y++) for(int x = 0; x < w; x++) used[(pg * MAXROWS + r + y) * MAXCOLS + c + x] = 1;
                it[nit++] = (item_p){ (u8)kind, (u8)id, (u8)pg, (u8)c, (u8)r, (u8)w, (u8)h };
                if(pg + 1 > npage) npage = pg + 1;
                return;
            }
}

static void layout(void){
    static u8 used[8 * MAXROWS * MAXCOLS];
    for(u32 i = 0; i < sizeof used; i++) used[i] = 0;
    nit = 0; npage = 1;
    u32 m = phw_mask();
    for(int w = 0; w < PHW_N; w++){
        if(!(m & (1u << w))) continue;
        int c, r;
        phw_span(w, &c, &r);
        place_item(used, IT_PHWIDGET, w, c, r);
    }
    int grouped = folder_count() >= 2;
    if(grouped) place_item(used, IT_PHFOLDER, 0, 1, 1);
    for(int a = 0; a < ui_app_count(); a++)
        if(app_home_visible(a) && !in_dock(a) && !(grouped && in_folder(a))) place_item(used, IT_PHAPP, a, 1, 1);
    pkg_sync();
    for(int k = 0; k < npkgs; k++) if(!in_dock(PH_PKG + k)) place_item(used, IT_PHAPP, PH_PKG + k, 1, 1);
}

/* Changes when the home screen would look different, so the glass backdrop behind the
 * dock is built again (which page is showing, how many apps are on it). */
u32 ph_home_sig(void){
    static int rest = 0;
    if(gest != G_PAGES && scroll == scroll_tgt) rest = scroll;
    return (u32)ph_nhome() * 131u + (u32)rest * 7u + (u32)ui_accent_index() + phw_mask() * 1009u + dock_gen * 7907u + pkg_generation() * 131071u;
}

static int pages(void){ layout(); return npage; }
static void clamp_scroll(void){
    scroll_max = (pages() - 1) * (int)sw;
    if(scroll_tgt < 0) scroll_tgt = 0;
    if(scroll_tgt > scroll_max) scroll_tgt = scroll_max;
    if(scroll < 0) scroll = 0;
    if(scroll > scroll_max) scroll = scroll_max;
}

static int item_x(const item_p *p){                 /* signed: an item of another page is off screen */
    return p->col * ((int)sw / cols()) + p->page * (int)sw - scroll;
}
static int item_visible(const item_p *p){ int x = item_x(p), w = p->w * ((int)sw / cols()); return x > -w && x < (int)sw; }
static rect_t item_rect(const item_p *p){
    return (rect_t){ (u32)item_x(p), (u32)(GRID_Y + p->row * CELL_H), (u32)(p->w * ((int)sw / cols())), (u32)(p->h * CELL_H) };
}
static rect_t widget_rect(const item_p *p){        /* with a margin inside its cells */
    rect_t r = item_rect(p);
    return (rect_t){ r.x + 8, r.y + 4, r.w - 16, r.h - 14 };
}
static rect_t search_rect(void){ return (rect_t){ 16, STATUS_H + 10, sw - 32, SEARCH_H }; }
/* the microphone at the right end of a search field: tap it and say a command */
static rect_t mic_rect(rect_t f){ return (rect_t){ f.x + f.w - 64, f.y, 64, f.h }; }
static rect_t dock_rect(void){ return (rect_t){ 16, sh - DOCK_H - NAV_H - 8, sw - 32, DOCK_H }; }
static rect_t dock_icon(int i, int n){
    rect_t d = dock_rect();
    int step = n > 0 ? (int)d.w / n : (int)d.w, size = 56;
    return (rect_t){ d.x + (u32)(i * step + (step - size) / 2), d.y + 10, size, size };
}
/* The dock holds app indices, not icons: slot i shows ui_apps[ph_dock[i]]->icon and opens
 * that same app. Empty slots are skipped, so a dock of three is centred like a dock of four. */
static int dock_count(void){
    int n = 0;
    for(int i = 0; i < UI_PH_DOCK; i++) if(dock_val(i) >= 0) n++;
    return n;
}
static int dock_app(int slot){
    for(int i = 0, n = 0; i < UI_PH_DOCK; i++){
        int a = dock_val(i);
        if(a >= 0 && n++ == slot) return a;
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
static int dr_top(void){ return STATUS_H + 88; }
static int dr_cellw(void){ return (int)sw / dr_cols(); }
static int dr_cellh(void){ return 116; }
static int contains(const char *name, const char *q){
    for(; ; name++){
        int i = 0;
        while(q[i]){
            char a = name[i], b = q[i];
            if(a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if(b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if(a != b) break;
            i++;
        }
        if(!q[i]) return 1;
        if(!*name) return 0;
    }
}
static int dr_match(int k){                       /* the k-th app the search field lets through */
    for(int i = 0, n = 0; i < ph_nhome(); i++){
        int a = ph_homeapp(i);
        if(contains(app_name(a), query) && n++ == k) return a;
    }
    return -1;
}
static int dr_count(void){ int n = 0; while(dr_match(n) >= 0) n++; return n; }
/* the apps in the drawer, sorted by name (the home grid keeps the registry's order) */
static int dr_app(int k){
    int n = dr_count();
    if(k < 0 || k >= n) return -1;
    /* selection sort by name, done by counting how many names come before each app */
    for(int i = 0; i < n; i++){
        int a = dr_match(i), before = 0;
        for(int j = 0; j < n; j++){
            if(j == i) continue;
            int b = dr_match(j);
            const char *x = app_name(a), *y = app_name(b);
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

static rect_t dr_field(void){ return (rect_t){ 16, STATUS_H + 16, sw - 32, 52 }; }
static rect_t web_row(void){                       /* under the matches, once something is typed */
    int n = dr_count(), r = (n + dr_cols() - 1) / dr_cols();
    return (rect_t){ 16, (u32)(dr_top() + r * dr_cellh() - dr_scroll), sw - 32, 56 };
}
static int dr_h(void){ return (int)sh - STATUS_H; }
static void drawer_open(int typing){
    if(!dr_pos){ dr_scroll = 0; query[0] = 0; }
    drawer = 1; folder = 0; folder_t = 0; dr_v = 0;
    if(!ui_anim_on) dr_pos = dr_h();
    if(typing) osk_show(1);
    home_dirty = 1; gui_damage_all();
}
static void drawer_close(void){                      /* slides away */
    drawer = 0; dr_v = 0;
    if(!ui_anim_on) dr_pos = 0;
    osk_show(0);
    home_dirty = 1; gui_damage_all();
}
static void drawer_gone(void){                       /* at once: something else takes the screen */
    drawer_close();
    dr_pos = 0;
}
int ph_drawer_full(void){ return drawer && dr_pos >= dr_h(); }
static void web_search(void){
    int b = -1;
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == UI_ICO_BROWSER) b = a;
    if(b >= 0) browser_open_text(query);
}
static int browser_app(void){
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == UI_ICO_BROWSER) return a;
    return -1;
}

/* A key while the search is up: -1 not ours, 0 used, 100 + app to open it. */
int ph_drawer_key(int c){
    if(!drawer || win_top_app() >= 0) return -1;
    u32 n = ui_len(query);
    if(c == 27){ if(hm_app >= 0) hm_close(); else drawer_close(); return 0; }
    if(c == '\n' || c == '\r'){
        int a = query[0] ? dr_app(0) : -1;
        if(a < 0 && query[0]){ web_search(); a = browser_app(); }
        if(a < 0) return 0;
        drawer_gone();
        return a + 100;
    }
    if(c == '\b' || c == 0x7F){ if(n) query[n - 1] = 0; }
    else if(c >= 32 && c < 127 && n + 1 < sizeof query){ query[n] = (char)c; query[n + 1] = 0; }
    else return 0;
    dr_scroll = 0;
    gui_damage_all();
    return 0;
}

static rect_t folder_box(void){
    int n = folder_count(), r = (n + 2) / 3;
    u32 w = 3 * 120 + 24, h = (u32)(56 + r * CELL_H + 8);
    return (rect_t){ (sw - w) / 2, (sh - h) / 2, w, h };
}
static rect_t folder_cell(int k){
    rect_t b = folder_box();
    return (rect_t){ b.x + 12 + (u32)(k % 3) * 120, b.y + 52 + (u32)(k / 3) * CELL_H, 120, CELL_H };
}

/* where the folder's tile is on the home screen: the folder grows out of it */
static rect_t folder_icon_rect(void){
    layout();
    for(int k = 0; k < nit; k++){
        if(it[k].kind != IT_PHFOLDER) continue;
        rect_t c = item_rect(&it[k]);
        return (rect_t){ c.x + (c.w - HOME_ICO) / 2, c.y + 8, HOME_ICO, HOME_ICO };
    }
    return folder_box();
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
    if(win_top_app() >= 0) return PH_NONE;
    if(ui_contains(mic_rect(search_rect()), x, y)) return PH_MIC;
    if(ui_contains(search_rect(), x, y)) return PH_SEARCH;
    layout();
    for(int k = 0; k < nit; k++){
        const item_p *p = &it[k];
        if(!item_visible(p)) continue;
        if(p->kind == IT_PHWIDGET){
            if(ui_contains(widget_rect(p), x, y)) return PH_WIDGET - p->id;
            continue;
        }
        /* only the icon and its name are tappable */
        rect_t c = item_rect(p);
        rect_t hot = { c.x + (c.w - HOME_ICO - 20) / 2, c.y + 4, HOME_ICO + 20, HOME_ICO + 34 };
        if(ui_contains(hot, x, y)) return p->kind == IT_PHFOLDER ? PH_FOLDER : p->id;
    }
    return PH_NONE;
}

static int hm_rows(int *what){
    int n = 0;
    if(hm_sure){ what[n++] = HM_YES; what[n++] = HM_NO; return n; }
    what[n++] = HM_OPEN;
    what[n++] = dock_slot_of(hm_app) >= 0 ? HM_DOCK_REMOVE : dock_free() >= 0 ? HM_DOCK_ADD : HM_DOCK_FULL;
    if(hm_app >= PH_PKG) what[n++] = HM_REMOVE;
    return n;
}
static rect_t hm_rect(void){
    int what[4], h = HM_HEAD + hm_rows(what) * HM_ROW + 8;
    int x = hm_x - HM_W / 2, y = hm_y - h - 40;
    if(x > (int)sw - HM_W - 12) x = (int)sw - HM_W - 12;
    if(x < 12) x = 12;
    if(y < STATUS_H + 8) y = hm_y + 48;                         /* no room above: under the icon */
    if(y > (int)sh - h - 12) y = (int)sh - h - 12;
    return (rect_t){ (u32)x, (u32)y, HM_W, (u32)h };
}
static void hm_close(void){
    if(hm_app < 0) return;
    hm_app = -1; hm_sure = 0;
    home_dirty = 1; gui_damage_all();
}
static void hm_open(int a, int x, int y){
    if(a < 0 || (a >= PH_PKG && a - PH_PKG >= npkgs)) return;
    hm_app = a; hm_sure = 0; hm_x = x; hm_y = y;
    home_dirty = 1; gui_damage_all();
}
/* the app under (x, y) on whatever is showing: the list, the folder, the dock or the grid */
static int icon_at(int x, int y){
    if(drawer && dr_pos >= dr_h()) return dr_at(x, y);
    if(folder && folder_t >= 256){
        for(int k = 0; k < folder_count(); k++) if(ui_contains(folder_cell(k), x, y)) return folder_app(k);
        return -1;
    }
    if(drawer || folder || dr_pos || folder_t || recents) return -1;
    int a = ph_hit(x, y);
    return a >= 0 ? a : -1;
}
/* the right mouse button on an icon is the same as holding it */
void ph_context(int x, int y){
    if(ph_locked() || win_top_app() >= 0) return;
    hm_close();
    hm_open(icon_at(x, y), x, y);
}
static void remove_package(int a){
    char id[PKG_ID_MAX], name[PKG_NAME_MAX];
    ui_copy(id, pkgs[a - PH_PKG].id, sizeof id);
    ui_copy(name, app_name(a), sizeof name);
    dock_remove(a);
    appwin_close(id);
    pkg_remove(id);
    pkg_sync();
    ui_notify(-1, "App removed", name);
}
/* a tap while the menu is up; the action for gui.c, as ph_update returns it */
static int hm_tap(int x, int y){
    rect_t r = hm_rect();
    if(!ui_contains(r, x, y)){ hm_close(); return PH_A_SCROLL; }
    int what[4], n = hm_rows(what), k = (y - (int)r.y - HM_HEAD) / HM_ROW;
    if(y < (int)r.y + HM_HEAD || k >= n) return PH_A_SCROLL;
    int a = hm_app;
    home_dirty = 1; gui_damage_all();
    switch(what[k]){
        case HM_OPEN:        hm_close(); drawer_gone(); folder = 0; folder_t = 0; return a + 100;
        case HM_DOCK_ADD:    dock_add(a); hm_close(); break;
        case HM_DOCK_REMOVE: dock_remove(a); hm_close(); break;
        case HM_REMOVE:      hm_sure = 1; break;
        case HM_YES:         hm_close(); remove_package(a); break;
        case HM_NO:          hm_close(); break;
        default:             break;                               /* a full dock: nothing to do */
    }
    return PH_A_SCROLL;
}
void ph_draw_menu(void){
    if(hm_app < 0 || (hm_app >= PH_PKG && hm_app - PH_PKG >= npkgs)) return;
    rect_t r = hm_rect();
    ui_rrect(r.x + 3, r.y + 6, r.w, r.h, 22, C_SHADOW);
    ui_rrect(r.x, r.y, r.w, r.h, 22, 0x2A343C);
    ui_rrect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, 21, 0x1B242A);
    char title[40];
    if(hm_sure){ ui_copy(title, "Remove ", sizeof title); ui_cat(title, app_name(hm_app)); }
    else ui_copy(title, app_name(hm_app), sizeof title);
    if(ui_len(title) > 28){ title[26] = '.'; title[27] = '.'; title[28] = 0; }
    if(hm_sure && ui_len(title) < 28) ui_cat(title, "?");
    ui_text(r.x + 18, r.y + 15, title, C_MUTED, 1);
    int what[4], n = hm_rows(what);
    for(int k = 0; k < n; k++){
        u32 y = r.y + HM_HEAD + (u32)k * HM_ROW;
        ui_fill((rect_t){ r.x + 16, y, r.w - 32, 1 }, 0x303C45);
        const char *label = what[k] == HM_OPEN ? "Open" : what[k] == HM_DOCK_ADD ? "Add to dock"
                          : what[k] == HM_DOCK_REMOVE ? "Remove from dock" : what[k] == HM_DOCK_FULL ? "Dock is full"
                          : what[k] == HM_REMOVE ? "Remove app" : what[k] == HM_YES ? "Remove" : "Keep";
        u32 col = what[k] == HM_DOCK_FULL ? 0x66747E : what[k] == HM_REMOVE || what[k] == HM_YES ? 0xFF8A8A : C_TEXT;
        ui_text(r.x + 18, y + 18, label, col, 2);
    }
}

/* Returns 1 when the press belongs to the shell. The action is taken on release,
 * so a swipe that starts on an icon never launches it. */
int ph_press(int x, int y, u64 now, int top_app){
    (void)now;
    if(ph_locked()) return 1;
    if(hm_app >= 0 || drawer || folder || dr_pos || folder_t || hg_app >= 0) return 1;     /* decided as the finger moves */
    int h = ph_hit(x, y);
    if(top_app >= 0) return h == PH_BACK || h == PH_KBD;     /* back and keyboard toggle belong to the shell */
    if(h != PH_NONE) return 1;
    return y >= STATUS_H;                     /* empty home: consume it, nothing to do */
}


/* Every widget does something when tapped. */
static int widget_tap(int w){
    int want_icon = w == PHW_CLOCK || w == PHW_CALENDAR ? UI_ICO_CLOCK : w == PHW_NOTES ? UI_ICO_NOTES : UI_ICO_SETTINGS;
    if(w == PHW_WEATHER && wx_city()[0]){ wx_refresh(); return PH_A_SCROLL; }
    if(w == PHW_WEATHER) ui_settings_page(3);          /* Widgets (apps/settings.c) */
    else if(w == PHW_NETWORK) ui_settings_page(6);     /* Network */
    else if(w == PHW_SYSTEM) ui_settings_page(7);      /* About phone */
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == want_icon) return a + 100;
    return PH_A_SCROLL;
}

int ph_grab_y(void){ return grab_y; }
int ph_card_active(void){ return hg_app >= 0; }

/* ---- what the blurred background is behind ---- */
int ph_plain(void){ return !recents && !dr_pos && !folder_t && hg_app < 0; }
int ph_covers(void){ return (dr_pos || folder_t) && win_top_app() < 0 && bd_ready(); }
int ph_scene(void){
    if(ph_locked() || phone_call_wants_screen()) return BD_NONE;
    if(!ph_plain()) return BD_HOME;
    if(pn_which()) return win_top_app() >= 0 ? win_top_app() : BD_HOME;
    return BD_NONE;
}
int ph_card_strength(void){          /* the smaller the app gets, the clearer the home behind it */
    int t = ((int)hg_now.w - (int)sw / 4) * 256 / ((int)sw / 2);
    return t < 0 ? 0 : t > 256 ? 256 : t;
}

static void recents_open(u64 now){
    recents = 1; rec_cur = 0;
    rec_scroll = rec_from = rec_tgt = 0;
    rec_anim = ui_anim_on ? 0 : 256;            /* slide starts at the bottom */
    rec_opening = ui_anim_on;                   /* the slide clock starts after the first frame warms the previews */
    rec_t0 = rec_open_t0 = now;
    rec_gen++;                                  /* refresh every preview for this session */
    rec_lift = rec_lift_to = 0; rec_lift_app = -1;
    drawer_gone(); folder = 0; folder_t = 0; hg_app = -1;
}

/* a picture of the app as it is now, to shrink under the finger */
static int card_take(int a){
    if(sw * sh > hg_cap){
        int save = heap_owner; heap_owner = 0;
        u32 *p = kmalloc(sw * sh * 4);
        heap_owner = save;
        if(!p) return -1;
        if(hg_px) kfree(hg_px);
        hg_px = p; hg_cap = sw * sh;
    }
    for(u32 i = 0; i < sw * sh; i++) hg_px[i] = 0x141B22;
    fb_target(hg_px, sw, sh);
    rect_t body = win_body(a);
    fb_set_clip(body.x, body.y, body.w, body.h);
    ui_app_enter(a);
    ui_apps[a]->draw(body, 0);
    ui_app_leave();
    fb_clear_clip();
    ph_draw_app_bar(a);
    fb_target_screen();
    return 0;
}

static rect_t card_full(void){ return (rect_t){ 0, STATUS_H, sw, sh - STATUS_H }; }
/* where app a's icon is on the home screen right now, so a closing app can shrink into it */
static rect_t icon_target(int a){
    int n = dock_count();
    for(int i = 0; i < n; i++) if(dock_app(i) == a) return dock_icon(i, n);
    layout();
    for(int k = 0; k < nit; k++){
        const item_p *p = &it[k];
        if(p->kind != IT_PHAPP || p->id != a || !item_visible(p)) continue;
        rect_t c = item_rect(p);
        return (rect_t){ c.x + (c.w - HOME_ICO) / 2, c.y + 8, HOME_ICO, HOME_ICO };
    }
    return (rect_t){ sw / 2 - sw / 16, sh - DOCK_H - NAV_H, sw / 8, (sh - STATUS_H) / 8 };   /* not on this page */
}
static void card_follow(int x, int y){
    int up = py - y;
    if(up < 0) up = 0;
    int p = up * 256 / ((int)sh * 55 / 100);
    if(p > 256) p = 256;
    int scale = 256 - p * 150 / 256;
    int w = (int)sw * scale / 256, h = ((int)sh - STATUS_H) * scale / 256;
    int left = ((int)sw - w) / 2 + (x - px) * 2 / 3;
    int top = (int)sh - up * 3 / 4 - h;
    if(top < STATUS_H) top = STATUS_H;
    hg_now = (rect_t){ (u32)left, (u32)top, (u32)w, (u32)h };
}

/* The back button sent app a to the background: let its picture shrink into its icon, as a swipe home does. */
int ph_close_card(int a){
    if(!ui_anim_on || a < 0 || hg_app >= 0 || card_take(a) != 0) return 0;
    hg_app = a; hg_end = 1; hg_now = card_full(); hg_to = icon_target(a);
    home_dirty = 1;
    return 1;
}

/* The finger has moved far enough to say what it is doing. */
static int classify(int x, int y, u64 now, int top_app){
    (void)now;
    int dx = x - px, dy = y - py;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int low = py >= (int)sh - NAV_H - 34;
    if(py < STATUS_H + 20 && dy > 0 && ady > adx && !folder && !recents) return G_NOTIF;
    if(recents){
        if(adx > ady){ g_from = rec_scroll; return G_REC_H; }
        if(dy < 0 && recent_press_app >= 0){ rec_lift_app = recent_press_app; rec_lift = rec_lift_to = 0; return G_REC_UP; }
        return G_REC_DOWN;
    }
    if(folder || folder_t){
        if(dy > 0 && ady > adx){ g_from = folder_t; return G_FOLDER; }
        if(low && dy < 0) folder = 0;
        return G_DONE;
    }
    if(top_app >= 0){
        if(px < 28 && dx > 0 && adx > ady){ gui_touch_cancel(); back_y = py; return G_BACK; }
        if(low && dy < 0 && ady >= adx && card_take(top_app) == 0){
            gui_touch_cancel();
            osk_show(0);
            hg_app = top_app; hg_end = 0; hg_now = card_full();
            return G_HOME;
        }
        return G_DONE;
    }
    if(drawer || dr_pos){
        if(ady < adx) return G_DONE;
        g_from = dr_pos; g_list = dr_scroll; return G_SHEET;
    }
    if(dy < 0 && ady > adx){                    /* up over the home screen: the app list comes with the finger */
        dr_scroll = 0; query[0] = 0;
        g_from = 0; g_list = 0; return G_SHEET;
    }
    if(adx >= ady && py > STATUS_H + 24 && py < (int)sh - DOCK_H - NAV_H){ g_from = scroll; return G_PAGES; }
    return G_DONE;
}

static void gesture_move(int x, int y){
    int dx = x - px, dy = y - py;
    if(gest == G_SHEET){
        /* one line: first the sheet comes up, then the list inside it scrolls */
        int u = g_from + g_list - dy, H = dr_h();
        if(u <= H){ dr_pos = u < 0 ? 0 : u; dr_scroll = 0; }
        else { dr_pos = H; dr_scroll = u - H > dr_max ? dr_max : u - H; }
    }
    else if(gest == G_PAGES){
        int v = g_from - dx;
        if(v < 0) v /= 3;                       /* past the first or last page it drags its feet */
        else if(v > scroll_max) v = scroll_max + (v - scroll_max) / 3;
        scroll = v;
    }
    else if(gest == G_FOLDER){
        int t = g_from - (dy * 256 / 220);
        folder_t = t < 0 ? 0 : t > 256 ? 256 : t;
    }
    else if(gest == G_BACK) back_x = dx < 0 ? 0 : dx > 96 ? 96 : dx;
    else if(gest == G_HOME) card_follow(x, y);
    else if(gest == G_REC_H){
        int end = (recent_count() - 1) * rec_step(), v = g_from - dx;
        if(end < 0) end = 0;
        if(v < 0) v /= 3;
        else if(v > end) v = end + (v - end) / 3;
        rec_scroll = rec_from = rec_tgt = v;
    }
    else if(gest == G_REC_UP) rec_lift = rec_lift_to = dy < 0 ? -dy : 0;
    else return;
    home_dirty = 1;
}

/* the page (or card) to settle on: the one a flick points to, otherwise the nearest */
static int settle(int at, int step, int v, int count){
    int page = at < 0 ? 0 : (at + step / 2) / step;
    if(v < -FLICK) page = at < 0 ? 0 : at / step + 1;
    else if(v > FLICK) page = at <= 0 ? 0 : (at + step - 1) / step - 1;
    if(page > count - 1) page = count - 1;
    return page < 0 ? 0 : page;
}

static int gesture_end(int x, int y, u64 now){
    int vx, vy, dx = x - px, dy = y - py;
    gui_velocity(&vx, &vy);
    int rested = gui_still_ticks() >= HOLD_TICKS;
    int low = py >= (int)sh - NAV_H - 34;
    home_dirty = 1; gui_damage_all();
    if(gest == G_SHEET){
        int H = dr_h();
        if(low && g_from == 0 && rested && -dy > 50){ recents_open(now); return PH_A_SCROLL; }
        if(dr_pos < H){
            int open = vy < -FLICK ? 1 : vy > FLICK ? 0 : g_from < H / 2 ? dr_pos > H / 4 : dr_pos > H * 3 / 4;
            if(open) drawer_open(0); else drawer_close();
        } else {
            drawer = 1;
            if(vy > FLICK || vy < -FLICK){ dr_v = -vy * 64 / 10; dr_acc = 0; }
        }
    }
    else if(gest == G_PAGES){
        layout();
        scroll_tgt = settle(scroll, (int)sw, vx, npage) * (int)sw;
    }
    else if(gest == G_FOLDER) folder = vy > FLICK ? 0 : vy < -FLICK ? 1 : folder_t > 150;
    else if(gest == G_BACK){ if(dx > 70) return PH_A_BACK; }
    else if(gest == G_HOME){
        if(rested && -dy > 50){ recents_open(now); return PH_A_SCROLL; }
        int home = vy < -FLICK ? 1 : vy > FLICK ? 0 : -dy > (int)sh / 5;
        if(home){
            hg_end = 1;
            hg_to = icon_target(hg_app);
            if(!ui_anim_on) hg_app = -1;
            return PH_A_HOME_DONE;
        }
        hg_end = 2; hg_to = card_full();
        if(!ui_anim_on) hg_app = -1;
    }
    else if(gest == G_REC_H){
        rec_cur = settle(rec_scroll, rec_step(), vx, recent_count());
        rec_from = rec_scroll; rec_tgt = rec_cur * rec_step(); rec_t0 = now;      /* ph_tick glides it */
    }
    else if(gest == G_REC_UP)
        rec_lift_to = (vy < -FLICK || (vy <= FLICK && rec_lift > rec_cardh() / 4)) ? (int)sh : 0;
    else if(gest == G_REC_DOWN){ if(dy > 60) recents = 0; }
    return PH_A_SCROLL;
}

/* A finger on something that is still gliding takes hold of it; nothing is tapped. */
static int catch_moving(int x, int y){
    (void)x;
    if(recents){
        if(rec_scroll == rec_tgt) return G_NONE;
        g_from = rec_scroll; rec_from = rec_tgt = rec_scroll;
        return G_REC_H;
    }
    if(win_top_app() >= 0) return G_NONE;
    int H = dr_h();
    if(dr_v || (dr_pos > 0 && dr_pos < H && y >= STATUS_H + H - dr_pos)){
        dr_v = 0;
        g_from = dr_pos; g_list = dr_scroll; return G_SHEET;
    }
    if(folder_t > 0 && folder_t < 256){ g_from = folder_t; return G_FOLDER; }
    if(!drawer && !folder && scroll != scroll_tgt && y > STATUS_H + 24 && y < (int)sh - DOCK_H - NAV_H){
        g_from = scroll; return G_PAGES;
    }
    return G_NONE;
}

/* Swipe up from the strip goes home; down from the status bar pulls the notifications;
 * swiping over the home screen turns its pages or brings up the app list. Returns the
 * action to take. */
int ph_update(int x, int y, int down, u64 now, int top_app){
    if(gest != G_PAGES) clamp_scroll();
    int action = PH_A_NONE;
    static u64 last_t = 0;
    if(down && px >= 0 && now - last_t > 80){ px = py = -1; pending = PH_NONE; gest = G_NONE; }
    if(down) last_t = now;
    if(hm_app >= 0 && (top_app >= 0 || ph_locked())) hm_close();
    if(hm_hold){                                      /* the finger that opened the menu: its lift is not a tap */
        if(!down) hm_hold = 0;
        return PH_A_NONE;
    }
    if(hm_app >= 0){
        static int mx0 = -1, my0 = -1;
        if(down){ if(mx0 < 0){ mx0 = x; my0 = y; } return PH_A_NONE; }
        if(mx0 < 0) return PH_A_NONE;
        int tx = mx0, ty = my0;
        mx0 = my0 = -1;
        return hm_tap(tx, ty);
    }
    if(down && px >= 0 && !swiping && gest == G_NONE && top_app < 0 && !ph_locked() && now - press_at >= LONG_PRESS){
        int a = icon_at(px, py);
        if(a >= 0){
            hm_open(a, px, py);
            hm_hold = 1;
            px = py = -1; pending = PH_NONE;
            return PH_A_SCROLL;
        }
    }
    if(down && px < 0){
        px = x; py = y; swiping = 0; press_at = now; gest = G_NONE;
        pending = ph_hit(x, y);
        recent_press_app = recents ? recent_at(x, y) : -1;
        if(hg_app >= 0 && hg_end) hg_app = -1;                    /* the last card is done with */
        if(!ph_locked()){
            gest = catch_moving(x, y);
            if(gest != G_NONE) swiping = 1;
        }
    }
    if(down && px >= 0){
        int d = (x > px ? x - px : px - x) + (y > py ? y - py : py - y);
        if(d > 8) swiping = 1;
    }
    if(ph_locked()){                             /* the lock screen and the first-boot setup own every touch */
        gest = G_NONE;
        if(lk_setup_active() || lk_auth_active()){
            if(lk_input(x, y, down, now)){ locked = 0; home_dirty = 1; gui_damage_all(); action = PH_A_SCROLL; }
            if(!down){ px = py = -1; swiping = 0; pending = PH_NONE; }
            return action;
        }
        if(down && px >= 0 && swiping){          /* the cover goes up and down with the finger */
            int off = py - y < 0 ? 0 : py - y;
            if(off != lock_off){ lock_off = off; home_dirty = 1; }
        }
        if(!down && px >= 0){                    /* far enough, or flicked: unlock, or the PIN / pattern / password page */
            int vx, vy;
            gui_velocity(&vx, &vy);
            if(py - y > 80 && vy <= FLICK){
                if(lk_method() == 0){ locked = 0; home_dirty = 1; }
                else lk_begin_auth();
                lock_off = 0;
                gui_damage_all(); action = PH_A_SCROLL;
            }
            px = py = -1; swiping = 0; pending = PH_NONE;
        }
        return action;
    }
    if(px < 0) return action;

    /* what is the finger doing? (also for a swipe so quick that it lifted at once) */
    if(gest == G_NONE && swiping){
        gest = classify(x, y, now, top_app);
        if(gest == G_NOTIF){
            grab_y = py;
            px = py = -1; swiping = 0; pending = PH_NONE; gest = G_NONE;
            return PH_A_PULL;
        }
    }
    {
        static int lx = -1, ly = -1;                    /* a finger held still redraws nothing */
        if(gest != G_NONE && (x != lx || y != ly || !down)) gesture_move(x, y);
        lx = down ? x : -1; ly = down ? y : -1;
    }
    if(down) return action;

    if(gest != G_NONE){
        if(gest != G_DONE) action = gesture_end(x, y, now);
    }
    /* a tap */
    else if(recents){
        if(recent_press_app >= 0) win_focus(recent_press_app);   /* tap a card: open it */
        recents = 0;
        action = PH_A_SCROLL; gui_damage_all();
    }
    else if(folder){
        int a = -1;
        for(int k = 0; k < folder_count(); k++) if(ui_contains(folder_cell(k), x, y)) a = folder_app(k);
        if(a >= 0){ folder = 0; folder_t = 0; action = a + 100; }
        else if(!ui_contains(folder_box(), x, y)) folder = 0;
        if(action == PH_A_NONE) action = PH_A_SCROLL;
        home_dirty = 1; gui_damage_all();
    }
    else if(drawer){
        int a = dr_at(x, y);
        if(ui_contains(mic_rect(dr_field()), x, y)){ dict_command(); action = PH_A_SCROLL; }
        else if(ui_contains(dr_field(), x, y)){ osk_show(1); action = PH_A_SCROLL; }
        else if(a >= 0){ drawer_gone(); action = a + 100; }
        else if(query[0] && ui_contains(web_row(), x, y) && browser_app() >= 0){
            web_search();
            drawer_gone();
            action = browser_app() + 100;
        }
        gui_damage_all();
    }
    else if(pending == PH_NOTIF && px < 110){                    /* tap the clock: lock the phone */
        locked = 1; lk_cover(); lock_off = 0; home_dirty = 1; gui_damage_all(); action = PH_A_SCROLL;
    }
    else if(pending == PH_BACK) action = PH_A_BACK;
    else if(pending == PH_KBD && top_app >= 0) action = PH_A_KBD;
    else if(pending >= 0 && py >= STATUS_H && top_app < 0){
        action = pending + 100;             /* 100 + the app index */
    }
    else if(top_app < 0 && pending == PH_MIC){ dict_command(); action = PH_A_SCROLL; }
    else if(top_app < 0 && pending == PH_SEARCH){ drawer_open(1); action = PH_A_SCROLL; }
    else if(top_app < 0 && pending == PH_FOLDER){
        folder = 1; if(!ui_anim_on) folder_t = 256;
        home_dirty = 1; action = PH_A_SCROLL; gui_damage_all();
    }
    else if(top_app < 0 && pending <= PH_WIDGET){
        action = widget_tap(PH_WIDGET - pending);
    }
    px = py = -1; swiping = 0; pending = PH_NONE; gest = G_NONE;
    return action;
}

/* one step of an ease-out towards 'to' for each of 'steps' timer ticks */
static int ease_to(int v, int to, int steps, int least){
    for(int k = 0; k < steps && v != to; k++){
        int d = to - v, st = d / 6;
        if(st > -least && st < least) st = d > 0 ? least : -least;
        v = (d > 0 ? d <= least : d >= -least) ? to : v + st;
    }
    return v;
}

/* everything that is on its way somewhere without a finger on it */
static void glide(void){
    static u64 last = 0;
    u64 now = timer_ticks();
    int steps = now - last > 8 ? 8 : (int)(now - last);
    last = now;
    if(!ui_anim_on) steps = 4096;
    if(!steps) return;
    if(gest != G_SHEET){
        int to = drawer ? dr_h() : 0;
        if(dr_pos != to){ dr_pos = ease_to(dr_pos, to, steps, 8); home_dirty = 1; }
        if(dr_v){
            for(int k = 0; k < steps && k < 8; k++){
                dr_acc += dr_v;
                dr_scroll += dr_acc / 64;
                dr_acc %= 64;
                dr_v = dr_v * 244 / 256;
            }
            if(dr_scroll < 0){ dr_scroll = 0; dr_v = 0; }
            if(dr_scroll > dr_max){ dr_scroll = dr_max; dr_v = 0; }
            if(dr_v > -64 && dr_v < 64) dr_v = 0;
            home_dirty = 1;
        }
    }
    if(gest != G_PAGES && scroll != scroll_tgt){ scroll = ease_to(scroll, scroll_tgt, steps, 6); home_dirty = 1; }
    if(gest != G_FOLDER){
        int to = folder ? 256 : 0;
        if(folder_t != to){ folder_t = ease_to(folder_t, to, steps, 14); home_dirty = 1; }
    }
    if(gest != G_BACK && back_x){ back_x = ease_to(back_x, 0, steps, 8); home_dirty = 1; }
    if(lock_off && px < 0){ lock_off = ease_to(lock_off, 0, steps, 8); home_dirty = 1; }
    if(hg_app >= 0 && hg_end){
        hg_now.x = (u32)ease_to((int)hg_now.x, (int)hg_to.x, steps, 6);
        hg_now.y = (u32)ease_to((int)hg_now.y, (int)hg_to.y, steps, 6);
        hg_now.w = (u32)ease_to((int)hg_now.w, (int)hg_to.w, steps, 6);
        hg_now.h = (u32)ease_to((int)hg_now.h, (int)hg_to.h, steps, 6);
        if(hg_now.x == hg_to.x && hg_now.y == hg_to.y && hg_now.w == hg_to.w && hg_now.h == hg_to.h){
            if(hg_end == 1){ bn_app = hg_app; bn_t0 = timer_ticks(); }        /* landed: the icon hops */
            hg_app = -1;
        }
        home_dirty = 1; gui_damage_all();
    }
    if(bn_app >= 0){ bounce_off(bn_app); home_dirty = 1; }
    if(recents && gest != G_REC_UP && rec_lift_app >= 0){
        if(rec_lift != rec_lift_to){ rec_lift = ease_to(rec_lift, rec_lift_to, steps, 24); home_dirty = 1; }
        else if(rec_lift_to){                       /* off the top: the app is closed */
            win_close_app(rec_lift_app);
            int m = recent_count();
            if(m == 0) recents = 0; else if(rec_cur > m - 1) rec_cur = m - 1;
            rec_from = rec_scroll; rec_tgt = rec_cur * rec_step(); rec_t0 = now;
            rec_lift = rec_lift_to = 0; rec_lift_app = -1;
            home_dirty = 1;
        } else rec_lift_app = -1;
    }
}

void ph_tick(void){
    if(gest != G_PAGES) clamp_scroll();
    if(win_top_app() >= 0){ folder = 0; folder_t = 0; if(dr_pos && !drawer) dr_pos = 0; }
    glide();
    {
        static u64 last_touch = 0;
        static u32 sig = 0;
        u64 now = timer_ticks();
        if(px >= 0) last_touch = now;
        if(!ph_locked() && !phone_call_wants_screen()) phw_tick(now, win_top_app() < 0 && !drawer && now - last_touch > 300);
        u32 s2 = phw_sig();
        if(s2 != sig && win_top_app() < 0){ sig = s2; home_dirty = 1; }
    }
    /* A call screen shows a running clock and two live audio meters, and the status bar
     * shows the same clock, so the screen has to be repainted without anyone touching it.
     * Ten times a second is enough for both and costs little. */
    if(phone_call_wants_screen()){
        static u64 last_call_frame = 0;
        u64 now = timer_ticks();
        if(now - last_call_frame >= 10){
            last_call_frame = now;
            gui_damage(0, 0, (int)fb_width(), STATUS_H);      /* the bar clock */
            phone_call_dyn_damage();                         /* and the call screen's clock and meters */
        }
        if(osk_visible()) osk_show(0);           /* nothing on a call screen is typed into */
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

static void label_line(rect_t c, u32 y, const char *s){
    u32 tw = ui_text_w(s, 1), x = c.x + (c.w - tw) / 2;
    ui_text(x + 1, y + 1, s, 0, 1);
    ui_text(x, y, s, C_TEXT, 1);
}
/* a name under its icon: on two lines when it is long, split at a space if there is one */
static void label_under(rect_t c, u32 y, const char *text){
    char line[16];
    u32 fit = c.w / 8 < 14 ? c.w / 8 : 14, len = ui_len(text);
    if(len <= fit){ label_line(c, y, text); return; }
    u32 cut = fit, next = fit;
    for(u32 i = fit; i > 0; i--) if(text[i] == ' '){ cut = i; next = i + 1; break; }
    ui_copy(line, text, cut + 1);
    label_line(c, y, line);
    const char *rest = text + next;
    ui_copy(line, rest, fit + 1);
    if(ui_len(rest) > fit){ line[fit - 2] = '.'; line[fit - 1] = '.'; line[fit] = 0; }
    label_line(c, y + 16, line);
}

/* how far up (pixels) the icon of app a is lifted right now: two hops, the second smaller */
static int bounce_off(int a){
    if(a != bn_app) return 0;
    u64 now = timer_ticks();
    int t = now >= bn_t0 ? (int)(now - bn_t0) : BN_DUR;
    if(t >= BN_DUR){ bn_app = -1; return 0; }
    int half = BN_DUR * 5 / 8, amp = 22;               /* 40 ticks up and down, then 24 ticks */
    int u = t, len = half;
    if(t >= half){ u = t - half; len = BN_DUR - half; amp = 8; }
    return amp * 4 * u * (len - u) / (len * len);
}

static void app_tile(int a, rect_t c, int selected){
    if(selected) ui_rrect(c.x + 6, c.y, c.w - 12, c.h - 6, 18, 0x2C373F);
    u32 ix = c.x + (c.w - HOME_ICO) / 2, iy = c.y + 8;
    app_icon(a, (int)ix, (int)iy - bounce_off(a), HOME_ICO);
    label_under(c, iy + HOME_ICO + 5, app_name(a));
}

static void folder_tile(rect_t c){
    u32 ix = c.x + (c.w - HOME_ICO) / 2, iy = c.y + 8;
    ui_rrect(ix, iy, HOME_ICO, HOME_ICO, 20, 0xDDE4EA);
    for(int k = 0; k < folder_count() && k < 9; k++)
        ui_app_icon(ui_apps[folder_app(k)]->icon, (int)ix + 7 + (k % 3) * 19, (int)iy + 7 + (k / 3) * 19, 16);
    label_under(c, iy + HOME_ICO + 5, "Tools");
}

static void search_bar(rect_t r, const char *text, const char *hint, int cursor){
    ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, 0xF3F6F8);
    ui_app_icon(UI_ICO_SEARCH, (int)r.x + 10, (int)r.y + 10, (int)r.h - 20);
    u32 tx = r.x + r.h + 4;
    if(text[0]) ui_text(tx, r.y + (r.h - 16) / 2, text, 0x1B252D, 1);
    else ui_text(tx, r.y + (r.h - 16) / 2, hint, 0x6B7A86, 1);
    if(cursor) ui_fill((rect_t){ tx + ui_text_w(text, 1), r.y + (r.h - 20) / 2, 2, 20 }, 0x1257DC);
    /* the microphone: red while it is listening */
    int cx = (int)(r.x + r.w) - 32, cy = (int)(r.y + r.h / 2) - 4;
    u32 mc = dict_state() == DICT_LISTEN ? 0xE5484D : dict_state() == DICT_IDLE ? 0x6B7A86 : 0x1257DC;
    ui_rrect((u32)(cx - 5), (u32)(cy - 10), 10, 16, 5, mc);
    ui_line(cx - 9, cy - 1, cx - 9, cy + 2, 2, mc); ui_line(cx - 9, cy + 2, cx - 5, cy + 8, 2, mc);
    ui_line(cx - 5, cy + 8, cx + 5, cy + 8, 2, mc); ui_line(cx + 5, cy + 8, cx + 9, cy + 2, 2, mc);
    ui_line(cx + 9, cy + 2, cx + 9, cy - 1, 2, mc);
    ui_line(cx, cy + 8, cx, cy + 12, 2, mc); ui_line(cx - 5, cy + 12, cx + 5, cy + 12, 2, mc);
}

void ph_draw_home(int sel){
    search_bar(search_rect(), "", "Search apps and the web", 0);
    layout();
    for(int k = 0; k < nit; k++){
        const item_p *p = &it[k];
        if(!item_visible(p)) continue;
        if(p->kind == IT_PHWIDGET) phw_draw(p->id, widget_rect(p));
        else if(p->kind == IT_PHFOLDER) folder_tile(item_rect(p));
        else app_tile(p->id, item_rect(p), p->id == sel);
    }
    int np = npage;
    if(np > 1){                                  /* page dots above the dock */
        int cur = (scroll + (int)sw / 2) / (int)sw, gap = 18, y = (int)sh - DOCK_H - NAV_H - 18;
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
        app_icon(a, (int)t.x, (int)t.y - bounce_off(a), (int)t.w);
        if(a < PH_PKG && win_is_open(a)) ui_disc((int)(t.x + t.w / 2), (int)(t.y + t.w + 8), 2, ui_accent());
    }
    ph_draw_nav();
}

/* The gesture strip: swipe up from here to go home, or hold to see the open apps. */
void ph_draw_nav(void){
    ui_rrect(sw / 2 - 48, sh - 11, 96, 5, 2, 0x8FA6B3);
}

/* ---- the app drawer ---- */
static int lerp_(int a, int b, int t){ return a + (b - a) * t / 256; }

static void draw_folder(void){
    rect_t b = folder_box();
    int t = folder_t;
    if(t < 256){                                   /* growing out of its tile (or going back) */
        rect_t from = folder_icon_rect();
        rect_t r = { (u32)lerp_((int)from.x, (int)b.x, t), (u32)lerp_((int)from.y, (int)b.y, t),
                     (u32)lerp_((int)from.w, (int)b.w, t), (u32)lerp_((int)from.h, (int)b.h, t) };
        ui_rrect(r.x, r.y, r.w, r.h, 20 + (u32)t * 12 / 256, ui_lerp(0xDDE4EA, 0x222D36, t * 255 / 256));
        for(int k = 0; k < folder_count() && k < 9; k++){
            rect_t c = folder_cell(k);
            int size = lerp_(16, HOME_ICO, t);
            int cx = lerp_((int)from.x + 15 + (k % 3) * 19, (int)(c.x + c.w / 2), t);
            int cy = lerp_((int)from.y + 15 + (k / 3) * 19, (int)c.y + 8 + HOME_ICO / 2, t);
            ui_app_icon_stretch(ui_apps[folder_app(k)]->icon, cx - size / 2, cy - size / 2, size, HOME_ICO);
        }
        return;
    }
    if(!ui_glass_panel(b.x, b.y, b.w, b.h, 32)){
        ui_rrect(b.x + 2, b.y + 6, b.w, b.h, 32, C_SHADOW);
        ui_rrect(b.x, b.y, b.w, b.h, 32, 0x222D36);
    }
    ui_text(b.x + (b.w - ui_text_w("Tools", 2)) / 2, b.y + 16, "Tools", C_TEXT, 2);
    for(int k = 0; k < folder_count(); k++) app_tile(folder_app(k), folder_cell(k), 0);
}

void ph_draw_drawer(void){
    if(ph_covers()){                                   /* fades in as the folder grows or the list rises */
        int t = dr_pos ? dr_pos * 1024 / dr_h() : folder_t;   /* the list: full a quarter of the way up */
        bd_draw(STATUS_H, (int)sh, t > 256 ? 256 : t);
    }
    if(folder_t > 0 && !dr_pos && win_top_app() < 0) draw_folder();
    if(!dr_pos) return;
    int n = dr_count();
    u32 off = (u32)(dr_h() - dr_pos);                  /* how far the sheet is still down */
    u32 top = STATUS_H + off;
    if(!bd_ready() && !ui_glass_panel(0, top, sw, sh - top, off ? 24 : 0)){
        if(off){ ui_rrect(0, top, sw, sh - top + 24, 24, 0x0B1219); }
        else ui_fill((rect_t){ 0, STATUS_H, sw, sh - STATUS_H }, 0x0B1219);
    }
    rect_t field = dr_field();
    field.y += off;
    search_bar(field, query, "Search apps and the web", osk_visible());
    int cols_ = dr_cols();
    int content = (n + cols_ - 1) / cols_ * dr_cellh() + (query[0] ? 64 : 0);
    int view = (int)sh - dr_top() - 24;
    dr_max = content > view ? content - view : 0;
    if(dr_scroll > dr_max) dr_scroll = dr_max;
    u32 clip = (u32)dr_top() - 8 + off;
    fb_set_clip(0, clip, sw, clip < sh ? sh - clip : 0);
    for(int k = 0; k < n; k++){
        rect_t c = dr_cell(k);
        c.y += off;
        if((int)c.y + (int)c.h < (int)clip || (int)c.y > (int)sh) continue;
        int a = dr_app(k);
        if(a < 0) continue;
        u32 size = 64;
        u32 ix = c.x + (c.w - size) / 2, iy = c.y + 6;
        app_icon(a, (int)ix, (int)iy, (int)size);
        label_under(c, iy + size + 5, app_name(a));
    }
    if(query[0]){
        rect_t w = web_row();
        w.y += off;
        char line[64] = "Search the web for \"";
        ui_cat(line, query);
        ui_cat(line, "\"");
        ui_rrect(w.x, w.y, w.w, w.h, 20, 0x222D36);
        ui_app_icon(UI_ICO_BROWSER, (int)w.x + 12, (int)w.y + 10, 36);
        ui_text(w.x + 60, w.y + 20, line, C_TEXT, 1);
    }
    fb_clear_clip();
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
    if((int)sh / 4 - 112 >= lock_off) ui_logo((int)sw / 2 - 44, (int)sh / 4 - 112 - lock_off, 88);
    ui_text((sw - tw) / 2 + 2, sh / 4 + 2 - (u32)lock_off, clk, 0, 6);
    ui_text((sw - tw) / 2, sh / 4 - (u32)lock_off, clk, C_TEXT, 6);
    const char *hint = lk_method_hint();
    u32 hw = ui_text_w(hint, 2);
    ui_text((sw - hw) / 2, sh - 120 - (u32)lock_off, hint, C_TEXT, 2);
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

void ph_draw_card(void){
    if(hg_app < 0 || !hg_px) return;
    int x = (int)hg_now.x, y = (int)hg_now.y;
    ui_rrect((u32)(x + 3), (u32)(y + 6), hg_now.w, hg_now.h, 18, C_SHADOW);
    fb_blit_over_scaled(x, y, hg_now.w, hg_now.h, sw, sh - STATUS_H, hg_px + (u32)STATUS_H * sw);
}

void ph_draw_back_hint(void){
    if(!back_x || win_top_app() < 0) return;
    int x = back_x / 2 - 20, ready = back_x > 70;
    ui_disc(x, back_y, 24, ready ? ui_accent() : 0x2A363F);
    u32 ink = ready ? 0x0B0F12 : C_TEXT;
    ui_line(x + 11, back_y - 7, x + 4, back_y, 3, ink);
    ui_line(x + 4, back_y, x + 11, back_y + 7, 3, ink);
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
