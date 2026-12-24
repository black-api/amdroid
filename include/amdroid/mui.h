#ifndef AMDROID_MUI_H
#define AMDROID_MUI_H
/* mui — the mobile component kit the touch build's screens are drawn with.
 *
 * The point of this file is that no screen works out its own colours, corner radii, row
 * heights or text sizes. A screen calls mui_begin() with the area it has, then asks for
 * the components it needs; the look lives here, in one place, and follows the accent
 * colour and the Glass setting. Every component takes a rectangle and draws inside it,
 * and the ones that can be touched have a matching hit-test function, so drawing and
 * input never drift apart.
 *
 * Nothing here knows about the phone: the Phone app, Settings and the shell all use it.
 */
#include "amdroid/ui.h"

/* ---- colours ---- */
typedef struct {
    u32 bg;             /* the page behind everything */
    u32 surface;        /* a card or a sheet on the page */
    u32 surface_hi;     /* ...pressed, or raised above it */
    u32 outline;        /* a hairline round a card or a field */
    u32 divider;
    u32 text, text_dim, text_faint;
    u32 accent, accent_soft, on_accent;
    u32 good, bad, warn;
} mui_colors_t;
const mui_colors_t *mui_c(void);

/* ---- metrics: worked out from the area a screen was given, so the same screen code
 * lays out sensibly on a 600x800 phone and in the 800x600 emulator window ---- */
typedef struct {
    u32 w, h;                     /* the area */
    u32 gut;                      /* the margin down each side */
    u32 gap;                      /* between things */
    u32 r_card, r_pill;           /* corner radii */
    u32 row_h;                    /* a list row */
    u32 bar_h;                    /* a top app bar */
    u32 tabs_h;                   /* the bottom tab bar */
    u32 t_display, t_title, t_body, t_label;   /* the type scale, as ui_text scales */
    u32 avatar;                   /* an avatar's diameter in a list */
} mui_metrics_t;
const mui_metrics_t *mui_m(void);
void mui_begin(rect_t area);      /* a screen calls this first, every time it draws */

/* ---- surfaces ---- */
void mui_page(rect_t r);                                  /* the page background */
void mui_card(rect_t r, u32 radius, int pressed);
void mui_sheet(rect_t r, u32 radius);                     /* a sheet that rises over the page */

/* ---- custom styles: per-widget freedom for apps (Fuss ui_* builtins and the
 * converter template). Every field may be -1, which means "the theme default",
 * so an all--1 style paints exactly what the plain functions above paint.
 * fg = main ink (text, or the filled part of a slider/switch), bg = fill/track,
 * border = 1px ring colour, radius = corner radius (buttons/chips default to a
 * pill, fields to 14, cards to the radius passed in), grad2 = bottom colour of a
 * vertical bg->grad2 gradient, shadow = drop-shadow offset in px (0/negative: none).
 * Field order here is the same as the trailing argument order in Fuss. */
typedef struct { int fg, bg, border, radius, grad2, shadow; } mui_style_t;
#define MUI_STYLE_DEFAULT { -1, -1, -1, -1, -1, -1 }
void mui_grad_rect(rect_t r, u32 radius, u32 top, u32 bottom);   /* vertical gradient, rounded */
void mui_rrect_b(rect_t r, u32 radius, u32 fill, int border);    /* rounded rect + optional ring */
void mui_shadow_rect(rect_t r, u32 radius, int offset, u32 alpha); /* soft silhouette under r */
void mui_card_ex(rect_t r, u32 radius, int pressed, const mui_style_t *st);

/* ---- text ---- */
enum { MUI_LEFT = -1, MUI_CENTER = 0, MUI_RIGHT = 1 };
void mui_text(rect_t r, u32 y, const char *s, u32 color, u32 scale, int align);
/* ...cut with an ellipsis when it does not fit in maxw */
void mui_text_fit(u32 x, u32 y, u32 maxw, const char *s, u32 color, u32 scale);
u32  mui_fit_scale(const char *s, u32 maxw, u32 from, u32 down_to);   /* the biggest scale that fits */
void mui_section(rect_t r, u32 y, const char *label);     /* a small all-caps section label */

/* ---- avatars ---- */
u32  mui_avatar_color(int accent);
void mui_avatar(int cx, int cy, int radius, const char *name, int accent, int icon);

/* ---- list rows ---- */
typedef struct {
    const char *title;
    const char *subtitle;
    u32  subtitle_color;          /* 0 for the usual dim colour */
    const char *avatar_name;      /* NULL for no avatar */
    int  avatar_accent;
    int  avatar_icon;             /* used when avatar_name is empty; -1 for none */
    int  lead_icon;               /* an icon instead of an avatar; -1 for none */
    u32  lead_color;
    int  trail_icon;              /* a round button at the right end; -1 for none */
    u32  trail_color;
    const char *trail_text;       /* instead of an icon (a time, a duration) */
    int  pressed, selected;
} mui_row_t;
void   mui_row(rect_t r, const mui_row_t *row);
rect_t mui_row_trail(rect_t r);                           /* the trailing button, for hit testing */

/* ---- buttons ---- */
enum { MUI_FILLED = 0, MUI_TONAL, MUI_PLAIN, MUI_DANGER };
void mui_button(rect_t r, const char *label, int kind, int pressed);
void mui_button_ex(rect_t r, const char *label, int kind, int pressed, const mui_style_t *st);
void mui_icon_button(rect_t r, int icon, u32 fg, u32 bg, int pressed);
void mui_action(int cx, int cy, int radius, int icon, u32 bg, u32 fg, int pressed);  /* a round one */
void mui_keycap(int cx, int cy, int radius, const char *glyph, const char *caption, int pressed);
void mui_chip(rect_t r, const char *label, int selected);
void mui_chip_ex(rect_t r, const char *label, int selected, const mui_style_t *st);
void mui_switch(rect_t r, int on);
void mui_switch_ex(rect_t r, int on, const mui_style_t *st);
void mui_slider(rect_t r, int v, int lo, int hi);
void mui_slider_ex(rect_t r, int v, int lo, int hi, const mui_style_t *st);
int  mui_slider_value(rect_t r, int x, int lo, int hi);
void mui_field(rect_t r, const char *label, const char *text, int focused, int caret);
void mui_field_ex(rect_t r, const char *label, const char *text, int focused, int caret, const mui_style_t *st);

/* ---- bars ---- */
void   mui_appbar(rect_t r, const char *title, int back, int act1, int act2);
rect_t mui_appbar_back(rect_t r);
rect_t mui_appbar_act(rect_t r, int which);               /* which: 0 the outer action, 1 the inner */
void   mui_tabs(rect_t r, const char *const *labels, const int *icons, const int *badges, int n, int cur);
int    mui_tabs_hit(rect_t r, int n, int x, int y);

/* ---- states ---- */
void mui_empty(rect_t r, int icon, const char *title, const char *body);
void mui_meter(rect_t r, int level, u32 color);            /* a real audio level, 0..255 */
void mui_duration(char *out, u32 seconds);                 /* "4:07" or "1:02:13" */

/* ---- scrolling with a finger: momentum and a rubber band at the ends ---- */
typedef struct { int y, max, vy; int last, dragging; } mui_scroll_t;
void mui_scroll_reset(mui_scroll_t *s);
void mui_scroll_set_max(mui_scroll_t *s, int content_h, int view_h);
void mui_scroll_drag(mui_scroll_t *s, int dy);             /* dy px of finger movement, down positive */
void mui_scroll_tick(mui_scroll_t *s);                     /* every frame: glide and settle */
void mui_scroll_bar(const mui_scroll_t *s, rect_t r);

#endif
