/* ui.c — immediate-mode widgets for Fuss window apps, drawn with the OS's own
 * mui painters (the same glass look as the built-in screens) into the app's canvas.
 *
 * One frame of an app looks like:
 *
 *     while true {
 *         ui_begin()
 *         ui_appbar("Music")
 *         ui_label("Volume")
 *         vol = ui_slider("vol", 0, 100, vol)
 *         if ui_button("Play") { ... }
 *         ui_end()
 *         fb_present()
 *         sleep_ms(16)
 *     }
 *
 * Layout is a cursor: widgets are placed in the current column/row container and
 * advance it. ui_col()/ui_row() push a container, ui_end() pops it, ui_card() is a
 * column with a card background behind its children. A widget takes the container's
 * full width in a column, or its natural width in a row; ui_button() returns 1 on
 * the frame its press lands, ui_slider()/ui_toggle()/ui_list()/ui_tabs() return the
 * (possibly changed) value, ui_textfield() returns the edited text while it has the
 * focus (ask ui_editing() before feeding poll_key() the frame's keys yourself).
 * The pointer comes from the desktop (hover, press, drag); values live in the
 * program's own variables — this file only owns transient state (focus, drag,
 * list scroll) keyed by the widget id string.
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/fb.h"
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include "amdroid/keyboard.h"
#include "amdroid/serial.h"
#include "amdroid/mouse.h"
#include "amdroid/timer.h"
#include "amdroid/kmath.h"
#include <string.h>

#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n

#define UI_MAXC   8
#define UI_MAXAUX 32
#define UI_SENTINEL 0xFFFFFFFFu   /* scratch pixels not painted by children */

typedef struct {
    int x, y, w;                  /* container box (before pad) */
    int cx, cy;                   /* cursor */
    int row_h;                    /* tallest child in a row */
    int pad, gap, is_row, is_card;
    int depth;                    /* card scratch depth, -1 when not a card */
    mui_style_t style;            /* container default style (ui_style); inherited by children */
} Ctn;

typedef struct { char id[32]; int scroll; int last_my; } Aux;

/* one app-driven animation: the ENGINE owns the clock/state, the APP picks the
 * target, duration and easing every frame (ui_tween/ui_glide below). */
typedef struct {
    char id[32];
    double from, to, cur;
    u32 t0, last;          /* start / last-call, in ms (timer_ticks is 100 Hz) */
    int dur_ms, ease, init;
} AnimSt;

typedef struct Ui {
    void *owner;
    Ctn st[UI_MAXC];
    int ns;
    int mx, my, down, pdown, pressed, released;
    u32 frame;
    int cw, ch;
    char focus_id[32], drag_id[32];
    char field_id[32];
    char field_buf[256];
    int field_dirty;
    Aux aux[UI_MAXAUX];
    int naux;
    AnimSt anims[24];
    int nanims;
    u32 *scr[4];
    int nscr;
    int scroll, scroll_max, content_h;   /* the root column scrolls (wheel / PgUp / PgDn) */
    int bar_top;                         /* pinned appbar height this frame (0: none) */
    int clip_n;                          /* ui_clip stack depth */
    int clip_x[8], clip_y[8], clip_w[8], clip_h[8];
    int canvas_open;                      /* ui_canvas window is 1 while drawing into scratch */
    int canvas_x, canvas_y, canvas_w, canvas_h, canvas_dep;
} Ui;

static Ui *uis[6];
static int nuis;

static void cpy32(char *dst, const char *src){
    int i = 0;
    if(src) while(src[i] && i < 31){ dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static Ui *ui_of(void *owner){
    for(int i = 0; i < nuis; i++) if(uis[i]->owner == owner) return uis[i];
    if(nuis >= (int)(sizeof uis / sizeof uis[0])) fz_die("too many ui programs");
    Ui *u = kcalloc(1, sizeof *u);
    if(!u) fz_die("out of memory");
    u->owner = owner;
    u->mx = u->my = -1;
    uis[nuis++] = u;
    return u;
}

void ui_release(void *owner){
    for(int i = 0; i < nuis; i++) if(uis[i]->owner == owner){
        for(int k = 0; k < 4; k++) if(uis[i]->scr[k]) kfree(uis[i]->scr[k]);
        kfree(uis[i]);
        uis[i] = uis[--nuis];
        return;
    }
}

static Ui *ui_cur(void){ return ui_of(fz_task_cur); }

static Aux *aux_of(Ui *u, const char *id){
    for(int i = 0; i < u->naux; i++) if(!strcmp(u->aux[i].id, id)) return &u->aux[i];
    if(u->naux >= UI_MAXAUX) return &u->aux[0];          /* pool full: share the first slot */
    Aux *a = &u->aux[u->naux++];
    memset(a, 0, sizeof *a);
    cpy32(a->id, id);
    return a;
}

static void need_str(Val v, const char *what){
    if(v.t != V_STR) fz_die("%s expects a string", what);
}

/* ---- animation engine: easings + per-id tweens (app decides, engine times) ---- */
static double ease_val(double t, int kind){
    if(t < 0) t = 0;
    if(t > 1) t = 1;
    if(kind == 1){ double u = 1 - t; return 1 - u * u * u; }              /* ease-out cubic */
    if(kind == 2){                                                        /* ease-in-out cubic */
        if(t < 0.5) return 4 * t * t * t;
        double u = -2 * t + 2; return 1 - u * u * u / 2;
    }
    if(kind == 3){ double u = t - 1, c = 1.70158; return 1 + (c + 1) * u * u * u + c * u * u; } /* ease-out back */
    if(kind == 4){                                                        /* ease-out bounce */
        if(t < 1 / 2.75) return 7.5625 * t * t;
        if(t < 2 / 2.75){ t -= 1.5 / 2.75; return 7.5625 * t * t + 0.75; }
        if(t < 2.5 / 2.75){ t -= 2.25 / 2.75; return 7.5625 * t * t + 0.9375; }
        t -= 2.625 / 2.75; return 7.5625 * t * t + 0.984375;
    }
    return t;                                                             /* 0 = linear */
}
static AnimSt *anim_of(Ui *u, const char *id){
    for(int i = 0; i < u->nanims; i++) if(!strcmp(u->anims[i].id, id)) return &u->anims[i];
    if(u->nanims >= (int)(sizeof u->anims / sizeof u->anims[0])) return &u->anims[0];
    AnimSt *a = &u->anims[u->nanims++];
    memset(a, 0, sizeof *a);
    cpy32(a->id, id);
    return a;
}
static u32 anim_now_ms(void){ return (u32)(timer_ticks() * 10); }
static double anim_tween(Ui *u, const char *id, double target, int dur_ms, int ease){
    AnimSt *a = anim_of(u, id);
    u32 now = anim_now_ms();
    if(!a->init){ a->init = 1; a->from = a->cur = target; a->to = target; a->t0 = a->last = now; a->dur_ms = dur_ms; a->ease = ease; return a->cur; }
    if(target != a->to || dur_ms != a->dur_ms || ease != a->ease){
        a->from = a->cur; a->to = target; a->t0 = now; a->dur_ms = dur_ms; a->ease = ease;
    }
    a->last = now;
    if(a->dur_ms <= 0){ a->cur = a->to; return a->cur; }
    double t = (double)(now - a->t0) / (double)a->dur_ms;
    if(t >= 1){ a->cur = a->to; return a->cur; }
    a->cur = a->from + (a->to - a->from) * ease_val(t, a->ease);
    return a->cur;
}
static void arc_stamp(int cx, int cy, int rx, int ry, double deg, int thick, u32 color){
    double t = deg * 0.017453292519943295;
    int x = (int)(cx + rx * kcos(t) + 0.5), y = (int)(cy + ry * ksin(t) + 0.5);
    if(thick <= 1) fb_putpixel((u32)x, (u32)y, color);
    else ui_disc(x, y, thick / 2, color);
}
static void draw_arc(int cx, int cy, int rx, int ry, double a0, double a1, int thick, u32 color){
    double sweep = a1 - a0;
    int steps = (int)(sweep < 0 ? -sweep : sweep) * 2;
    if(steps < 8) steps = 8;
    if(steps > 720) steps = 720;
    for(int i = 0; i <= steps; i++) arc_stamp(cx, cy, rx, ry, a0 + sweep * i / steps, thick, color);
}
static int inside(Ui *u, rect_t r){ return u->mx >= (int)r.x && u->mx < (int)(r.x + r.w) && u->my >= (int)r.y && u->my < (int)(r.y + r.h); }
static int hit(Ui *u, rect_t r){ return u->pressed && inside(u, r); }

static Val bi_ui_begin(Val *a, int n);
/* place a widget of natural size (want_w <= 0: take the column width) and advance */
static rect_t place(Ui *u, int want_w, int want_h){
    if(u->ns == 0){ Val z = {0}; bi_ui_begin(&z, 0); }
    Ctn *c = &u->st[u->ns - 1];
    rect_t r;
    if(c->is_row){
        r = (rect_t){ (u32)c->cx, (u32)(c->y + c->pad), (u32)(want_w > 0 ? want_w : c->w - c->pad * 2), (u32)want_h };
        c->cx += r.w + c->gap;
        if(want_h > c->row_h) c->row_h = want_h;
    } else {
        /* fully above the visible area (the screen top, or the pinned appbar): place nothing */
        int hide_top = (c == &u->st[0]) ? u->bar_top : 0;
        if(c->cy + want_h <= hide_top){ c->cy += want_h + c->gap; return (rect_t){ (u32)(c->x + c->pad), 0, (u32)(want_w > 0 ? want_w : c->w - c->pad * 2), 0 }; }
        r = (rect_t){ (u32)(c->x + c->pad), (u32)c->cy, (u32)(want_w > 0 ? want_w : c->w - c->pad * 2), (u32)want_h };
        c->cy += want_h + c->gap;
        if(c == &u->st[0]){
            int bottom = (int)r.y + u->scroll + want_h;
            if(bottom > u->content_h) u->content_h = bottom;
        }
    }
    return r;
}
static Ctn *push_ctn(Ui *u, int is_row, int is_card){
    if(u->ns >= UI_MAXC) fz_die("ui containers nested too deep");
    Ctn *p = &u->st[u->ns - 1], *c = &u->st[u->ns++];
    memset(c, 0, sizeof *c);
    c->is_row = is_row; c->is_card = is_card; c->depth = -1;
    c->pad = p->pad; c->gap = p->gap; c->style = p->style;
    if(is_row){
        c->x = p->cx; c->y = p->cy; c->w = p->w - p->pad * 2 - (p->cx - p->x - p->pad);
        c->cx = c->x; c->cy = c->y + c->pad;
    } else {
        c->x = p->x + p->pad; c->y = p->cy;
        c->w = is_card ? p->w - p->pad * 2 : p->w - p->pad * 2;
        c->cx = c->x; c->cy = c->y + c->pad;
    }
    return c;
}
/* the height/width a container consumed, for advancing its parent */
static void ctn_extent(Ctn *c, int *ew, int *eh){
    if(c->is_row){ *ew = c->cx - c->x - (c->gap ? 0 : 0); *eh = c->row_h + c->pad * 2; }
    else { *ew = c->w; *eh = (c->cy - (c->gap ? c->gap : 0)) - c->y + c->pad; }
}
static void pop_advance(Ui *u){
    Ctn *c = &u->st[u->ns - 1];
    int ew, eh;
    ctn_extent(c, &ew, &eh);
    u->ns--;
    Ctn *p = &u->st[u->ns - 1];
    if(p->is_row){
        if(eh > p->row_h) p->row_h = eh;
        p->cx = c->x + ew + p->gap;
    } else {
        int ny = c->y + eh + p->gap;
        if(ny > p->cy) p->cy = ny;
        if(p == &u->st[0]){
            int bottom = c->y + u->scroll + eh;
            if(bottom > u->content_h) u->content_h = bottom;
        }
    }
}

/* ---- pointer + keys ---- */
static int ckback = -1;                    /* console-mode key pushback */
static int ui_getkey(void){
    if(fz_task_cur) return fz_task_key();
    if(ckback >= 0){ int c = ckback; ckback = -1; return c; }
    if(serial_has_input()) return serial_getc();
    if(keyboard_has_input()) return keyboard_getchar();
    return -1;
}
static void ui_ungetkey(int c){
    if(fz_task_cur) fz_task_key_unget(c);
    else if(ckback < 0) ckback = c;
}
/* wheel steps arrive as keys 150/151 (appwin), PgUp/PgDn scroll too; every other
 * key goes straight back for the program's own poll_key() */
static void scroll_drain(Ui *u){
    for(;;){
        int c = ui_getkey();
        if(c < 0) return;
        if(c == 151) u->scroll += 48;
        else if(c == 150) u->scroll -= 48;
        else if(c == 0x89) u->scroll += u->ch * 7 / 8;
        else if(c == 0x88) u->scroll -= u->ch * 7 / 8;
        else { ui_ungetkey(c); return; }
    }
}
static void mouse_snapshot(Ui *u){
    if(fz_task_cur){
        fz_task_mouse_state(&u->mx, &u->my, &u->down);
    } else {
        static int lx = -1, ly = -1, init;
        mouse_event_t ev;
        int pressed = 0, got = 0;
        if(!init){ lx = (int)fb_width() / 2; ly = (int)fb_height() / 2; init = 1; }
        if(mouse_poll(&ev)){
            got = 1; pressed = ev.pressed;
            if(ev.abs){ lx = (int)((long)ev.ax * (long)(fb_width() - 1) / 32767); ly = (int)((long)ev.ay * (long)(fb_height() - 1) / 32767); }
            else {
                lx += ev.dx; ly += ev.dy;
                if(lx < 0) lx = 0; if(ly < 0) ly = 0;
                if(lx >= (int)fb_width()) lx = (int)fb_width() - 1;
                if(ly >= (int)fb_height()) ly = (int)fb_height() - 1;
            }
            u->down = (ev.btns & 1) ? 1 : 0;
            if(ev.pressed & 1) u->down = 1;
        }
        u->mx = lx; u->my = ly;
        if(got) fz_cons_mouse_note(lx, ly, u->down, pressed);   /* keep lib.c's raw mouse_* in step */
    }
    u->pressed = u->down && !u->pdown;
    u->released = !u->down && u->pdown;
    u->pdown = u->down;
}

/* ---- widgets ---- */
static void clip_apply(Ui *u);               /* defined with ui_clip below */
BI(ui_begin){
    UNUSED_ARGS;
    if(!fb_ready()) fz_die("ui_begin needs graphics (fb_ready is 0)");
    Ui *u = ui_cur();
    u->cw = (int)fb_width(); u->ch = (int)fb_height();
    if(u->scroll < 0) u->scroll = 0;
    if(u->scroll > u->scroll_max) u->scroll = u->scroll_max;
    scroll_drain(u);
    if(u->scroll < 0) u->scroll = 0;
    if(u->scroll > u->scroll_max) u->scroll = u->scroll_max;
    mouse_snapshot(u);
    u->frame++;
    u->content_h = 0;
    u->clip_n = 0; u->bar_top = 0; fb_clear_clip();
    mui_begin((rect_t){ 0, 0, (u32)u->cw, (u32)u->ch });
    mui_page((rect_t){ 0, 0, (u32)u->cw, (u32)u->ch });
    u->ns = 0;
    Ctn *root = &u->st[u->ns++];
    memset(root, 0, sizeof *root);
    { mui_style_t d = MUI_STYLE_DEFAULT; root->style = d; }
    root->x = root->y = 0; root->w = u->cw;
    root->cx = root->pad = mui_m()->gut ? (int)mui_m()->gut : 14;
    root->cy = root->pad - u->scroll;
    root->gap = (int)mui_m()->gap;
    if(root->gap < 6) root->gap = 10;
    return fz_num(0);
}
BI(ui_end){
    UNUSED_ARGS;
    Ui *u = ui_cur();
    if(u->ns <= 1){
        /* the frame's end: work out how far the root column can scroll, draw the bar */
        if(u->bar_top){ u->clip_n = 0; u->bar_top = 0; clip_apply(u); }   /* unclip the content below the appbar */
        int pad = u->ns ? u->st[0].pad : 14;
        u->scroll_max = u->content_h - u->ch + pad;
        if(u->scroll_max < 0) u->scroll_max = 0;
        if(u->scroll > u->scroll_max) u->scroll = u->scroll_max;
        if(u->scroll_max > 0){
            mui_scroll_t s;
            memset(&s, 0, sizeof s);
            s.y = u->scroll; s.max = u->scroll_max;
            mui_scroll_bar(&s, (rect_t){ 0, 0, (u32)u->cw, (u32)u->ch });
        }
        return fz_num(0);
    }
    Ctn *c = &u->st[u->ns - 1];
    if(c->is_card){
        /* the card's children were painted into the scratch: bg first, then the pixels */
        int dep = c->depth;
        int x = c->x, y = c->y, w = c->w, h = (c->cy - (c->gap ? c->gap : 0)) - c->y + c->pad;
        u32 *scr = (dep >= 0 && dep < 4) ? u->scr[dep] : NULL;
        pop_advance(u);
        fb_target_screen();
        { mui_style_t cs = c->style;
          if(cs.bg >= 0 || cs.grad2 >= 0 || cs.border >= 0 || cs.shadow > 0 || cs.radius >= 0)
              mui_card_ex((rect_t){ (u32)x, (u32)y, (u32)w, (u32)h }, mui_m()->r_card, 0, &cs);
          else mui_card((rect_t){ (u32)x, (u32)y, (u32)w, (u32)h }, mui_m()->r_card, 0); }
        if(scr){
            u32 *dst = fb_target_buf();
            int sw = u->cw;
            for(int yy = y; yy < y + h && yy < u->ch; yy++) if(yy >= 0 && yy >= u->bar_top)
                for(int xx = x; xx < x + w && xx < sw; xx++) if(xx >= 0){
                    u32 v = scr[yy * sw + xx];
                    if(v != UI_SENTINEL) dst[yy * sw + xx] = v;
                }
            { int ty = y < u->bar_top ? u->bar_top : y; if(ty < 0) ty = 0;
              if(h > 0 && y + h > ty) fb_touch_range((u32)ty, (u32)(y + h)); }
        }
        u->nscr = dep < 0 ? u->nscr : dep;
        return fz_num(0);
    }
    pop_advance(u);
    return fz_num(0);
}
static Val cont_begin(Val *a, int n, int is_row, int is_card){
    (void)a; (void)n;
    Ui *u = ui_cur();
    if(u->ns == 0){ Val z = {0}; bi_ui_begin(&z, 0); }
    if(is_card){
        if(u->nscr >= 3) fz_die("ui_card nested too deep");
        int dep = u->nscr++;
        if(!u->scr[dep]){
            size_t bytes = (size_t)u->cw * (size_t)u->ch * 4;
            u->scr[dep] = kmalloc(bytes);
            if(!u->scr[dep]) fz_die("ui_card: out of memory");
        }
        size_t np = (size_t)u->cw * (size_t)u->ch;
        for(size_t i = 0; i < np; i++) u->scr[dep][i] = UI_SENTINEL;
        Ctn *c = push_ctn(u, 0, 1);
        c->depth = dep;
        fb_target(u->scr[dep], (u32)u->cw, (u32)u->ch);
    } else push_ctn(u, is_row, 0);
    return fz_num(0);
}
BI(ui_col){ return cont_begin(a, n, 0, 0); }
BI(ui_row){ return cont_begin(a, n, 1, 0); }
BI(ui_card){ return cont_begin(a, n, 0, 1); }
BI(ui_pad){ Ui *u = ui_cur(); if(u->ns) u->st[u->ns - 1].pad = (int)fz_numof(a[0]); return fz_num(0); }
BI(ui_gap){ Ui *u = ui_cur(); if(u->ns) u->st[u->ns - 1].gap = (int)fz_numof(a[0]); return fz_num(0); }
BI(ui_space){
    Ui *u = ui_cur(); int px = (int)fz_numof(a[0]);
    Ctn *c = &u->st[u->ns - 1];
    if(c->is_row){ c->cx += px; } else c->cy += px;
    return fz_num(0);
}
BI(ui_sep){
    Ui *u = ui_cur();
    rect_t r = place(u, 0, 9);
    ui_fill((rect_t){ r.x, r.y + 4, r.w, 1 }, mui_c()->divider);
    return fz_num(0);
}
static Ctn *top_ctn(Ui *u){
    if(u->ns == 0) return NULL;
    return &u->st[u->ns - 1];
}
/* trailing style args: fg,bg,border,radius,grad2,shadow (any prefix; missing = -1).
 * Explicit args win; an -1/absent field inherits the container style. */
static mui_style_t style_from(Ui *u, Val *a, int n, int first){
    mui_style_t d = MUI_STYLE_DEFAULT;
    Ctn *t = top_ctn(u);
    mui_style_t s = t ? t->style : d;
    for(int i = 0; i < 6; i++){
        int idx = first + i;
        if(idx < n){
            double v = fz_numof(a[idx]);
            int *f = i == 0 ? &s.fg : i == 1 ? &s.bg : i == 2 ? &s.border : i == 3 ? &s.radius : i == 4 ? &s.grad2 : &s.shadow;
            *f = v < 0 ? -1 : (int)v;
        }
    }
    return s;
}
BI(ui_label){
    Ui *u = ui_cur();
    need_str(a[0], "ui_label()");
    int scale = n > 1 ? (int)fz_numof(a[1]) : 1;
    if(scale < 1) scale = 1;
    const char *s = fz_tostr(a[0]);
    int tw = (int)ui_text_w(s, (u32)scale), th = FONT_H * scale + 4;
    rect_t r = place(u, tw, th);
    mui_style_t st = style_from(u, a, n, 2);
    u32 fg = st.fg >= 0 ? (u32)st.fg : mui_c()->text;
    if(st.bg >= 0){
        u32 rad = st.radius >= 0 ? (u32)st.radius : 0;
        if(st.grad2 >= 0) mui_grad_rect(r, rad, (u32)st.bg, (u32)st.grad2);
        else mui_rrect_b(r, rad, (u32)st.bg, st.border);
    }
    ui_text(r.x, r.y + 2, s, fg, (u32)scale);
    return fz_num(0);
}
BI(ui_section){
    Ui *u = ui_cur();
    need_str(a[0], "ui_section()");
    int th = FONT_H * mui_m()->t_label + 12;
    rect_t r = place(u, 0, th);
    mui_section(r, r.y, fz_tostr(a[0]));
    return fz_num(0);
}
BI(ui_button){
    Ui *u = ui_cur();
    need_str(a[0], "ui_button()");
    int kind = n > 1 ? (int)fz_numof(a[1]) : MUI_FILLED;
    const char *s = fz_tostr(a[0]);
    int tw = (int)ui_text_w(s, mui_m()->t_body);
    int w = tw > 0 ? tw + 36 : 90;
    rect_t r = place(u, w, 40);
    int hov = inside(u, r);
    mui_style_t st = style_from(u, a, n, 2);
    mui_button_ex(r, s, kind, hov && u->down, &st);
    return fz_num(hit(u, r) ? 1 : 0);
}
BI(ui_chip){
    Ui *u = ui_cur();
    need_str(a[0], "ui_chip()");
    int sel = n > 1 ? (int)fz_numof(a[1]) : 0;
    const char *s = fz_tostr(a[0]);
    int w = (int)ui_text_w(s, mui_m()->t_label) + 32;
    rect_t r = place(u, w, 36);
    mui_style_t st = style_from(u, a, n, 2);
    mui_chip_ex(r, s, sel, &st);
    return fz_num(hit(u, r) ? 1 : 0);
}
BI(ui_slider){
    Ui *u = ui_cur();
    need_str(a[0], "ui_slider()");
    const char *id = fz_tostr(a[0]);
    double lo = fz_numof(a[1]), hi = fz_numof(a[2]), val = fz_numof(a[3]);
    if(hi <= lo) hi = lo + 1;
    rect_t r = place(u, 0, 32);
    if(u->pressed && inside(u, r)) cpy32(u->drag_id, id);
    if(!strcmp(u->drag_id, id) && u->down && u->mx >= (int)r.x){
        double t = (double)(u->mx - (int)r.x) / (double)r.w;
        if(t < 0) t = 0; if(t > 1) t = 1;
        val = lo + t * (hi - lo);
    }
    if(u->released && !strcmp(u->drag_id, id)) u->drag_id[0] = 0;
    int iv = (int)((val - lo) * 1000.0 / (hi - lo) + 0.5);
    mui_style_t st = style_from(u, a, n, 4);
    mui_slider_ex(r, iv, 0, 1000, &st);
    return fz_num(val);
}
BI(ui_toggle){
    Ui *u = ui_cur();
    need_str(a[0], "ui_toggle()");
    rect_t r = place(u, 54, 32);
    mui_style_t st = style_from(u, a, n, 2);
    mui_switch_ex(r, fz_numof(a[1]) != 0, &st);
    if(hit(u, r)) return fz_num(fz_numof(a[1]) != 0 ? 0 : 1);
    return a[1];
}
/* a labelled bar, 0..100: display only (a loading or progress readout) */
BI(ui_progress){
    Ui *u = ui_cur();
    need_str(a[0], "ui_progress()");
    const char *s = fz_tostr(a[0]);
    int val = (int)fz_numof(a[1]);
    if(val < 0) val = 0;
    if(val > 100) val = 100;
    rect_t r = place(u, 0, 48);
    const mui_colors_t *c = mui_c();
    u32 lab_fg = c->text, track_c = c->surface_hi, fill_c = c->accent;
    /* trailing fg,bg,fill override the label colour, track and value fill */
    if(n > 2 && fz_numof(a[2]) >= 0) lab_fg = (u32)(long long)fz_numof(a[2]) & 0xFFFFFFu;
    if(n > 3 && fz_numof(a[3]) >= 0) track_c = (u32)(long long)fz_numof(a[3]) & 0xFFFFFFu;
    if(n > 4 && fz_numof(a[4]) >= 0) fill_c = (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu;
    ui_text(r.x, r.y + 2, s, lab_fg, mui_m()->t_label);
    rect_t bar = { r.x, r.y + 32, r.w, 10 };
    ui_rrect(bar.x, bar.y, bar.w, bar.h, 5, track_c);
    /* the fill glides to its value (built-in animation; first sight snaps) */
    char pid[32]; pid[0] = 'P'; pid[1] = ':'; pid[2] = 0;
    for(int i = 0; s[i] && i < 29; i++){ pid[2 + i] = s[i]; pid[3 + i] = 0; }
    double dv = anim_tween(u, pid, val, 350, 1);
    int ival = (int)(dv + 0.5);
    if(ival < 0) ival = 0;
    if(ival > 100) ival = 100;
    u32 fw = (u32)((u64)bar.w * (u32)ival / 100);
    if(fw > 0) ui_rrect(bar.x, bar.y, fw < 10 ? 10 : fw, bar.h, 5, fill_c);
    return fz_num(0);
}
/* a box + label that flips 0/1 when tapped, like ui_toggle but in list-form style */
BI(ui_checkbox){
    Ui *u = ui_cur();
    need_str(a[0], "ui_checkbox()");
    const char *s = fz_tostr(a[0]);
    int on = fz_numof(a[1]) != 0;
    int tw = (int)ui_text_w(s, mui_m()->t_body);
    rect_t r = place(u, 28 + 8 + tw, 32);
    const mui_colors_t *c = mui_c();
    /* trailing fg,bg,accent override text, off-box and on-box/check colours */
    u32 lab_fg = c->text, off_c = c->surface_hi, on_c = c->accent, mark_c = c->on_accent;
    if(n > 2 && fz_numof(a[2]) >= 0) lab_fg = (u32)(long long)fz_numof(a[2]) & 0xFFFFFFu;
    if(n > 3 && fz_numof(a[3]) >= 0) off_c = (u32)(long long)fz_numof(a[3]) & 0xFFFFFFu;
    if(n > 4 && fz_numof(a[4]) >= 0){ on_c = (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu; }
    ui_rrect(r.x, r.y + 6, 20, 20, 5, on ? on_c : off_c);
    if(on) ui_rrect(r.x + 5, r.y + 11, 10, 10, 2, mark_c);
    ui_text(r.x + 28, r.y + 8, s, lab_fg, mui_m()->t_body);
    if(hit(u, r)) return fz_num(on ? 0 : 1);
    return a[1];
}
/* a picture placeholder: a framed box with a caption (drop a real image in by hand later) */
BI(ui_image){
    Ui *u = ui_cur();
    need_str(a[0], "ui_image()");
    const char *s = fz_tostr(a[0]);
    rect_t r = place(u, 0, 116);
    const mui_colors_t *c = mui_c();
    ui_rrect(r.x, r.y, r.w, r.h, 12, c->surface_hi);
    ui_disc((int)(r.x + r.w - 34), (int)(r.y + 30), 10, c->accent_soft);
    ui_rrect(r.x + 10, r.y + r.h - 42, r.w - 20, 24, 8, c->accent_soft);
    u32 tw = ui_text_w(s, mui_m()->t_label);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + r.h - 28, s, c->text_dim, mui_m()->t_label);
    return fz_num(0);
}
BI(ui_textfield){
    Ui *u = ui_cur();
    need_str(a[0], "ui_textfield()"); need_str(a[1], "ui_textfield()");
    const char *id = fz_tostr(a[0]);
    const char *text = fz_tostr(a[1]);
    rect_t r = place(u, 0, 56);
    int focused = !strcmp(u->focus_id, id);
    if(u->pressed && inside(u, r) && !focused){
        cpy32(u->focus_id, id);
        cpy32(u->field_id, id);
        { int fi = 0; while(text[fi] && fi < (int)sizeof u->field_buf - 1){ u->field_buf[fi] = text[fi]; fi++; } u->field_buf[fi] = 0; }
        u->field_dirty = 0;
        focused = 1;
    }
    if(focused){
        int len = (int)strlen(u->field_buf);
        int c;
        while((c = ui_getkey()) >= 0){
            if(c == 27){ u->focus_id[0] = 0; focused = 0; break; }
            if(c == '\n' || c == '\r'){ u->focus_id[0] = 0; focused = 0; break; }
            if(c == 8 || c == 127){ if(len > 0){ u->field_buf[--len] = 0; u->field_dirty = 1; } }
            else if(c >= 32 && c < 127 && len < (int)sizeof u->field_buf - 1){ u->field_buf[len++] = (char)c; u->field_buf[len] = 0; u->field_dirty = 1; }
        }
        mui_style_t st = style_from(u, a, n, 2);
        mui_field_ex(r, "", u->field_buf, focused, focused && ((u->frame / 30) % 2 == 0), &st);
        return fz_strv(fz_strdup(u->field_buf));
    }
    if(u->pressed && !inside(u, r) && u->focus_id[0] && !strcmp(u->focus_id, id)) u->focus_id[0] = 0;
    { mui_style_t st = style_from(u, a, n, 2);
      mui_field_ex(r, "", text, 0, 0, &st); }
    return a[1];
}
BI(ui_editing){ Ui *u = ui_cur(); return fz_num(u->focus_id[0] ? 1 : 0); }
BI(ui_list){
    Ui *u = ui_cur();
    need_str(a[0], "ui_list()");
    if(a[1].t != V_ARR) fz_die("ui_list() expects an array of strings");
    const char *id = fz_tostr(a[0]);
    int sel = (int)fz_numof(a[2]);
    int nrow = a[1].a->len;
    int rowh = (int)mui_m()->row_h;
    int want_h = n > 3 ? (int)fz_numof(a[3]) : rowh * 6;
    int maxh = rowh * nrow;
    if(want_h > maxh) want_h = maxh;
    if(want_h <= 0) want_h = rowh;
    rect_t r = place(u, 0, want_h + 4);
    Aux *ax = aux_of(u, id);
    int maxscroll = maxh - want_h;
    if(ax->scroll < 0) ax->scroll = 0;
    if(ax->scroll > maxscroll) ax->scroll = maxscroll;
    /* keep the selection in view */
    if(sel >= 0 && sel < nrow){
        int top = sel * rowh - ax->scroll;
        if(top < 0) ax->scroll = sel * rowh;
        else if(top + rowh > want_h) ax->scroll = sel * rowh + rowh - want_h;
        if(ax->scroll < 0) ax->scroll = 0;
        if(ax->scroll > maxscroll) ax->scroll = maxscroll;
    }
    int ret = sel;
    int down_in = u->down && inside(u, r);
    if(down_in && u->pressed) cpy32(u->drag_id, id);
    if(!strcmp(u->drag_id, id)){
        if(u->down && u->my >= 0){
            if(ax->last_my >= 0 && inside(u, r)){
                ax->scroll -= (u->my - ax->last_my);
                if(ax->scroll < 0) ax->scroll = 0;
                if(ax->scroll > maxscroll) ax->scroll = maxscroll;
            }
            ax->last_my = u->my;
        } else { u->drag_id[0] = 0; ax->last_my = -1; }
    }
    /* background + rows */
    mui_card(r, mui_m()->r_card, 0);
    int first = ax->scroll / rowh;
    for(int i = first; i < nrow; i++){
        int ry = (int)r.y + 2 + i * rowh - ax->scroll;
        if(ry + rowh < (int)r.y || ry >= (int)r.y + want_h) continue;
        Val it = a[1].a->items[i];
        mui_row_t row;
        memset(&row, 0, sizeof row);
        row.title = it.t == V_STR ? (const char *)it.s : fz_tostr(it);
        row.selected = (i == sel);
        mui_row((rect_t){ r.x + 2, (u32)ry, r.w - 4, (u32)rowh }, &row);
    }
    if(u->pressed && inside(u, r)){
        int idx = (ax->scroll + (u->my - (int)r.y - 2)) / rowh;
        if(idx >= 0 && idx < nrow) ret = idx;
    }
    return fz_num((double)ret);
}
BI(ui_tabs){
    Ui *u = ui_cur();
    need_str(a[0], "ui_tabs()");
    if(a[1].t != V_ARR) fz_die("ui_tabs() expects an array of labels");
    int cur = (int)fz_numof(a[2]);
    int nlab = a[1].a->len;
    if(nlab <= 0) return fz_num((double)cur);
    rect_t r = place(u, 0, (int)mui_m()->tabs_h);
    const char *labels[16];
    int icons[16] = {0}, badges[16] = {0};
    int nl = nlab > 16 ? 16 : nlab;
    for(int i = 0; i < nl; i++){
        Val it = a[1].a->items[i];
        labels[i] = it.t == V_STR ? (const char *)it.s : fz_tostr(it);
        icons[i] = -1;
    }
    mui_tabs(r, labels, icons, badges, nl, cur);
    int hit_i = mui_tabs_hit(r, nl, u->mx, u->my);
    if(u->pressed && hit_i >= 0) return fz_num((double)hit_i);
    return fz_num((double)cur);
}
BI(ui_appbar){
    Ui *u = ui_cur();
    need_str(a[0], "ui_appbar()");
    int act1 = n > 1 ? (int)fz_numof(a[1]) : -1;
    int act2 = n > 2 ? (int)fz_numof(a[2]) : -1;
    if(u->ns == 0){ Val z = {0}; bi_ui_begin(&z, 0); }
    int bh = (int)mui_m()->bar_h;
    rect_t r = { 0, 0, (u32)u->cw, (u32)bh };
    mui_appbar(r, fz_tostr(a[0]), 1, act1, act2);
    Ctn *root = &u->st[0];
    if(!u->bar_top){
        /* The bar is pinned: content starts just under it and scrolls up beneath it.
         * (Resetting the cursor to bh here used to throw the scroll offset away, so
         * PgUp/PgDn and the wheel never moved an appbar page.) Clip the content to
         * below the bar while it draws; ui_end (root) takes the clip off again. */
        if(root->cy < bh) root->cy = bh - u->scroll;
        u->bar_top = bh;
        if(u->clip_n == 0 && bh > 0 && bh < u->ch){
            u->clip_x[0] = 0; u->clip_y[0] = bh;
            u->clip_w[0] = u->cw; u->clip_h[0] = u->ch - bh;
            u->clip_n = 1;
            clip_apply(u);
        }
    }
    if(u->pressed){
        if(inside(u, mui_appbar_back(r))) return fz_num(1);
        if(act1 >= 0 && inside(u, mui_appbar_act(r, 0))) return fz_num(2);
        if(act2 >= 0 && inside(u, mui_appbar_act(r, 1))) return fz_num(3);
    }
    return fz_num(0);
}

/* ---- animations the APP drives: it picks target/duration/easing each frame,
 * the engine keeps the clock and the in-between values (see AnimSt). ---- */
BI(ui_ease){
    int kind = n > 1 ? (int)fz_numof(a[1]) : 1;
    return fz_num(ease_val(fz_numof(a[0]), kind));
}
BI(ui_tween){
    Ui *u = ui_cur();
    need_str(a[0], "ui_tween()");
    double target = fz_numof(a[1]);
    int dur = n > 2 ? (int)fz_numof(a[2]) : 300;
    int ease = n > 3 ? (int)fz_numof(a[3]) : 1;
    return fz_num(anim_tween(u, fz_tostr(a[0]), target, dur, ease));
}
BI(ui_anim_done){
    Ui *u = ui_cur();
    need_str(a[0], "ui_anim_done()");
    AnimSt *an = anim_of(u, fz_tostr(a[0]));
    if(!an->init || an->dur_ms <= 0) return fz_num(1);
    return fz_num((anim_now_ms() - an->t0) >= (u32)an->dur_ms ? 1 : 0);
}
BI(ui_glide){
    Ui *u = ui_cur();
    need_str(a[0], "ui_glide()");
    AnimSt *an = anim_of(u, fz_tostr(a[0]));
    double target = fz_numof(a[1]);
    double rate = n > 2 ? fz_numof(a[2]) : 8.0;      /* per second */
    u32 now = anim_now_ms();
    if(!an->init){ an->init = 1; an->cur = target; an->to = target; }
    an->to = target;
    u32 dt = now - an->last;
    an->last = now;
    double f = (double)dt * rate / 1000.0;
    if(f > 1) f = 1;
    an->cur += (an->to - an->cur) * f;
    if((an->to - an->cur) < 0.001 && (an->to - an->cur) > -0.001) an->cur = an->to;
    return fz_num(an->cur);
}
/* ---- freehand curves at absolute coords (drawn into the current target,
 * card scratch included; they do not advance the layout cursor) ---- */
BI(ui_line2){
    ui_line((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), (int)fz_numof(a[3]), 1,
            (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(ui_disc){
    (void)0;
    ui_disc((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]),
            (u32)(long long)fz_numof(a[3]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(ui_ring){
    int th = (int)fz_numof(a[3]); if(th < 1) th = 1;
    ui_ring((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), th,
            (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(ui_rrect){
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x >= 0 && y >= 0)
        ui_rrect((u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]), (u32)fz_numof(a[4]),
                 (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(ui_arc){
    int th = (int)fz_numof(a[7]); if(th < 1) th = 1;
    draw_arc((int)fz_numof(a[0]), (int)fz_numof(a[1]), (int)fz_numof(a[2]), (int)fz_numof(a[3]),
             fz_numof(a[4]), fz_numof(a[5]), th, (u32)(long long)fz_numof(a[6]) & 0xFFFFFFu);
    return fz_num(0);
}
BI(ui_bezier){
    double x0 = fz_numof(a[0]), y0 = fz_numof(a[1]), c0x = fz_numof(a[2]), c0y = fz_numof(a[3]);
    double c1x = fz_numof(a[4]), c1y = fz_numof(a[5]), x1 = fz_numof(a[6]), y1 = fz_numof(a[7]);
    u32 color = (u32)(long long)fz_numof(a[8]) & 0xFFFFFFu;
    int th = (int)fz_numof(a[9]); if(th < 1) th = 1;
    for(int i = 0; i <= 160; i++){
        double t = (double)i / 160.0, uu = 1.0 - t;
        double x = uu*uu*uu*x0 + 3*uu*uu*t*c0x + 3*uu*t*t*c1x + t*t*t*x1;
        double y = uu*uu*uu*y0 + 3*uu*uu*t*c0y + 3*uu*t*t*c1y + t*t*t*y1;
        if(th <= 1) fb_putpixel((u32)x, (u32)y, color);
        else ui_disc((int)x, (int)y, th / 2, color);
    }
    return fz_num(0);
}
/* a round gauge in the layout: an arc that tweens toward value (0..1) */
BI(ui_gauge){
    Ui *u = ui_cur();
    need_str(a[0], "ui_gauge()");
    const char *s = fz_tostr(a[0]);
    double val = fz_numof(a[1]);
    if(val < 0) val = 0;
    if(val > 1) val = 1;
    u32 color = n > 2 ? ((u32)(long long)fz_numof(a[2]) & 0xFFFFFFu) : mui_c()->accent;
    rect_t r = place(u, 0, 72);
    char gid[32]; gid[0] = 'G'; gid[1] = ':'; gid[2] = 0;
    for(int i = 0; s[i] && i < 29; i++){ gid[2 + i] = s[i]; gid[3 + i] = 0; }
    double dv = anim_tween(u, gid, val, 500, 1);
    int cx = (int)r.x + 40, cy = (int)r.y + 36;
    /* track */
    for(int d = 120; d <= 420; d += 3) arc_stamp(cx, cy, 30, 30, d, 5, mui_c()->surface_hi);
    /* value arc (120deg .. 420deg sweep, 0 at top-left going clockwise) */
    int end = 120 + (int)(300 * dv + 0.5);
    for(int d = 120; d <= end; d += 3) arc_stamp(cx, cy, 30, 30, d, 5, color);
    ui_text(r.x + 84, r.y + 28, s, mui_c()->text, mui_m()->t_label);
    char num[16]; int nn = 0;
    int pct = (int)(dv * 100 + 0.5);
    char rev[8]; int ri = 0;
    if(pct == 0) rev[ri++] = '0';
    while(pct > 0 && ri < 6){ rev[ri++] = (char)('0' + pct % 10); pct /= 10; }
    while(ri > 0) num[nn++] = rev[--ri];
    num[nn++] = '%'; num[nn] = 0;
    ui_text(r.x + 84, r.y + 48, num, mui_c()->text_dim, mui_m()->t_label);
    return fz_num(0);
}
/* a spinning arc for "working…" states; the angle comes from the frame count */
BI(ui_spinner){
    Ui *u = ui_cur();
    need_str(a[0], "ui_spinner()");
    const char *s = fz_tostr(a[0]);
    u32 color = n > 1 ? ((u32)(long long)fz_numof(a[1]) & 0xFFFFFFu) : mui_c()->accent;
    rect_t r = place(u, 0, 36);
    int cx = (int)r.x + 18, cy = (int)r.y + 18;
    double a0 = (double)((u->frame * 8) % 360);
    draw_arc(cx, cy, 12, 12, a0, a0 + 260, 4, color);
    ui_text(r.x + 42, r.y + 10, s, mui_c()->text, mui_m()->t_body);
    return fz_num(0);
}

/* ---- custom styles + free draw (1.10) ---- */
/* ui_style(fg,bg,border,radius,grad2,shadow): set the current container's default
 * style; children inherit it, pop restores the parent's. -1 leaves a field alone. */
BI(ui_style){
    Ui *u = ui_cur();
    Ctn *t = top_ctn(u);
    if(!t){ Val z = {0}; bi_ui_begin(&z, 0); t = top_ctn(u); }
    for(int i = 0; i < 6 && i < n; i++){
        double v = fz_numof(a[i]);
        int *f = i == 0 ? &t->style.fg : i == 1 ? &t->style.bg : i == 2 ? &t->style.border : i == 3 ? &t->style.radius : i == 4 ? &t->style.grad2 : &t->style.shadow;
        if(v >= 0) *f = (int)v;
        else *f = -1;
    }
    return fz_num(0);
}
BI(ui_style_end){
    Ui *u = ui_cur();
    Ctn *t = top_ctn(u);
    if(t){ mui_style_t d = MUI_STYLE_DEFAULT; t->style = d; }
    return fz_num(0);
}
BI(ui_rrect_b){
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x >= 0 && y >= 0){
        rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
        mui_rrect_b(r, (u32)fz_numof(a[4]), (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu, (int)fz_numof(a[6]));
    }
    return fz_num(0);
}
BI(ui_grad){
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x >= 0 && y >= 0){
        rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
        mui_grad_rect(r, (u32)fz_numof(a[6]), (u32)(long long)fz_numof(a[4]) & 0xFFFFFFu, (u32)(long long)fz_numof(a[5]) & 0xFFFFFFu);
    }
    return fz_num(0);
}
BI(ui_shadow){
    double x = fz_numof(a[0]), y = fz_numof(a[1]);
    if(x >= 0 && y >= 0){
        rect_t r = { (u32)x, (u32)y, (u32)fz_numof(a[2]), (u32)fz_numof(a[3]) };
        mui_shadow_rect(r, (u32)fz_numof(a[4]), (int)fz_numof(a[5]), (u32)fz_numof(a[6]));
    }
    return fz_num(0);
}
static void clip_apply(Ui *u){
    if(u->clip_n <= 0){ fb_clear_clip(); return; }
    int i = u->clip_n - 1;
    fb_set_clip((u32)u->clip_x[i], (u32)u->clip_y[i], (u32)u->clip_w[i], (u32)u->clip_h[i]);
}
BI(ui_clip){
    Ui *u = ui_cur();
    if(u->clip_n >= 8) return fz_num(0);
    int x0 = u->clip_n ? u->clip_x[u->clip_n - 1] : 0;
    int y0 = u->clip_n ? u->clip_y[u->clip_n - 1] : 0;
    int x1 = u->clip_n ? u->clip_x[u->clip_n - 1] + u->clip_w[u->clip_n - 1] : u->cw;
    int y1 = u->clip_n ? u->clip_y[u->clip_n - 1] + u->clip_h[u->clip_n - 1] : u->ch;
    int nx = (int)fz_numof(a[0]), ny = (int)fz_numof(a[1]), nw = (int)fz_numof(a[2]), nh = (int)fz_numof(a[3]);
    if(nx < x0) nx = x0; if(ny < y0) ny = y0;
    if(nx + nw > x1) nw = x1 - nx; if(ny + nh > y1) nh = y1 - ny;
    if(nw < 0) nw = 0; if(nh < 0) nh = 0;
    u->clip_x[u->clip_n] = nx; u->clip_y[u->clip_n] = ny;
    u->clip_w[u->clip_n] = nw; u->clip_h[u->clip_n] = nh;
    u->clip_n++;
    clip_apply(u);
    return fz_num(0);
}
BI(ui_clip_end){
    Ui *u = ui_cur();
    if(u->clip_n > 0) u->clip_n--;
    clip_apply(u);
    return fz_num(0);
}
BI(ui_canvas){
    Ui *u = ui_cur();
    if(u->canvas_open) fz_die("ui_canvas already open");
    if(u->nscr >= 4) fz_die("ui_canvas: scratch pool busy");
    int dep = u->nscr++;
    if(!u->scr[dep]){
        size_t bytes = (size_t)u->cw * (size_t)u->ch * 4;
        u->scr[dep] = kmalloc(bytes);
        if(!u->scr[dep]) fz_die("ui_canvas: out of memory");
    }
    size_t np = (size_t)u->cw * (size_t)u->ch;
    for(size_t i = 0; i < np; i++) u->scr[dep][i] = UI_SENTINEL;
    u->canvas_x = (int)fz_numof(a[0]); u->canvas_y = (int)fz_numof(a[1]);
    u->canvas_w = (int)fz_numof(a[2]); u->canvas_h = (int)fz_numof(a[3]);
    u->canvas_dep = dep;
    u->canvas_open = 1;
    fb_target(u->scr[dep], (u32)u->cw, (u32)u->ch);
    return fz_num(0);
}
BI(ui_canvas_end){
    Ui *u = ui_cur();
    if(!u->canvas_open) return fz_num(0);
    int dep = u->canvas_dep;
    u32 *scr = u->scr[dep];
    int x = u->canvas_x, y = u->canvas_y, w = u->canvas_w, h = u->canvas_h;
    u->canvas_open = 0;
    u->nscr = dep < u->nscr ? dep : u->nscr;
    fb_target_screen();
    if(n > 0 && fz_numof(a[0]) >= 0){
        rect_t br = { (u32)x, (u32)y, (u32)w, (u32)h };
        mui_rrect_b(br, 0, (u32)(long long)fz_numof(a[0]) & 0xFFFFFFu, -1);
    }
    if(scr){
        u32 *dst = fb_target_buf();
        int sw = u->cw;
        int x1 = x + w < sw ? x + w : sw, y1 = y + h < u->ch ? y + h : u->ch;
        for(int yy = y; yy < y1; yy++) if(yy >= 0)
            for(int xx = x; xx < x1; xx++) if(xx >= 0){
                u32 v = scr[yy * sw + xx];
                if(v != UI_SENTINEL) dst[yy * sw + xx] = v;
            }
        if(y1 > y && y >= 0) fb_touch_range((u32)y, (u32)y1);
    }
    return fz_num(0);
}

const BDef ui_defs[] = {
    { "ui_begin", 0, bi_ui_begin }, { "ui_end", 0, bi_ui_end },
    { "ui_col", 0, bi_ui_col }, { "ui_row", 0, bi_ui_row }, { "ui_card", 0, bi_ui_card },
    { "ui_pad", 1, bi_ui_pad }, { "ui_gap", 1, bi_ui_gap },
    { "ui_space", 1, bi_ui_space }, { "ui_sep", 0, bi_ui_sep },
    { "ui_label", -1, bi_ui_label }, { "ui_section", 1, bi_ui_section },
    { "ui_button", -1, bi_ui_button }, { "ui_chip", -1, bi_ui_chip },
    { "ui_slider", -1, bi_ui_slider }, { "ui_toggle", -1, bi_ui_toggle },
    { "ui_textfield", -1, bi_ui_textfield }, { "ui_editing", 0, bi_ui_editing },
    { "ui_list", -1, bi_ui_list }, { "ui_tabs", 3, bi_ui_tabs },
    { "ui_progress", -1, bi_ui_progress }, { "ui_checkbox", -1, bi_ui_checkbox },
    { "ui_image", 1, bi_ui_image },
    { "ui_appbar", -1, bi_ui_appbar },
    { "ui_ease", -1, bi_ui_ease }, { "ui_tween", -1, bi_ui_tween },
    { "ui_anim_done", 1, bi_ui_anim_done }, { "ui_glide", -1, bi_ui_glide },
    { "ui_line", 5, bi_ui_line2 }, { "ui_disc", 4, bi_ui_disc },
    { "ui_ring", 5, bi_ui_ring }, { "ui_rrect", 6, bi_ui_rrect },
    { "ui_arc", 8, bi_ui_arc }, { "ui_bezier", 10, bi_ui_bezier },
    { "ui_gauge", -1, bi_ui_gauge }, { "ui_spinner", -1, bi_ui_spinner },
    { "ui_style", -1, bi_ui_style }, { "ui_style_end", 0, bi_ui_style_end },
    { "ui_rrect_b", 7, bi_ui_rrect_b }, { "ui_grad", 7, bi_ui_grad },
    { "ui_shadow", 7, bi_ui_shadow }, { "ui_clip", 4, bi_ui_clip },
    { "ui_clip_end", 0, bi_ui_clip_end }, { "ui_canvas", 4, bi_ui_canvas },
    { "ui_canvas_end", -1, bi_ui_canvas_end },
};
const int ui_ndefs = (int)(sizeof ui_defs / sizeof ui_defs[0]);
