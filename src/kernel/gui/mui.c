/* mui.c — the mobile component kit. See include/amdroid/mui.h for what it is for. */
#include "amdroid/mui.h"
#include "amdroid/fb.h"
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

/* ---- surfaces ---- */
void mui_page(rect_t r){ ui_fill(r, mui_c()->bg); }

void mui_card(rect_t r, u32 radius, int pressed){
    const mui_colors_t *c = mui_c();
    if(!r.w || !r.h) return;
    ui_rrect(r.x, r.y, r.w, r.h, radius, pressed ? c->surface_hi : c->surface);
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
    const mui_colors_t *c = mui_c();
    u32 bg = c->surface, fg = c->text;
    switch(kind){
        case MUI_FILLED: bg = c->accent;      fg = c->on_accent; break;
        case MUI_TONAL:  bg = c->accent_soft; fg = c->accent;    break;
        case MUI_DANGER: bg = c->bad;         fg = 0xFFFFFF;     break;
        default:         bg = 0;              fg = c->accent;    break;
    }
    if(pressed) bg = bg ? ui_lerp(bg, 0xFFFFFF, 28) : c->surface_hi;
    if(bg) ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, bg);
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
    const mui_colors_t *c = mui_c();
    if(selected) ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, c->accent);
    else { ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, c->outline); ui_rrect(r.x + 1, r.y + 1, r.w - 2, r.h - 2, r.h / 2, c->bg); }
    u32 tw = ui_text_w(label, m.t_label);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + (r.h - FONT_H) / 2, label,
            selected ? c->on_accent : c->text_dim, m.t_label);
}

void mui_switch(rect_t r, int on){
    const mui_colors_t *c = mui_c();
    u32 h = r.h, w = r.w;
    ui_rrect(r.x, r.y, w, h, h / 2, on ? c->accent : c->outline);
    int kr = (int)h / 2 - 4;
    int kx = on ? (int)(r.x + w - h / 2) : (int)(r.x + h / 2);
    ui_disc(kx, (int)(r.y + h / 2), kr, on ? c->on_accent : c->text_dim);
}

void mui_slider(rect_t r, int v, int lo, int hi){
    const mui_colors_t *c = mui_c();
    if(hi <= lo) hi = lo + 1;
    if(v < lo) v = lo;
    if(v > hi) v = hi;
    u32 track = 6, ty = r.y + r.h / 2 - track / 2;
    u32 fill = (u32)((v - lo) * (int)r.w / (hi - lo));
    ui_rrect(r.x, ty, r.w, track, track / 2, c->outline);
    if(fill) ui_rrect(r.x, ty, fill, track, track / 2, c->accent);
    ui_disc((int)(r.x + fill), (int)(r.y + r.h / 2), 11, c->accent);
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
    const mui_colors_t *c = mui_c();
    ui_rrect(r.x, r.y, r.w, r.h, 14, focused ? c->accent : c->outline);
    ui_rrect(r.x + 2, r.y + 2, r.w - 4, r.h - 4, 12, c->surface);
    u32 pad = 14;
    if(label && label[0]) ui_text(r.x + pad, r.y + 8, label, focused ? c->accent : c->text_faint, 1);
    u32 ty = label && label[0] ? r.y + 8 + FONT_H + 4 : r.y + (r.h - FONT_H * m.t_body) / 2;
    if(text && text[0]) mui_text_fit(r.x + pad, ty, r.w - pad * 2 - 12, text, c->text, m.t_body);
    else if(!focused) ui_text(r.x + pad, ty, "-", c->text_faint, m.t_body);
    if(focused && caret){
        u32 tw = text ? ui_text_w(text, m.t_body) : 0;
        u32 cx = r.x + pad + tw;
        if(cx < r.x + r.w - pad) ui_fill((rect_t){ cx + 2, ty, 2, FONT_H * m.t_body }, c->accent);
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
