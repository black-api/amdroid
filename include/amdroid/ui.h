#ifndef AMDROID_UI_H
#define AMDROID_UI_H
/* Shared API for the GUI core and for apps (the files in the apps folder).
 * An app is one file: it fills an app_t and is listed in apps/registry.c. */
#include "amdroid/types.h"
#include "amdroid/font.h"

typedef struct { u32 x, y, w, h; } rect_t;

/* ---- palette (0x00RRGGBB) ---- */
#define C_WIN       0x1C2328      /* window surface */
#define C_WIN_EDGE  0x2F3A42
#define C_SEP       0x2A343B
#define C_BAR       0x161C21      /* taskbar pill */
#define C_BAR_EDGE  0x2B353D
#define C_MENU      0x1A2026
#define C_CARD      0x222B31
#define C_CARD_HI   0x2C373F
#define C_HOVER     0x2F3B44
#define C_SHADOW    0x030405
#define C_TEXT      0xF2F5F7
#define C_MUTED     0xA5B3BC
#define C_DIM       0x8FA1AD
#define C_GOOD      0x3DDC97
#define C_WARN      0xFFB547

/* ---- metrics ---- */
#define UI_SCALE    2                       /* UI text is drawn at 2x */
#define UI_CW       (FONT_W * UI_SCALE)     /* 16 px per character */
#define UI_CH       (FONT_H * UI_SCALE)     /* 32 px per line */
#define UI_TITLE_H  48                      /* window title bar */
#define UI_PAD      20                      /* inside a window */
#define UI_ROW_H    40                      /* list rows */
#define UI_HEAD_Y   56                      /* top of a list header, from the body top */
#define UI_BTN_H    40                      /* buttons */

/* ---- settings the user can change (ui.c) ---- */
#define UI_NACCENT 4
int         ui_accent_index(void);
void        ui_set_accent(int i);
u32         ui_accent(void);
u32         ui_accent_color_of(int i);
const char *ui_accent_name(int i);
extern int  ui_anim_on;                     /* animations on/off */

/* ---- wallpaper settings (wallpaper.c) ---- */
int         ui_wall_count(void);
int         ui_wall_index(void);
void        ui_wall_set(int i);
const char *ui_wall_name(int i);
u32         ui_wall_swatch(int i);          /* a colour to preview it with */
/* The user's own picture ("My picture"). The two "use" calls make it the wallpaper and return
 * NULL, or say why not. path (may be NULL) is where the file is, to load it again at boot. */
const char *ui_wall_use(const u8 *data, u32 len, const char *path);
const char *ui_wall_use_file(const char *path);
int         ui_wall_custom(u32 *w, u32 *h);          /* 1 when there is one; its resolution */
int         ui_wall_fit(void);                       /* 0 fill the screen, 1 whole picture */
void        ui_wall_set_fit(int fit);
u32         ui_wall_gen(void);                       /* goes up when the wallpaper changes */

/* ---- desktop preferences (prefs.c): the Dynamic Island, the dock, widgets, sound, display ----
 * Settings and the Control Center change these, then call ui_prefs_changed(): the screen is
 * repainted and the values are saved to AMDROID.CFG a moment later. */
#define UI_PH_DOCK 4                 /* app slots in the phone's dock */
#define UI_NWIDGETS 5
enum { WID_CLOCK, WID_SYSTEM, WID_CALENDAR, WID_NETWORK, WID_NOTES };
enum { ISL_IDLE_NAME, ISL_IDLE_CLOCK, ISL_IDLE_STATS, ISL_IDLE_HIDDEN, ISL_IDLE_N };
enum { ISL_STYLE_BLACK, ISL_STYLE_ACCENT, ISL_STYLE_OUTLINE, ISL_STYLE_N };
enum { DOCK_RIGHT, DOCK_LEFT, DOCK_BOTTOM, DOCK_EDGE_N };
typedef struct {
    int magic;
    /* Dynamic Island */
    int isl_idle;            /* ISL_IDLE_*: what the resting pill shows */
    int isl_size;            /* 0 small, 1 medium, 2 large */
    int isl_style;           /* ISL_STYLE_* */
    int isl_secs;            /* how long a notification stays: 2, 4, 8 or 12 */
    int isl_snap;            /* not used any more */
    int isl_dock;            /* the edge the island and taskbar are on (gui/layout.c); 0 = default */
    int isl_along;           /* on a side: how far down it sits, in thousandths of the screen; 0 = middle */
    int dnd;                 /* do not disturb: notifications go to the list, not the island */
    /* Dock */
    int dock_on, dock_edge, dock_size /* 0..2 */, dock_zoom /* 0 off, 1 low, 2 high */;
    /* Widgets */
    int wid_on;              /* master switch */
    int wid_mask;            /* which widgets are shown (1 << WID_*) */
    int wid_x[UI_NWIDGETS], wid_y[UI_NWIDGETS];   /* -1 = the automatic place */
    /* Sound and display */
    int volume;              /* 0..100 */
    int brightness;          /* 20..100 */
    /* Glass: windows, bar, menus and panels become frosted, see-through glass */
    int glass;               /* on / off */
    int glass_blur;          /* 0 soft, 1 medium, 2 strong */
    int glass_tint;          /* 0 clear, 1 frosted, 2 dark */
    /* Taskbar: the built-in apps pinned to it (1 << app index); others show only while open */
    int tb_pins;
    /* On-screen keyboard colour theme (0..UI_KBD_THEMES-1) */
    int kbd_theme;
    /* Developer mode (Android-style): dev_mode unlocked by tapping the build number 7x; root and
     * unlock are the toggles inside Developer options. Terminal needs all three; Tasks needs dev_mode. */
    int dev_mode, dev_root, dev_unlock;
    /* The phone's dock: which app sits in each slot (an index into ui_apps, -1 for empty).
     * The icon drawn and the app opened both come from here, so they cannot disagree. */
    int ph_dock[UI_PH_DOCK];
    /* Wallpaper: which one, fill or fit, and the file of "My picture" ("" = none) */
    int wall_id, wall_fit;
    char wall_file[64];
    /* Window/island geometry and motion (Settings: Appearance + Dynamic Island) */
    int curve_rad;           /* the one shared window/island curve, px 8..32 */
    int strip_h;             /* island strip height on top/bottom edges, px 40..80 */
    int strip_w;             /* island strip width on left/right edges, px 40..80 */
    int anim_on;             /* animations on/off (the persisted ui_anim_on) */
    int arena_mb;            /* heap (MB) for each windowed Fuss app, 2..90; applies to newly opened apps */
    /* Liquid Glass (Settings: Appearance): 0 off, 1 classic glass, 2 Liquid Regular, 3 Liquid Clear */
    int glass_mode;
    int glass_reduce;        /* accessibility: reduce transparency (near-opaque glass, no liquid effects) */
    int isl_fs;              /* island in a screen-filling app: 0 front, 1 hide + hover reveals (default), 2 hidden */
    /* Liquid Glass knobs (Settings: Appearance). Every percentage field scales one
     * hardcoded renderer constant in glass.c/ui.c; 100 = the look those constants
     * gave before the knob existed. Appended last (prefs v11) so older AMDROID.CFG
     * files keep their layout. */
    int glass_blur_pct;      /* 0..100: backdrop blur radius = pct/10 at quarter size (old 0/1/2 steps: 20/40/70) */
    int glass_opacity;       /* 0..100: % of the tint strength (100 = full tint) */
    int glass_sheen;         /* 0..100: % of the top highlight */
    int glass_edge;          /* 0..100: % of the rim/edge light */
    int glass_dim;           /* 0..100: Liquid Clear dimming behind the glass (35 = the old 90/256) */
    int glass_tintmix;       /* 0..100: % of the accent colour mixed into the tint (old fixed lerp 14/256 ~ 5) */
    int glass_corner;        /* 0..24: extra px added to every glass panel's corner radius */
    int glass_adapt;         /* 1: Liquid Regular adapts tint strength to the backdrop (0: fixed) */
} ui_prefs_t;
#define UI_KBD_THEMES 4          /* Night, Light, Ocean, Rose (see osk.c) */
int  ui_pinned(int a);                       /* app a has a fixed place on the taskbar */
void ui_pin(int a, int on);
void ui_keyboard_show(int on);               /* on-screen keyboard, for touch devices */
int  ui_portrait(void);                      /* the phone boot: framebuffer taller than wide */
int  ui_keyboard_visible(void);
extern ui_prefs_t ui_prefs;
void ui_prefs_changed(void);
void win_relayout(int animate);              /* windows.c: refit windows into the (possibly new) work area */
int  ui_mouse_held(void);                    /* the mouse buttons now down (bit 0 = left) */
int  ui_mouse_x(void);                       /* the pointer position, screen coords */
int  ui_mouse_y(void);
void ui_icon_scaled(int which, u32 x, u32 y, u32 size, u32 c);   /* an icon at 'size' px */
void ui_settings_page(int page);
void ui_open_named(const char *name);        /* open a built-in app by name */             /* the page Settings shows next time it draws */
void ui_prefs_live(void);                    /* a slider moved: apply and save, repaint nothing (brightness re-shows the screen) */

struct app;
/* ---- notifications: they appear in the Dynamic Island, one after another ----
 * app is the app a click on the notification opens (an index into ui_apps), or -1.
 * ui_msg_set(s) is a short form: a notification with just a title. */
void        ui_notify(int app, const char *title, const char *body);
void        ui_msg_set(const char *s);
/* ---- a download as a live activity in the Dynamic Island (browser.c drives it) ----
 * ui_download_begin: the clicked file becomes a ball at (from_x,from_y) and flies into the
 * island, wherever the island is docked (top, bottom, or collapsed into a side bar — the
 * card grows out of the bar exactly like a notification). ui_download_progress(pct, bytes):
 * pct 0..100, or -1 when the total size is not known yet. ui_download_done(ok, saved_path):
 * the icon morphs to a check (or a cross) for a moment, then the island goes back to
 * whatever it was showing before the download. */
void        ui_download_begin(const char *name, int from_x, int from_y);
void        ui_download_progress(int pct, u32 bytes);
void        ui_download_done(int ok, const char *path);
int         ui_download_active(void);
/* Everything that was announced, newest first (the Notification Center lists it). */
#define UI_HIST_MAX 24
int         ui_hist_count(void);
int         ui_hist_get(int i, int *app, char *title, u32 tcap, char *body, u32 bcap, u64 *at);
void        ui_hist_remove(int i);
void        ui_hist_clear(void);
int         ui_app_index(const struct app *app);   /* the index of an app in ui_apps, or -1 */
/* Accounting (the GUI wraps every call into an app with these): CPU cycles used by an app's
 * code, and its heap blocks are tagged with owner app+1. */
void        ui_app_enter(int a);
void        ui_app_leave(void);
u64         ui_app_cycles(int a);
int         ui_app_is_open(int a);          /* the app has a window (maybe minimized) */
int         ui_app_is_front(int a);         /* its window is the one in front, where keys go */
void        ui_app_close(int a);            /* closes its window */

/* ---- drawing ----
 * A window is drawn again when its app gets a key, a click or the wheel. An app whose
 * picture changes at any other time (a clock, a download: in its tick or its move) says so: */
void ui_redraw(void);
/* only this part of the window changed (screen coordinates, as the app drew it): a video
 * picture redraws its box, not the whole window */
void ui_redraw_rect(rect_t r);
void ui_fill(rect_t r, u32 c);
/* Animation helpers: t runs 0..255. ui_ease gives an ease-out curve, ui_lerp blends colours. */
int  ui_ease(int t);
u32  ui_lerp(u32 a, u32 b, int t);
void ui_rrect(u32 x, u32 y, u32 w, u32 h, u32 r, u32 c);   /* rounded rectangle */
void ui_rrect_tb(u32 x, u32 y, u32 w, u32 h, u32 rt, u32 rb, u32 c); /* top/bottom radii differ */
void ui_rrect_4(u32 x, u32 y, u32 w, u32 h, u32 rtl, u32 rtr, u32 rbl, u32 rbr, u32 c); /* per-corner radii (dynamic window curve) */
/* A panel with an edge: glass when the Glass setting is on, else edge colour + fill colour. */
void ui_panel(u32 x, u32 y, u32 w, u32 h, u32 r, u32 edge, u32 fill);
int  ui_glass_panel(u32 x, u32 y, u32 w, u32 h, u32 r);    /* the glass panel only; 0 when Glass is off */
int  ui_glass_panel_tb(u32 x, u32 y, u32 w, u32 h, u32 rt, u32 rb); /* top/bottom radii differ */
int  ui_glass_panel_4(u32 x, u32 y, u32 w, u32 h, u32 rtl, u32 rtr, u32 rbl, u32 rbr); /* per-corner radii */
/* Anti-aliased primitives (coordinates are pixel-centred; cx,cy is an exact centre). */
void ui_disc(int cx, int cy, int r, u32 c);                /* filled circle */
void ui_ring(int cx, int cy, int r, int thick, u32 c);     /* circle outline */
void ui_line(int x0, int y0, int x1, int y1, int thick, u32 c); /* thick line segment */
void ui_text(u32 x, u32 y, const char *s, u32 fg, u32 scale);
u32  ui_text_w(const char *s, u32 scale);
void ui_text_right(rect_t r, u32 y, const char *s, u32 fg, u32 scale);
int  ui_contains(rect_t r, int x, int y);
void ui_icon(int which, u32 x, u32 y, u32 c);               /* 32x32 icon */
void ui_cursor(int x, int y);                              /* the mouse pointer */
#define UI_CURSOR_W 12
#define UI_CURSOR_H 16

/* ---- text helpers (no libc in the kernel) ---- */
void ui_num(u32 v, char *out);
void ui_cat(char *dst, const char *src);
void ui_copy(char *dst, const char *src, u32 n);
int  ui_streq(const char *a, const char *b);
u32  ui_len(const char *s);
void ui_uptime(char *out, u64 ticks);      /* hh:mm:ss, out needs 9 bytes */
void ui_clock(char *out);                  /* hh:mm from the RTC, 6 bytes */
void ui_ip(char *out, u32 ip);

/* ---- lists inside a window body: a header row, then rows ---- */
rect_t ui_list_head(rect_t b);
rect_t ui_list_row(rect_t b, int i);
int    ui_list_rows(rect_t b);             /* how many rows fit in the body */
rect_t ui_button(rect_t b, u32 w);         /* a button at the top right of the body */

/* ---- icons ---- */
enum { UI_ICO_START, UI_ICO_SEARCH, UI_ICO_FILES, UI_ICO_TASKS,
       UI_ICO_SETTINGS, UI_ICO_ABOUT, UI_ICO_TERM,
       UI_ICO_CALC, UI_ICO_CLOCK, UI_ICO_NOTES, UI_ICO_NET, UI_ICO_BROWSER,
       UI_ICO_STORE, UI_ICO_VIDEO, UI_ICO_CC,
       /* the phone set: the dialer, the call screen, the shell's status bar */
       UI_ICO_PHONE, UI_ICO_CALL_IN, UI_ICO_CALL_OUT, UI_ICO_CALL_MISSED, UI_ICO_HANGUP,
       UI_ICO_CONTACTS, UI_ICO_STAR, UI_ICO_DIALPAD, UI_ICO_MIC, UI_ICO_MIC_OFF,
       UI_ICO_SPEAKER, UI_ICO_PAUSE, UI_ICO_PLUS, UI_ICO_BACKSPACE, UI_ICO_CHECK,
       UI_ICO_TRASH, UI_ICO_PENCIL, UI_ICO_APPS, UI_ICO_LOCK, UI_ICO_BATTERY,
       UI_ICO_ETH, UI_ICO_CLOSE, UI_ICO_MORE, UI_ICO_MESSAGE,
       UI_ICO_MUSIC, UI_ICO_IMAGE, UI_ICO_CODE, UI_ICO_ARCHIVE, UI_ICO_EXE };

/* ---- apps ----
 * open/close are optional (NULL). draw is called every frame with the
 * window body. key and click get input while the window has focus.
 * Coordinates passed to click are screen pixels. */
typedef struct app {
    const char *name;
    int icon;                                /* UI_ICO_* */
    void (*open)(void);
    void (*close)(void);
    void (*draw)(rect_t body, int focused);
    int  (*key)(int c);                      /* return 1 if used; Esc closes the window when 0 */
    void (*click)(rect_t body, int x, int y);
    void (*move)(rect_t body, int x, int y);  /* the pointer moved, for the focused window; (-1, -1) when it left */
    void (*tick)(void);                       /* every timer tick while the app is open, even minimized (optional) */
    void (*scroll)(rect_t body, int x, int y, int dz);   /* the wheel over the window: dz > 0 is down (optional) */
    void (*scroll_px)(rect_t body, int x, int y, int dy); /* a finger dragged over the window: dy px of
                                                           * scrolling, down positive (optional; without it the
                                                           * GUI turns the drag into wheel steps) */
    int  home;                                /* home-grid visibility: UI_HOME_* (0 = always) */
    int  nochrome;                            /* the phone build: the app draws its own bars and
                                               * fills the screen (no shell title bar above it) */
    int  (*back)(void);                       /* the phone build: the shell's back arrow; return 1
                                               * when the app went back a level itself (optional) */
    int  (*clip)(int op, char *buf, u32 cap); /* the clipboard (optional): CLIP_COPY / CLIP_CUT put the text in
                                               * buf and return its length (0: nothing to copy; a cut also removes
                                               * it); CLIP_CAN_PASTE returns 1 when a text field has the keys (2
                                               * when it takes new lines too). Paste itself arrives as key presses. */
} app_t;
enum { CLIP_COPY = 0, CLIP_CUT, CLIP_CAN_PASTE };
/* Which apps appear on the phone home grid. NORMAL: always. HIDDEN: never (moved into Settings).
 * DEV: only in Developer Mode. ROOT: only when developer + rooted + unlocked (e.g. Terminal). */
enum { UI_HOME_NORMAL = 0, UI_HOME_HIDDEN = 2, UI_HOME_DEV = 1, UI_HOME_ROOT = 3 };

/* ---- the Phone app's call screen (apps/phone.c) ----
 * A call has to be answered whatever is on the screen, so the phone shell draws this
 * itself instead of waiting for the app to be opened. One implementation, two callers. */
void phone_call_draw(rect_t area);
int  phone_call_click(rect_t area, int x, int y);   /* 1 when the press was used */
int  phone_call_wants_screen(void);
void phone_call_dyn_damage(void);            /* repaints just the call screen's clock and meters */
void phone_show_number(const char *number);         /* open the keypad with it typed in */

/* The apps, in the order of their keys (1, 2, 3, ...). NULL-terminated. */
#define UI_MAX_APPS 19
extern const app_t *const ui_apps[UI_MAX_APPS + 1];
/* Installed (.adp) apps run in windows of their own: these slots of ui_apps, after the
 * built-in apps and a NULL (so ui_app_count() and the lists of apps do not include them). */
#define UI_FIRST_WIN 15
#define UI_NWIN      4
int appwin_launch(const char *id);          /* opens an installed app in a window; 0 on success */
void appwin_close(const char *id);          /* closes its windows (before it is removed) */
int ui_app_count(void);

/* ---- how the screen is doing, over the last second (for the Tasks app) ---- */
typedef struct {
    u32 loops;           /* turns of the GUI loop: input is read this often */
    u32 redraws;         /* turns that had something to draw */
    u32 avg_us, max_us;  /* time to draw and show one of those */
    u32 screen_tenths;   /* pixels drawn, in tenths of a screen (10 = the whole screen once) */
} ui_perf_t;
void ui_perf(ui_perf_t *out);

#endif
