/* The GUI main loop: input routing, drawing order and the cursor. */
#include "amdroid/screenshot.h"
#include "amdroid/gui.h"
#include "amdroid/clipboard.h"
#include "amdroid/recorder.h"
#include "amdroid/nlog.h"
#include "amdroid/fb.h"
#include "amdroid/mouse.h"
#include "amdroid/keyboard.h"
#include "amdroid/serial.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include "amdroid/auth.h"
#include "amdroid/net.h"
#include "amdroid/mp3.h"
#include "amdroid/update.h"
#include "amdroid/wifi.h"
#include "amdroid/sched.h"
#include "amdroid/pkg.h"
#include "amdroid/fuss.h"
#include "amdroid/tel.h"
#include "gui_internal.h"
#include "amdroid/amd.h"
#include "amdroid/sysdlg.h"
#include "amdroid/acpi.h"
#include "amdroid/bootguard.h"

static int start_open = 0;
static int rs_app = -1, rs_gx = 0, rs_gy = 0;      /* a window being resized, and the grab offset */
#ifndef PHONE
static int last_title_app = -1;                    /* for double-clicks on a title bar */
static u64 last_title_at = 0;
#endif
static int drag_px = 0, drag_py = 0;               /* where a title-bar drag started */
static u64 start_opened_at = 0;      /* when the Start menu opened, for its slide */
static int hov_item = -1;
static u64 hov_since = 0;            /* when the pointer came onto that taskbar item */
static int g_mx = 0, g_my = 0, g_held = 0;     /* the pointer, for the panels and apps */
static int present_all = 0;          /* show the whole back buffer again after this frame */
int ui_mouse_x(void){ return g_mx; }
int ui_mouse_y(void){ return g_my; }
int ui_mouse_held(void){ return g_held; }
void gui_present_all(void){ present_all = 1; }

static int shot_taking = 0;      /* this frame is for a screenshot: no pointer */
static int touch_mode = 0;       /* the last pointer event came from a tablet, not a mouse */

static void set_start(int open, u64 now){
    if(open && !start_open){ start_opened_at = now; tb_menu_reset(); }
    start_open = open;
    osk_show(open && touch_mode);         /* the Start menu is searchable: a finger needs keys, a mouse user has a keyboard */
}

/* ---- repainting ----
 * Only the parts of the screen that changed are drawn again. Each layer reports what
 * changed (gui_damage); the frame then redraws those rectangles from the wallpaper up and
 * copies just them to the screen. With nothing reported, nothing is drawn at all. */
#define DMG_MAX 12
typedef struct { int x0, y0, x1, y1; } box_t;
static box_t dmg[DMG_MAX];
static int ndmg = 0;
static int scr_w = 0, scr_h = 0;

static long box_area(box_t b){ return (long)(b.x1 - b.x0) * (b.y1 - b.y0); }
static box_t box_union(box_t a, box_t b){
    return (box_t){ a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0,
                    a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1 };
}

void gui_damage(int x, int y, int w, int h){
    box_t b = { x < 0 ? 0 : x, y < 0 ? 0 : y, x + w > scr_w ? scr_w : x + w, y + h > scr_h ? scr_h : y + h };
    if(b.x1 <= b.x0 || b.y1 <= b.y0) return;
    /* boxes that overlap or nearly touch become one, so no pixel is drawn twice for nothing */
    for(int again = 1; again; ){
        again = 0;
        for(int i = 0; i < ndmg; i++){
            box_t u = box_union(dmg[i], b);
            if(box_area(u) <= box_area(dmg[i]) + box_area(b) + 4096){
                b = u;
                dmg[i] = dmg[--ndmg];
                again = 1;
                break;
            }
        }
    }
    if(ndmg == DMG_MAX){                      /* no room left: one box around them all */
        for(int i = 0; i < ndmg; i++) b = box_union(b, dmg[i]);
        ndmg = 0;
    }
    dmg[ndmg++] = b;
}

void gui_damage_all(void){
    ndmg = 0;
    dmg[ndmg++] = (box_t){ 0, 0, scr_w, scr_h };
}

/* ---- how the screen is doing, for the Tasks app: measured over the last full second ---- */
static ui_perf_t perf, perf_run;
static u64 perf_sec = 0, perf_us_sum = 0, perf_px_sum = 0;
static u64 cal_tsc = 0, cal_tick = 0, cyc_per_tick = 0;

void ui_perf(ui_perf_t *out){ *out = perf; }

static void perf_frame(u64 cycles, u64 pixels){
    u32 us = cyc_per_tick ? (u32)(cycles * 10000 / cyc_per_tick) : 0;
    perf_run.redraws++;
    perf_us_sum += us;
    perf_px_sum += pixels;
    if(us > perf_run.max_us) perf_run.max_us = us;
}

static void perf_loop(u64 now){
    u64 tsc = sched_tsc();
    if(!cal_tick){ cal_tick = now; cal_tsc = tsc; }
    else if(now - cal_tick >= 50){               /* how many CPU cycles a timer tick lasts */
        cyc_per_tick = (tsc - cal_tsc) / (now - cal_tick);
        cal_tick = now; cal_tsc = tsc;
    }
    perf_run.loops++;
    if(now / 100 != perf_sec){
        perf_sec = now / 100;
        perf = perf_run;
        perf.avg_us = perf.redraws ? (u32)(perf_us_sum / perf.redraws) : 0;
        perf.screen_tenths = (u32)(perf_px_sum * 1000 / ((u64)scr_w * (u64)scr_h * 100));
#ifdef GUI_PERF_LOG
        console_printf("[perf] loops %u redraws %u avg %u us max %u us screen %u/10\n",
                       perf.loops, perf.redraws, perf.avg_us, perf.max_us, perf.screen_tenths);
#endif
        perf_run = (ui_perf_t){ 0 };
        perf_us_sum = perf_px_sum = 0;
    }
}

/* Starts an app from the taskbar, the Start menu or a key. Terminal leaves the GUI. */
/* Runs an installed .adp app full screen until it exits, then repaints. */
void gui_run_pkg(const char *id){ appwin_launch(id); }   /* in a window of its own (appwin.c) */

static void close_all(void);

/* Restart or shut down: every app closes (Notes saves), the settings and the disk are
 * written, then ACPI turns the machine off or resets it. */
static void gui_power(int restart){
    close_all();
    prefs_flush();
    tel_flush();                      /* contacts, the call log and the call settings */
    u32 sw = fb_width(), sh = fb_height();
    fb_clear_base_clip(); fb_clear_clip();
    ui_fill((rect_t){ 0, 0, sw, sh }, 0x0B0F12);
    const char *msg = restart ? "Restarting..." : "Shutting down...";
    ui_text((sw - ui_text_w(msg, 3)) / 2, sh / 2 - 24, msg, C_TEXT, 3);
    fb_swap();
    timer_sleep(400);
    if(restart) acpi_reboot();
    acpi_poweroff();
    /* still here: no ACPI power off on this machine */
    ui_fill((rect_t){ 0, 0, sw, sh }, 0x0B0F12);
    const char *safe = "It is now safe to turn off your computer.";
    ui_text((sw - ui_text_w(safe, 2)) / 2, sh / 2 - 16, safe, C_TEXT, 2);
    fb_swap();
    for(;;) __asm__ volatile("hlt");
}

extern const app_t app_term;

/* Opens app a (an index into ui_apps) the way the Start menu does: used by
 * other kernel services (e.g. the webview bridge opening the Browser). */
int gui_open_app_index(int a){
    if(a < 0 || a >= UI_MAX_APPS || !ui_apps[a] || !app_dev_visible(a)) return -1;
    win_open_app(a, timer_ticks());
    return 0;
}

static void launch(int a, u64 now, int *next_vt){
    if(a >= PH_PKG){                                   /* an installed app's own icon */
#ifdef PHONE
        const char *id = ph_pkg_id(a);
#else
        const char *id = desk_pkg_id(a);
#endif
        if(id) gui_run_pkg(id);
        start_open = 0;
        return;
    }
    if(a == UI_MAX_APPS){                              /* Terminal: a window, not the VT */
        int t = ui_app_index(&app_term);
        if(t >= 0) win_open_app(t, now);
        start_open = 0;
        return;
    }
    if(a == UI_MAX_APPS + 1){ *next_vt = 3; return; }  /* Sign out: back to the login screen */
    if(a == UI_MAX_APPS + 2 || a == UI_MAX_APPS + 3){ start_open = 0; gui_power(a == UI_MAX_APPS + 2); return; }
    const char *pid = tb_menu_pkg(a);                  /* an installed app from the Start menu? */
    if(pid){ start_open = 0; gui_run_pkg(pid); return; }
    if(!app_dev_visible(a)){ start_open = 0; return; }  /* Fuss Builder outside Developer Mode */
    win_open_app(a, now);
    start_open = 0;
}

/* Leaving for good (sign out): every app closes properly, so Notes saves and the
 * browser's renderer goes away. */
static void close_all(void){
    for(int a = 0; a < UI_MAX_APPS; a++) if(ui_apps[a] && win_is_open(a)) win_close_app(a);
}

static __attribute__((unused)) void run_item(item_t it, u64 now, int *next_vt){
    if(it.kind == IT_START || it.kind == IT_SEARCH){ set_start(!start_open, now); return; }
    if(it.kind == IT_TERM){ launch(UI_MAX_APPS, now, next_vt); return; }
    if(it.kind == IT_CC){ pn_toggle(PN_CC, now); return; }
    int a = it.app;
    if(win_is_open(a) && !win_is_min(a) && win_top_app() == a){ win_minimize(a); return; }
    launch(a, now, next_vt);
}

/* ---- right-click menus ---- */

enum { A_OPEN = 1, A_CLOSE, A_MIN, A_MAX, A_RESTORE, A_SNAP_L, A_SNAP_R,
       A_TERM, A_APP, A_WALL, A_SORT, A_ABOUT_APP,
       A_DND, A_ISL_RESET, A_ISL_SET, A_WID_REMOVE, A_WID_RESET, A_WID_TOGGLE, A_WID_SET, A_DOCK_TOGGLE, A_DOCK_SET,
       A_PIN, A_UNPIN, A_SHOT, A_REC, A_PKG_ASK, A_PKG_REMOVE, A_KEEP, A_FULLSCREEN };

/* Settings, on the page for one of the new features. */
static void open_settings_page(int page, u64 now, int *next_vt){
    int set = -1;
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == UI_ICO_SETTINGS) set = a;
    ui_settings_page(page);
    if(set >= 0){ launch(set, now, next_vt); win_mark_dirty(set); }
}

static int find_app(int icon){
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == icon) return a;
    return -1;
}

/* Start or stop the screen recorder; both answer with a notification. */
void gui_rec_toggle(void){
    char msg[48];
    if(rec_active()){
        ui_notify(-1, "Saving the recording...", "This takes a moment");
        gui_damage_all();
        int ok = rec_stop(msg, sizeof msg) == 0;
        ui_notify(find_app(UI_ICO_FILES), ok ? "Recording saved" : "Recording not saved", msg);
    } else if(rec_start(msg, sizeof msg) == 0){
        ui_notify(-1, "Recording the screen", "Stop it from the quick panel or Alt+R");
    } else ui_notify(-1, "Cannot record", msg);
}

static void add(cm_item_t *m, int *n, const char *label, int action, int sep){
    cm_item_t *it = &m[(*n)++];
    ui_copy(it->label, label, sizeof it->label);
    it->action = action; it->sep = sep; it->enabled = 1; it->danger = 0;
}

/* The context packs what was clicked: an app index, plus 100 for a desktop-background click. */
static int pkg_menu_x, pkg_menu_y;      /* where a package's menu was opened, to ask there */
static void on_right_press(rect_t bar, int n, int sw, int sh, int x, int y, u64 now){
    cm_item_t m[CM_MAX];
    int k = 0;
    start_open = 0;
#ifdef PHONE
    (void)bar; (void)n; (void)sw; (void)sh; (void)now; (void)m; (void)k;
    ph_context(x, y);
    return;
#endif
    int hi = tb_hit(bar, n, x, y);
    if(hi >= 0){
        item_t it[TB_MAX_ITEMS];
        tb_items(it);
        if(it[hi].kind != IT_APP) return;
        int a = it[hi].app;
        add(m, &k, win_is_open(a) ? (win_is_min(a) ? "Show" : "Bring to front") : "Open", A_OPEN, 0);
        if(a < ui_app_count()) add(m, &k, ui_pinned(a) ? "Unpin from taskbar" : "Pin to taskbar", ui_pinned(a) ? A_UNPIN : A_PIN, 1);
        if(win_is_open(a)){ add(m, &k, "Close window", A_CLOSE, 1); m[k - 1].danger = 1; }
        cm_open(x, y, m, k, a, (u32)sw, (u32)sh, now);
        return;
    }
    if(pn_hit(bar, (u32)sw, x, y)) return;
    if(isl_hit(x, y) || tb_notch_hit(x, y)){
        add(m, &k, ui_prefs.dnd ? "Turn off Do Not Disturb" : "Do Not Disturb", A_DND, 0);
        add(m, &k, "Reset island position", A_ISL_RESET, 0);
        add(m, &k, "Island settings", A_ISL_SET, 1);
        cm_open(x, y, m, k, -1, (u32)sw, (u32)sh, now);
        return;
    }
    int dk = dk_hit(x, y);
    if(dk >= 0){
        add(m, &k, win_is_open(dk) ? (win_is_min(dk) ? "Show" : "Bring to front") : "Open", A_OPEN, 0);
        if(win_is_open(dk)){ add(m, &k, "Close window", A_CLOSE, 1); m[k - 1].danger = 1; }
        add(m, &k, "Hide the dock", A_DOCK_TOGGLE, 1);
        add(m, &k, "Dock settings", A_DOCK_SET, 0);
        cm_open(x, y, m, k, dk, (u32)sw, (u32)sh, now);
        return;
    }
    if(dk_over(x, y)){
        add(m, &k, "Hide the dock", A_DOCK_TOGGLE, 0);
        add(m, &k, "Dock settings", A_DOCK_SET, 0);
        cm_open(x, y, m, k, -1, (u32)sw, (u32)sh, now);
        return;
    }
    int a = win_at(x, y);
    if(a >= 0){
        rect_t r = win_rect_of(a);
        if(win_is_fullscreen(a) && win_fs_bar_top(a) < -(int)UI_TITLE_H + 8) return;   /* bar hidden: the app gets the click */
        if(y >= (int)(r.y + UI_TITLE_H)) return;          /* inside an app: apps have no menus yet */
        win_focus(a);
        add(m, &k, "Minimize", A_MIN, 0);
        add(m, &k, win_is_max(a) ? "Restore" : "Maximize", win_is_max(a) ? A_RESTORE : A_MAX, 0);
        add(m, &k, win_is_fullscreen(a) ? "Exit fullscreen" : "Fullscreen", A_FULLSCREEN, 0);
        add(m, &k, "Snap to left half", A_SNAP_L, 1);
        add(m, &k, "Snap to right half", A_SNAP_R, 0);
        add(m, &k, "Close", A_CLOSE, 1);
        m[k - 1].danger = 1;
        cm_open(x, y, m, k, a, (u32)sw, (u32)sh, now);
        return;
    }
    int wd = wid_at(x, y);
    if(wd >= 0){
        desk_select(-1);
        add(m, &k, "Remove this widget", A_WID_REMOVE, 0);
        add(m, &k, "Reset widget places", A_WID_RESET, 0);
        add(m, &k, "Hide all widgets", A_WID_TOGGLE, 1);
        add(m, &k, "Widget settings", A_WID_SET, 0);
        cm_open(x, y, m, k, wd, (u32)sw, (u32)sh, now);
        return;
    }
    int d = desk_hit(x, y);
    if(d >= 0){
        desk_select(d);
        add(m, &k, "Open", A_OPEN, 0);
        if(d >= PH_PKG){
            pkg_menu_x = x; pkg_menu_y = y;
            add(m, &k, "Remove app", A_PKG_ASK, 1);
            m[k - 1].danger = 1;
        } else add(m, &k, ui_pinned(d) ? "Unpin from taskbar" : "Pin to taskbar", ui_pinned(d) ? A_UNPIN : A_PIN, 1);
        cm_open(x, y, m, k, d, (u32)sw, (u32)sh, now);
        return;
    }
    desk_select(-1);
    int files = find_app(UI_ICO_FILES), bro = find_app(UI_ICO_BROWSER), set = find_app(UI_ICO_SETTINGS);
    add(m, &k, "Open Terminal", A_TERM, 0);
    if(files >= 0){ add(m, &k, "Open Files", A_APP, 0); m[k - 1].action = A_APP + 100 * (files + 1); }
    if(bro >= 0){ add(m, &k, "Open Browser", A_APP, 0); m[k - 1].action = A_APP + 100 * (bro + 1); }
    add(m, &k, "Next wallpaper", A_WALL, 1);
    add(m, &k, "Take a screenshot", A_SHOT, 0);
    add(m, &k, rec_active() ? "Stop recording" : "Record the screen", A_REC, 0);
    add(m, &k, ui_prefs.wid_on ? "Hide widgets" : "Show widgets", A_WID_TOGGLE, 0);
    if(set >= 0){ add(m, &k, "Settings", A_APP, 0); m[k - 1].action = A_APP + 100 * (set + 1); }
    add(m, &k, "Sort icons", A_SORT, 1);
    add(m, &k, "About am-droid", A_ABOUT_APP, 0);
    cm_open(x, y, m, k, -1, (u32)sw, (u32)sh, now);
}

static void do_action(int action, int a, u64 now, int *next_vt){
    if(action >= 100){                     /* open an app named in the action */
        launch(action / 100 - 1, now, next_vt);
        return;
    }
    switch(action){
        case A_OPEN:    launch(a, now, next_vt); break;
        case A_CLOSE:   if(win_is_open(a)) win_close_app(a); break;
        case A_MIN:     win_minimize(a); break;
        case A_MAX:     if(!win_is_max(a)) win_toggle_max(a); break;
        case A_RESTORE: if(win_is_max(a)) win_toggle_max(a); break;
        case A_FULLSCREEN: win_toggle_fullscreen(a); break;
        case A_SNAP_L:  win_snap(a, 1); break;
        case A_SNAP_R:  win_snap(a, 2); break;
        case A_TERM:    launch(UI_MAX_APPS, now, next_vt); break;
        case A_WALL:{
            int w = (ui_wall_index() + 1) % ui_wall_count();
            ui_wall_set(w);
            ui_notify(find_app(UI_ICO_SETTINGS), "Wallpaper changed", ui_wall_name(w));
            break;
        }
        case A_SORT:    desk_sort(); break;
        case A_SHOT:    shot_request(30); break;      /* once the menu has gone */
        case A_REC:     gui_rec_toggle(); break;
        case A_ABOUT_APP:{ int ab = find_app(UI_ICO_ABOUT); if(ab >= 0) launch(ab, now, next_vt); break; }
        case A_DND:       ui_prefs.dnd = !ui_prefs.dnd; ui_prefs_changed(); break;
        case A_ISL_RESET: isl_reset_position(); ui_prefs_changed(); break;
        case A_ISL_SET:   open_settings_page(1, now, next_vt); break;
        case A_WID_REMOVE: wid_remove(a); break;
        case A_WID_RESET: wid_reset_positions(); break;
        case A_WID_TOGGLE: ui_prefs.wid_on = !ui_prefs.wid_on; ui_prefs_changed(); break;
        case A_WID_SET:   open_settings_page(3, now, next_vt); break;
        case A_DOCK_TOGGLE: ui_prefs.dock_on = !ui_prefs.dock_on; ui_prefs_changed(); break;
        case A_DOCK_SET:  open_settings_page(2, now, next_vt); break;
        case A_PIN:       ui_pin(a, 1); break;
        case A_PKG_ASK:{                            /* "Remove app" asks once more */
            cm_item_t m[CM_MAX];
            int k = 0;
            add(m, &k, "Keep it", A_KEEP, 0);
            add(m, &k, "Yes, remove it", A_PKG_REMOVE, 1);
            m[k - 1].danger = 1;
            cm_open(pkg_menu_x, pkg_menu_y, m, k, a, (u32)scr_w, (u32)scr_h, now);
            break;
        }
        case A_PKG_REMOVE:{
            const char *id = desk_pkg_id(a);
            if(!id) break;
            char name[PKG_NAME_MAX], kept[PKG_ID_MAX];
            ui_copy(name, desk_pkg_name(a), sizeof name);
            ui_copy(kept, id, sizeof kept);
            appwin_close(kept);
            pkg_remove(kept);
            desk_select(-1);
            ui_notify(-1, "App removed", name);
            break;
        }
        case A_UNPIN:     ui_pin(a, 0); break;
    }
}

/* ---- touch ----
 * A finger is an absolute pointer with one button: a USB tablet, or the VNC screen of a
 * phone. It has no wheel, so a drag that is mostly up and down scrolls the window under
 * it. A tap is held back until the finger comes up, so scrolling a list never also presses
 * whatever the finger started on; a sideways drag still belongs to the app (a slider), and
 * a long press on the desktop opens the same menu as a right-click there. */
#define TOUCH_SLOP   10      /* this much movement and the finger is dragging, not tapping */
#define TOUCH_NOTCH  48      /* pixels of finger travel that make one wheel step */
#define TOUCH_LONG   50      /* ticks (10 ms each) held still before it is a long press */

static int t_active = 0;         /* a finger is down */
static int t_app = -1;           /* the window it went down in, or -1 for the desktop */
static int t_x0 = 0, t_y0 = 0;   /* where it went down */
static int t_last_y = 0;         /* where it was last, for the scroll */
static int t_scrolled = 0;       /* it became a scroll: no click when the finger comes up */
static int t_axis = 0;           /* 2: a sideways drag, the app has it */
static int t_long = 0;           /* the long press already opened its menu */
static int t_acc = 0;            /* pixels of scroll not yet turned into wheel steps */
static u64 t_down_at = 0;        /* when it went down, for the long press */

/* ---- how fast the finger is moving ----
 * The last few places it was, so a gesture can tell a flick from a slow drag. */
#define VN 16
static struct { int x, y; u64 t; } vs[VN];
static int vhead = 0, vcount = 0;

static void vel_track(int x, int y, int held, u64 now){
    static int was = 0;
    if(held && !was) vcount = 0;
    was = held;
    if(!held) return;
    int last = (vhead + VN - 1) % VN;
    if(vcount && vs[last].x == x && vs[last].y == y) return;
    vs[vhead].x = x; vs[vhead].y = y; vs[vhead].t = now;
    vhead = (vhead + 1) % VN;
    if(vcount < VN) vcount++;
}
u32 gui_still_ticks(void){                     /* how long the finger has not moved */
    return vcount ? (u32)(timer_ticks() - vs[(vhead + VN - 1) % VN].t) : 0;
}
void gui_velocity(int *vx, int *vy){           /* pixels per tenth of a second; 0 once it rests */
    *vx = *vy = 0;
    if(vcount < 2 || gui_still_ticks() > 6) return;
    int last = (vhead + VN - 1) % VN, k = last;
    for(int i = 1; i < vcount; i++){
        int p = (vhead + VN - 1 - i) % VN;
        if(vs[last].t - vs[p].t > 8) break;
        k = p;
    }
    int dt = (int)(vs[last].t - vs[k].t);
    if(dt < 2) dt = 2;
    *vx = (vs[last].x - vs[k].x) * 10 / dt;
    *vy = (vs[last].y - vs[k].y) * 10 / dt;
}

/* ---- the glide after a flick ---- */
static int fl_app = -1, fl_x, fl_y, fl_v, fl_acc;      /* fl_v: finger speed, 1/64 px a tick */
static u64 fl_at;

static void fling_start(int a, int x, int y){
    int vx, vy;
    gui_velocity(&vx, &vy);
    if(vy > -25 && vy < 25) return;
    if(vy > 300) vy = 300;
    if(vy < -300) vy = -300;
    fl_app = a; fl_x = x; fl_y = y; fl_v = vy * 64 / 10; fl_acc = 0; fl_at = timer_ticks();
}
static void fling_tick(u64 now){
    if(fl_app < 0) return;
    const app_t *app = ui_apps[fl_app];
    if(!app || !app->scroll_px || !win_is_open(fl_app) || win_top_app() != fl_app){ fl_app = -1; return; }
    int steps = (int)(now - fl_at), move = 0;
    if(steps > 6) steps = 6;
    fl_at = now;
    for(int k = 0; k < steps; k++){
        fl_acc += fl_v;
        move += fl_acc / 64;
        fl_acc %= 64;
        fl_v = fl_v * 244 / 256;
    }
    if(move){
        ui_app_enter(fl_app);
        app->scroll_px(win_body(fl_app), fl_x, fl_y, -move);
        ui_app_leave();
        win_mark_dirty(fl_app);
    }
    if(fl_v > -64 && fl_v < 64) fl_app = -1;
}

/* The shell took the gesture over: the app under the finger gets nothing more of it. */
void gui_touch_cancel(void){ t_active = 0; t_app = -1; fl_app = -1; }

/* A tap: the app gets the press it has been waiting for. */
static void touch_click(void){
    int a = t_app;
    t_app = -1;
    if(a < 0 || a >= UI_MAX_APPS || !ui_apps[a] || !ui_apps[a]->click || !win_is_open(a)) return;
    ui_app_enter(a);
    ui_apps[a]->click(win_body(a), t_x0, t_y0);
    ui_app_leave();
    win_mark_dirty(a);
}

/* The finger moved. Once it is clearly a drag, up-and-down scrolls, sideways is the app's. */
static void touch_move(int x, int y){
    if(t_app < 0){                                   /* the desktop: only the long press matters */
        int dx = x - t_x0, dy = y - t_y0;
        if((dx < 0 ? -dx : dx) > TOUCH_SLOP || (dy < 0 ? -dy : dy) > TOUCH_SLOP) t_axis = 2;
        return;
    }
    const app_t *app = ui_apps[t_app];
    int can_scroll = win_is_open(t_app) && app && (app->scroll || app->scroll_px);
#ifdef PHONE
    /* up from the bottom edge is the shell's "home" gesture: the app neither scrolls nor clicks */
    if(!t_scrolled && t_y0 >= (int)fb_height() - 50 && t_y0 - y > 8){ t_active = 0; t_app = -1; return; }
#endif
    if(t_scrolled){
        int dy = y - t_last_y;
        t_last_y = y;
        if(!dy || !can_scroll) return;
        if(app->scroll_px){
            /* pixels, the way the app itself would move them */
            ui_app_enter(t_app);
            app->scroll_px(win_body(t_app), x, y, -dy);
            ui_app_leave();
        } else {
            t_acc -= dy;
            int dz = 0;
            while(t_acc >= TOUCH_NOTCH){ t_acc -= TOUCH_NOTCH; dz++; }
            while(t_acc <= -TOUCH_NOTCH){ t_acc += TOUCH_NOTCH; dz--; }
            if(dz){
                ui_app_enter(t_app);
                app->scroll(win_body(t_app), x, y, dz);
                ui_app_leave();
            }
        }
        win_mark_dirty(t_app);
        return;
    }
    int dx = x - t_x0, dy = y - t_y0;
    int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    if(ax <= TOUCH_SLOP && ay <= TOUCH_SLOP) return;
    if(ay >= ax && can_scroll){ t_scrolled = 1; t_last_y = y; t_acc = 0; }
    else { t_axis = 2; touch_click(); }              /* a slider or a drag in the app */
}

/* Every turn: the long press, and the finger coming up. */
static void touch_frame(int mx, int my, int held, rect_t bar, int n, int sw, int sh, u64 now){
    if(!t_active) return;
    if(!(held & 1)){                                 /* the finger came up */
        if(!t_scrolled && !t_long) touch_click();    /* a tap */
        else if(t_scrolled && t_app >= 0 && ui_apps[t_app] && ui_apps[t_app]->scroll_px) fling_start(t_app, mx, my);
        t_active = 0; t_app = -1;
        return;
    }
    /* a long press means something on the desktop only; held on an app it is still a tap */
    if(t_app < 0 && !t_axis && !t_long && now - t_down_at >= TOUCH_LONG){
        t_long = 1;
        on_right_press(bar, n, sw, sh, t_x0, t_y0, now);
        return;
    }
    if(!t_long) touch_move(mx, my);
}

#ifdef PHONE
/* The finger that is down belongs to the notification island or its pop-up, so the
 * shell underneath must not read it as a tap on an icon or a swipe. */
static int overlay_grab = 0;
#endif

#ifndef PHONE
/* A click (not a drag) on the one-piece bar: an icon, the clock, or the island itself. */
static void notch_click(rect_t bar, int n, int x, int y, u64 now, int *next_vt){
    item_t it[TB_MAX_ITEMS];
    tb_items(it);
    int hi = tb_hit(bar, n, x, y);
    if(hi >= 0){
        if(it[hi].kind != IT_START && it[hi].kind != IT_SEARCH) start_open = 0;
        run_item(it[hi], now, next_vt);
        return;
    }
    start_open = 0;
    if(tb_face_hit(x, y)){                           /* the live ball acts on what it shows */
        int a = face_click();
        if(a >= 0) launch(a, now, next_vt);
        else if(a == FACE_CARD) isl_toggle_open();
        return;
    }
    if(tb_clock_hit(bar, x, y)) pn_toggle(PN_NC, now);
    else isl_toggle_open();
}
#endif

/* A mouse press at (x, y). */
static void on_press(rect_t bar, int n, int sw, int x, int y, u64 now, int *next_vt){
    if(osk_press(x, y)) return;                       /* the keyboard covers everything else */
#ifdef PHONE
    if(!ph_locked() && !phone_call_wants_screen()){
        if(pn_which()){                              /* a tap outside the island only closes it */
            overlay_grab = 1;
            if(pn_hit(bar, (u32)sw, x, y)) pn_press(bar, (u32)sw, x, y, now);
            else pn_close();
            return;
        }
        if(isl_hit(x, y)){ overlay_grab = 1; isl_press(x, y); return; }
    }
#endif
    /* An open panel owns its press before the phone shell does. */
    if(pn_which()){
        if(pn_hit(bar, (u32)sw, x, y)){
            int a = pn_press(bar, (u32)sw, x, y, now);
            if(a >= 0) launch(a, now, next_vt);
            return;
        }
        pn_close_outside(now);                       /* a click elsewhere closes it */
#ifndef PHONE
        if(tb_hit(bar, n, x, y) < 0 && !tb_clock_hit(bar, x, y) && !isl_hit(x, y) && !tb_notch_hit(x, y)) return;
#endif
    }
#ifdef PHONE
    if(phone_call_wants_screen()){                  /* the call screen owns every press */
        phone_call_click((rect_t){ 0, PHONE_STATUS_H, (u32)sw, (u32)fb_height() - PHONE_STATUS_H }, x, y);
        gui_damage_all();
        return;
    }
    if(ph_recents_active()) return;                 /* the overview decides on release, not on press */
    if(ph_press(x, y, now, win_top_app())) return;    /* shell: back, status, empty home */
#endif
    if(cm_is_open()){
        int action, ctx;
        if(cm_click(x, y, &action, &ctx)) do_action(action, ctx, now, next_vt);
        return;                                    /* a click outside only closes the menu */
    }
#ifdef PHONE
    (void)n;
#else                                                 /* the phone draws no taskbar or dock */
  if(!win_is_fullscreen(win_top_app())){
    /* A maximized+merged window's title buttons lie in the island strip and
     * are drawn on top of it (win_draw_max_buttons): take their clicks first,
     * or the island gate below would swallow them. */
    if(win_top_app() >= 0 && win_is_max(win_top_app())){
        int a = win_top_app();
        if(ui_contains(win_close_button(a), x, y)){ win_close_app(a); return; }
        if(ui_contains(win_max_button(a), x, y)){ win_toggle_max(a); return; }
        if(ui_contains(win_min_button(a), x, y)){ win_minimize(a); return; }
    }
    if(isl_hit(x, y)){
        isl_press(x, y);                             /* a click or a drag: decided when the button comes up */
        return;
    }
    if(tb_notch_hit(x, y)){ isl_press_bar(x, y); return; }   /* the same for the one-piece bar */

    if(start_open){
        rect_t m = tb_menu(bar, (u32)sw);
        if(ui_contains(m, x, y)){
            int a = tb_menu_hit(m, x, y);
            if(a >= 0) launch(a, now, next_vt);
            return;
        }
        start_open = 0;
        if(tb_hit(bar, n, x, y) < 0 && !tb_clock_hit(bar, x, y)) return;
    }

    int hi = tb_hit(bar, n, x, y);
    if(hi >= 0){
        item_t it[TB_MAX_ITEMS];
        tb_items(it);
        run_item(it[hi], now, next_vt);
        return;
    }
    if(tb_clock_hit(bar, x, y)){ pn_toggle(PN_NC, now); return; }

    int dk = dk_hit(x, y);
    if(dk >= 0){
        if(win_is_open(dk) && !win_is_min(dk) && win_top_app() == dk) win_minimize(dk);
        else launch(dk, now, next_vt);
        return;
    }
    if(dk_over(x, y)) return;                        /* the dock's own surface */
  }
#endif

    int a = win_at(x, y);
    if(a < 0){
        int wd = wid_at(x, y);
        if(wd >= 0){ desk_select(-1); wid_press(wd, x, y); return; }
        /* the desktop: icons */
        int open = desk_press(x, y, now);
        if(open >= 0) launch(open, now, next_vt);
        else if(touch_mode){                         /* a long press here opens the desktop menu */
            t_active = 1; t_app = -1; t_x0 = x; t_y0 = y; t_last_y = y;
            t_scrolled = 0; t_axis = 0; t_long = 0; t_acc = 0; t_down_at = now;
        }
        return;
    }
    desk_select(-1);
#ifdef PHONE
    /* A phone window has no chrome: no close, maximize or minimize button, no resize
     * corner and no title bar to drag. Leaving those hit tests in place stole the top of
     * every app (and the top right corner closed it), which is wrong on a phone and
     * plainly wrong for an app that draws its own bar there. The shell's gestures do
     * this job instead. */
    win_focus(a);
#else
    rect_t r = win_rect_of(a);
    if(ui_contains(win_close_button(a), x, y)){ win_close_app(a); return; }
    if(ui_contains(win_max_button(a), x, y)){ win_focus(a); if(win_is_fullscreen(a)) win_toggle_fullscreen(a); else win_toggle_max(a); return; }
    if(ui_contains(win_min_button(a), x, y)){ win_minimize(a); return; }
    win_focus(a);
    if(!win_is_fullscreen(a) && ui_contains(win_grip(a), x, y)){          /* resize corner */
        rs_app = a;
        rs_gx = (int)(r.x + r.w) - x;
        rs_gy = (int)(r.y + r.h) - y;
        return;
    }
    if(win_is_fullscreen(a)){
        int bt = win_fs_bar_top(a);
        if(y >= bt && y < bt + UI_TITLE_H){      /* the revealed bar: buttons above already took their clicks */
            if(a == last_title_app && now - last_title_at < 40){
                win_toggle_fullscreen(a);
                last_title_app = -1;
                return;
            }
            last_title_app = a;
            last_title_at = now;
            return;                              /* swallowed: no dragging a fullscreen window */
        }
        /* bar hidden: the top of the screen belongs to the app */
    } else if(y < (int)(r.y + UI_TITLE_H)){             /* title bar: drag, or double-click to maximize */
        if(a == last_title_app && now - last_title_at < 40){
            win_toggle_max(a);
            last_title_app = -1;
            return;
        }
        last_title_app = a;
        last_title_at = now;
        drag_px = x; drag_py = y;
        win_drag_app = a;
        win_drag_dx = x - (int)r.x;
        win_drag_dy = y - (int)r.y;
        return;
    }
#endif
    const app_t *app = ui_apps[a];
    if(app->click){
#ifdef PHONE
        int finger = 1;                              /* on the phone a mouse drag is a finger drag */
#else
        /* A laptop touchpad has no wheel and no second finger to scroll with, so holding the button and dragging up or down
         * scrolls a window that can scroll, the way a finger does (a mostly sideways drag stays the app's: sliders). */
        int finger = 1;
#endif
        int caught = fl_app == a;                    /* touching a gliding list stops it, nothing is clicked */
        fl_app = -1;
        if(finger && (app->scroll || app->scroll_px)){
            /* a finger: wait to see whether this is a tap or the start of a drag */
            t_active = 1; t_app = a; t_x0 = x; t_y0 = y; t_last_y = y;
            t_scrolled = caught; t_axis = 0; t_long = 0; t_acc = 0; t_down_at = now;
            win_mark_dirty(a);
            return;
        }
        ui_app_enter(a); app->click(win_body(a), x, y); ui_app_leave();
    }
    win_mark_dirty(a);
}

/* The pointer is drawn unless the top window captured it (a game that called
 * cursor_hide): the pointer still works for that app, it is just not shown. */
static int cursor_shown(int mx, int my){
    int top = win_top_app();
    if(top >= 0 && appwin_hide_cursor(top) &&
       ui_contains(win_rect_of(top), mx, my)) return 0;
    return 1;
}

/* Draws the desktop, back to front, inside one damaged box (the clip is set to it). */
static void compose(box_t box, u64 now, const item_t *it, int n, rect_t bar, int hover, int hov_amt, int mx, int my, u32 sw){
    /* a window that covers the whole box hides the wallpaper, the icons and the windows under it */
    int from = win_cover(box.x0, box.y0, box.x1, box.y1, now);
#ifdef PHONE
    if(phone_call_wants_screen()){
        /* A call has to be answerable whatever was on the screen, including the lock
         * screen, so the shell draws the call itself. Only the call's own controls are
         * reachable while it is up: the phone stays locked underneath. */
        phone_call_draw((rect_t){ 0, PHONE_STATUS_H, sw, (u32)fb_height() - PHONE_STATUS_H });
        ph_draw_status();
    } else if(ph_locked()){
        ph_draw_lock();                              /* the lock screen: wallpaper, big clock, swipe-up hint */
    } else if(bd_panel()){
        /* blurred where the panel is, dimming more under it the further it comes; pn_draw goes
         * on top and nothing else is drawn */
        int at = pn_depth(), all = (int)fb_height();
        bd_draw(0, at, 256);
        bd_draw(at, all, at * 256 / all);
    } else if(ph_drawer_full()){
        ph_draw_drawer();                            /* every app, A to Z */
        ph_draw_status();
    } else if(ph_recents_active()){
        /* the app overview fills the whole screen with its glass sheet and cached previews, so the
         * wallpaper, the home icons and every open app window underneath are hidden: don't redraw
         * them each animation frame (redrawing live apps under the overview is what made it lag). */
        ph_draw_recents();
        ph_draw_status();
    } else if(ph_card_active()){
        if(bd_ready()) bd_draw(0, (int)fb_height(), ph_card_strength());   /* the home screen behind it */
        else{
            wall_draw();
            ph_draw_home(-1);
            ph_draw_status();
            ph_draw_dock();
        }
        ph_draw_card();
    } else if(ph_covers()){
        ph_draw_drawer();                            /* the folder, or the app list on its way up */
        ph_draw_status();
    } else {
        if(from < 0){
            wall_draw();
            ph_draw_home(-1);
        }
        win_draw_all(now, from < 0 ? 0 : from);
        ph_draw_status();
        if(win_top_app() >= 0) ph_draw_app_bar(win_top_app());
        else{
            ph_draw_dock();
            ph_draw_drawer();                        /* the folder, or the app list on its way up */
        }
        ph_draw_back_hint();
    }
    if(!ph_locked() && !phone_call_wants_screen()){
        if(!ph_recents_active()) ph_draw_menu();     /* a held icon's menu */
        pn_draw(bar, sw, now);                       /* the notification island */
        if(!pn_which()) isl_draw(now);               /* a notification popping up */
    }
    cm_draw(mx, my, now);
    osk_draw();
    amd_ui_draw();                                   /* "Allow debugging?" goes over everything */
    sysdlg_draw();                                   /* and a system dialog over that */
    if(!shot_taking && cursor_shown(mx, my)) ui_cursor(mx, my);
    (void)it; (void)n; (void)hover; (void)hov_amt; (void)mx; (void)my;
#else
    if(bd_desk_ready()){
        bd_desk_draw(now);                           /* behind a menu: blurred and still */
    } else {
        if(from < 0){
            wall_draw();
            desk_draw();
            wid_draw();
        }
        win_draw_all(now, from < 0 ? 0 : from);
        dk_draw();
    }
    isl_draw_hint();
    if(!win_is_fullscreen(win_top_app())){
        if(lay_edge() != EDGE_NONE){                     /* the island is the bar; its cards go over it */
            tb_draw(it, n, bar, hover, hov_amt, win_top_app(), start_open);
            isl_draw(now);
        } else isl_draw(now);
        if(lay_edge() == EDGE_NONE) tb_draw(it, n, bar, hover, hov_amt, win_top_app(), start_open);
        win_draw_max_buttons(now);                       /* maximized+merged: its _/max/x sit on top of the strip */
    }
    if(start_open && !win_is_fullscreen(win_top_app())) tb_menu_draw(bar, sw, tb_menu_slide(now, start_opened_at), mx, my);
    pn_draw(bar, sw, now);
    cm_draw(mx, my, now);
    osk_draw();
    amd_ui_draw();                                   /* "Allow debugging?" goes over everything */
    sysdlg_draw();                                   /* and a system dialog over that */
    if(!shot_taking && cursor_shown(mx, my)) ui_cursor(mx, my);
#endif
}

/* A key press: the Start menu's search, then the focused app, then the desktop's own keys. */
/* Copy, cut or paste in app 'top'; 1 when the app took it (else the key goes on to the app as usual) */
static int clip_key(int top, int c){
    static char buf[CLIP_MAX + 1];
    int r = 0;
    ui_app_enter(top);
    if(c == 22){
        int can = ui_apps[top]->clip(CLIP_CAN_PASTE, 0, 0);
        const char *t = clip_get(0);
        if(can && t[0]){
            r = 1;
            for(u32 i = 0; t[i]; i++){
                int ch = (u8)t[i];
                if(ch == '\n' && can < 2) ch = ' ';
                ui_apps[top]->key(ch);
            }
        }
    } else {
        buf[0] = 0;
        int n = ui_apps[top]->clip(c == 3 ? CLIP_COPY : CLIP_CUT, buf, sizeof buf);
        if(n > 0){ buf[n < CLIP_MAX ? n : CLIP_MAX] = 0; clip_set(buf, (u32)n); r = 1; }
    }
    ui_app_leave();
    if(r){ win_mark_dirty(top); ui_redraw(); }
    return r;
}

static void on_key(int c, u64 now, int *next_vt){
    int top = win_top_app();
    if(c == 27 && osk_visible()){ osk_show(0); return; }   /* Esc closes the touch keyboard */
#ifdef PHONE
    /* the search field comes first: its letters have no app to go to */
    if(!ph_locked() && !pn_which() && !(c >= KEY_DICTATE && c <= KEY_RECORD)){      /* the system keys (dictate, voice, screenshot, record) are not for the search field */
        int r = ph_drawer_key(c);
        if(r >= 100){ launch(r - 100, now, next_vt); return; }
        if(r == 0) return;
    }
#endif
    if(c >= 32 && c < 127 && osk_visible()){
        /* a character typed on the on-screen keyboard: no global shortcuts for it */
        if(top >= 0 && ui_apps[top]->key){
            ui_app_enter(top); ui_apps[top]->key(c); ui_app_leave();
            win_mark_dirty(top);
        }
        return;
    }
    if(c == KEY_SCREENSHOT){ shot_request(0); return; }
    if(c == KEY_RECORD){ gui_rec_toggle(); return; }
    if(c == 27 && cm_is_open()){ cm_close(); return; }
    if(pn_key(c)) return;
    if(start_open){
        int r = tb_menu_key(c);
        if(r >= 0){ launch(r, now, next_vt); return; }
        if(r == TB_KEY_CLOSE){ start_open = 0; return; }
        if(r == TB_KEY_USED) return;
    }
    /* Ctrl+C / Ctrl+X / Ctrl+V (and the on-screen keyboard's Copy, Cut, Paste) */
    if((c == 3 || c == 24 || c == 22) && top >= 0 && ui_apps[top]->clip && clip_key(top, c)) return;
    /* the focused app gets the key first, so typing in Notes or Calculator
     * never triggers a shortcut */
    if(top >= 0 && ui_apps[top]->key){
        ui_app_enter(top);
        int used = ui_apps[top]->key(c);
        ui_app_leave();
        win_mark_dirty(top);
        if(used) return;
    }
    if(c == 27 && top >= 0) win_close_app(top);
    else if((c == 'q' || c == 'Q') && top < 0) *next_vt = 2;      /* with no window open: to the text shell */
    else if(c == '\t') win_cycle_focus();
    else if(c >= '1' && c <= '9' && c - '1' < ui_app_count()) launch(c - '1', now, next_vt);
    else if(c == '0') launch(UI_MAX_APPS, now, next_vt);            /* Terminal */
}

int gui_run(void){
    if(!fb_ready()){
        console_puts("No framebuffer available; GUI requires GRUB framebuffer.\n");
        return 2;
    }
    mouse_init();
    t_active = 0; t_app = -1;                 /* gestures do not survive a sign-out */

    u32 sw = fb_width(), sh = fb_height();
    scr_w = (int)sw; scr_h = (int)sh;
    prefs_load();
    wall_init(sw, sh);
    osk_init(sw, sh);
#ifdef PHONE
    ph_init(sw, sh);
#endif
#ifndef PHONE
    lay_init(sw, sh);
#endif
    win_init(sw, sh);
    desk_init(sw, sh);
    wid_init(sw, sh);
    dk_init(sw, sh);
    gui_damage_all();

    /* first notifications: who signed in, and the network */
    static int greeted_uid = -2;
    if(greeted_uid != auth_uid()){
        greeted_uid = auth_uid();
        char body[64] = "Signed in as ";
        ui_cat(body, auth_name()[0] ? auth_name() : "nobody");
        ui_notify(-1, "Welcome to am-droid", body);
        if(net_up()){
            u32 ip = 0, gw = 0; u8 mac[6];
            net_info(&ip, &gw, mac);
            char a[24], b2[64] = "Address ";
            ui_ip(a, ip);
            ui_cat(b2, a);
            ui_notify(find_app(UI_ICO_NET), "Network connected", b2);
        }
        /* something the boot guard left out (a driver that crashed or hung): say so, once */
        if(bg_notice()[0]) ui_notify(find_app(UI_ICO_SETTINGS), "Some hardware was left out", bg_notice());
    }

    int mx = (int)sw / 2, my = (int)sh / 2;
    int held = 0, next_vt = 0;
    int apps = UI_MAX_APPS;                   /* every slot, the app windows too (NULLs skipped) */
    int cur_x = -1, cur_y = -1;              /* where the pointer was last drawn */
    int move_app = -1, move_x = -1, move_y = -1;

    while(!next_vt){
        u64 now = timer_ticks();
        if(acpi_power_button()) gui_power(0);     /* the power button: a clean shutdown */
        item_t it[TB_MAX_ITEMS];
        int n = tb_items(it);
#ifndef PHONE
        lay_tick(now);
        tb_hold(start_open || pn_which() || cm_is_open());
        face_tick(now);
        tb_update(n, sw, sh);
#endif
        rect_t bar = tb_bar(n, sw, sh);

#ifdef PHONE
        static int tap_lift = 0;
        if(tap_lift){ held &= ~1; tap_lift = 0; }
#endif
        mouse_event_t ev;
        if(mouse_poll(&ev)){
            /* a tablet (or a VNC touch) reports where the pointer is; a mouse reports movement */
            if(ev.abs) touch_mode = 1;
            else if(ev.dx || ev.dy || ev.wheel || ev.btns || ev.pressed) touch_mode = 0;
            if(ev.abs){
                /* a tablet (or a VNC touch) says where the pointer is, so it
                   lands on the touch instead of accumulating movement */
                mx = (int)((long)ev.ax * (long)(sw - 1) / 32767);
                my = (int)((long)ev.ay * (long)(sh - 1) / 32767);
            } else {
                mx = mx + ev.dx < 0 ? 0 : (mx + ev.dx >= (int)sw ? (int)sw - 1 : mx + ev.dx);
                my = my + ev.dy < 0 ? 0 : (my + ev.dy >= (int)sh ? (int)sh - 1 : my + ev.dy);
            }
            if(amd_ui_active()){                    /* the debug bridge is asking: only it gets the touch */
                if(ev.pressed & 1) amd_ui_click(mx, my);
                ev.pressed = 0; ev.btns = 0; ev.wheel = 0;
            }
            if(sysdlg_active()){                    /* a system dialog is asking: only it gets the touch */
                if(ev.pressed & 1) sysdlg_click(mx, my);
                ev.pressed = 0; ev.btns = 0; ev.wheel = 0;
            }
            if(ev.pressed & 1) on_press(bar, n, (int)sw, mx, my, now, &next_vt);
            if(ev.pressed & 2) on_right_press(bar, n, (int)sw, (int)sh, mx, my, now);
            held = ev.btns;
#ifdef PHONE
            /* A tap that began and ended during one slow frame: the shell decides on release, so
             * give it a frame with the finger down, or the tap is lost. Not for a quick drag. */
            if((ev.pressed & 1) && !(held & 1) && ev.drag <= TOUCH_SLOP){ held |= 1; tap_lift = 1; }
#endif
            g_mx = mx; g_my = my; g_held = held;
            if(ev.wheel && pn_which() && pn_hit(bar, sw, mx, my)){
                pn_scroll(ev.wheel);
            } else if(ev.wheel && !cm_is_open() && !start_open){
                int a = win_at(mx, my);
                if(a >= 0 && ui_apps[a]->scroll){
                    ui_app_enter(a);
                    ui_apps[a]->scroll(win_body(a), mx, my, ev.wheel);
                    ui_app_leave();
                    win_mark_dirty(a);
                }
            }
        }
        g_mx = mx; g_my = my; g_held = held;
        vel_track(mx, my, held & 1, now);
        touch_frame(mx, my, held, bar, n, (int)sw, (int)sh, now);
        fling_tick(now);
#ifdef PHONE
        {
            int in_bar = win_top_app() >= 0 && my >= PHONE_STATUS_H && my < PHONE_STATUS_H + PHONE_BAR_H;
            /* A swipe that starts in the padding under the keyboard's last row (no key there)
             * still belongs to the shell, so "swipe up for home" works while typing. */
            static int nav_grab = 0, was_down = 0;
            if((held & 1) && !was_down) nav_grab = osk_visible() && my >= (int)sh - 12;
            was_down = held & 1;
            if(pn_which() && (ph_locked() || phone_call_wants_screen())) pn_close();
            int act = (overlay_grab || phone_call_wants_screen() || (osk_visible() && !in_bar && !nav_grab && !(ph_drawer_active() && !osk_contains(mx, my))))
                      ? 0 : ph_update(mx, my, held & 1, now, win_top_app());
            if(!(held & 1)) overlay_grab = 0;
            if(nav_grab && (ph_recents_active() || ph_drawer_active())) osk_show(0);
            if(act == 1 || act == 7){                /* home; 7: the shell has already animated it */
                int anim = ui_anim_on;
                if(act == 7){ ui_anim_on = 0; gui_touch_cancel(); }
                osk_show(0);
                for(int a = 0; a < UI_MAX_APPS; a++) if(ui_apps[a] && win_is_open(a)) win_minimize(a);
                ui_anim_on = anim;
            }
            else if(act == 6){                       /* the panel is being pulled down: it follows from here */
                osk_show(0); gui_touch_cancel(); overlay_grab = 1;
                pn_grab(ph_grab_y(), now);
            }
            else if(act == 2){ osk_show(0); pn_toggle(PN_NC, now); }
            else if(act == 3){                       /* back: up a level inside the app, else it goes to the background */
                osk_show(0);
                int top = win_top_app(), used = 0;
                if(top >= 0 && ui_apps[top]->back){
                    ui_app_enter(top); used = ui_apps[top]->back(); ui_app_leave();
                }
                if(used) win_mark_dirty(top);
                else if(top >= 0){                    /* recents is what closes it */
                    int anim = ui_anim_on, card = ph_close_card(top);
                    if(card){ ui_anim_on = 0; gui_touch_cancel(); }
                    win_minimize(top);
                    ui_anim_on = anim;
                }
            }
            else if(act == 5){ osk_show(!osk_visible()); }
            else if((act >= 100 && act < 100 + UI_MAX_APPS) || (act >= 100 + PH_PKG && act < 100 + PH_PKG + PKG_MAX_APPS))
                launch(act - 100, now, &next_vt);
        }
        if(next_vt) break;
#endif
        osk_update(mx, my, touch_mode);
        osk_tick(now);
        nlog_tick();
        if(!(held & 1)) osk_release();
        {
            int a = isl_drag(mx, my, held & 1);          /* a click on the island ends here */
            if(a >= 0) launch(a, now, &next_vt);
#ifndef PHONE
            if(a == ISL_BAR_CLICK) notch_click(bar, n, mx, my, now, &next_vt);
#endif
        }
        wid_update(mx, my, held);
        {
            int pn_app = pn_update(bar, sw, mx, my, held);
            if(pn_app >= 0) launch(pn_app, now, &next_vt);
        }
        desk_update(mx, my, held & 1);
        for(int a = 0; a < apps; a++)
            if(ui_apps[a] && win_is_open(a) && ui_apps[a]->tick){ ui_app_enter(a); ui_apps[a]->tick(); ui_app_leave(); }
        mp3_pump();                                  /* the shared MP3 stream (Music, trailers, Fuss) */
        update_tick();                               /* the daily automatic update check, when due */
        if(rs_app >= 0){
            if(held & 1){
                rect_t r = win_rect_of(rs_app);
                win_set_size(rs_app, mx + rs_gx - (int)r.x, my + rs_gy - (int)r.y);
            } else rs_app = -1;
        }
        if(win_drag_app >= 0){
            if(held & 1){
                /* a maximized or snapped window keeps its place until it is really moved */
                if(win_is_max(win_drag_app)){
                    int moved = (mx > drag_px ? mx - drag_px : drag_px - mx) + (my > drag_py ? my - drag_py : drag_py - my);
                    if(moved > 8) win_drag_dx = win_unsnap_for_drag(win_drag_app, mx);
                }
                /* the screen edges: left and right halves, and the top to maximize */
                win_snap_zone = mx <= 2 ? 1 : (mx >= (int)sw - 3 ? 2 : (my <= 2 ? 3 : 0));
                rect_t r = win_rect_of(win_drag_app);
                int nx = mx - win_drag_dx, ny = my - win_drag_dy;
                if(nx < 0) nx = 0;
                if(nx > (int)sw - (int)r.w) nx = (int)sw - (int)r.w;
                if(ny < 0) ny = 0;            /* windows may go up to the top edge (under the island) */
                if(ny > (int)sh - 100) ny = (int)sh - 100;
                if(!win_is_max(win_drag_app)) win_move(win_drag_app, nx, ny);
            } else {
                if(win_snap_zone) win_snap(win_drag_app, win_snap_zone);
                win_snap_zone = 0;
                win_drag_app = -1;
            }
        }

        /* what the pointer is over, topmost first: a menu, the island, the taskbar, a window, the desktop */
        int over_menu = cm_inside(mx, my) || (start_open && ui_contains(tb_menu(bar, sw), mx, my)) || pn_hit(bar, sw, mx, my);
        int fs_top = win_is_fullscreen(win_top_app());
        int hover = (over_menu || fs_top) ? -1 : tb_hit(bar, n, mx, my);
        int over_top = over_menu || hover >= 0 || (!fs_top && (isl_hit(mx, my) || tb_notch_hit(mx, my) || dk_over(mx, my)));
        int over_win = over_top ? -1 : win_at(mx, my);
        win_set_pointer(over_top ? -1 : mx, over_top ? -1 : my);
        desk_set_hover(over_top || start_open || pn_which() || over_win >= 0 || wid_at(mx, my) >= 0 || wid_dragging() ? -1 : desk_hit(mx, my));
        dk_update(mx, my, fs_top || over_menu || start_open || pn_which() || isl_hit(mx, my) || tb_notch_hit(mx, my), now);
        {
            /* the focused app follows the pointer while it is over its window */
            int tp = win_top_app();
            int px = over_win == tp ? mx : -1, py = over_win == tp ? my : -1;
            if(tp >= 0 && ui_apps[tp]->move && (tp != move_app || px != move_x || py != move_y)){
                ui_app_enter(tp); ui_apps[tp]->move(win_body(tp), px, py); ui_app_leave();
            }
            move_app = tp; move_x = px; move_y = py;
        }
        if(hover != hov_item){ hov_item = hover; hov_since = now; }
        int hov_amt = !ui_anim_on || now - hov_since >= 10 ? 255 : (int)((now - hov_since) * 255 / 10);

        int rv = keyboard_get_requested_vt();
        if(rv == 1) gui_damage_all();                 /* Ctrl+Alt+F1 while here: paint everything again */
        else if(rv != -1) next_vt = rv;
        for(int k = 0; k < 32 && !next_vt && keyboard_has_input(); k++){
            int kc = keyboard_getchar();
            if(amd_ui_active()){ amd_ui_key(kc); continue; }
            if(sysdlg_active()){ sysdlg_key(kc); continue; }
            on_key(kc, now, &next_vt);
        }
        if(serial_has_input()){
            int c = serial_getc();
            if(c == 'q' || c == 'Q') next_vt = 2;
        }
        if(next_vt) break;

        /* every layer reports what changed since it was last drawn */
        tel_tick();                   /* audio and signalling for a call, and the saved phone data */
        wifi_tick(); wifi_autostart();   /* Wi-Fi: frames in, the join, a saved network after boot */
        { const char *an = wifi_autostart_note(); if(an) ui_notify(find_app(UI_ICO_NET), "Wi-Fi did not connect", an); }
        {   /* a join that just worked (by itself at start-up, or typed in): say so, and say whether it is remembered */
            static int was_up;
            int up = wifi_state() == WS_UP;
            if(up && !was_up){
                char body[72]; ui_copy(body, wifi_ssid(), sizeof body);
                if(wifi_remembered() < 0) ui_cat(body, " (not remembered: no disk)");
                ui_notify(find_app(UI_ICO_NET), "Wi-Fi connected", body);
            }
            was_up = up;
        }
        { static u64 nw = 0; u64 t = timer_ticks(); if(t - nw >= 100){ nw = t; net_watch(); } }   /* a cable plugged in later */
        amd_tick(1);                  /* the debug bridge */
#ifdef PHONE
        ph_tick();
        ph_damage();
#endif
        prefs_tick(now);
        isl_update(sw, now, ui_anim_on);
#ifndef PHONE
        isl_damage_hint();
#endif
        glass_tick();
        desk_damage(mx, my);
        wid_damage(now);
        dk_damage(now);
        pn_damage(bar, sw, now);
        win_damage(now);
        isl_damage(now);
        tb_damage(n, bar, hover, hov_amt, win_top_app(), start_open, now);
        tb_menu_damage(bar, sw, start_open, tb_menu_slide(now, start_opened_at), mx, my);
        cm_damage(mx, my, now);
        if(mx != cur_x || my != cur_y){
            gui_damage(cur_x, cur_y, UI_CURSOR_W, UI_CURSOR_H);
            gui_damage(mx, my, UI_CURSOR_W, UI_CURSOR_H);
            cur_x = mx; cur_y = my;
        }

#ifdef PHONE
        bd_tick(now);
#else
        bd_desk_tick((start_open || pn_which()) && !lay_moving(), now);
#endif
        if(shot_due(now)){ shot_taking = 1; gui_damage_all(); }

        int drew = ndmg;
        if(ndmg){
            box_t todo[DMG_MAX];
            int ntodo = ndmg;
            u64 t0 = sched_tsc(), pixels = 0;
            for(int i = 0; i < ndmg; i++) todo[i] = dmg[i];
            ndmg = 0;                                 /* drawing may report damage for the next frame */
            for(int i = 0; i < ntodo; i++){
                box_t b = todo[i];
                fb_set_base_clip((u32)b.x0, (u32)b.y0, (u32)(b.x1 - b.x0), (u32)(b.y1 - b.y0));
                compose(b, now, it, n, bar, hover, hov_amt, mx, my, sw);
                pixels += (u64)box_area(b);
            }
            fb_clear_base_clip();
            if(present_all){ fb_present(0, 0, sw, sh); present_all = 0; }
            else for(int i = 0; i < ntodo; i++)
                fb_present((u32)todo[i].x0, (u32)todo[i].y0, (u32)(todo[i].x1 - todo[i].x0), (u32)(todo[i].y1 - todo[i].y0));
            perf_frame(sched_tsc() - t0, pixels);
        }
        if(present_all){ fb_present(0, 0, sw, sh); present_all = 0; }      /* brightness changed with nothing else to draw */
        if(shot_taking){                              /* the frame just drawn is the picture */
            char msg[48];
            int ok = shot_save(msg, sizeof msg) == 0;
#ifndef PHONE
            if(ok) face_shot();
#endif
            shot_taking = 0;
            gui_damage_all();
            ui_notify(find_app(UI_ICO_FILES), ok ? "Screenshot saved" : "Screenshot not saved", msg);
        }
        rec_frame(now, drew || present_all);
        if(rec_full()) gui_rec_toggle();           /* out of room: save what there is */
        perf_loop(now);
        proc_sleep_ticks(1);              /* to the next timer tick; programs started from the GUI run meanwhile */
    }

    if(next_vt == 3) close_all();
    mouse_disable();
    fb_clear(0x000000);
    fb_swap();
    return next_vt;
}
