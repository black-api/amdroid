/* aw.c — AW (Any Widget): a declarative layout GUI for Fuss programs.
 *
 * ui.* is immediate-mode: you draw widgets in cursor order, frame by frame.
 * AW is the other way round: the program builds a layout tree once —
 *
 *     root = aw_col()
 *     card = aw_card()
 *     aw_add(card, aw_title("Now playing"))
 *     row  = aw_row()
 *     play = aw_button("play", "Play")
 *     stop = aw_button("stop", "Stop", 1)
 *     aw_add(row, play)
 *     aw_add(row, stop)
 *     vol  = aw_slider("vol", 0, 100, 65)
 *     aw_add(card, row)
 *     aw_add(card, vol)
 *     aw_pad(root, 16)
 *     aw_add(root, card)
 *
 * — and every frame hands the tree to aw_show(root), which lays it out
 * (padding, gaps, fixed sizes, flex weights along each container's axis and
 * stretch/start/center/end across it), draws it with the mui painters and
 * works out the pointer. Afterwards aw_clicked(node) says a widget was
 * pressed this frame and aw_value(node) reads a slider/toggle/chip/check;
 * aw_set(node, v) drives one from code and aw_text(node, s) changes a
 * label's or button's words. Layout knobs: aw_pad(node, px) inside padding,
 * aw_gap(node, px) between children, aw_w/aw_h(node, px) fixed size,
 * aw_weight(node, f) flex share of the leftover space, aw_align(node, mode)
 * 0 start, 1 center, 2 end across the container (-1/unset: stretch).
 *
 * Node handles are small integers, valid until aw_reset() (or the program
 * ends). Build the tree again after a reset. The look is mui's, so an AW
 * screen matches the built-in screens and ui.* apps.
 *
 * Round 2: aw_textfield (keys while focused; aw_editing()/aw_get_text()),
 * aw_list/aw_tabs (string arrays), aw_scrolly (wheel-scrolling clipped
 * column), aw_image (caption placeholder), and aw_sysdialog — an OS-drawn
 * modal (sysdlg.c) for system-level actions, gated by the "system" package
 * permission like shell_run. See docs/aw.md.
 *
 * Mixing the two GUIs in one app: yes. aw_show_at(root, x, y, w, h) lays the
 * tree out in that rect only (page paint included), so a frame can be
 * ui_begin() + ui_appbar(...) + ui_end() + aw_show_at(root, 0, 60, ...) —
 * the appbar is 60 px — as long as the two systems' widgets do not overlap.
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/fb.h"
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include "amdroid/sysdlg.h"
#include "amdroid/husser.h"
#include "amdroid/fat32.h"
#include "amdroid/auth.h"
#include "amdroid/fetch.h"
#include <string.h>

#define WEB_FAIL_LEN 0xFFFFFFFFu
#define BI(name) static Val bi_##name(Val *v, int n)
#define AW_MAXN 256
#define AW_MAXOWNERS 6

enum { AW_COL, AW_ROW, AW_CARD, AW_LABEL, AW_TITLE, AW_SECTION, AW_BUTTON,
       AW_CHIP, AW_SLIDER, AW_TOGGLE, AW_CHECK, AW_PROGRESS, AW_SPACE, AW_SEP,
       AW_TEXTFIELD, AW_LIST, AW_TABS, AW_SCROLL, AW_IMAGE, AW_WEBVIEW };

typedef struct {
    int kind, parent, next, first;   /* tree links; -1 = none */
    char text[80];
    char buf[128];                   /* a text field's editable text */
    char (*items)[48];               /* a list's/tabs' copied labels, NULL otherwise */
    int nitems;
    int scroll;                      /* list/scroll container scroll offset, px */
    char id[32];                     /* widget id (not label text) */
    double value, lo, hi;
    int style;                       /* button kind (mui_button kinds) */
    int pad, gap, fw, fh;            /* gap -1: the theme gap; fw/fh -1: natural */
    double weight;
    int align;                       /* -1 stretch, 0 start, 1 center, 2 end */
    u32 scale;                       /* label text scale */
    int clicked;                     /* pressed this frame (set by aw_show) */
    int nw, nh;                      /* measured natural size */
    rect_t r;                        /* laid-out rect */
} AwNode;

typedef struct {
    void *owner;
    AwNode nd[AW_MAXN];
    int n;
    int mx, my, down, pdown, pressed, released;
    int drag;                        /* slider node being dragged, -1 */
    int focus;                       /* text field node with the keys, -1 */
    int wheel;                       /* wheel/PgUp/PgDn delta drained this show */
    int frame;                       /* aw_show count (caret blink) */
    int cw, ch;
    /* aw_webview state (Husser is a singleton: one host at a time) */
    int web_open, web_focus, web_scroll;
    u32 web_w, web_h, web_need_seq, web_nav_seq, web_fetch_seq, web_last_fetch;
    char web_cur[128];               /* the page currently shown (load arg) */
    struct { u32 kind, idx; } web_served[48];
    int web_nserved;
    /* bridge (phase 3): invoke() queue for the app's Fuss code, and the
     * package perms read from META (storage/dialog/network channels) */
    struct { u32 id; char channel[48]; char payload[1024]; } web_inv[8];
    int web_ninv;
    u32 inv_cur_id;
    char inv_cur_channel[48], inv_cur_payload[1024];
    char web_perms[96];
    int web_perms_loaded;
} Aw;

static void *web_host;               /* the Aw owner whose Husser this is */

static Aw *aws[AW_MAXOWNERS];
static int naws;

static Aw *aw_of(void *owner){
    for(int i = 0; i < naws; i++) if(aws[i]->owner == owner) return aws[i];
    if(naws >= AW_MAXOWNERS) fz_die("too many aw programs");
    Aw *a = kcalloc(1, sizeof *a);
    if(!a) fz_die("out of memory");
    a->owner = owner;
    a->drag = -1;
    a->focus = -1;
    aws[naws++] = a;
    return a;
}
static Aw *aw_cur(void){ return aw_of(fz_task_cur); }

static void free_items(Aw *a){
    for(int i = 0; i < a->n; i++) if(a->nd[i].items){ kfree(a->nd[i].items); a->nd[i].items = 0; a->nd[i].nitems = 0; }
}

void aw_release(void *owner){
    if(web_host == owner){ husser_close(); web_host = 0; }
    for(int i = 0; i < naws; i++) if(aws[i]->owner == owner){
        free_items(aws[i]);
        kfree(aws[i]);
        aws[i] = aws[--naws];
        return;
    }
}

static void copy(char *dst, const char *src, int cap){
    int i = 0;
    if(src) while(src[i] && i < cap - 1){ dst[i] = src[i]; i++; }
    dst[i] = 0;
}
static void need_str(Val v, const char *what){
    if(v.t != V_STR) fz_die("%s expects a string", what);
}
static int new_node(Aw *a, int kind){
    if(a->n >= AW_MAXN) fz_die("aw: too many nodes (build the tree once, or aw_reset)");
    AwNode *nd = &a->nd[a->n];
    memset(nd, 0, sizeof *nd);
    nd->kind = kind;
    nd->parent = nd->next = nd->first = -1;
    nd->pad = kind == AW_CARD ? 12 : 0;
    nd->gap = -1;
    nd->fw = nd->fh = -1;
    nd->align = -1;
    nd->scale = 1;
    return a->n++;
}
static int node_idx(Aw *a, Val v, const char *what){
    int i = (int)fz_numof(v);
    if(i < 0 || i >= a->n) fz_die("%s: bad aw node", what);
    return i;
}
static int gap_of(AwNode *nd){
    if(nd->gap >= 0) return nd->gap;
    int g = (int)mui_m()->gap;
    return g < 6 ? 10 : g;
}

/* ---- builders: the person/code makes the layout ---- */
BI(aw_reset){ Aw *a = aw_cur(); free_items(a); a->n = 0; a->drag = -1; a->focus = -1; return fz_num(0); }
BI(aw_col){ return fz_num(new_node(aw_cur(), AW_COL)); }
BI(aw_row){ return fz_num(new_node(aw_cur(), AW_ROW)); }
BI(aw_card){ return fz_num(new_node(aw_cur(), AW_CARD)); }
BI(aw_sep){ return fz_num(new_node(aw_cur(), AW_SEP)); }
BI(aw_label){
    Aw *a = aw_cur(); need_str(v[0], "aw_label()");
    int i = new_node(a, AW_LABEL);
    copy(a->nd[i].text, fz_tostr(v[0]), (int)sizeof a->nd[i].text);
    a->nd[i].scale = n > 1 ? (u32)fz_numof(v[1]) : mui_m()->t_body;
    if(!a->nd[i].scale) a->nd[i].scale = 1;
    return fz_num(i);
}
BI(aw_title){
    Aw *a = aw_cur(); need_str(v[0], "aw_title()");
    int i = new_node(a, AW_TITLE);
    copy(a->nd[i].text, fz_tostr(v[0]), (int)sizeof a->nd[i].text);
    a->nd[i].scale = mui_m()->t_title;
    return fz_num(i);
}
BI(aw_section){
    Aw *a = aw_cur(); need_str(v[0], "aw_section()");
    int i = new_node(a, AW_SECTION);
    copy(a->nd[i].text, fz_tostr(v[0]), (int)sizeof a->nd[i].text);
    a->nd[i].scale = mui_m()->t_label;
    return fz_num(i);
}
BI(aw_button){
    Aw *a = aw_cur(); need_str(v[0], "aw_button() id"); need_str(v[1], "aw_button() text");
    int i = new_node(a, AW_BUTTON);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy(a->nd[i].text, fz_tostr(v[1]), (int)sizeof a->nd[i].text);
    a->nd[i].style = n > 2 ? (int)fz_numof(v[2]) : MUI_FILLED;
    return fz_num(i);
}
BI(aw_chip){
    Aw *a = aw_cur(); need_str(v[0], "aw_chip() id"); need_str(v[1], "aw_chip() text");
    int i = new_node(a, AW_CHIP);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy(a->nd[i].text, fz_tostr(v[1]), (int)sizeof a->nd[i].text);
    a->nd[i].value = n > 2 ? fz_numof(v[2]) : 0;
    return fz_num(i);
}
BI(aw_slider){
    Aw *a = aw_cur(); need_str(v[0], "aw_slider()");
    int i = new_node(a, AW_SLIDER);
    AwNode *nd = &a->nd[i];
    copy(nd->id, fz_tostr(v[0]), (int)sizeof nd->id);
    nd->lo = fz_numof(v[1]); nd->hi = fz_numof(v[2]); nd->value = fz_numof(v[3]);
    if(nd->hi <= nd->lo) nd->hi = nd->lo + 1;
    return fz_num(i);
}
BI(aw_toggle){
    Aw *a = aw_cur(); need_str(v[0], "aw_toggle()");
    int i = new_node(a, AW_TOGGLE);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    a->nd[i].value = fz_numof(v[1]);
    return fz_num(i);
}
BI(aw_check){
    Aw *a = aw_cur(); need_str(v[0], "aw_check()");
    int i = new_node(a, AW_CHECK);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    a->nd[i].value = fz_numof(v[1]);
    if(n > 2){ need_str(v[2], "aw_check() text"); copy(a->nd[i].text, fz_tostr(v[2]), (int)sizeof a->nd[i].text); }
    return fz_num(i);
}
BI(aw_progress){
    Aw *a = aw_cur(); need_str(v[0], "aw_progress()");
    int i = new_node(a, AW_PROGRESS);
    copy(a->nd[i].text, fz_tostr(v[0]), (int)sizeof a->nd[i].text);
    a->nd[i].value = fz_numof(v[1]);
    return fz_num(i);
}
BI(aw_space){ Aw *a = aw_cur(); int i = new_node(a, AW_SPACE); a->nd[i].value = fz_numof(v[0]); return fz_num(i); }
BI(aw_scrolly){ return fz_num(new_node(aw_cur(), AW_SCROLL)); }
BI(aw_image){
    Aw *a = aw_cur(); need_str(v[0], "aw_image()");
    int i = new_node(a, AW_IMAGE);
    copy(a->nd[i].text, fz_tostr(v[0]), (int)sizeof a->nd[i].text);
    return fz_num(i);
}
/* aw_webview(id, path): a Husser-hosted page (the package-webview route —
 * original HTML/CSS/JS assets packaged flat with the app). Subresource
 * needs and relative fetch()s are answered from the app's own files;
 * http(s) needs/fetch go through net_fetch when the package declares
 * the network permission; link navigation stays local-only. One
 * webview at a time system-wide (Husser is a singleton); a second one
 * draws "busy". The page's amdroid.invoke() bridge is served below. */
BI(aw_webview){
    Aw *a = aw_cur(); need_str(v[0], "aw_webview() id"); need_str(v[1], "aw_webview() path");
    int i = new_node(a, AW_WEBVIEW);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy(a->nd[i].buf, fz_tostr(v[1]), (int)sizeof a->nd[i].buf);
    return fz_num(i);
}
/* Bridge poll API (phase 3): the page's amdroid.invoke() calls that are
 * not builtin channels (storage/dialog/log) land here. Usage per frame,
 * after aw_show:
 *     while aw_web_pending() > 0 {
 *         aw_web_next()
 *         if aw_web_channel() == "score" { aw_web_reply(200, "{\"points\":42}") }
 *         else { aw_web_reply_err("unknown channel") }
 *     }
 * aw_web_reply's body is delivered to the JS promise as the reply text. */
BI(aw_web_pending){ return fz_num(aw_cur()->web_ninv); }
BI(aw_web_next){
    Aw *a = aw_cur();
    if(a->web_ninv <= 0) return fz_num(0);
    a->inv_cur_id = a->web_inv[0].id;
    copy(a->inv_cur_channel, a->web_inv[0].channel, (int)sizeof a->inv_cur_channel);
    copy(a->inv_cur_payload, a->web_inv[0].payload, (int)sizeof a->inv_cur_payload);
    for(int i = 1; i < a->web_ninv; i++) a->web_inv[i - 1] = a->web_inv[i];
    a->web_ninv--;
    return fz_num(a->inv_cur_id);
}
BI(aw_web_channel){
    Aw *a = aw_cur();
    return fz_strv(fz_strdup(a->inv_cur_id ? a->inv_cur_channel : ""));
}
BI(aw_web_payload){
    Aw *a = aw_cur();
    return fz_strv(fz_strdup(a->inv_cur_id ? a->inv_cur_payload : ""));
}
BI(aw_web_reply){
    Aw *a = aw_cur();
    if(!a->inv_cur_id) return fz_num(0);
    need_str(v[1], "aw_web_reply() body");
    const char *body = fz_tostr(v[1]);
    husser_fetch_res(a->inv_cur_id, (u32)fz_numof(v[0]), body, (u32)strlen(body));
    a->inv_cur_id = 0;
    return fz_num(1);
}
BI(aw_web_reply_err){
    Aw *a = aw_cur();
    if(!a->inv_cur_id) return fz_num(0);
    husser_fetch_res(a->inv_cur_id, 500, NULL, WEB_FAIL_LEN);
    a->inv_cur_id = 0;
    return fz_num(1);
}
BI(aw_textfield){
    Aw *a = aw_cur(); need_str(v[0], "aw_textfield() id"); need_str(v[1], "aw_textfield() text");
    int i = new_node(a, AW_TEXTFIELD);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy(a->nd[i].buf, fz_tostr(v[1]), (int)sizeof a->nd[i].buf);
    return fz_num(i);
}
static void copy_items(Aw *a, int i, Val arr, const char *what){
    if(arr.t != V_ARR) fz_die("%s expects an array of strings", what);
    int n = arr.a->len;
    if(n > 64) n = 64;
    int save = heap_owner; heap_owner = 0;    /* the kernel's, freed in aw_release */
    char (*items)[48] = kcalloc((size_t)(n > 0 ? n : 1), 48);
    heap_owner = save;
    if(!items) fz_die("aw: out of memory");
    for(int k = 0; k < n; k++){
        Val it = arr.a->items[k];
        copy(items[k], it.t == V_STR ? (const char *)it.s : fz_tostr(it), 48);
    }
    a->nd[i].items = items;
    a->nd[i].nitems = n;
}
BI(aw_list){
    Aw *a = aw_cur(); need_str(v[0], "aw_list()");
    int i = new_node(a, AW_LIST);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy_items(a, i, v[1], "aw_list()");
    a->nd[i].value = fz_numof(v[2]);
    return fz_num(i);
}
BI(aw_tabs){
    Aw *a = aw_cur(); need_str(v[0], "aw_tabs()");
    int i = new_node(a, AW_TABS);
    copy(a->nd[i].id, fz_tostr(v[0]), (int)sizeof a->nd[i].id);
    copy_items(a, i, v[1], "aw_tabs()");
    a->nd[i].value = fz_numof(v[2]);
    return fz_num(i);
}
BI(aw_editing){ Aw *a = aw_cur(); return fz_num(a->focus >= 0 ? 1 : 0); }
BI(aw_get_text){
    Aw *a = aw_cur(); AwNode *nd = &a->nd[node_idx(a, v[0], "aw_get_text()")];
    return fz_strv(fz_strdup(nd->kind == AW_TEXTFIELD ? nd->buf : nd->text));
}
/* The system dialog: drawn by the shell over a frozen screen, so the answer
 * is the user's, not the app's. Blocks this task (sleeping in slices while
 * the desktop runs) until answered; returns 1 for the OK button, 0 for
 * Cancel/Esc (also when another dialog is already up). Gated behind the
 * "system" package permission at install time (pkg.c / adp-build.py). */
BI(aw_sysdialog){
    need_str(v[0], "aw_sysdialog() title"); need_str(v[1], "aw_sysdialog() body");
    need_str(v[2], "aw_sysdialog() ok"); need_str(v[3], "aw_sysdialog() cancel");
    if(!fz_task_cur) fz_die("aw_sysdialog() needs a windowed app");
    if(sysdlg_request(fz_task_cur, fz_tostr(v[0]), fz_tostr(v[1]), fz_tostr(v[2]), fz_tostr(v[3])) < 0)
        return fz_num(0);
    for(;;){
        int r = sysdlg_result(fz_task_cur);
        if(r >= 0){ sysdlg_done(fz_task_cur); return fz_num(r); }
        fz_task_sleep(30);
    }
}

static void detach(Aw *a, int ci){
    AwNode *ch = &a->nd[ci];
    int p = ch->parent;
    if(p < 0) return;
    AwNode *pn = &a->nd[p];
    if(pn->first == ci) pn->first = ch->next;
    else for(int s = pn->first; s >= 0; s = a->nd[s].next)
        if(a->nd[s].next == ci){ a->nd[s].next = ch->next; break; }
    ch->parent = ch->next = -1;
}
BI(aw_add){
    Aw *a = aw_cur();
    int pi = node_idx(a, v[0], "aw_add() parent"), ci = node_idx(a, v[1], "aw_add() child");
    detach(a, ci);
    a->nd[ci].parent = pi;
    if(a->nd[pi].first < 0) a->nd[pi].first = ci;
    else { int s = a->nd[pi].first; while(a->nd[s].next >= 0) s = a->nd[s].next; a->nd[s].next = ci; }
    return fz_num(pi);
}

/* ---- layout knobs ---- */
#define KNOB(name, field, cast) \
    BI(name){ Aw *a = aw_cur(); int i = node_idx(a, v[0], #name "()"); a->nd[i].field = cast fz_numof(v[1]); return fz_num(i); }
KNOB(aw_pad, pad, (int))
KNOB(aw_gap, gap, (int))
KNOB(aw_w, fw, (int))
KNOB(aw_h, fh, (int))
KNOB(aw_align, align, (int))
KNOB(aw_kind, style, (int))
BI(aw_weight){ Aw *a = aw_cur(); int i = node_idx(a, v[0], "aw_weight()"); a->nd[i].weight = fz_numof(v[1]); return fz_num(i); }
BI(aw_text){
    Aw *a = aw_cur(); int i = node_idx(a, v[0], "aw_text() node"); need_str(v[1], "aw_text()");
    if(a->nd[i].kind == AW_TEXTFIELD) copy(a->nd[i].buf, fz_tostr(v[1]), (int)sizeof a->nd[i].buf);
    else copy(a->nd[i].text, fz_tostr(v[1]), (int)sizeof a->nd[i].text);
    return fz_num(i);
}
BI(aw_set){ Aw *a = aw_cur(); int i = node_idx(a, v[0], "aw_set()"); a->nd[i].value = fz_numof(v[1]); return fz_num(i); }
BI(aw_value){ Aw *a = aw_cur(); return fz_num(a->nd[node_idx(a, v[0], "aw_value()")].value); }
BI(aw_clicked){ Aw *a = aw_cur(); return fz_num(a->nd[node_idx(a, v[0], "aw_clicked()")].clicked ? 1 : 0); }

/* ---- measure, arrange, draw ---- */
static void measure(Aw *a, int i){
    AwNode *nd = &a->nd[i];
    int nch = 0, sum_main = 0, max_cross = 0;
    int is_row = nd->kind == AW_ROW;
    if(nd->kind == AW_COL || nd->kind == AW_CARD || nd->kind == AW_SCROLL || is_row){
        for(int c = nd->first; c >= 0; c = a->nd[c].next){
            measure(a, c);
            nch++;
            sum_main += is_row ? a->nd[c].nw : a->nd[c].nh;
            int cross = is_row ? a->nd[c].nh : a->nd[c].nw;
            if(cross > max_cross) max_cross = cross;
        }
    }
    switch(nd->kind){
    case AW_LABEL: case AW_TITLE:
        nd->nw = (int)ui_text_w(nd->text, nd->scale) + 4;
        nd->nh = FONT_H * (int)nd->scale + 8;
        break;
    case AW_SECTION:
        nd->nw = (int)ui_text_w(nd->text, nd->scale) + 4;
        nd->nh = FONT_H * (int)nd->scale + 12;
        break;
    case AW_BUTTON:
        nd->nw = (int)ui_text_w(nd->text, mui_m()->t_body) + 36;
        nd->nh = 40;
        break;
    case AW_CHIP:
        nd->nw = (int)ui_text_w(nd->text, mui_m()->t_label) + 32;
        nd->nh = 36;
        break;
    case AW_SLIDER: nd->nw = 168; nd->nh = 32; break;
    case AW_TOGGLE: nd->nw = 54; nd->nh = 32; break;
    case AW_CHECK:
        nd->nw = 28 + (nd->text[0] ? (int)ui_text_w(nd->text, mui_m()->t_body) + 8 : 0);
        nd->nh = 32;
        break;
    case AW_PROGRESS: nd->nw = 168; nd->nh = 48; break;
    case AW_SPACE: nd->nw = nd->nh = (int)nd->value; break;
    case AW_SEP: nd->nw = nd->nh = 0; break;
    case AW_TEXTFIELD: nd->nw = 200; nd->nh = 56; break;
    case AW_LIST: {
        int rows = nd->nitems < 6 ? nd->nitems : 6;
        if(rows < 1) rows = 1;
        nd->nw = 220;
        nd->nh = rows * (int)mui_m()->row_h + 4;
        break;
    }
    case AW_TABS: nd->nw = 220; nd->nh = (int)mui_m()->tabs_h; break;
    case AW_IMAGE: nd->nw = 220; nd->nh = 116; break;
    case AW_WEBVIEW: nd->nw = 320; nd->nh = 240; break;
    case AW_COL: case AW_CARD: case AW_SCROLL:
        nd->nw = max_cross + nd->pad * 2;
        nd->nh = sum_main + (nch > 1 ? (nch - 1) * gap_of(nd) : 0) + nd->pad * 2;
        break;
    case AW_ROW:
        nd->nw = sum_main + (nch > 1 ? (nch - 1) * gap_of(nd) : 0) + nd->pad * 2;
        nd->nh = max_cross + nd->pad * 2;
        break;
    }
    if(nd->fw >= 0) nd->nw = nd->fw;
    if(nd->fh >= 0) nd->nh = nd->fh;
}

static void arrange(Aw *a, int i, rect_t r){
    AwNode *nd = &a->nd[i];
    nd->r = r;
    int is_row = nd->kind == AW_ROW;
    if(nd->kind != AW_COL && nd->kind != AW_CARD && nd->kind != AW_SCROLL && !is_row) return;
    if(nd->kind == AW_SCROLL){           /* column of natural heights, shifted by the scroll offset */
        rect_t in = { r.x + (u32)nd->pad, r.y + (u32)nd->pad,
                      r.w > (u32)(nd->pad * 2) ? r.w - (u32)(nd->pad * 2) : 0,
                      r.h > (u32)(nd->pad * 2) ? r.h - (u32)(nd->pad * 2) : 0 };
        int pos = (int)in.y - nd->scroll;
        for(int c = nd->first; c >= 0; c = a->nd[c].next){
            AwNode *ch = &a->nd[c];
            int ccross = (int)in.w, coff = 0;
            if(ch->align == 0){ ccross = ch->nw; }
            else if(ch->align == 1){ ccross = ch->nw; coff = ((int)in.w - ccross) / 2; }
            else if(ch->align == 2){ ccross = ch->nw; coff = (int)in.w - ccross; }
            if(ccross < 0) ccross = 0;
            arrange(a, c, (rect_t){ in.x + (u32)coff, (u32)pos, (u32)ccross, (u32)ch->nh });
            pos += ch->nh + gap_of(nd);
        }
        return;
    }
    rect_t in = { r.x + (u32)nd->pad, r.y + (u32)nd->pad,
                  r.w > (u32)(nd->pad * 2) ? r.w - (u32)(nd->pad * 2) : 0,
                  r.h > (u32)(nd->pad * 2) ? r.h - (u32)(nd->pad * 2) : 0 };
    int axis_len = is_row ? (int)in.w : (int)in.h;
    int cross_len = is_row ? (int)in.h : (int)in.w;
    int nch = 0, nat = 0;
    double wsum = 0;
    for(int c = nd->first; c >= 0; c = a->nd[c].next){
        nch++;
        nat += is_row ? a->nd[c].nw : a->nd[c].nh;
        if(a->nd[c].weight > 0) wsum += a->nd[c].weight;
    }
    int gap = gap_of(nd);
    int free_ = axis_len - nat - (nch > 1 ? (nch - 1) * gap : 0);
    if(free_ < 0) free_ = 0;
    int pos = is_row ? (int)in.x : (int)in.y;
    int rem = free_;
    double wleft = wsum;
    for(int c = nd->first; c >= 0; c = a->nd[c].next){
        AwNode *ch = &a->nd[c];
        int cmain = is_row ? ch->nw : ch->nh;
        if(ch->weight > 0 && wsum > 0){
            int extra = wleft - ch->weight <= 0 ? rem : (int)((double)rem * ch->weight / wleft);
            cmain += extra;
            rem -= extra;
            wleft -= ch->weight;
        }
        int ccross_nat = is_row ? ch->nh : ch->nw;
        int ccross = cross_len, coff = 0;
        if(ch->align == 0){ ccross = ccross_nat; }
        else if(ch->align == 1){ ccross = ccross_nat; coff = (cross_len - ccross) / 2; }
        else if(ch->align == 2){ ccross = ccross_nat; coff = cross_len - ccross; }
        if(ccross < 0) ccross = 0;
        rect_t cr = is_row ? (rect_t){ (u32)pos, in.y + (u32)coff, (u32)cmain, (u32)ccross }
                           : (rect_t){ in.x + (u32)coff, (u32)pos, (u32)ccross, (u32)cmain };
        arrange(a, c, cr);
        pos += cmain + gap;
    }
}

static int inside_pt(Aw *a, rect_t r){
    return a->mx >= (int)r.x && a->mx < (int)(r.x + r.w) && a->my >= (int)r.y && a->my < (int)(r.y + r.h);
}

/* ---- aw_webview: Husser (ring-3) hosts the page, AW blits its frames ---- */
#define WEB_FAIL_LEN 0xFFFFFFFFu

/* Read a page-relative resource from the app's files. Resolution order
 * (assets are packaged flat next to MAIN.FAS, under APPS/<ID>/):
 *   1. the running program's directory + rel   (the sibling rule, as imports)
 *   2. rel as given (root-relative, like read_file)
 *   3. the basename of rel, in the program's directory
 * NULL when not found. */
static char *web_read(const char *rel, u32 *len){
    char path[160];
    const char *p = rel;
    while(p[0] == '.' && p[1] == '/') p += 2;
    while(*p == '/') p++;
    char *q = path;
    for(const char *s = p; *s && *s != '?' && *s != '#'; s++)
        if(q < path + sizeof path - 1) *q++ = *s;
    *q = 0;
    char dir[96];
    dir[0] = 0;
    const char *prog = fz_task_prog_path();
    if(prog && *prog){
        copy(dir, prog, (int)sizeof dir);
        char *slash = 0;
        for(char *s = dir; *s; s++) if(*s == '/') slash = s;
        if(slash) *slash = 0; else dir[0] = 0;
    }
    char cand[224];
    char *buf = 0; u32 n = 0;
    if(dir[0]){
        int m = 0;
        for(const char *s = dir; *s && m < 100; s++) cand[m++] = *s;
        if(m < 110) cand[m++] = '/';
        for(const char *s = path; *s && m < 220; s++) cand[m++] = *s;
        cand[m] = 0;
        if(fz_read_fat(cand, &buf, &n) == 0){ *len = n; return buf; }
    }
    if(fz_read_fat(path, &buf, &n) == 0){ *len = n; return buf; }
    const char *base = path;
    for(const char *s = path; *s; s++) if(*s == '/') base = s + 1;
    if(base != path){
        if(dir[0]){
            int m = 0;
            for(const char *s = dir; *s && m < 100; s++) cand[m++] = *s;
            if(m < 110) cand[m++] = '/';
            for(const char *s = base; *s && m < 220; s++) cand[m++] = *s;
            cand[m] = 0;
            if(fz_read_fat(cand, &buf, &n) == 0){ *len = n; return buf; }
        }
        if(fz_read_fat(base, &buf, &n) == 0){ *len = n; return buf; }
    }
    return 0;
}

static int web_is_local(const char *url){
    if(!url || !*url) return 0;
    if(!strncmp(url, "data:", 5)) return 0;
    for(const char *p = url; *p; p++)
        if(p[0] == ':' && p[1] == '/') return 0;   /* some scheme:// */
    return 1;
}

/* ---- bridge channels: storage / dialog, gated by the META perms ---- */
static int web_progdir(char *out, int cap){
    const char *prog = fz_task_prog_path();
    if(!prog || !*prog) return 0;
    const char *slash = 0;
    for(const char *p = prog; *p; p++) if(*p == '/') slash = p;
    if(!slash) return 0;
    int n = (int)(slash - prog);
    if(n <= 0 || n >= cap) return 0;
    memcpy(out, prog, (size_t)n);
    out[n] = 0;
    return 1;
}

/* The running package's declared permissions (perms= in APPS/<ID>/META,
 * written by pkg at install). Fail-closed: no META, no permissions. */
static int web_perm(Aw *a, const char *perm){
    if(!a->web_perms_loaded){
        a->web_perms_loaded = 1;
        a->web_perms[0] = 0;
        u32 len = 0;
        char *meta = web_read("META", &len);
        if(meta){
            char *p = strstr(meta, "perms=");
            if(p){
                p += 6;
                int i = 0;
                while(*p && *p != '\n' && *p != '\r' && i < (int)sizeof a->web_perms - 1)
                    a->web_perms[i++] = *p++;
                a->web_perms[i] = 0;
            }
            kfree(meta);
        }
    }
    int plen = (int)strlen(perm);
    const char *p = a->web_perms;
    while(*p){
        while(*p == ' ' || *p == '\t') p++;
        const char *e = p;
        while(*e && *e != ',') e++;
        const char *t = e;
        while(t > p && (t[-1] == ' ' || t[-1] == '\t')) t--;
        if(t - p == plen && !strncmp(p, perm, plen)) return 1;
        p = *e == ',' ? e + 1 : e;
    }
    return 0;
}

/* Tiny JSON helpers (the bridge payloads are flat {"k":"v"} objects). */
static int json_str(const char *body, const char *key, char *out, int cap){
    char pat[40];
    int m = 0;
    pat[m++] = '"';
    for(const char *s = key; *s && m < 38; s++) pat[m++] = *s;
    pat[m++] = '"';
    pat[m] = 0;
    const char *p = strstr(body, pat);
    if(!p) return 0;
    p = strchr(p + m, ':');
    if(!p) return 0;
    p++;
    while(*p == ' ' || *p == '\t') p++;
    if(*p != '"') return 0;
    p++;
    int i = 0;
    while(*p && *p != '"'){
        char c = *p++;
        if(c == '\\' && *p){
            char e = *p++;
            c = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e;
            if(e == 'u'){ for(int k = 0; k < 4 && *p; k++) p++; c = '?'; }
        }
        if(i < cap - 1) out[i++] = c;
    }
    out[i] = 0;
    return 1;
}

static void json_escape(char *out, int cap, const char *in){
    int i = 0;
    for(const char *p = in; *p && i < cap - 8; p++){
        unsigned char c = (unsigned char)*p;
        if(c == '"' || c == '\\'){ out[i++] = '\\'; out[i++] = (char)c; }
        else if(c == '\n'){ out[i++] = '\\'; out[i++] = 'n'; }
        else if(c == '\r'){ out[i++] = '\\'; out[i++] = 'r'; }
        else if(c == '\t'){ out[i++] = '\\'; out[i++] = 't'; }
        else if(c >= 32) out[i++] = (char)c;
    }
    out[i] = 0;
}

static void web_reply_text(u32 id, u32 status, const char *body){
    husser_fetch_res(id, status, body, (u32)strlen(body));
}
static void web_reply_fail(u32 id, u32 status){
    husser_fetch_res(id, status, NULL, WEB_FAIL_LEN);
}
static void web_reply_json_err(u32 id, u32 status, const char *msg){
    char buf[160];
    char esc[96];
    json_escape(esc, sizeof esc, msg);
    int m = 0;
    const char *pre = "{\"error\":\"";
    for(const char *p = pre; *p; p++) buf[m++] = *p;
    for(const char *p = esc; *p; p++) buf[m++] = *p;
    buf[m++] = '"'; buf[m++] = '}'; buf[m] = 0;
    web_reply_text(id, status, buf);
}

/* storage channel: <progdir>/AMDSTORE.TXT, one "key\tvalue" per line. */
#define STORE_MAX (64u * 1024u)
static int store_path(Aw *a, char *out, int cap){
    (void)a;
    char dir[96];
    if(!web_progdir(dir, sizeof dir)) return 0;
    int m = 0;
    for(const char *p = dir; *p && m < cap - 16; p++) out[m++] = *p;
    const char *suf = "/AMDSTORE.TXT";
    for(const char *p = suf; *p && m < cap - 1; p++) out[m++] = *p;
    out[m] = 0;
    return 1;
}

static char *store_load(Aw *a, u32 *len){
    char path[160];
    if(!store_path(a, path, sizeof path)){ *len = 0; return 0; }
    char *buf = 0; u32 n = 0;
    if(fz_read_fat(path, &buf, &n) != 0){ *len = 0; return 0; }
    if(n > STORE_MAX){ kfree(buf); *len = 0; return 0; }
    *len = n;
    return buf;
}

static int store_save(Aw *a, const char *buf, u32 len){
    char path[160];
    if(!store_path(a, path, sizeof path)) return -1;
    if(!auth_may(path, 1)) return -1;
    if(fat32_write_path(path, buf, len) != 0) return -1;
    auth_claim(path);
    return 0;
}

static int store_key_ok(const char *k){
    int n = 0;
    for(const char *p = k; *p; p++){
        char c = *p;
        if(!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
             (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
            return 0;
        n++;
    }
    return n >= 1 && n <= 48;
}

/* Find key's line [start,end) in store content (end past the '\n'). */
static int store_find(const char *buf, u32 len, const char *key,
                      u32 *vstart, u32 *vend, u32 *lstart, u32 *lend){
    u32 klen = (u32)strlen(key);
    u32 i = 0;
    while(i < len){
        u32 ls = i;
        while(i < len && buf[i] != '\n') i++;
        u32 le = i < len ? i + 1 : i;
        u32 tab = ls;
        while(tab < le && buf[tab] != '\t' && buf[tab] != '\n') tab++;
        if(buf[tab] == '\t' && tab - ls == klen && !strncmp(buf + ls, key, klen)){
            *vstart = tab + 1;
            *vend = le && buf[le - 1] == '\n' ? le - 1 : le;
            *lstart = ls; *lend = le;
            return 1;
        }
        i = le;
    }
    return 0;
}

static void invoke_storage(Aw *a, u32 id, const char *body){
    if(!web_perm(a, "storage")){
        web_reply_json_err(id, 403, "the storage channel needs the storage permission");
        return;
    }
    char op[16], key[64], val[2100];
    if(!json_str(body, "op", op, sizeof op)){ web_reply_json_err(id, 400, "missing op"); return; }
    if(!strcmp(op, "keys") || !strcmp(op, "read") || !strcmp(op, "write")){
        u32 clen = 0;
        char *content = store_load(a, &clen);
        if(!strcmp(op, "keys")){
            char *out = kmalloc(4096);
            if(!out){ if(content) kfree(content); web_reply_json_err(id, 500, "out of memory"); return; }
            int m = 0;
            const char *pre = "{\"keys\":[";
            for(const char *p = pre; *p; p++) out[m++] = *p;
            int first = 1;
            u32 i = 0;
            while(content && i < clen){
                u32 ls = i;
                while(i < clen && content[i] != '\n') i++;
                u32 le = i < clen ? i + 1 : i;
                u32 tab = ls;
                while(tab < le && content[tab] != '\t' && content[tab] != '\n') tab++;
                if(content[tab] == '\t' && tab > ls){
                    if(!first && m < 4000) out[m++] = ',';
                    first = 0;
                    if(m < 4000) out[m++] = '"';
                    for(u32 k = ls; k < tab && m < 4000; k++){
                        char c = content[k];
                        if(c == '"' || c == '\\') out[m++] = '\\';
                        if(m < 4000) out[m++] = c;
                    }
                    if(m < 4000) out[m++] = '"';
                }
                i = le;
            }
            out[m++] = ']'; out[m++] = '}'; out[m] = 0;
            if(content) kfree(content);
            web_reply_text(id, 200, out);
            kfree(out);
            return;
        }
        /* read/write: app-dir files by bare name only (no directories) */
        char path[32];
        if(!json_str(body, "path", path, sizeof path) || !store_key_ok(path) ||
           strchr(path, '/') || path[0] == '.'){
            if(content) kfree(content);
            web_reply_json_err(id, 400, "bad path"); return;
        }
        for(char *p = path; *p; p++)      /* FAT here is upper-case 8.3 */
            if(*p >= 'a' && *p <= 'z') *p -= 32;
        char dir[96], full[160];
        if(!web_progdir(dir, sizeof dir)){ if(content) kfree(content); web_reply_fail(id, 500); return; }
        int fm = 0;
        for(const char *p = dir; *p && fm < 120; p++) full[fm++] = *p;
        if(fm < 150) full[fm++] = '/';
        for(const char *p = path; *p && fm < 155; p++) full[fm++] = *p;
        full[fm] = 0;
        if(!strcmp(op, "read")){
            char *data = 0; u32 dlen = 0;
            if(content) kfree(content);
            if(fz_read_fat(full, &data, &dlen) != 0){
                web_reply_json_err(id, 404, "no such file"); return;
            }
            if(dlen > STORE_MAX){
                kfree(data);
                web_reply_json_err(id, 413, "file too large"); return;
            }
            char *out = kmalloc((size_t)dlen * 2 + 64);
            if(!out){ kfree(data); web_reply_json_err(id, 500, "out of memory"); return; }
            char *esc = kmalloc((size_t)dlen * 2 + 2);
            if(!esc){ kfree(data); kfree(out); web_reply_json_err(id, 500, "out of memory"); return; }
            json_escape(esc, (int)((size_t)dlen * 2 + 2), data);
            kfree(data);
            int m = 0;
            const char *pre = "{\"text\":\"";
            for(const char *p = pre; *p; p++) out[m++] = *p;
            for(const char *p = esc; *p; p++) out[m++] = *p;
            out[m++] = '"'; out[m++] = '}'; out[m] = 0;
            kfree(esc);
            web_reply_text(id, 200, out);
            kfree(out);
            return;
        }
        /* write */
        if(content) kfree(content);
        char *text = kmalloc(16384);
        if(!text){ web_reply_json_err(id, 500, "out of memory"); return; }
        if(!json_str(body, "text", text, 16384)){
            kfree(text);
            web_reply_json_err(id, 400, "missing text"); return;
        }
        int ok = auth_may(full, 1) && fat32_write_path(full, text, (u32)strlen(text)) == 0;
        if(ok) auth_claim(full);
        kfree(text);
        if(ok) web_reply_text(id, 200, "{\"ok\":true}");
        else web_reply_json_err(id, 403, "cannot write the file");
        return;
    }
    if(!json_str(body, "key", key, sizeof key) || !store_key_ok(key)){
        web_reply_json_err(id, 400, "bad key"); return;
    }
    u32 len = 0;
    char *content = store_load(a, &len);
    u32 vs = 0, ve = 0, ls = 0, le = 0;
    int found = content && store_find(content, len, key, &vs, &ve, &ls, &le);
    if(!strcmp(op, "get")){
        if(found){
            char raw[2100];
            u32 n = ve - vs < sizeof raw - 1 ? ve - vs : sizeof raw - 1;
            memcpy(raw, content + vs, n); raw[n] = 0;
            char esc[2200];
            json_escape(esc, sizeof esc, raw);
            char buf[2300];
            int m = 0;
            const char *pre = "{\"value\":\"";
            for(const char *p = pre; *p; p++) buf[m++] = *p;
            for(const char *p = esc; *p && m < (int)sizeof buf - 4; p++) buf[m++] = *p;
            buf[m++] = '"'; buf[m++] = '}'; buf[m] = 0;
            web_reply_text(id, 200, buf);
        } else web_reply_text(id, 200, "{\"value\":null}");
    } else if(!strcmp(op, "set") || !strcmp(op, "remove")){
        if(!strcmp(op, "set") && !json_str(body, "value", val, sizeof val)){
            if(content) kfree(content);
            web_reply_json_err(id, 400, "missing value"); return;
        }
        u32 cap = len + (u32)strlen(key) + 2100 + 8;
        if(cap > STORE_MAX){
            if(content) kfree(content);
            web_reply_json_err(id, 413, "store is full"); return;
        }
        char *nc = kmalloc(cap);
        if(!nc){ if(content) kfree(content); web_reply_json_err(id, 500, "out of memory"); return; }
        u32 m = 0;
        if(content){
            if(ls > 0){ memcpy(nc, content, ls); m = ls; }
            if(le < len){ memcpy(nc + m, content + le, len - le); m += len - le; }
        }
        if(!strcmp(op, "set")){
            for(const char *p = key; *p; p++) nc[m++] = *p;
            nc[m++] = '\t';
            for(char *p = val; *p; p++)
                nc[m++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : *p;
            nc[m++] = '\n';
        }
        if(content) kfree(content);
        if(store_save(a, nc, m) != 0){
            kfree(nc);
            web_reply_json_err(id, 500, "cannot write the store"); return;
        }
        kfree(nc);
        web_reply_text(id, 200, "{\"ok\":true}");
    } else {
        web_reply_json_err(id, 400, "unknown storage op");
    }
    if(content) kfree(content);
}

/* dialog channel: the OS-drawn sysdlg, like aw_sysdialog. Needs system. */
static void invoke_dialog(Aw *a, u32 id, const char *body){
    if(!web_perm(a, "system")){
        web_reply_json_err(id, 403, "the dialog channel needs the system permission");
        return;
    }
    if(!fz_task_cur){ web_reply_fail(id, 500); return; }
    char op[16], title[128], msg[512], ok[48], cancel[48];
    json_str(body, "op", op, sizeof op);
    json_str(body, "title", title, sizeof title);
    json_str(body, "message", msg, sizeof msg);
    if(!json_str(body, "ok", ok, sizeof ok)) copy(ok, "OK", sizeof ok);
    if(!json_str(body, "cancel", cancel, sizeof cancel)) copy(cancel, "Cancel", sizeof cancel);
    if(!strcmp(op, "alert")) cancel[0] = 0;
    if(sysdlg_request(fz_task_cur, title, msg, ok, cancel) < 0){
        web_reply_json_err(id, 409, "another dialog is already up");
        return;
    }
    int r = 0;
    for(;;){
        r = sysdlg_result(fz_task_cur);
        if(r >= 0) break;
        fz_task_sleep(30);
    }
    sysdlg_done(fz_task_cur);
    web_reply_text(id, 200, r ? "{\"result\":1}" : "{\"result\":0}");
}

static void url_decode(char *out, int cap, const char *in){
    int i = 0;
    for(const char *p = in; *p && i < cap - 1; p++){
        if(p[0] == '%' && p[1] && p[2]){
            int v = 0;
            for(int k = 1; k <= 2; k++){
                char h = p[k];
                v = v * 16 + (h >= '0' && h <= '9' ? h - '0' :
                              h >= 'a' && h <= 'f' ? h - 'a' + 10 :
                              h >= 'A' && h <= 'F' ? h - 'A' + 10 : 0);
            }
            out[i++] = (char)v;
            p += 2;
        } else out[i++] = *p;
    }
    out[i] = 0;
}

/* One amdroid.invoke() from the page. Builtins answer here; anything else
 * is queued for the app's Fuss code (aw_web_next / aw_web_reply). */
static void web_invoke(Aw *a, u32 id, const char *channel, const char *body){
    if(!strcmp(channel, "storage")){ invoke_storage(a, id, body); return; }
    if(!strcmp(channel, "dialog")){ invoke_dialog(a, id, body); return; }
    if(!strcmp(channel, "log")){
        web_reply_text(id, 200, "{\"ok\":true}");
        return;
    }
    if(!strcmp(channel, "notify")){
        char title[128], msg[512];
        json_str(body, "title", title, sizeof title);
        json_str(body, "message", msg, sizeof msg);
        ui_notify(-1, title, msg);
        web_reply_text(id, 200, "{\"ok\":true}");
        return;
    }
    if(!strcmp(channel, "shell")){
        /* electron shell.openExternal: open the URL in the Browser app */
        char op[16], url[512];
        if(!json_str(body, "op", op, sizeof op) || strcmp(op, "open") ||
           !json_str(body, "url", url, sizeof url) ||
           (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))){
            web_reply_json_err(id, 400, "shell: only http(s) URLs");
            return;
        }
        extern const app_t app_browser;
        extern void browser_open_text(const char *s);
        extern int gui_open_app_index(int a);     /* gui.c: launch an app by index */
        int ai = ui_app_index(&app_browser);
        if(ai < 0){ web_reply_json_err(id, 500, "the Browser is not available"); return; }
        browser_open_text(url);
        gui_open_app_index(ai);
        web_reply_text(id, 200, "{\"ok\":true}");
        return;
    }
    if(a->web_ninv >= (int)(sizeof a->web_inv / sizeof a->web_inv[0])){
        web_reply_fail(id, 503);
        return;
    }
    int i = a->web_ninv++;
    a->web_inv[i].id = id;
    copy(a->web_inv[i].channel, channel, (int)sizeof a->web_inv[i].channel);
    copy(a->web_inv[i].payload, body, (int)sizeof a->web_inv[i].payload);
}

static void web_reset_queues(Aw *a){
    a->web_nserved = 0;
    a->web_ninv = 0;
    a->inv_cur_id = 0;
    a->web_last_fetch = 0;
    a->web_fetch_seq = 0;
    a->web_need_seq = 0;
    const volatile husser_shm_t *h = husser_header();
    a->web_nav_seq = h ? h->nav_seq : 0;
}

/* Load `path` (an app file) into Husser at the node's current size. */
static int web_load(Aw *a, AwNode *nd, rect_t r, const char *path){
    u32 len = 0;
    char *html = web_read(path, &len);
    if(!html) return -1;
    u32 w = r.w > HUSSER_MAX_W ? HUSSER_MAX_W : r.w;
    u32 hh = r.h > HUSSER_MAX_H ? HUSSER_MAX_H : r.h;
    if(!a->web_open){
        if(husser_open(w, hh) < 0){ kfree(html); return -1; }
        web_host = a->owner;
        a->web_open = 1;
    } else if(w != a->web_w || hh != a->web_h){
        husser_resize(w, hh);
    }
    a->web_w = w; a->web_h = hh;
    a->web_scroll = 0;
    copy(a->web_cur, path, (int)sizeof a->web_cur);
    husser_set_url(path);
    husser_load(html, len, 0);
    kfree(html);
    (void)nd;
    web_reset_queues(a);
    return 0;
}

/* Answer Husser's subresource needs + relative fetch()s from app files. */
static void web_serve(Aw *a){
    const volatile husser_shm_t *h = husser_header();
    if(!h) return;
    if(h->need_seq != a->web_need_seq){
        a->web_need_seq = h->need_seq;
        for(u32 k = 0; k < h->need_count && k < HUSSER_NEED_MAX; k++){
            u32 kind = h->need[k].kind, idx = h->need[k].idx;
            if(kind < 1 || kind > 3) continue;
            int dup = 0;
            for(int s = 0; s < a->web_nserved; s++)
                if(a->web_served[s].kind == kind && a->web_served[s].idx == idx){ dup = 1; break; }
            if(dup) continue;
            if(a->web_nserved < (int)(sizeof a->web_served / sizeof a->web_served[0])){
                a->web_served[a->web_nserved].kind = kind;
                a->web_served[a->web_nserved].idx = idx;
                a->web_nserved++;
            }
            char url[HUSSER_URL_NEED];
            copy(url, (const char *)h->need[k].url, (int)sizeof url);
            if(!strncmp(url, "data:", 5)) continue;    /* Husser decodes those itself */
            u32 len = 0; char *buf = 0;
            if(web_is_local(url)) buf = web_read(url, &len);
            else if((!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)) &&
                    web_perm(a, "network")){
                /* remote subresource (script/css/img): GET via net_fetch */
                u8 *data = 0; u32 dlen = 0;
                if(!net_fetch(url, &data, &dlen, 4u << 20)){ buf = (char *)data; len = dlen; }
            }
            husser_res(kind, idx, buf, buf ? len : WEB_FAIL_LEN);
            if(buf) kfree(buf);
        }
    }
    if(h->fetch_seq != a->web_fetch_seq){
        a->web_fetch_seq = h->fetch_seq;
        static u8 ent[HUSSER_FETCH_ENT];
        for(u32 k = 0; k < h->fetch_count && k < HUSSER_FETCH_MAX; k++){
            husser_read(HUSSER_FETCHQ_OFF + (u64)k * HUSSER_FETCH_ENT, ent, 4);
            u32 id = (u32)ent[0] | (u32)ent[1] << 8 | (u32)ent[2] << 16 | (u32)ent[3] << 24;
            if(id <= a->web_last_fetch) continue;
            a->web_last_fetch = id;
            husser_read(HUSSER_FETCHQ_OFF + (u64)k * HUSSER_FETCH_ENT, ent, HUSSER_FETCH_ENT);
            /* entry: u32 id, URL\0, method\0, ctype\0, u32 body len, body */
            char u[512], method[16];
            const char *p = (const char *)ent + 4;
            int lim = (int)HUSSER_FETCH_ENT - 4, at = 0;
            while(at < lim && p[at]){ if(at < (int)sizeof u - 1) u[at] = p[at]; at++; }
            u[at < (int)sizeof u ? at : (int)sizeof u - 1] = 0;
            at++;
            int mm = 0;
            while(at < lim && p[at]){ if(mm < 15) method[mm++] = p[at]; at++; }
            method[mm] = 0;
            at++;
            while(at < lim && p[at]) at++;   /* skip content type */
            at++;
            u32 blen = 0;
            if(at + 4 <= lim){
                const u8 *b = ent + 4 + at;
                blen = (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
                at += 4;
                if(blen > (u32)(lim - at)) blen = (u32)(lim - at);
            }
            char *fbody = kmalloc((size_t)blen + 1);
            if(fbody){ memcpy(fbody, p + at, blen); fbody[blen] = 0; }
            if(!strncmp(u, "amdroid://invoke/", 17)){
                char channel[48];
                url_decode(channel, sizeof channel, u + 17);
                web_invoke(a, id, channel, fbody ? fbody : "");
            } else if(!strncmp(u, "http://", 7) || !strncmp(u, "https://", 8)){
                if(strcmp(method, "GET") && strcmp(method, "HEAD")){
                    web_reply_fail(id, 501);   /* net_fetch is GET-only */
                } else if(!web_perm(a, "network")){
                    web_reply_fail(id, 403);
                } else {
                    u8 *data = 0; u32 dlen = 0;
                    if(!net_fetch(u, &data, &dlen, 1u << 20))
                        husser_fetch_res(id, 200, data, dlen);
                    else
                        web_reply_fail(id, 502);
                    if(data) kfree(data);
                }
            } else {
                u32 len = 0; char *buf = 0;
                if(web_is_local(u)) buf = web_read(u, &len);
                husser_fetch_res(id, buf ? 200 : 404, buf, buf ? len : 0);
                if(buf) kfree(buf);
            }
            if(fbody) kfree(fbody);
        }
    }
    if(h->nav_seq != a->web_nav_seq){
        a->web_nav_seq = h->nav_seq;
        char url[512];
        copy(url, (const char *)h->nav_url, (int)sizeof url);
        /* local navigation only: reload from the app's files */
        AwNode *nd = 0;
        for(int i = 0; i < a->n; i++) if(a->nd[i].kind == AW_WEBVIEW){ nd = &a->nd[i]; break; }
        if(nd && web_is_local(url) && url[0]){
            rect_t r = nd->r;
            u32 len = 0; char *html = web_read(url, &len);
            if(html){
                a->web_scroll = 0;
                copy(a->web_cur, url, (int)sizeof a->web_cur);
                husser_set_url(url);
                husser_load(html, len, 0);
                kfree(html);
                web_reset_queues(a);
            }
        }
    }
}

static void web_draw(Aw *a, int i){
    AwNode *nd = &a->nd[i];
    rect_t r = nd->r;
    const mui_colors_t *mc = mui_c();
    if(r.w < 8 || r.h < 8) return;
    if(web_host && web_host != a->owner){
        mui_text_fit(r.x, r.y + 4, r.w, "webview busy (another app is using Husser)",
                     mc->text_dim, mui_m()->t_label);
        return;
    }
    if(!a->web_open && husser_alive()){        /* the Browser owns Husser right now */
        mui_text_fit(r.x, r.y + 4, r.w, "webview busy (Browser is using Husser)",
                     mc->text_dim, mui_m()->t_label);
        return;
    }
    if(a->web_open && !husser_alive()){
        mui_text_fit(r.x, r.y + 4, r.w, "webview stopped (the page crashed Husser)",
                     mc->text_dim, mui_m()->t_label);
        a->web_open = 0;
        if(web_host == a->owner) web_host = 0;
        return;
    }
    if(!a->web_open){
        if(web_load(a, nd, r, nd->buf) < 0){
            mui_text_fit(r.x, r.y + 4, r.w, "cannot read the webview page",
                         mc->text_dim, mui_m()->t_label);
            return;
        }
    }
    husser_pump();
    web_serve(a);
    const volatile husser_shm_t *h = husser_header();
    u32 w = r.w > HUSSER_MAX_W ? HUSSER_MAX_W : r.w;
    u32 hh = r.h > HUSSER_MAX_H ? HUSSER_MAX_H : r.h;
    if((w != a->web_w || hh != a->web_h) && h && h->frame_seq && !husser_busy()){
        a->web_w = w; a->web_h = hh;
        husser_resize(w, hh);
    }
    int hov = inside_pt(a, r);
    if(a->pressed && hov){
        a->web_focus = 1;
        husser_click(a->mx - (int)r.x, a->my - (int)r.y);
    } else if(a->pressed && !hov) a->web_focus = 0;
    if(hov && a->wheel && h){
        int maxs = (int)h->page_h - (int)a->web_h;
        if(maxs < 0) maxs = 0;
        a->web_scroll += a->wheel;
        if(a->web_scroll < 0) a->web_scroll = 0;
        if(a->web_scroll > maxs) a->web_scroll = maxs;
        husser_paint((u32)a->web_scroll);
    }
    if(a->web_focus && h && h->input_focus && fz_task_cur){
        int c;
        while((c = fz_task_key()) >= 0){
            if(c == 27) husser_key(27);
            else husser_key((u32)(c & 0x7F));
        }
    }
    if(h && h->frame_seq){
        fb_set_clip(r.x, r.y, r.w, r.h);
        husser_blit(r.x, r.y, r.w, r.h);
        fb_clear_clip();
    } else {
        mui_text_fit(r.x, r.y + 4, r.w, "loading…", mc->text_dim, mui_m()->t_label);
    }
}

static void draw_node(Aw *a, int i){
    AwNode *nd = &a->nd[i];
    rect_t r = nd->r;
    const mui_colors_t *mc = mui_c();
    mui_style_t def = MUI_STYLE_DEFAULT;
    rect_t clip = { 0, 0, 0, 0 };
    int clip_on = 0, clip_content = 0;
    nd->clicked = 0;
    switch(nd->kind){
    case AW_CARD: mui_card(r, mui_m()->r_card, 0); break;
    case AW_LABEL: case AW_TITLE:
        mui_text_fit(r.x, r.y + 2, r.w, nd->text, mc->text, nd->scale);
        break;
    case AW_SECTION: mui_section(r, r.y, nd->text); break;
    case AW_BUTTON: {
        int hov = inside_pt(a, r);
        mui_button_ex(r, nd->text, nd->style, hov && a->down, &def);
        if(a->pressed && hov) nd->clicked = 1;
        break;
    }
    case AW_CHIP: {
        mui_chip_ex(r, nd->text, nd->value != 0, &def);
        if(a->pressed && inside_pt(a, r)){ nd->value = nd->value ? 0 : 1; nd->clicked = 1; }
        break;
    }
    case AW_SLIDER: {
        if(a->pressed && inside_pt(a, r)) a->drag = i;
        if(a->drag == i && a->down && a->mx >= (int)r.x && r.w > 0){
            double t = (double)(a->mx - (int)r.x) / (double)r.w;
            if(t < 0) t = 0; if(t > 1) t = 1;
            nd->value = nd->lo + t * (nd->hi - nd->lo);
        }
        if(a->released && a->drag == i) a->drag = -1;
        int iv = (int)((nd->value - nd->lo) * 1000.0 / (nd->hi - nd->lo) + 0.5);
        mui_slider_ex(r, iv, 0, 1000, &def);
        break;
    }
    case AW_TOGGLE:
        mui_switch_ex(r, nd->value != 0, &def);
        if(a->pressed && inside_pt(a, r)){ nd->value = nd->value ? 0 : 1; nd->clicked = 1; }
        break;
    case AW_CHECK: {
        int on = nd->value != 0;
        int hov = inside_pt(a, r);
        rect_t box = { r.x, r.y + 4, 24, 24 };
        mui_rrect_b(box, 6, on ? mc->accent : mc->surface_hi, 0);
        if(on){
            ui_line((int)box.x + 5, (int)box.y + 12, (int)box.x + 10, (int)box.y + 17, 3, mc->on_accent);
            ui_line((int)box.x + 10, (int)box.y + 17, (int)box.x + 19, (int)box.y + 7, 3, mc->on_accent);
        }
        if(nd->text[0]) mui_text_fit(r.x + 32, r.y + 6, r.w > 32 ? r.w - 32 : 0, nd->text, mc->text, mui_m()->t_body);
        if(a->pressed && hov){ nd->value = on ? 0 : 1; nd->clicked = 1; }
        break;
    }
    case AW_PROGRESS: {
        int v = (int)nd->value;
        if(v < 0) v = 0; if(v > 100) v = 100;
        if(nd->text[0]) mui_text_fit(r.x, r.y + 2, r.w, nd->text, mc->text, mui_m()->t_label);
        rect_t bar = { r.x, r.y + 32, r.w, 10 };
        ui_rrect(bar.x, bar.y, bar.w, bar.h, 5, mc->surface_hi);
        if(v > 0 && bar.w > 0) ui_rrect(bar.x, bar.y, bar.w * (u32)v / 100, bar.h, 5, mc->accent);
        break;
    }
    case AW_SEP:
        if(r.h > 0) ui_fill((rect_t){ r.x, r.y + r.h / 2, r.w, 1 }, mc->divider);
        break;
    case AW_TEXTFIELD: {
        int focused = a->focus == i;
        if(a->pressed && inside_pt(a, r) && !focused) a->focus = i;
        else if(a->pressed && !inside_pt(a, r) && focused) a->focus = -1;
        focused = a->focus == i;
        if(focused && fz_task_cur){
            int len = (int)strlen(nd->buf);
            int c;
            while((c = fz_task_key()) >= 0){
                if(c == 27 || c == '\n' || c == '\r'){ a->focus = -1; focused = 0; break; }
                if(c == 8 || c == 127){ if(len > 0) nd->buf[--len] = 0; }
                else if(c >= 32 && c < 127 && len < (int)sizeof nd->buf - 1){ nd->buf[len++] = (char)c; nd->buf[len] = 0; }
            }
        }
        mui_field(r, "", nd->buf, focused, focused && ((a->frame / 30) & 1) == 0);
        break;
    }
    case AW_LIST: {
        int rowh = (int)mui_m()->row_h;
        int sel = (int)nd->value;
        int content = nd->nitems * rowh + 4;
        int maxscroll = content - (int)r.h;
        if(maxscroll < 0) maxscroll = 0;
        if(inside_pt(a, r)) nd->scroll += a->wheel;
        if(sel >= 0 && sel < nd->nitems){
            int top = sel * rowh - nd->scroll;
            if(top < 0) nd->scroll = sel * rowh;
            else if(top + rowh > (int)r.h) nd->scroll = sel * rowh + rowh - (int)r.h;
        }
        if(nd->scroll < 0) nd->scroll = 0;
        if(nd->scroll > maxscroll) nd->scroll = maxscroll;
        mui_card(r, mui_m()->r_card, 0);
        fb_set_clip(r.x, r.y, r.w, r.h);
        for(int k = nd->scroll / rowh; k < nd->nitems; k++){
            int ry = (int)r.y + 2 + k * rowh - nd->scroll;
            if(ry + rowh < (int)r.y || ry >= (int)r.y + (int)r.h) continue;
            mui_row_t row;
            memset(&row, 0, sizeof row);
            row.title = nd->items[k];
            row.selected = (k == sel);
            mui_row((rect_t){ r.x + 2, (u32)ry, r.w - 4, (u32)rowh }, &row);
        }
        fb_clear_clip();
        if(a->pressed && inside_pt(a, r)){
            int idx = (nd->scroll + (a->my - (int)r.y - 2)) / rowh;
            if(idx >= 0 && idx < nd->nitems){ nd->value = idx; nd->clicked = 1; }
        }
        break;
    }
    case AW_TABS: {
        const char *ptrs[16];
        int icons[16], badges[16] = { 0 };
        int n = nd->nitems > 16 ? 16 : nd->nitems;
        for(int k = 0; k < n; k++){ ptrs[k] = nd->items[k]; icons[k] = -1; }
        int cur = (int)nd->value;
        if(cur < 0) cur = 0;
        if(n > 0 && cur >= n) cur = n - 1;
        if(n > 0){
            mui_tabs(r, ptrs, icons, badges, n, cur);
            if(a->pressed){
                int hit_i = mui_tabs_hit(r, n, a->mx, a->my);
                if(hit_i >= 0){ nd->value = hit_i; nd->clicked = 1; }
            }
        }
        break;
    }
    case AW_IMAGE: {
        mui_rrect_b(r, 12, mc->surface_hi, -1);
        ui_disc((int)(r.x + r.w - 34), (int)(r.y + 30), 10, mc->accent_soft);
        ui_rrect(r.x + 10, r.y + r.h - 42, r.w - 20, 24, 8, mc->accent_soft);
        u32 tw = ui_text_w(nd->text, mui_m()->t_label);
        ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + r.h - 28, nd->text, mc->text_dim, mui_m()->t_label);
        break;
    }
    case AW_WEBVIEW: web_draw(a, i); break;
    case AW_SCROLL: {
        int content = nd->pad * 2, nch = 0;
        for(int c = nd->first; c >= 0; c = a->nd[c].next){ content += a->nd[c].nh; nch++; }
        if(nch > 1) content += (nch - 1) * gap_of(nd);
        if(inside_pt(a, r)) nd->scroll += a->wheel;
        int maxscroll = content - (int)r.h;
        if(maxscroll < 0) maxscroll = 0;
        if(nd->scroll < 0) nd->scroll = 0;
        if(nd->scroll > maxscroll) nd->scroll = maxscroll;
        clip = r; clip_on = 1; clip_content = content;
        break;
    }
    default: break;   /* COL/ROW/SPACE paint nothing themselves */
    }
    if(clip_on) fb_set_clip(clip.x, clip.y, clip.w, clip.h);
    for(int c = nd->first; c >= 0; c = a->nd[c].next) draw_node(a, c);
    if(clip_on){
        fb_clear_clip();
        if(clip_content > (int)clip.h){
            mui_scroll_t s;
            memset(&s, 0, sizeof s);
            s.y = nd->scroll;
            s.max = clip_content - (int)clip.h;
            mui_scroll_bar(&s, clip);
        }
    }
}

static void aw_show_impl(Aw *a, int root, rect_t area){
    a->cw = (int)fb_width(); a->ch = (int)fb_height();
    a->mx = a->my = -1; a->down = 0;
    if(fz_task_cur) fz_task_mouse_state(&a->mx, &a->my, &a->down);
    a->pressed = a->down && !a->pdown;
    a->released = !a->down && a->pdown;
    a->pdown = a->down;
    a->frame++;
    /* wheel/PgUp/PgDn arrive as keys (150/151, 0x88/0x89 — see ui.c's
     * scroll_drain): take them here, put anything else back for the app
     * (or for a focused text field below, which reads the ungotten key). */
    a->wheel = 0;
    if(fz_task_cur) for(;;){
        int c = fz_task_key();
        if(c < 0) break;
        if(c == 151) a->wheel += 48;
        else if(c == 150) a->wheel -= 48;
        else if(c == 0x89) a->wheel += a->ch * 7 / 8;
        else if(c == 0x88) a->wheel -= a->ch * 7 / 8;
        else { fz_task_key_unget(c); break; }
    }
    mui_begin(area);
    mui_page(area);
    measure(a, root);
    int gut = mui_m()->gut ? (int)mui_m()->gut : 14;
    rect_t rr = { area.x + (u32)gut, area.y + (u32)gut,
                  area.w > (u32)(gut * 2) ? area.w - (u32)(gut * 2) : 0,
                  area.h > (u32)(gut * 2) ? area.h - (u32)(gut * 2) : 0 };
    if(a->nd[root].fw >= 0) rr.w = (u32)a->nd[root].fw;
    if(a->nd[root].fh >= 0) rr.h = (u32)a->nd[root].fh;
    arrange(a, root, rr);
    draw_node(a, root);
}

BI(aw_show){
    Aw *a = aw_cur();
    if(!fb_ready()) fz_die("aw_show needs graphics (fb_ready is 0)");
    aw_show_impl(a, node_idx(a, v[0], "aw_show()"),
                 (rect_t){ 0, 0, (u32)fb_width(), (u32)fb_height() });
    return fz_num(0);
}

/* aw_show inside a sub-rectangle only: the page paint and the layout stay in
 * the rect, so AW can share a frame with ui.* — draw a ui_appbar (60 px)
 * first, ui_end(), then aw_show_at(root, 0, 60, fb_width(), fb_height() - 60).
 * The two systems snapshot the pointer separately, which is fine as long as
 * their widgets do not overlap. */
BI(aw_show_at){
    Aw *a = aw_cur();
    if(!fb_ready()) fz_die("aw_show_at needs graphics (fb_ready is 0)");
    rect_t area = { (u32)(int)fz_numof(v[1]), (u32)(int)fz_numof(v[2]),
                    (u32)(int)fz_numof(v[3]), (u32)(int)fz_numof(v[4]) };
    aw_show_impl(a, node_idx(a, v[0], "aw_show_at()"), area);
    return fz_num(0);
}

const BDef aw_defs[] = {
    { "aw_reset", 0, bi_aw_reset },
    { "aw_col", 0, bi_aw_col }, { "aw_row", 0, bi_aw_row }, { "aw_card", 0, bi_aw_card },
    { "aw_label", -1, bi_aw_label }, { "aw_title", -1, bi_aw_title }, { "aw_section", 1, bi_aw_section },
    { "aw_button", -1, bi_aw_button }, { "aw_chip", -1, bi_aw_chip },
    { "aw_slider", 4, bi_aw_slider }, { "aw_toggle", 2, bi_aw_toggle },
    { "aw_check", -1, bi_aw_check }, { "aw_progress", 2, bi_aw_progress },
    { "aw_space", 1, bi_aw_space }, { "aw_sep", 0, bi_aw_sep },
    { "aw_add", 2, bi_aw_add },
    { "aw_pad", 2, bi_aw_pad }, { "aw_gap", 2, bi_aw_gap },
    { "aw_w", 2, bi_aw_w }, { "aw_h", 2, bi_aw_h },
    { "aw_weight", 2, bi_aw_weight }, { "aw_align", 2, bi_aw_align }, { "aw_kind", 2, bi_aw_kind },
    { "aw_text", 2, bi_aw_text }, { "aw_set", 2, bi_aw_set },
    { "aw_value", 1, bi_aw_value }, { "aw_clicked", 1, bi_aw_clicked },
    { "aw_show", 1, bi_aw_show }, { "aw_show_at", 5, bi_aw_show_at },
    { "aw_textfield", -1, bi_aw_textfield }, { "aw_list", 3, bi_aw_list },
    { "aw_tabs", 3, bi_aw_tabs }, { "aw_image", 1, bi_aw_image },
    { "aw_scrolly", 0, bi_aw_scrolly }, { "aw_editing", 0, bi_aw_editing },
    { "aw_get_text", 1, bi_aw_get_text }, { "aw_sysdialog", 4, bi_aw_sysdialog },
    { "aw_webview", 2, bi_aw_webview },
    { "aw_web_pending", 0, bi_aw_web_pending }, { "aw_web_next", 0, bi_aw_web_next },
    { "aw_web_channel", 0, bi_aw_web_channel }, { "aw_web_payload", 0, bi_aw_web_payload },
    { "aw_web_reply", 2, bi_aw_web_reply }, { "aw_web_reply_err", 1, bi_aw_web_reply_err },
};
const int aw_ndefs = (int)(sizeof aw_defs / sizeof aw_defs[0]);
