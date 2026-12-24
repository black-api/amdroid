/* sysdlg.c — the system dialog popup. See include/amdroid/sysdlg.h.
 *
 * One slot, owned by the task that asked. The shell draws it over a frozen,
 * dimmed copy of the screen (the AMD popup's backdrop), takes the answer
 * itself (click or Enter/Esc, routed in gui.c while it is up), and the
 * asking task collects the result and releases the slot. If the owner ends
 * first, fz_release_resources() releases the slot via sysdlg_done(). */
#include "gui_internal.h"
#include "amdroid/sysdlg.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include <string.h>

#define DL_LINES 8
#define DL_LINE_MAX 56

static void *owner;
static int shown, result = -1;
static char title[64], ok_label[24], cancel_label[24];
static char lines[DL_LINES][DL_LINE_MAX];
static int nlines;
static u32 *snap;

static void copy(char *dst, const char *src, int cap){
    int i = 0;
    if(src) while(src[i] && i < cap - 1){ dst[i] = src[i]; i++; }
    dst[i] = 0;
}

/* word-wrap the body into DL_LINES lines of at most DL_LINE_MAX-1 chars */
static void wrap(const char *s){
    nlines = 0;
    if(!s) return;
    while(*s && nlines < DL_LINES){
        while(*s == ' ' || *s == '\n') s++;
        if(!*s) break;
        char *o = lines[nlines];
        int n = 0;
        const char *word = s;
        while(*s && *s != ' ' && *s != '\n') s++;
        int wl = (int)(s - word);
        if(wl >= DL_LINE_MAX - 1){           /* one long word: hard-split it */
            while(wl > 0 && nlines < DL_LINES){
                int take = wl > DL_LINE_MAX - 1 ? DL_LINE_MAX - 1 : wl;
                memcpy(lines[nlines], word, (size_t)take);
                lines[nlines][take] = 0;
                word += take; wl -= take;
                nlines++;
            }
            continue;
        }
        memcpy(o, word, (size_t)wl);
        n = wl;
        while(*s == ' ' || *s == '\n'){
            const char *w2 = s + 1;
            while(*w2 == ' ') w2++;
            int l2 = 0;
            while(w2[l2] && w2[l2] != ' ' && w2[l2] != '\n') l2++;
            if(!*s || l2 == 0 || n + 1 + l2 > DL_LINE_MAX - 1) break;
            o[n++] = ' ';
            memcpy(o + n, w2, (size_t)l2);
            n += l2;
            s = w2 + l2;
        }
        o[n] = 0;
        nlines++;
        while(*s == ' ') s++;
    }
    if(*s && nlines == DL_LINES){            /* truncated: ellipsis on the last line */
        char *o = lines[DL_LINES - 1];
        int n = (int)strlen(o);
        if(n > DL_LINE_MAX - 4) n = DL_LINE_MAX - 4;
        o[n++] = '.'; o[n++] = '.'; o[n++] = '.'; o[n] = 0;
    }
}

int sysdlg_request(void *own, const char *t, const char *body, const char *ok, const char *cancel){
    if(owner || !own) return -1;
    owner = own;
    result = -1;
    copy(title, t, (int)sizeof title);
    copy(ok_label, ok && ok[0] ? ok : "OK", (int)sizeof ok_label);
    copy(cancel_label, cancel, (int)sizeof cancel_label);
    wrap(body);
    /* The backdrop snapshot is taken in sysdlg_draw(), not here: the asking
     * task runs with the framebuffer aimed at its own canvas, and copying
     * that as if it were the screen gives a striped mess. In the draw the
     * target is the screen, so the capture is the real frame behind us. */
    if(snap){ kfree(snap); snap = 0; }
    shown = 1;
    gui_damage_all();
    return 0;
}

int sysdlg_result(void *own){
    if(!owner || owner != own) return 0;     /* slot gone (owner ended): treat as cancel */
    return result;
}

void sysdlg_done(void *own){
    if(!owner || owner != own) return;
    owner = 0;
    shown = 0;
    result = -1;
    if(snap){ kfree(snap); snap = 0; }
    gui_damage_all();
}

int sysdlg_active(void){ return shown; }

typedef struct { rect_t card, cancel, ok; } geo_t;
static geo_t geo(void){
    u32 sw = fb_width(), sh = fb_height();
    const mui_metrics_t *m = mui_m();
    u32 w = sw - 32 < 460 ? sw - 32 : 460;
    u32 h = 22 + (u32)(FONT_H * (int)m->t_title + 12) +
            (u32)nlines * (u32)(FONT_H * (int)m->t_label + 6) + 20 + 56 + 20;
    geo_t g;
    g.card = (rect_t){ (sw - w) / 2, (sh - h) / 2, w, h };
    u32 bw = cancel_label[0] ? (w - 60) / 2 : 200;
    u32 by = g.card.y + h - 76;
    g.ok = (rect_t){ cancel_label[0] ? g.card.x + 40 + bw : g.card.x + (w - bw) / 2, by, bw, 56 };
    g.cancel = (rect_t){ g.card.x + 20, by, bw, 56 };
    return g;
}

void sysdlg_draw(void){
    if(!shown) return;
    u32 sw = fb_width(), sh = fb_height();
    if(!snap){                                   /* first draw: freeze the screen behind us, dimmed */
        const u32 *now = fb_backbuffer();
        if(now && sw && sh){
            int save = heap_owner; heap_owner = 0;
            snap = kmalloc((size_t)sw * sh * 4);
            heap_owner = save;
            if(snap){
                memcpy(snap, now, (size_t)sw * sh * 4);
                if(ui_prefs.glass) glass_blur_picture(snap, 6);
                for(u32 i = 0; i < sw * sh; i++) snap[i] = (snap[i] >> 1) & 0x7F7F7F;
            }
        }
    }
    if(snap) fb_blit(snap);
    mui_begin((rect_t){ 0, 0, sw, sh });
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    geo_t g = geo();
    if(!ui_glass_panel(g.card.x, g.card.y, g.card.w, g.card.h, 28))
        ui_rrect(g.card.x, g.card.y, g.card.w, g.card.h, 28, c->surface);
    u32 y = g.card.y + 22;
    mui_text(g.card, y, title, c->text, m->t_title, MUI_CENTER);
    y += FONT_H * m->t_title + 12;
    for(int i = 0; i < nlines; i++){
        mui_text(g.card, y, lines[i], c->text_dim, m->t_label, MUI_CENTER);
        y += FONT_H * m->t_label + 6;
    }
    mui_button(g.ok, ok_label, MUI_FILLED, 0);
    if(cancel_label[0]) mui_button(g.cancel, cancel_label, MUI_TONAL, 0);
}

static void answer(int ok){
    result = ok ? 1 : 0;
    shown = 0;              /* the asking task collects the result and releases the slot */
    gui_damage_all();
}

void sysdlg_click(int x, int y){
    if(!shown) return;
    geo_t g = geo();
    if(ui_contains(g.ok, x, y)) answer(1);
    else if(cancel_label[0] && ui_contains(g.cancel, x, y)) answer(0);
}

void sysdlg_key(int c){
    if(!shown) return;
    if(c == '\n' || c == '\r') answer(1);
    else if(c == 27) answer(0);
}
