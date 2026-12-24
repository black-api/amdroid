#ifndef AMDROID_GUI_INTERNAL_H
#define AMDROID_GUI_INTERNAL_H
/* Shared between the GUI core modules (not used by apps). */
#include "amdroid/ui.h"

/* Fuss Builder is a developer tool: it only shows (desktop, dock, taskbar, Start menu,
 * Store) and launches when Developer Mode is on. Everything else is unaffected. */
extern const app_t app_builder;
static inline int app_dev_visible(int a){
    return a < 0 || a >= UI_MAX_APPS || !ui_apps[a] || ui_apps[a] != &app_builder || ui_prefs.dev_mode;
}

/* ---- backdrop.c: the blurred desktop behind the Start menu and the panels ---- */
#ifndef PHONE
void bd_desk_tick(int want, u64 now);
int  bd_desk_ready(void);
void bd_desk_draw(u64 now);
#endif

/* ---- gui.c: repainting. A layer calls these when what it shows has changed. ---- */
void gui_damage(int x, int y, int w, int h);
void gui_damage_all(void);

/* ---- layout.c: the edge the island and taskbar are on, and the area left free (desktop) ---- */
enum { EDGE_NONE, EDGE_TOP, EDGE_BOTTOM, EDGE_LEFT, EDGE_RIGHT };   /* NONE: island top, bar bottom */
#define LAY_STRIP_H 56                /* default island strip height (prefs.strip_h overrides, Settings) */
#define LAY_STRIP_W 60                 /* default island strip width (prefs.strip_w overrides) */
int    lay_strip_h(void);              /* layout.c: the strip sizes in use (Settings prefs, clamped) */
int    lay_strip_w(void);
void   lay_init(u32 sw, u32 sh);
void   lay_tick(u64 now);
int    lay_edge(void);
rect_t lay_work(void);                 /* the free area now (it glides while the bars move) */
rect_t lay_work_to(void);              /* ...and where it is going */
int    lay_t(void);                    /* 0..255, eased: how far a move has got */
int    lay_moving(void);
int    lay_mix(int a, int b);
rect_t lay_mix_rect(rect_t a, rect_t b);
int    lay_curve_radius(void);           /* the shared island/window curve radius */
void   tb_relayout_begin(void);        /* taskbar.c, desktop.c, windows.c: the edge is changing */
void   desk_relayout_begin(void);
void   win_relayout(int animate);
void   win_relayout_step(void);

/* ---- osk.c: the touch keyboard ---- */
void osk_init(u32 w, u32 h);
void osk_show(int on);
int  osk_visible(void);
int  osk_top(void);                           /* the screen row where the keyboard (and its key pop-up) begins; the screen height when it is hidden */
int  osk_contains(int x, int y);
void osk_draw(void);
void osk_damage(void);
int  osk_press(int x, int y);                 /* 1 when the press was on the keyboard */
void osk_update(int x, int y, int touch);
void osk_tick(u64 now);
void osk_release(void);

/* ---- phone.c: home screen and shell gestures (the touch build) ---- */
#define PHONE_STATUS_H 40
#define PHONE_BAR_H    56
#define PHONE_NAV_H    18        /* the gesture strip the nav pill sits in */
void gui_rec_toggle(void);                  /* the screen recorder: start, or stop and save */

#ifdef PHONE
void ph_init(u32 w, u32 h);
void ph_damage(void);
void ph_tick(void);
void ph_draw_home(int sel);
void ph_draw_dock(void);
void ph_draw_status(void);
int  ph_locked(void);
/* lockscreen.c: lock methods + first-boot setup */
void lk_init(u32 w, u32 h);
int  lk_setup_active(void);
int  lk_auth_active(void);
int  lk_method(void);                         /* 0 swipe, 1 PIN, 2 pattern, 3 password */
const char *lk_method_hint(void);
void lk_cover(void);
void lk_begin_auth(void);
void lk_draw(void);
int  lk_input(int x, int y, int down, u64 now);
void lk_reset(void);
const char *lk_method_name(void);
void lk_start_change(void);
void ph_lock_now(void);
void ph_draw_lock(void);
void ph_draw_app_bar(int a);
int  ph_press(int x, int y, u64 now, int top_app);
void ph_context(int x, int y);              /* right button on an icon: its menu */
void ph_draw_menu(void);                    /* the held icon's menu, over everything */
int  ph_update(int x, int y, int down, u64 now, int top_app); /* 0 none, 1 home, 2 notifications, 3 back, 4 scroll, 100+app */
int  ph_recents_active(void);
void ph_draw_recents(void);
int  ph_drawer_active(void);
u32  ph_home_sig(void);                       /* changes when the home screen's look changes */
void ph_draw_drawer(void);
int  ph_drawer_full(void);                  /* the app list covers the whole screen */
int  ph_close_card(int a);                  /* start the shrink-into-icon for an app the back button closes */
int  ph_card_active(void);                  /* an app is shrinking under the finger */
void ph_draw_card(void);
void ph_draw_back_hint(void);
int  ph_grab_y(void);                       /* where the panel pull started */
void pn_grab(int y, u64 now);               /* the panel follows the finger from here (shade.c) */
u32  gui_still_ticks(void);                 /* how long the finger has not moved */
void gui_velocity(int *vx, int *vy);        /* the finger's speed, pixels per tenth of a second */
void gui_touch_cancel(void);
int  ph_drawer_key(int c);                  /* typing in the search: -1 not used, 100+app */
void browser_open_text(const char *s);      /* apps/browser.c: an address, or words to search */
void ph_draw_nav(void);                       /* the gesture strip at the bottom */
void close_all_home(void);
#endif

/* ---- prefs.c ---- */
void prefs_load(void);
void prefs_tick(u64 now);
void prefs_touch(void);
void prefs_flush(void);                       /* write the settings now (before power off) */                       /* saved soon, without repainting everything */

/* ---- wallpaper.c ---- */
void wall_init(u32 w, u32 h);
void wall_draw(void);

/* ---- amd.c: the debug bridge's "Allow debugging?" popup (see amdroid/amd.h) ---- */
int  amd_ui_active(void);
void amd_ui_draw(void);
void amd_ui_click(int x, int y);
void amd_ui_key(int c);

/* ---- glass.c: the blurred picture of the desktop that glass panels show ---- */
const u32 *glass_backdrop(void);              /* screen-sized, or NULL when Glass is off or cannot be built */
void       glass_tick(void);                  /* every turn: repaints when what is behind the glass changed */
int        glass_blur_picture(u32 *pic, int radius);   /* blurs a screen-sized picture in place */

#ifdef PHONE
/* ---- backdrop.c: the frozen, blurred, darkened background behind the phone's overlays ---- */
#define BD_NONE (-2)                          /* no overlay is up */
#define BD_HOME (-1)                          /* it is over the home screen; 0 and up: over that app */
void bd_tick(u64 now);                        /* every turn, before drawing */
int  bd_ready(void);
int  bd_panel(void);                          /* the notification panel is over it */
void bd_draw(int y0, int y1, int t);          /* rows of it; t: 0 as it was .. 256 blurred and dark */
int  ph_scene(void);                          /* what is behind the overlay now up, or BD_NONE */
int  ph_plain(void);                          /* no phone overlay of the shell's own is up */
int  ph_covers(void);                         /* the folder or app list is up over the home screen */
int  ph_card_strength(void);                  /* how blurred the home is behind a shrinking app */
int  pn_depth(void);                          /* how far down the notification panel is */
#endif
void       glass_params(u32 *tint, u32 *ta);  /* the tint colour and strength for the settings */
void       ui_glass_recede(int on);          /* ui.c: an unfocused window's glass surface recedes (Liquid Glass) */

/* ---- windows.c ---- */
#define WIN_ANIM_TICKS 20                 /* open animation: 200 ms */
void   win_init(u32 sw, u32 sh);
int    win_is_open(int a);
int    win_is_min(int a);
rect_t win_rect_of(int a);
rect_t win_body(int a);
rect_t win_close_button(int a);
int    win_top_app(void);
int    win_at(int x, int y);             /* the topmost visible window under (x, y), or -1 */
void   win_open_app(int a, u64 now);
void   win_close_app(int a);
void   win_minimize(int a);
void   win_focus(int a);
void   win_cycle_focus(void);
void   win_move(int a, int x, int y);
void   win_set_size(int a, int w, int h);
rect_t win_grip(int a);             /* the resize corner of a window */
rect_t win_max_button(int a);
rect_t win_min_button(int a);
void   win_toggle_max(int a);
void   win_toggle_fullscreen(int a);   /* fill the screen; auto-hiding title bar */
int    appwin_hide_cursor(int a);      /* 1 when a Fuss-app window captured the mouse */
int    win_is_fullscreen(int a);
int    win_fs_bar_top(int a);          /* current title-bar top in fullscreen (<=0 slide) */
void   win_snap(int a, int zone);      /* 1 left half, 2 right half, 3 maximize */
int    win_unsnap_for_drag(int a, int mx);
int    win_is_max(int a);
int    win_is_screen_filling(int a);   /* fullscreen, maximized, or a phone nochrome app */
void   win_set_pointer(int x, int y);   /* the pointer when it is over a window or the desktop, else -1 */
void   win_mark_dirty(int a);          /* the app's window shows something new */
void   win_mark_dirty_rect(int a, rect_t r);   /* ...in this part of it only (screen coordinates) */
void   win_damage(u64 now);            /* reports the windows that moved or changed */
extern int win_snap_zone;
#define WIN_MIN_W 360
#define WIN_MIN_H 240
void   win_draw_all(u64 now, int from);   /* from: the lowest window (by stacking) to draw */
void   win_draw_max_buttons(u64 now);     /* maximized+merged: _/max/x on top of the island strip */
int    win_cover(int x0, int y0, int x1, int y1, u64 now);   /* the topmost window hiding all of the box, or -1 */
extern int win_drag_app, win_drag_dx, win_drag_dy;

/* ---- taskbar.c ---- */
#define IT_START  0
#define IT_SEARCH 1
#define IT_APP    2
#define IT_TERM   3
#define IT_CC     4                           /* the Control Center button */
#define TB_MAX_ITEMS (UI_MAX_APPS + 4)
typedef struct { int kind; int app; } item_t;
int    tb_items(item_t *it);
rect_t tb_bar(int n, u32 sw, u32 sh);
int    tb_hit(rect_t bar, int n, int x, int y);
int    tb_clock_hit(rect_t bar, int x, int y);      /* the clock: opens the Notification Center */
void   tb_draw(const item_t *it, int n, rect_t bar, int hover, int hover_amt, int top, int start_open);
u32    tb_cpu_tenths(void);               /* CPU use now, in tenths of a percent */
u32    tb_ram_pct(void);
int    ui_glass_panel_flat(u32 x, u32 y, u32 w, u32 h, u32 r);   /* ui.c: glass with no edge line */
void   tb_update(int n, u32 sw, u32 sh);     /* every turn, before anything asks for the bar */
void   tb_damage(int n, rect_t bar, int hover, int hover_amt, int top, int start_open, u64 now);
/* The Start menu: a search box and the entries that match it. An entry is an app index,
 * UI_MAX_APPS for Terminal or UI_MAX_APPS + 1 for Sign out. */
#define TB_KEY_UNUSED (-1)
#define TB_KEY_USED   (-2)
#define TB_KEY_CLOSE  (-3)
rect_t tb_menu(rect_t bar, u32 sw);
void   tb_menu_reset(void);                   /* when it opens: an empty search */
const char *tb_menu_pkg(int id);              /* installed-app id for a menu id, or NULL */
/* the phone's lists hold installed apps too, numbered from PH_PKG (the desktop's Start menu
   uses the few numbers just past UI_MAX_APPS) */
#define PH_PKG 64
const char *ph_pkg_id(int a);                /* the package behind number a, or NULL */
void   gui_run_pkg(const char *id);           /* launch an installed .adp app full screen */
int    tb_menu_hit(rect_t m, int x, int y);   /* the entry at (x, y), or -1 */
int    tb_menu_key(int c);                    /* an entry to open, or one of TB_KEY_* */
int    tb_menu_slide(u64 now, u64 opened_at); /* how far below its place the opening menu still is */
void   tb_menu_draw(rect_t bar, u32 sw, int dy, int mx, int my);   /* dy: slide offset; mx, my: the pointer */
void   tb_menu_damage(rect_t bar, u32 sw, int open, int dy, int mx, int my);

/* ---- island.c ---- */
void isl_update(u32 sw, u64 now, int animate);
void isl_draw(u64 now);
void isl_damage(u64 now);
int  isl_hit(int x, int y);                   /* is the pointer on the island */
int  isl_fs_suppressed(void);             /* a screen-filling app is up and the pref says hide (modes 1/2) */
int  isl_card_showing(void);              /* a notification/download card is on the island now */
rect_t isl_box(void);                         /* the island's box now (empty while docked as the bar) */
void isl_press(int x, int y);                 /* a press on it: a click, or the start of a drag */
int  isl_drag(int mx, int my, int held);      /* every turn: follows the drag; returns the app a click opens, or -1 */
int  isl_dragging(void);                /* carried under the pointer */
int  isl_sliding(void);                 /* being slid up or down its side */
#define ISL_BAR_CLICK (-2)              /* isl_drag: a click on the one-piece taskbar */
void isl_press_bar(int x, int y);       /* a press on it: the taskbar's click, or a drag */
int  isl_drop_take(rect_t *r);          /* once after a drag: where it was let go */
int  tb_notch_hit(int x, int y);        /* taskbar.c: docked, is (x, y) on the one-piece bar */
rect_t tb_notch_rect(void);             /* its shape now (w 0 when not docked) */
int  isl_pressing(void);                /* the button is down on the island or its bar */
int  tb_face_hit(int x, int y);         /* docked on a side: on the live ball */
/* face.c: the live ball */
#define FACE_DONE (-2)                  /* face_click: nothing more to do */
#define FACE_CARD (-3)                  /* open the island's card */
void face_tick(u64 now);
u32  face_sig(void);                    /* changes when it must be drawn again */
void face_draw(int cx, int cy, int r);
int  face_click(void);                  /* an app to open, or FACE_* */
void face_shot(void);                   /* a screenshot was taken */
void face_note(int app);                /* a notification arrived... */
void face_seen(void);                   /* ...and has been looked at */
int  face_holding(void);                /* a card should wait: the ball is showing something short */
int  store_progress(void);              /* apps/store.c: 0..100 while a download runs, else -1 */
void tb_hold(int on);                   /* something is open from it: a side bar stays out */
int  isl_click(void);                         /* returns the app a clicked notification opens, or -1 */
void isl_reset_position(void);
void isl_damage_hint(void);
void isl_draw_hint(void);               /* while it is dragged: the edge it would go to */
void isl_close(void);
void isl_toggle_open(void);
int  isl_step(int cur, int target);           /* one tick of the island's easing */
int  ui_mouse_x(void);
int  ui_mouse_y(void);

/* ---- panels.c: Control Center and Notification Center ---- */
enum { PN_NONE, PN_CC, PN_NC };
int  pn_which(void);                          /* the open panel, or PN_NONE */
void pn_toggle(int which, u64 now);
void pn_close(void);
void pn_close_outside(u64 now);               /* a click outside closed it */
int  pn_hit(rect_t bar, u32 sw, int x, int y);
int  pn_press(rect_t bar, u32 sw, int x, int y, u64 now);   /* an app to open (UI_MAX_APPS = Terminal), or -1 */
int  pn_update(rect_t bar, u32 sw, int mx, int my, int held); /* app to launch on release, or -1 */
void pn_scroll(int dz);
int  pn_key(int c);
void pn_damage(rect_t bar, u32 sw, u64 now);
void pn_draw(rect_t bar, u32 sw, u64 now);
void ui_date_text(char *out, u32 cap);        /* "Fri 20 Nov 2026" */

/* ---- widgets.c: draggable cards on the desktop ---- */
void wid_init(u32 sw, u32 sh);
void wid_draw(void);
void wid_damage(u64 now);
int  wid_at(int x, int y);                    /* the widget under (x, y), or -1 */
void wid_press(int w, int x, int y);          /* a press on a widget: starts a drag */
void wid_update(int mx, int my, int held);    /* every turn: moves a dragged widget */
int  wid_dragging(void);
void wid_remove(int w);
void wid_reset_positions(void);
const char *wid_name(int w);

/* ---- dock.c: the magnifying dock ---- */
void dk_init(u32 sw, u32 sh);
void dk_update(int mx, int my, int blocked, u64 now);   /* every turn; blocked: the pointer is over something above it */
int  dk_hit(int x, int y);                              /* the app whose icon is under (x, y), or -1 */
int  dk_reserve_left(void);                             /* ...of the left edge */
int  dk_reserve_bottom(void);                           /* ...of the strip above the taskbar */
int  dk_reserve_right(void);                            /* pixels of the right edge the dock covers */
int  dk_over(int x, int y);                             /* the dock itself is under (x, y) */
void dk_damage(u64 now);
void dk_draw(void);

/* ---- repainting ---- */
void gui_present_all(void);                   /* show the whole back buffer again (brightness changed) */

/* ---- desktop.c: icons on the desktop ---- */
const char *desk_pkg_id(int a);              /* an installed app's desktop icon: its package, or NULL */
const char *desk_pkg_name(int a);
void desk_init(u32 sw, u32 sh);
void desk_draw_plain(void);                   /* the icons with no selection, hover or drag (for the glass) */
u32  desk_signature(void);                    /* changes when an icon moves */
void desk_draw(void);
void desk_damage(int mx, int my);
void desk_set_hover(int a);                   /* the icon under the pointer, or -1 */
int  desk_hit(int x, int y);                  /* the app whose icon is at (x, y), or -1 */
int  desk_press(int x, int y, u64 now);       /* returns an app to open on a double-click, or -1 */
void desk_update(int x, int y, int down);     /* drags; drops on release */
void desk_select(int a);
void desk_sort(void);

/* ---- menu.c: right-click menus ---- */
#define CM_MAX 10
typedef struct { char label[32]; int action; int sep; int enabled; int danger; } cm_item_t;   /* sep: a line above it */
void cm_open(int x, int y, const cm_item_t *list, int n, int ctx, u32 sw, u32 sh, u64 now);
int  cm_is_open(void);
void cm_close(void);
int  cm_click(int x, int y, int *action, int *ctx);   /* 1 with the action when an item was chosen */
int  cm_inside(int x, int y);
void cm_draw(int mx, int my, u64 now);
void cm_damage(int mx, int my, u64 now);

#endif
