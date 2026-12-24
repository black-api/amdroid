/* mui.c — the mobile component kit. See include/amdroid/mui.h for what it is for. */
#include "amdroid/mui.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include "amdroid/font.h"
#include "gui_internal.h"

/* ---- colours: one dark scheme, tinted by the accent the user chose ---- */
static mui_colors_t col;
const mui_colors_t *mui_c(void){
    u32 a = ui_accent();
    col.bg          = 0x0D1116;
    col.surface     = 0x171D24;
    col.surface_hi  = 0x222A33;
    col.outline     = 0x2A333C;
    col.divider     = 0x1F262D;
    col.text        = 0xF4F7F9;
    col.text_dim    = 0x9CABB6;
    col.text_faint  = 0x6B7884;
    col.accent      = a;
    col.accent_soft = ui_lerp(col.surface, a, 48);
    col.on_accent   = 0x070C10;
    col.good        = 0x35D07F;
    col.bad         = 0xF2544B;
    col.warn        = 0xFFB547;
    return &col;
}

/* ---- metrics ---- */
static mui_metrics_t m;
const mui_metrics_t *mui_m(void){ return &m; }

void mui_begin(rect_t area){
    m.w = area.w; m.h = area.h;
    /* a phone screen is about 600 px across; everything scales from how much there is */
    u32 w = area.w;
    m.gut   = w >= 520 ? 24 : (w >= 380 ? 16 : 10);
    m.gap   = w >= 520 ? 14 : 10;
    m.r_card = 18;
    m.r_pill = 999;
    m.row_h = area.h >= 700 ? 76 : (area.h >= 520 ? 68 : 58);
    m.bar_h = 60;
    m.tabs_h = area.h >= 700 ? 82 : 72;
    m.t_display = 5;
    m.t_title   = 3;
    m.t_body    = 2;
    m.t_label   = 1;
    if(w < 420){ m.t_display = 4; m.t_title = 2; }
    m.avatar = m.row_h - 24;
}

/* ---- custom styles: -1 in any field means the theme default ----
 * A styled widget then paints exactly like the plain one. Gradient fills are
 * drawn row by row through the same rounded geometry ui_rrect uses (solid
 * middle band/corner edges, the corners done with fb_blend_mask), so a
 * gradient keeps the same silhouette and anti-aliasing as a flat fill. */
static const mui_style_t st_none = MUI_STYLE_DEFAULT;
static const mui_style_t *st_or_none(const mui_style_t *st){ return st ? st : &st_none; }
static u32 st_col(int v, u32 dflt){ return v >= 0 ? (u32)v : dflt; }
static u32 st_radius(const mui_style_t *st, u32 dflt){
    return st->radius >= 0 ? (u32)st->radius : dflt;
}

/* the corner coverage mask ui_rrect blends with, reimplemented here so the
 * gradient/border helpers share one geometry (gui/ui.c corner_mask is static). */
static u32 isqrt32(u32 v){
    u32 r = 0, bit = 1u << 30;
    while(bit > v) bit >>= 2;
    while(bit){
        if(v >= r + bit){ v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}
#define RR_MAXR2 32
static u8 *mc_mask[RR_MAXR2 + 1];
static const u8 *mc_corner(u32 r){
    if(mc_mask[r]) return mc_mask[r];
    int save = heap_owner; heap_owner = 0;
    u8 *mm = kmalloc(r * r);
    heap_owner = save;
    if(!mm) return 0;
    for(u32 py = 0; py < r; py++)
        for(u32 px = 0; px < r; px++){
            int dx = (int)(px * 256 + 128) - (int)(r * 256);
            int dy = (int)(py * 256 + 128) - (int)(r * 256);
            int cov = (int)(r * 256) - (int)isqrt32((u32)(dx * dx + dy * dy)) + 128;
            mm[py * r + px] = (u8)(cov <= 0 ? 0 : cov >= 256 ? 255 : cov);
        }
    mc_mask[r] = mm;
    return mm;
}
static u32 mc_clamp_r(u32 w, u32 h, u32 r){
    if(r > h / 2) r = h / 2;
    if(r > w / 2) r = w / 2;
    if(r > RR_MAXR2) r = RR_MAXR2;
    return r;
}
/* fill r with rowcol(y) through the rounded silhouette (same bands/corners as ui_rrect) */
static void mc_fill(rect_t r, u32 radius, u32 (*rowcol)(void *, u32), void *ctx){
    if(!r.w || !r.h) return;
    u32 rad = mc_clamp_r(r.w, r.h, radius);
    const u8 *mm = rad ? mc_corner(rad) : 0;
    if(!mm){ for(u32 y = 0; y < r.h; y++) fb_fill_rect(r.x, r.y + y, r.w, 1, rowcol(ctx, y)); return; }
    for(u32 y = rad; y + rad < r.h; y++) fb_fill_rect(r.x, r.y + y, r.w, 1, rowcol(ctx, y));
    for(u32 y = 0; y < rad; y++) fb_fill_rect(r.x + rad, r.y + y, r.w - 2 * rad, 1, rowcol(ctx, y));
    for(u32 y = 0; y < rad; y++) fb_fill_rect(r.x + rad, r.y + r.h - rad + y, r.w - 2 * rad, 1, rowcol(ctx, r.h - rad + y));
    u8 rowbuf[RR_MAXR2];
    for(u32 py = 0; py < rad; py++){
        const u8 *src = mm + py * rad;
        fb_blend_mask((i32)r.x, (i32)(r.y + py), rad, 1, src, rowcol(ctx, py));
        fb_blend_mask((i32)r.x, (i32)(r.y + r.h - 1 - py), rad, 1, src, rowcol(ctx, r.h - 1 - py));
        for(u32 px = 0; px < rad; px++) rowbuf[px] = src[rad - 1 - px];
        fb_blend_mask((i32)(r.x + r.w - rad), (i32)(r.y + py), rad, 1, rowbuf, rowcol(ctx, py));
        fb_blend_mask((i32)(r.x + r.w - rad), (i32)(r.y + r.h - 1 - py), rad, 1, rowbuf, rowcol(ctx, r.h - 1 - py));
    }
}
typedef struct { u32 top, bot; u32 h; } grad_ctx_t;
static u32 grad_row(void *ctx, u32 y){
    grad_ctx_t *g = ctx;
    if(g->h <= 1) return g->top;
    return ui_lerp(g->top, g->bot, (int)(y * 255 / (g->h - 1)));
}
static u32 flat_row(void *ctx, u32 y){ (void)y; return *(u32 *)ctx; }

void mui_grad_rect(rect_t r, u32 radius, u32 top, u32 bottom){
    grad_ctx_t g = { top, bottom, r.h };
    mc_fill(r, radius, grad_row, &g);
}

void mui_rrect_b(rect_t r, u32 radius, u32 fill, int border){
    if(!r.w || !r.h) return;
    ui_rrect(r.x, r.y, r.w, r.h, radius, border >= 0 ? (u32)border : fill);
    if(border >= 0 && r.w > 2 && r.h > 2)
        ui_rrect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, radius > 2 ? radius - 2 : 0, fill);
}

void mui_shadow_rect(rect_t r, u32 radius, int offset, u32 alpha){
    if(!r.w || !r.h || offset <= 0 || !alpha) return;
    if(alpha > 256) alpha = 256;
    rect_t s = { r.x + (u32)offset, r.y + (u32)offset, r.w, r.h };
    u32 rad = mc_clamp_r(s.w, s.h, radius);
    if(!rad){ fb_blend_rect(s.x, s.y, s.w, s.h, C_SHADOW, alpha); return; }
    fb_blend_rect(s.x, s.y + rad, s.w, s.h - 2 * rad, C_SHADOW, alpha);
    fb_blend_rect(s.x + rad, s.y, s.w - 2 * rad, rad, C_SHADOW, alpha);
    fb_blend_rect(s.x + rad, s.y + s.h - rad, s.w - 2 * rad, rad, C_SHADOW, alpha);
    const u8 *mm = mc_corner(rad);
    if(!mm) return;
    u8 scaled[RR_MAXR2 * RR_MAXR2];
    for(u32 i = 0; i < rad * rad; i++) scaled[i] = (u8)((u32)mm[i] * alpha / 256);
    u8 rowbuf[RR_MAXR2];
    for(u32 py = 0; py < rad; py++){
        const u8 *src = scaled + py * rad;
        fb_blend_mask((i32)s.x, (i32)(s.y + py), rad, 1, src, C_SHADOW);
        fb_blend_mask((i32)s.x, (i32)(s.y + s.h - 1 - py), rad, 1, src, C_SHADOW);
        for(u32 px = 0; px < rad; px++) rowbuf[px] = src[rad - 1 - px];
        fb_blend_mask((i32)(s.x + s.w - rad), (i32)(s.y + py), rad, 1, rowbuf, C_SHADOW);
        fb_blend_mask((i32)(s.x + s.w - rad), (i32)(s.y + s.h - 1 - py), rad, 1, rowbuf, C_SHADOW);
    }
}

/* one filled+ring pass for a styled surface: shadow, then border ring (outer colour
 * with the fill inset by 1px) or a plain/gradient fill when no border is asked for */
static void st_surface(rect_t r, u32 radius, const mui_style_t *st, u32 bg_default){
    if(st->shadow > 0) mui_shadow_rect(r, radius, st->shadow, 110);
    u32 bg = st_col(st->bg, bg_default);
    if(st->border >= 0 && r.w > 2 && r.h > 2){
        ui_rrect(r.x, r.y, r.w, r.h, radius, (u32)st->border);
        rect_t ir = { r.x + 1, r.y + 1, r.w - 2, r.h - 2 };
        u32 inner_r = radius > 2 ? radius - 2 : 0;
        if(st->grad2 >= 0) mui_grad_rect(ir, inner_r, ui_lerp(bg, (u32)st->grad2, r.h > 1 ? 2 : 0), (u32)st->grad2);
        else mc_fill(ir, inner_r, flat_row, &bg);
    } else if(st->grad2 >= 0) mui_grad_rect(r, radius, bg, (u32)st->grad2);
    else mc_fill(r, radius, flat_row, &bg);
}

/* ---- surfaces ---- */
void mui_page(rect_t r){ ui_fill(r, mui_c()->bg); }

void mui_card(rect_t r, u32 radius, int pressed){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_card_ex(r, radius, pressed, &st);
}

void mui_card_ex(rect_t r, u32 radius, int pressed, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    if(!r.w || !r.h) return;
    u32 rad = st_radius(st, radius);
    if(st->bg < 0 && st->grad2 < 0 && st->border < 0 && st->shadow <= 0 && st->radius < 0){
        ui_rrect(r.x, r.y, r.w, r.h, rad, pressed ? c->surface_hi : c->surface);
        return;
    }
    st_surface(r, rad, st, pressed ? c->surface_hi : c->surface);
}

void mui_sheet(rect_t r, u32 radius){
    const mui_colors_t *c = mui_c();
    if(!ui_glass_panel(r.x, r.y, r.w, r.h, radius)){
        ui_rrect(r.x + 1, r.y + 3, r.w, r.h, radius, C_SHADOW);
        ui_rrect(r.x, r.y, r.w, r.h, radius, c->surface);
    }
    ui_rrect(r.x, r.y, r.w, 1, 0, c->outline);
}

/* ---- text ---- */
void mui_text(rect_t r, u32 y, const char *s, u32 color, u32 scale, int align){
    if(!s || !s[0]) return;
    u32 tw = ui_text_w(s, scale);
    u32 x = r.x;
    if(align == MUI_CENTER) x = r.w > tw ? r.x + (r.w - tw) / 2 : r.x;
    else if(align == MUI_RIGHT) x = r.w > tw ? r.x + r.w - tw : r.x;
    ui_text(x, y, s, color, scale);
}

void mui_text_fit(u32 x, u32 y, u32 maxw, const char *s, u32 color, u32 scale){
    if(!s || !s[0] || !maxw) return;
    u32 cw = FONT_W * scale;
    u32 fits = maxw / (cw ? cw : 1);
    u32 n = ui_len(s);
    if(n <= fits){ ui_text(x, y, s, color, scale); return; }
    if(fits <= 2){ return; }
    char cut[96];
    u32 keep = fits - 2 < sizeof cut - 3 ? fits - 2 : (u32)sizeof cut - 3;
    for(u32 i = 0; i < keep; i++) cut[i] = s[i];
    cut[keep] = '.'; cut[keep + 1] = '.'; cut[keep + 2] = 0;
    ui_text(x, y, cut, color, scale);
}

u32 mui_fit_scale(const char *s, u32 maxw, u32 from, u32 down_to){
    for(u32 sc = from; sc > down_to; sc--) if(ui_text_w(s, sc) <= maxw) return sc;
    return down_to;
}

void mui_section(rect_t r, u32 y, const char *label){
    mui_text(r, y, label, mui_c()->text_faint, m.t_label, MUI_LEFT);
}

/* ---- avatars ---- */
u32 mui_avatar_color(int accent){
    static const u32 pal[6] = { 0x3A6FD8, 0x2FA37A, 0xC2603C, 0x8A5FCB, 0xC0427E, 0x2F7E96 };
    return pal[(accent < 0 ? 0 : accent) % 6];
}

/* up to two initials from a name ("Ada Lovelace" -> "AL") */
static void initials(const char *name, char *out){
    int n = 0;
    for(const char *p = name; *p && n < 2; ){
        while(*p == ' ') p++;
        if(!*p) break;
        char c = *p;
        if(c >= 'a' && c <= 'z') c = (char)(c - 32);
        if((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out[n++] = c;
        while(*p && *p != ' ') p++;
    }
    out[n] = 0;
}

void mui_avatar(int cx, int cy, int radius, const char *name, int accent, int icon){
    u32 base = mui_avatar_color(accent);
    ui_disc(cx, cy, radius, base);
    char ini[4] = "";
    if(name && name[0]) initials(name, ini);
    if(ini[0]){
        u32 scale = (u32)radius >= 30 ? 3 : ((u32)radius >= 20 ? 2 : 1);
        u32 tw = ui_text_w(ini, scale), th = FONT_H * scale;
        ui_text((u32)cx - tw / 2, (u32)cy - th / 2, ini, 0xFFFFFF, scale);
    } else if(icon >= 0){
        u32 size = (u32)radius * 5 / 4;
        ui_icon_scaled(icon, (u32)cx - size / 2, (u32)cy - size / 2, size, 0xFFFFFF);
    }
}

/* ---- list rows ---- */
rect_t mui_row_trail(rect_t r){
    u32 s = r.h > 52 ? 44u : 36u;
    return (rect_t){ r.x + r.w - m.gut - s, r.y + (r.h - s) / 2, s, s };
}

void mui_row(rect_t r, const mui_row_t *row){
    const mui_colors_t *c = mui_c();
    if(row->pressed) ui_rrect(r.x + m.gut / 2, r.y + 2, r.w - m.gut, r.h - 4, 14, c->surface_hi);
    else if(row->selected) ui_rrect(r.x + m.gut / 2, r.y + 2, r.w - m.gut, r.h - 4, 14, c->accent_soft);

    u32 x = r.x + m.gut;
    int cy = (int)r.y + (int)r.h / 2;
    if(row->avatar_name || row->avatar_icon >= 0){
        int rad = (int)m.avatar / 2;
        mui_avatar((int)x + rad, cy, rad, row->avatar_name, row->avatar_accent, row->avatar_icon);
        x += m.avatar + m.gap;
    } else if(row->lead_icon >= 0){
        u32 s = 30;
        ui_icon_scaled(row->lead_icon, x, (u32)cy - s / 2, s, row->lead_color ? row->lead_color : c->text_dim);
        x += s + m.gap;
    }

    rect_t tr = mui_row_trail(r);
    u32 right = r.x + r.w - m.gut;
    if(row->trail_icon >= 0) right = tr.x - m.gap;
    else if(row->trail_text && row->trail_text[0]) right = tr.x + tr.w - ui_text_w(row->trail_text, m.t_label) - m.gap;
    u32 avail = right > x ? right - x : 0;

    if(row->subtitle && row->subtitle[0]){
        mui_text_fit(x, r.y + r.h / 2 - FONT_H * m.t_body - 2, avail, row->title, c->text, m.t_body);
        mui_text_fit(x, r.y + r.h / 2 + 4, avail, row->subtitle,
                     row->subtitle_color ? row->subtitle_color : c->text_dim, m.t_label);
    } else {
        mui_text_fit(x, (u32)cy - FONT_H * m.t_body / 2, avail, row->title, c->text, m.t_body);
    }

    if(row->trail_icon >= 0){
        mui_icon_button(tr, row->trail_icon, row->trail_color ? row->trail_color : c->accent, c->surface_hi, 0);
    } else if(row->trail_text && row->trail_text[0]){
        ui_text(r.x + r.w - m.gut - ui_text_w(row->trail_text, m.t_label),
                (u32)cy - FONT_H * m.t_label / 2, row->trail_text, c->text_faint, m.t_label);
    }
}

/* ---- buttons ---- */
void mui_button(rect_t r, const char *label, int kind, int pressed){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_button_ex(r, label, kind, pressed, &st);
}

void mui_button_ex(rect_t r, const char *label, int kind, int pressed, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    u32 bg = c->surface, fg = c->text;
    switch(kind){
        case MUI_FILLED: bg = c->accent;      fg = c->on_accent; break;
        case MUI_TONAL:  bg = c->accent_soft; fg = c->accent;    break;
        case MUI_DANGER: bg = c->bad;         fg = 0xFFFFFF;     break;
        default:         bg = 0;              fg = c->accent;    break;
    }
    if(pressed) bg = bg ? ui_lerp(bg, 0xFFFFFF, 28) : c->surface_hi;
    u32 rad = st_radius(st, r.h / 2);
    int styled = st->bg >= 0 || st->border >= 0 || st->grad2 >= 0 || st->shadow > 0 || st->radius >= 0;
    if(!styled){
        if(bg) ui_rrect(r.x, r.y, r.w, r.h, rad, bg);
    } else {
        /* a custom bg replaces the kind fill; with no custom bg the kind fill is the default.
         * PLAIN kind has bg==0 (transparent); only paint a surface when the caller
         * actually asked for one, so a radius/shadow-only style does not turn it black. */
        mui_style_t s2 = *st;
        int plain_no_fill = (bg == 0 && st->bg < 0);
        if(s2.bg < 0 && !plain_no_fill) s2.bg = (int)bg;
        if(s2.bg >= 0 || s2.grad2 >= 0 || s2.border >= 0){
            if(plain_no_fill && s2.grad2 < 0 && s2.border < 0 && st->shadow > 0)
                mui_shadow_rect(r, rad, st->shadow, 110);
            else st_surface(r, rad, &s2, bg);
        } else if(st->shadow > 0) mui_shadow_rect(r, rad, st->shadow, 110);
    }
    fg = st_col(st->fg, fg);
    u32 tw = ui_text_w(label, m.t_body);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + (r.h - FONT_H * m.t_body) / 2, label, fg, m.t_body);
}

void mui_icon_button(rect_t r, int icon, u32 fg, u32 bg, int pressed){
    if(bg) ui_disc((int)(r.x + r.w / 2), (int)(r.y + r.h / 2), (int)(r.w / 2),
                   pressed ? ui_lerp(bg, 0xFFFFFF, 40) : bg);
    u32 s = r.w * 5 / 8;
    ui_icon_scaled(icon, r.x + (r.w - s) / 2, r.y + (r.h - s) / 2, s, fg);
}

void mui_action(int cx, int cy, int radius, int icon, u32 bg, u32 fg, int pressed){
    ui_disc(cx, cy + 2, radius, C_SHADOW);
    ui_disc(cx, cy, radius, pressed ? ui_lerp(bg, 0xFFFFFF, 40) : bg);
    u32 s = (u32)radius;
    ui_icon_scaled(icon, (u32)cx - s / 2, (u32)cy - s / 2, s, fg);
}

void mui_keycap(int cx, int cy, int radius, const char *glyph, const char *caption, int pressed){
    const mui_colors_t *c = mui_c();
    if(pressed) ui_disc(cx, cy, radius, c->accent_soft);
    u32 gs = radius >= 44 ? 4u : (radius >= 34 ? 3u : 2u);
    u32 gw = ui_text_w(glyph, gs), gh = FONT_H * gs;
    int ty = caption && caption[0] ? cy - (int)gh / 2 - 6 : cy - (int)gh / 2;
    ui_text((u32)cx - gw / 2, (u32)ty, glyph, c->text, gs);
    if(caption && caption[0]){
        u32 cwid = ui_text_w(caption, 1);
        ui_text((u32)cx - cwid / 2, (u32)(ty + (int)gh + 2), caption, c->text_faint, 1);
    }
}

void mui_chip(rect_t r, const char *label, int selected){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_chip_ex(r, label, selected, &st);
}

void mui_chip_ex(rect_t r, const char *label, int selected, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    u32 rad = st_radius(st, r.h / 2);
    u32 fg = selected ? c->on_accent : c->text_dim;
    if(st->bg >= 0 || st->border >= 0 || st->grad2 >= 0 || st->shadow > 0 || st->radius >= 0){
        mui_style_t s2 = *st;
        if(s2.bg < 0) s2.bg = (int)(selected ? c->accent : c->bg);
        if(s2.border < 0 && !selected) s2.border = (int)c->outline;
        st_surface(r, rad, &s2, (u32)s2.bg);
    } else if(selected) ui_rrect(r.x, r.y, r.w, r.h, rad, c->accent);
    else { ui_rrect(r.x, r.y, r.w, r.h, rad, c->outline); ui_rrect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, r.h / 2, c->bg); }
    fg = st_col(st->fg, fg);
    u32 tw = ui_text_w(label, m.t_label);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + (r.h - FONT_H) / 2, label, fg, m.t_label);
}

void mui_switch(rect_t r, int on){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_switch_ex(r, on, &st);
}

void mui_switch_ex(rect_t r, int on, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    u32 h = r.h, w = r.w;
    u32 track = st_col(st->bg, on ? c->accent : c->outline);
    ui_rrect(r.x, r.y, w, h, st_radius(st, h / 2), track);
    int kr = (int)h / 2 - 4;
    int kx = on ? (int)(r.x + w - h / 2) : (int)(r.x + h / 2);
    u32 knob = st->fg >= 0 ? (u32)st->fg : (on ? c->on_accent : c->text_dim);
    ui_disc(kx, (int)(r.y + h / 2), kr, knob);
}

void mui_slider(rect_t r, int v, int lo, int hi){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_slider_ex(r, v, lo, hi, &st);
}

void mui_slider_ex(rect_t r, int v, int lo, int hi, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    if(hi <= lo) hi = lo + 1;
    if(v < lo) v = lo;
    if(v > hi) v = hi;
    u32 track = 6, ty = r.y + r.h / 2 - track / 2;
    u32 fill = (u32)((v - lo) * (int)r.w / (hi - lo));
    u32 track_c = st_col(st->bg, c->outline);
    u32 fill_c  = st_col(st->fg, c->accent);
    ui_rrect(r.x, ty, r.w, track, track / 2, track_c);
    if(fill) ui_rrect(r.x, ty, fill, track, track / 2, fill_c);
    ui_disc((int)(r.x + fill), (int)(r.y + r.h / 2), 11, fill_c);
    ui_disc((int)(r.x + fill), (int)(r.y + r.h / 2), 7, 0xFFFFFF);
}
int mui_slider_value(rect_t r, int x, int lo, int hi){
    if(!r.w) return lo;
    int d = x - (int)r.x;
    if(d < 0) d = 0;
    if(d > (int)r.w) d = (int)r.w;
    return lo + d * (hi - lo) / (int)r.w;
}

void mui_field(rect_t r, const char *label, const char *text, int focused, int caret){
    const mui_style_t st = MUI_STYLE_DEFAULT;
    mui_field_ex(r, label, text, focused, caret, &st);
}

void mui_field_ex(rect_t r, const char *label, const char *text, int focused, int caret, const mui_style_t *st){
    const mui_colors_t *c = mui_c();
    st = st_or_none(st);
    u32 rad = st_radius(st, 14);
    u32 ring = st_col(st->border, focused ? c->accent : c->outline);
    u32 inner = st_col(st->bg, c->surface);
    u32 ink = st->fg >= 0 ? (u32)st->fg : c->text;
    if(st->shadow > 0) mui_shadow_rect(r, rad, st->shadow, 110);
    ui_rrect(r.x, r.y, r.w, r.h, rad, ring);
    if(st->grad2 >= 0 && r.h > 4) mui_grad_rect((rect_t){ r.x + 2, r.y + 2, r.w - 4, r.h - 4 }, rad > 2 ? rad - 2 : 0, inner, (u32)st->grad2);
    else ui_rrect(r.x + 2, r.y + 2, r.w - 4, r.h - 4, rad > 2 ? rad - 2 : 0, inner);
    u32 pad = 14;
    if(label && label[0]) ui_text(r.x + pad, r.y + 8, label, focused ? ink : c->text_faint, 1);
    u32 ty = label && label[0] ? r.y + 8 + FONT_H + 4 : r.y + (r.h - FONT_H * m.t_body) / 2;
    if(text && text[0]) mui_text_fit(r.x + pad, ty, r.w - pad * 2 - 12, text, ink, m.t_body);
    else if(!focused) ui_text(r.x + pad, ty, "-", c->text_faint, m.t_body);
    if(focused && caret){
        u32 tw = text ? ui_text_w(text, m.t_body) : 0;
        u32 cx = r.x + pad + tw;
        if(cx < r.x + r.w - pad) ui_fill((rect_t){ cx + 2, ty, 2, FONT_H * m.t_body }, focused ? ink : c->accent);
    }
}

/* ---- bars ---- */
rect_t mui_appbar_back(rect_t r){ return (rect_t){ r.x + 4, r.y, 56, r.h }; }
rect_t mui_appbar_act(rect_t r, int which){
    u32 s = 48, pad = 6;
    return (rect_t){ r.x + r.w - pad - s - (u32)which * (s + 4), r.y + (r.h - s) / 2, s, s };
}

void mui_appbar(rect_t r, const char *title, int back, int act1, int act2){
    const mui_colors_t *c = mui_c();
    if(back){
        rect_t b = mui_appbar_back(r);
        int cx = (int)(b.x + b.w / 2), cy = (int)(b.y + b.h / 2);
        ui_line(cx + 6, cy - 9, cx - 4, cy, 3, c->text);
        ui_line(cx - 4, cy, cx + 6, cy + 9, 3, c->text);
    }
    u32 left = back ? r.x + 60 : r.x + m.gut;
    u32 right = r.x + r.w - m.gut;
    if(act1 >= 0) right = mui_appbar_act(r, 0).x - 6;
    if(act2 >= 0) right = mui_appbar_act(r, 1).x - 6;
    u32 scale = mui_fit_scale(title, right > left ? right - left : 1, m.t_title, 1);
    ui_text(left, r.y + (r.h - FONT_H * scale) / 2, title, c->text, scale);
    if(act1 >= 0) mui_icon_button(mui_appbar_act(r, 0), act1, c->text, 0, 0);
    if(act2 >= 0) mui_icon_button(mui_appbar_act(r, 1), act2, c->text, 0, 0);
}

int mui_tabs_hit(rect_t r, int n, int x, int y){
    if(n <= 0 || !ui_contains(r, x, y)) return -1;
    int i = (x - (int)r.x) * n / (int)r.w;
    return i < 0 ? 0 : (i >= n ? n - 1 : i);
}

void mui_tabs(rect_t r, const char *const *labels, const int *icons, const int *badges, int n, int cur){
    const mui_colors_t *c = mui_c();
    if(!ui_glass_panel(r.x, r.y, r.w, r.h, 0)) ui_fill(r, 0x121820);
    ui_fill((rect_t){ r.x, r.y, r.w, 1 }, c->divider);
    if(n <= 0) return;
    u32 step = r.w / (u32)n;
    for(int i = 0; i < n; i++){
        u32 cx = r.x + step * (u32)i + step / 2;
        int on = i == cur;
        u32 fg = on ? c->accent : c->text_faint;
        if(on) ui_rrect(cx - step * 2 / 5, r.y + 8, step * 4 / 5, 34, 17, c->accent_soft);
        ui_icon_scaled(icons[i], cx - 13, r.y + 13, 26, fg);
        u32 tw = ui_text_w(labels[i], 1);
        ui_text(cx - tw / 2, r.y + 48, labels[i], fg, 1);
        if(badges && badges[i] > 0){
            char t[8];
            ui_num((u32)(badges[i] > 99 ? 99 : badges[i]), t);
            u32 bw = ui_text_w(t, 1) + 10;
            ui_rrect(cx + 8, r.y + 6, bw, 18, 9, c->bad);
            ui_text(cx + 13, r.y + 7, t, 0xFFFFFF, 1);
        }
    }
}

/* ---- states ---- */
void mui_empty(rect_t r, int icon, const char *title, const char *body){
    const mui_colors_t *c = mui_c();
    int cx = (int)(r.x + r.w / 2), cy = (int)(r.y + r.h / 2);
    ui_disc(cx, cy - 46, 40, c->surface);
    if(icon >= 0) ui_icon_scaled(icon, (u32)(cx - 22), (u32)(cy - 68), 44, c->text_faint);
    mui_text(r, (u32)(cy + 6), title, c->text, m.t_body, MUI_CENTER);
    if(body) mui_text(r, (u32)(cy + 6 + (int)FONT_H * (int)m.t_body + 8), body, c->text_faint, m.t_label, MUI_CENTER);
}

void mui_meter(rect_t r, int level, u32 color){
    const mui_colors_t *c = mui_c();
    if(level < 0) level = 0;
    if(level > 255) level = 255;
    ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, c->outline);
    u32 w = r.w * (u32)level / 255;
    if(w) ui_rrect(r.x, r.y, w, r.h, r.h / 2, color);
}

void mui_duration(char *out, u32 seconds){
    u32 h = seconds / 3600, mn = (seconds / 60) % 60, s = seconds % 60;
    int i = 0;
    if(h){
        if(h >= 10) out[i++] = (char)('0' + h / 10);
        out[i++] = (char)('0' + h % 10);
        out[i++] = ':';
        out[i++] = (char)('0' + mn / 10);
    } else {
        if(mn >= 10) out[i++] = (char)('0' + mn / 10);
        out[i++] = (char)('0' + mn % 10);
    }
    if(h) out[i++] = (char)('0' + mn % 10);
    out[i++] = ':';
    out[i++] = (char)('0' + s / 10);
    out[i++] = (char)('0' + s % 10);
    out[i] = 0;
}

/* ---- scrolling ---- */
void mui_scroll_reset(mui_scroll_t *s){ s->y = 0; s->vy = 0; s->last = 0; s->dragging = 0; }
void mui_scroll_set_max(mui_scroll_t *s, int content_h, int view_h){
    s->max = content_h > view_h ? content_h - view_h : 0;
    if(s->y > s->max) s->y = s->max;
    if(s->y < 0) s->y = 0;
}
void mui_scroll_drag(mui_scroll_t *s, int dy){
    s->y += dy;
    s->vy = 0;                     /* the shell glides it after a flick */
    s->dragging = 1;
    if(s->y < 0) s->y = 0;
    if(s->y > s->max) s->y = s->max;
}
void mui_scroll_tick(mui_scroll_t *s){
    s->dragging = 0;
    if(!ui_anim_on){ s->vy = 0; return; }
    if(s->vy){
        s->y += s->vy;
        s->vy = s->vy * 7 / 10;                 /* friction */
        if(s->vy > -2 && s->vy < 2) s->vy = 0;
        if(s->y < 0){ s->y = 0; s->vy = 0; }
        if(s->y > s->max){ s->y = s->max; s->vy = 0; }
    }
}
void mui_scroll_bar(const mui_scroll_t *s, rect_t r){
    if(s->max <= 0) return;
    const mui_colors_t *c = mui_c();
    u32 track = r.h;
    u32 knob = track * track / (u32)(track + (u32)s->max);
    if(knob < 24) knob = 24;
    u32 at = (track - knob) * (u32)s->y / (u32)s->max;
    ui_rrect(r.x + r.w - 5, r.y + at, 3, knob, 2, c->outline);
}
