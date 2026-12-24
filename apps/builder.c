/* builder.c — Fuss Builder: a visual way to start a Fuss app.
 *
 * Two panes. Left: a compact palette of widgets (click to add) and the app as a
 * list of nodes (click one to select it; Up/Down/Copy/Del under the list).
 * Right: the selected node's settings, Save and a Show code toggle, and a live
 * preview running the generated program in its own Fuss task. Every edit rebuilds
 * the preview. "Save" writes <TITLE>.FAS (from the app title) to the disk root: run
 * it with `fuss <TITLE>.FAS`, or package it for the Store with tools/adp-build.py.
 *
 * The generated code is the same ui.* calls from src/kernel/fuss/ui.c, laid out
 * in the same flow - so what you see here is exactly what you keep (and can then
 * edit by hand). Card/Row nodes are structural: everything after them, up to the
 * matching End node, sits inside them.
 */
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/fuss.h"
#include "amdroid/fat32.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include <string.h>

/* ---- the node list ---- */
enum { K_LABEL, K_SECTION, K_BUTTON, K_CHIP, K_SLIDER, K_TOGGLE, K_CHECK, K_FIELD,
       K_PROGRESS, K_IMAGE, K_LIST, K_TABS,
       K_CARD, K_ROW, K_SEP, K_SPACE, K_END, K_N };
typedef struct { int kind; char text[64]; char a[24]; char b[24]; } Node;
#define MAXNODES 64
static Node nodes[MAXNODES];
static int nnodes, sel = -1, list_scroll;
static int editing = -1;              /* -1 none, 0 = text, 1 = numA, 2 = numB */
static int show_code;                 /* the generated source pane (off by default: less clutter) */
#define ROWH 28                       /* node list row height */
#define LISTPAD 6                     /* padding inside the list card */

static const char *kind_name(int k){
    switch(k){
    case K_LABEL: return "Label"; case K_SECTION: return "Section";
    case K_BUTTON: return "Button"; case K_CHIP: return "Chip";
    case K_SLIDER: return "Slider"; case K_TOGGLE: return "Toggle";
    case K_CHECK: return "Checkbox"; case K_FIELD: return "Text field";
    case K_PROGRESS: return "Progress"; case K_IMAGE: return "Image";
    case K_LIST: return "List"; case K_TABS: return "Tabs";
    case K_CARD: return "Card"; case K_ROW: return "Row";
    case K_SEP: return "Separator"; case K_SPACE: return "Space";
    case K_END: return "End"; default: return "?";
    }
}
/* kinds whose second property is a simple on/off (drawn as a tappable pill, not a text box) */
static int bool_a_kind(int k){ return k == K_TOGGLE || k == K_CHECK || k == K_CHIP; }
static int props_kind(int k){ return k != K_CARD && k != K_ROW && k != K_SEP && k != K_END; }
static const char *prop_text_label(int k){
    switch(k){
    case K_SLIDER: case K_TOGGLE: case K_FIELD: return "Id";
    case K_CHECK: case K_PROGRESS: return "Label";
    case K_IMAGE: return "Caption";
    case K_LIST: return "Items, comma apart";
    case K_TABS: return "Labels, comma apart";
    case K_SPACE: return "";
    default: return "Text";
    }
}
static const char *prop_a_label(int k){
    switch(k){
    case K_BUTTON: return "Style";
    case K_SLIDER: return "Min";
    case K_TOGGLE: case K_CHECK: case K_CHIP: return "State";
    case K_PROGRESS: return "Value 0-100";
    case K_LIST: return "Id";
    case K_TABS: return "Id";
    case K_SPACE: return "Pixels";
    default: return "";
    }
}
static const char *prop_b_label(int k){
    return k == K_SLIDER ? "Max" : (k == K_LIST ? "Height px" : "");
}

static void node_defaults(Node *n, int kind){
    memset(n, 0, sizeof *n);
    n->kind = kind;
    switch(kind){
    case K_LABEL: strcpy(n->text, "Label"); break;
    case K_SECTION: strcpy(n->text, "Section"); break;
    case K_BUTTON: strcpy(n->text, "Button"); strcpy(n->a, "0"); break;
    case K_SLIDER: strcpy(n->text, "vol"); strcpy(n->a, "0"); strcpy(n->b, "100"); break;
    case K_TOGGLE: strcpy(n->text, "onoff"); strcpy(n->a, "0"); break;
    case K_FIELD: strcpy(n->text, "name"); break;
    case K_CHIP: strcpy(n->text, "Chip"); strcpy(n->a, "0"); break;
    case K_CHECK: strcpy(n->text, "Check me"); strcpy(n->a, "0"); break;
    case K_PROGRESS: strcpy(n->text, "Loading"); strcpy(n->a, "65"); break;
    case K_IMAGE: strcpy(n->text, "Photo"); break;
    case K_LIST: strcpy(n->text, "One, Two, Three"); strcpy(n->a, "items"); strcpy(n->b, "160"); break;
    case K_TABS: strcpy(n->text, "Home, Search, Library"); strcpy(n->a, "tabs"); break;
    case K_SPACE: strcpy(n->a, "12"); break;
    default: break;
    }
}

/* ---- the app itself: its title (the "Screen" property) and save file name ---- */
static char app_title[32] = "My App";
/* MYAPP.FAS-style name from the title: upper-case letters/digits/underscores, 8 max */
static void file_name(char *out){          /* out holds at least 13 bytes */
    int k = 0;
    for(const char *p = app_title; *p && k < 8; p++){
        char c = *p;
        if(c >= 'a' && c <= 'z') c = (char)(c - 32);
        if(!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) c = '_';
        out[k++] = c;
    }
    if(!k) out[k++] = 'M';
    out[k] = 0;
    strcat(out, ".FAS");
}

/* ---- undo/redo: a snapshot of (nodes, count, selection, title), taken before each change ---- */
#define UNDO_MAX 16
static Node undo_snap[UNDO_MAX][MAXNODES], redo_snap[UNDO_MAX][MAXNODES];
static int undo_nn[UNDO_MAX], undo_sel[UNDO_MAX], redo_nn[UNDO_MAX], redo_sel[UNDO_MAX];
static char undo_title[UNDO_MAX][32], redo_title[UNDO_MAX][32];
static int undo_top, redo_top;
static void snap_take(Node dst[][MAXNODES], int *nns, int *sels, char titles[][32], int *top){
    if(*top >= UNDO_MAX){
        memmove(dst[0], dst[1], sizeof(Node) * MAXNODES * (UNDO_MAX - 1));
        memmove(nns, nns + 1, sizeof(int) * (UNDO_MAX - 1));
        memmove(sels, sels + 1, sizeof(int) * (UNDO_MAX - 1));
        memmove(titles[0], titles[1], 32 * (UNDO_MAX - 1));
        (*top)--;
    }
    memcpy(dst[*top], nodes, sizeof nodes);
    nns[*top] = nnodes; sels[*top] = sel;
    strcpy(titles[*top], app_title);
    (*top)++;
}
static void snap_drop(Node snap[][MAXNODES], int *nns, int *sels, char titles[][32], int *top){
    if(*top <= 0) return;
    (*top)--;
    memcpy(nodes, snap[*top], sizeof nodes);
    nnodes = nns[*top]; sel = sels[*top];
    strcpy(app_title, titles[*top]);
}
static void push_undo(void){
    snap_take(undo_snap, undo_nn, undo_sel, undo_title, &undo_top);
    redo_top = 0;
}
static void do_undo(void){
    if(undo_top <= 0) return;
    snap_take(redo_snap, redo_nn, redo_sel, redo_title, &redo_top);
    snap_drop(undo_snap, undo_nn, undo_sel, undo_title, &undo_top);
}
static void do_redo(void){
    if(redo_top <= 0) return;
    snap_take(undo_snap, undo_nn, undo_sel, undo_title, &undo_top);
    snap_drop(redo_snap, redo_nn, redo_sel, redo_title, &redo_top);
}

/* ---- code generation ---- */
static char code_buf[16384];
static u32 code_len;
static void code_add(const char *s){
    while(*s && code_len + 1 < sizeof code_buf) code_buf[code_len++] = *s++;
    code_buf[code_len] = 0;
}
static void code_str(const char *s){
    code_add("\"");
    for(; *s; s++){
        if(*s == '"' || *s == '\\'){ if(code_len + 1 < sizeof code_buf) code_buf[code_len++] = '\\'; }
        if(code_len + 1 < sizeof code_buf) code_buf[code_len++] = *s;
    }
    code_buf[code_len] = 0;
    code_add("\"");
}
static int to_int(const char *s, int dflt){
    int v = 0, neg = 0, any = 0;
    while(*s == ' ') s++;
    if(*s == '-'){ neg = 1; s++; }
    while(*s >= '0' && *s <= '9'){ any = 1; v = v * 10 + (*s++ - '0'); }
    return any ? (neg ? -v : v) : dflt;
}
/* the items of a list/tabs node as a Fuss array literal: ["a", "b"] */
static void code_items(const char *s){
    code_add("[");
    int first = 1;
    while(*s){
        while(*s == ' ') s++;
        if(!*s) break;
        if(!first) code_add(", ");
        first = 0;
        code_add("\"");
        while(*s && *s != ','){
            if(*s == '"' || *s == '\\') code_add("\\");
            char tmp[2] = { *s, 0 };
            code_add(tmp);
            s++;
        }
        code_add("\"");
        if(*s == ',') s++;
    }
    code_add("]");
}
/* v<index> variable names: v0, v1, ... */
static void var_name(char *out, int i){
    char rev[12]; int n = 0;
    out[0] = 'v';
    if(i == 0){ out[1] = '0'; out[2] = 0; return; }
    while(i > 0){ rev[n++] = (char)('0' + i % 10); i /= 10; }
    int k = 1;
    while(n > 0) out[k++] = rev[--n];
    out[k] = 0;
}
static void gen_code(void){
    code_len = 0; code_buf[0] = 0;
    code_add("# Built with Fuss Builder - edit freely.\n");
    for(int i = 0; i < nnodes; i++){
        Node *n = &nodes[i];
        char var[16];
        char num[16];
        var_name(var, i);
        switch(n->kind){
        case K_SLIDER: {
            int lo = to_int(n->a, 0), hi = to_int(n->b, 100);
            int mid = (lo + hi) / 2;
            if(mid < 0){ num[0] = '-'; ui_num((u32)(0 - mid), num + 1); }
            else ui_num((u32)mid, num);
            code_add(var); code_add(" = "); code_add(num); code_add("\n");
            break; }
        case K_TOGGLE: code_add(var); code_add(" = "); code_add(to_int(n->a, 0) ? "true" : "false"); code_add("\n"); break;
        case K_CHECK: code_add(var); code_add(" = "); code_add(to_int(n->a, 0) ? "true" : "false"); code_add("\n"); break;
        case K_CHIP: code_add(var); code_add(" = "); code_add(to_int(n->a, 0) ? "1" : "0"); code_add("\n"); break;
        case K_PROGRESS: { int pv = to_int(n->a, 65); if(pv < 0) pv = 0; if(pv > 100) pv = 100;
            char pn[8] = ""; ui_num((u32)pv, pn);
            code_add(var); code_add(" = "); code_add(pn); code_add("\n"); break; }
        case K_FIELD: code_add(var); code_add(" = \"\"\n"); break;
        case K_LIST: case K_TABS: code_add(var); code_add(" = 0\n"); break;
        default: break;
        }
    }
    code_add("running = true\nnone = 0 - 1\nwhile running {\n");
    code_add("ui_begin()\n");
    code_add("if ui_appbar("); code_str(app_title); code_add(") == 1 { running = false }\n");
    for(int i = 0; i < nnodes; i++){
        Node *n = &nodes[i];
        char var[16];
        var_name(var, i);
        switch(n->kind){
        case K_LABEL: code_add("ui_label("); code_str(n->text); code_add(")\n"); break;
        case K_SECTION: code_add("ui_section("); code_str(n->text); code_add(")\n"); break;
        case K_BUTTON: {
            int k = to_int(n->a, 0); if(k < 0 || k > 3) k = 0;
            char kn[4] = ""; ui_num((u32)k, kn);
            code_add("if ui_button("); code_str(n->text); code_add(", "); code_add(kn);
            code_add(") { }  # TODO: your click code\n");
            break; }
        case K_SLIDER:
            code_add(var); code_add(" = ui_slider("); code_str(n->text);
            code_add(", "); code_add(n->a[0] ? n->a : "0"); code_add(", "); code_add(n->b[0] ? n->b : "100");
            code_add(", "); code_add(var); code_add(")\n");
            break;
        case K_TOGGLE: code_add(var); code_add(" = ui_toggle("); code_str(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_FIELD: code_add(var); code_add(" = ui_textfield("); code_str(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_CHIP: code_add(var); code_add(" = ui_chip("); code_str(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_CHECK: code_add(var); code_add(" = ui_checkbox("); code_str(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_PROGRESS: code_add("ui_progress("); code_str(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_IMAGE: code_add("ui_image("); code_str(n->text); code_add(")\n"); break;
        case K_LIST: code_add(var); code_add(" = ui_list("); code_str(n->a); code_add(", "); code_items(n->text); code_add(", "); code_add(var); code_add(", "); code_add(n->b[0] ? n->b : "160"); code_add(")\n"); break;
        case K_TABS: code_add(var); code_add(" = ui_tabs("); code_str(n->a); code_add(", "); code_items(n->text); code_add(", "); code_add(var); code_add(")\n"); break;
        case K_CARD: code_add("ui_card()\n"); break;
        case K_ROW: code_add("ui_row()\n"); break;
        case K_SEP: code_add("ui_sep()\n"); break;
        case K_SPACE: code_add("ui_space("); code_add(n->a[0] ? n->a : "12"); code_add(")\n"); break;
        case K_END: code_add("ui_end()\n"); break;
        default: break;
        }
    }
    code_add("ui_end()\nfb_present()\nif not ui_editing() {\n");
    code_add("k = poll_key()\nwhile k != none {\nif k == 27 { running = false }\nk = poll_key()\n}\n}\n");
    code_add("sleep_ms(16)\n}\n");
}

/* ---- the live preview ---- */
#define PV_W 480
#define PV_H 360
static fz_task_t *pv_task;
static u32 *pv_canvas;
static rect_t pv_shown;
static int pv_broken;                 /* the generated program errored */
static void preview_rebuild(void){
    gen_code();
    if(fat32_write_path("BUILDER.FAS", (const u8 *)code_buf, code_len) != 0) return;
    if(pv_task){ fuss_task_free(pv_task); pv_task = 0; }
    if(!pv_canvas) pv_canvas = kcalloc((size_t)PV_W * PV_H, 4);
    if(!pv_canvas) return;
    pv_task = fuss_task_new("BUILDER.FAS", pv_canvas, PV_W, PV_H);
    pv_broken = 0;
    pv_shown.w = 0;
}

/* ---- templates: one tap fills the app with a useful starting shape ---- */
static void tmpl_add(int kind, const char *text, const char *a, const char *b){
    if(nnodes >= MAXNODES) return;
    Node *n = &nodes[nnodes++];
    node_defaults(n, kind);
    if(text) strcpy(n->text, text);
    if(a) strcpy(n->a, a);
    if(b) strcpy(n->b, b);
}
static void apply_template(int t){
    push_undo();
    nnodes = 0; sel = -1;
    switch(t){
    case 0: break;                                  /* Blank */
    case 1:                                         /* Form */
        tmpl_add(K_SECTION, "Details", 0, 0);
        tmpl_add(K_FIELD, "name", 0, 0);
        tmpl_add(K_FIELD, "email", 0, 0);
        tmpl_add(K_BUTTON, "Send", "0", 0);
        break;
    case 2:                                         /* Settings */
        tmpl_add(K_SECTION, "Settings", 0, 0);
        tmpl_add(K_TOGGLE, "wifi", "1", 0);
        tmpl_add(K_TOGGLE, "alerts", "0", 0);
        tmpl_add(K_SLIDER, "volume", "0", "100");
        tmpl_add(K_SEP, 0, 0, 0);
        tmpl_add(K_BUTTON, "Done", "0", 0);
        break;
    default:                                        /* Player */
        tmpl_add(K_SECTION, "Now playing", 0, 0);
        tmpl_add(K_LABEL, "Song title", 0, 0);
        tmpl_add(K_PROGRESS, "progress", "65", 0);
        tmpl_add(K_ROW, 0, 0, 0);
        tmpl_add(K_BUTTON, "Prev", 0, 0);
        tmpl_add(K_BUTTON, "Play", 0, 0);
        tmpl_add(K_BUTTON, "Next", 0, 0);
        tmpl_add(K_END, 0, 0, 0);
        tmpl_add(K_LIST, "One, Two, Three", "songs", "160");
        break;
    }
    if(nnodes) sel = 0;
    preview_rebuild();
}

/* ---- layout: two panes. Left = templates, grouped palette, node tree, actions.
 * Right = settings row, Save/Code buttons, big preview, optional code. ---- */
typedef struct {
    rect_t pal[17]; int npal;          /* 12 widgets + 5 layout pieces */
    rect_t tmpl[4];                    /* Blank / Form / Settings / Player */
    rect_t list;                       /* the node tree card */
    rect_t fld[3]; int nfield;
    rect_t kindp[4];                   /* button style pills (full-width row under the text field) */
    rect_t up, down, dup, del, save, codebtn, undo, redo;
    rect_t preview, code;
    u32 post_x, fld_y;                 /* right pane x and settings-row y, for drawing */
} Lay;
static Lay lay;
static void layout(rect_t b){
    memset(&lay, 0, sizeof lay);
    const mui_metrics_t *m = mui_m();
    u32 gap = m->gap ? m->gap : 10;
    if(gap < 8) gap = 10;
    u32 gut = m->gut ? m->gut : 14;
    u32 top = b.y + 10;
    u32 bottom = b.y + b.h - 10;
    if(bottom <= top + 40) bottom = top + 40;
    /* left pane */
    u32 lw = b.w * 36 / 100;
    if(lw < 200) lw = 200;
    if(lw > 300) lw = 300;
    u32 lx = b.x + gut;
    /* templates row */
    u32 tw = (lw - 12) / 4;
    for(int i = 0; i < 4; i++) lay.tmpl[i] = (rect_t){ lx + (u32)i * (tw + 4), top + 22, tw, 24 };
    /* grouped palette: widgets (12 = 4 rows), then layout (5 = 2 rows) */
    u32 cellw = (lw - 12) / 3, cellh = 26;
    u32 wy = top + 76;
    for(int i = 0; i < 17; i++){
        u32 gy = i < 12 ? wy : wy + 4 * (cellh + 5) + 26;
        int r = i < 12 ? i : i - 12;
        lay.pal[i] = (rect_t){ lx + (u32)(i % 3) * (cellw + 6), gy + (u32)(r / 3) * (cellh + 5), cellw, cellh };
    }
    lay.npal = 17;
    u32 pal_bottom = wy + 4 * (cellh + 5) + 26 + 2 * cellh + 5;
    u32 ay = bottom - 36;
    u32 list_y = pal_bottom + 34;
    i32 list_h = (i32)ay - 12 - (i32)list_y;
    if(list_h < 60) list_h = 60;
    lay.list = (rect_t){ lx, list_y, lw, (u32)list_h };
    u32 aw = (lw - 18) / 4;
    lay.up   = (rect_t){ lx, ay, aw, 36 };
    lay.down = (rect_t){ lx + (aw + 6), ay, aw, 36 };
    lay.dup  = (rect_t){ lx + 2 * (aw + 6), ay, aw, 36 };
    lay.del  = (rect_t){ lx + 3 * (aw + 6), ay, lw - 3 * (aw + 6), 36 };
    /* right pane */
    u32 rx = lx + lw + gap;
    u32 rw = b.x + b.w - gut - rx;
    if(rw < 80) rw = 80;
    lay.post_x = rx;
    u32 fy = top + 24;
    lay.fld_y = fy;
    lay.nfield = 0;
    int is_button = sel >= 0 && sel < nnodes && nodes[sel].kind == K_BUTTON;
    if(sel >= 0 && sel < nnodes && props_kind(nodes[sel].kind)){
        int n = is_button ? 1 : 1 + (prop_a_label(nodes[sel].kind)[0] ? 1 : 0) + (prop_b_label(nodes[sel].kind)[0] ? 1 : 0);
        u32 fw = (rw - (u32)(n - 1) * gap) / (u32)n;
        for(int f = 0; f < n; f++) lay.fld[lay.nfield++] = (rect_t){ rx + (u32)f * (fw + gap), fy, fw, 52 };
        if(is_button){                 /* style pills on their own full-width row */
            u32 kw = (rw - 18) / 4;
            for(int k = 0; k < 4; k++) lay.kindp[k] = (rect_t){ rx + (u32)k * (kw + 6), fy + 52 + gap, kw, 30 };
        }
    } else if(sel < 0){                /* nothing selected: the Screen's own property, its title */
        lay.fld[lay.nfield++] = (rect_t){ rx, fy, rw, 52 };
    }
    u32 ty = fy + 52 + gap + (is_button ? 30 + gap : 0);
    lay.save = (rect_t){ rx, ty, 176, 38 };
    lay.codebtn = (rect_t){ rx + 184, ty, 124, 38 };
    lay.undo = (rect_t){ b.x + b.w - gut - 176, top, 84, 22 };
    lay.redo = (rect_t){ b.x + b.w - gut - 88, top, 84, 22 };
    u32 py = ty + 38 + gap;
    if(show_code){
        lay.code = (rect_t){ rx, bottom - 150, rw, 150 };
        lay.preview = (rect_t){ rx, py, rw, (bottom - 150 - gap) - py };
    } else {
        lay.code = (rect_t){ 0, 0, 0, 0 };
        lay.preview = (rect_t){ rx, py, rw, bottom - py };
    }
}
/* a small pill button with scale-1 text (mui_button's body text is too big here) */
static void pill(rect_t r, const char *label, u32 bg, u32 fg){
    ui_rrect(r.x, r.y, r.w, r.h, r.h / 2, bg);
    char buf[40];
    ui_copy(buf, label, sizeof buf);
    /* never let a label spill out of its pill */
    u32 len = ui_len(buf);
    while(len > 1 && ui_text_w(buf, 1) > r.w - 5) buf[--len] = 0;
    u32 tw = ui_text_w(buf, 1);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + (r.h - 16) / 2, buf, fg, 1);
}
/* shorten s in place until it fits maxw pixels at scale 1 */
static void fit_text(char *s, u32 maxw){
    u32 len = ui_len(s);
    while(len > 1 && ui_text_w(s, 1) > maxw) s[--len] = 0;
}

/* ---- the app ---- */
static void b_open(void){
    editing = -1; sel = -1; list_scroll = 0;
    if(nnodes == 0){
        node_defaults(&nodes[nnodes++], K_LABEL); strcpy(nodes[0].text, "Hello");
        node_defaults(&nodes[nnodes++], K_BUTTON); strcpy(nodes[1].text, "Tap me");
        node_defaults(&nodes[nnodes++], K_SLIDER);
        sel = 0;
    }
    pv_broken = 0;
    preview_rebuild();
}
static void b_close(void){
    if(pv_task){ fuss_task_free(pv_task); pv_task = 0; }
    if(pv_canvas){ kfree(pv_canvas); pv_canvas = 0; }
    editing = -1;
}
static void b_draw(rect_t b, int focused){
    (void)focused;
    mui_begin(b);
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    mui_page(b);
    layout(b);
    u32 lx = lay.list.x, top = b.y + 10;
    u32 rx = lay.post_x;
    /* templates */
    static const char *tmpl_name[] = { "Blank", "Form", "Setup", "Player" };
    ui_text(lx, top + 4, "Start from:", c->text_faint, 1);
    for(int i = 0; i < 4; i++) pill(lay.tmpl[i], tmpl_name[i], c->surface_hi, c->text);
    /* grouped palette: widgets, then layout pieces */
    static const char *pal_name[] = { "Label", "Section", "Button", "Chip", "Slider", "Toggle",
                                      "Check", "Field", "Progress", "Image", "List", "Tabs",
                                      "Card", "Row", "Sep", "Space", "End" };
    ui_text(lx, lay.pal[0].y - 18, "Widgets:", c->text_faint, 1);
    ui_text(lx, lay.pal[12].y - 18, "Layout:", c->text_faint, 1);
    for(int i = 0; i < lay.npal; i++)
        pill(lay.pal[i], pal_name[i], c->accent_soft, c->accent);
    /* the component tree, indented by container depth */
    {
        char head2[48], num[12] = "";
        ui_copy(head2, "In your app (", sizeof head2);
        ui_num((u32)nnodes, num); ui_cat(head2, num); ui_cat(head2, "):");
        ui_text(lx, lay.list.y - 20, head2, c->text_faint, 1);
    }
    ui_rrect(lay.list.x, lay.list.y, lay.list.w, lay.list.h, 12, c->surface);
    int dep[MAXNODES], d = 0;
    for(int i = 0; i < nnodes; i++){
        if(nodes[i].kind == K_END && d > 0) d--;
        dep[i] = d;
        if(nodes[i].kind == K_CARD || nodes[i].kind == K_ROW) d++;
    }
    int vis = lay.list.h > LISTPAD * 2 ? (int)((lay.list.h - LISTPAD * 2) / ROWH) : 0;
    if(list_scroll > nnodes - vis) list_scroll = nnodes - vis;
    if(list_scroll < 0) list_scroll = 0;
    for(int i = list_scroll; i < nnodes && i < list_scroll + vis; i++){
        u32 ry = lay.list.y + LISTPAD + (u32)(i - list_scroll) * ROWH;
        u32 xoff = (u32)dep[i] * 14;
        rect_t r = { lay.list.x + LISTPAD + xoff, ry, lay.list.w - LISTPAD * 2 - xoff, ROWH - 4 };
        if(i == sel) ui_rrect(r.x, r.y, r.w, r.h, 8, c->accent_soft);
        char line[96];
        ui_copy(line, kind_name(nodes[i].kind), sizeof line);
        if(nodes[i].text[0]){ strcat(line, ": "); strcat(line, nodes[i].text); }
        fit_text(line, r.w - 16);
        u32 col = nodes[i].kind == K_END ? c->text_faint
                : (nodes[i].kind == K_CARD || nodes[i].kind == K_ROW) ? c->accent : c->text;
        ui_text(r.x + 8, r.y + 6, line, col, 1);
    }
    /* actions under the tree: words, not symbols */
    pill(lay.up, "Up", c->accent_soft, c->accent);
    pill(lay.down, "Down", c->accent_soft, c->accent);
    pill(lay.dup, "Copy", c->accent_soft, c->accent);
    pill(lay.del, "Del", c->bad, 0xFFFFFF);
    /* heading + undo/redo (top-right of the settings pane) */
    char head[72];
    if(sel >= 0 && sel < nnodes){
        ui_copy(head, "Selected: ", sizeof head);
        ui_cat(head, kind_name(nodes[sel].kind));
        ui_text(rx, top + 4, head, c->text_faint, 1);
    } else {
        ui_text(rx, top + 4, "Screen", c->text_faint, 1);
    }
    pill(lay.undo, "Undo", undo_top > 0 ? c->accent_soft : c->surface, undo_top > 0 ? c->accent : c->text_faint);
    pill(lay.redo, "Redo", redo_top > 0 ? c->accent_soft : c->surface, redo_top > 0 ? c->accent : c->text_faint);
    /* settings: the Screen's title when nothing is selected, else the widget's properties.
     * Typed controls where typing numbers would be silly: style pills, an On/Off pill. */
    if(sel < 0){
        mui_field(lay.fld[0], "App title", app_title, editing == 3, editing == 3 && ((timer_ticks() / 30) % 2 == 0));
    } else if(sel < nnodes && props_kind(nodes[sel].kind)){
        Node *n = &nodes[sel];
        mui_field(lay.fld[0], prop_text_label(n->kind), n->text, editing == 0, editing == 0 && ((timer_ticks() / 30) % 2 == 0));
        if(lay.nfield >= 2){
            if(bool_a_kind(n->kind)){
                int on = n->a[0] == '1';
                pill(lay.fld[1], on ? "On" : "Off", on ? c->accent : c->surface_hi, on ? c->on_accent : c->text_dim);
            } else mui_field(lay.fld[1], prop_a_label(n->kind), n->a, editing == 1, editing == 1 && ((timer_ticks() / 30) % 2 == 0));
        }
        if(lay.nfield >= 3)
            mui_field(lay.fld[2], prop_b_label(n->kind), n->b, editing == 2, editing == 2 && ((timer_ticks() / 30) % 2 == 0));
        if(n->kind == K_BUTTON){
            static const char *stn[] = { "Filled", "Tonal", "Text", "Danger" };
            int cur = to_int(n->a, 0);
            for(int k = 0; k < 4; k++)
                pill(lay.kindp[k], stn[k], k == cur ? c->accent : c->accent_soft, k == cur ? c->on_accent : c->accent);
        }
    } else if(sel < nnodes){
        ui_text(rx, lay.fld_y + 8, "(nothing to set for this one)", c->text_faint, 1);
    }
    {
        char sb[28], fn[16];
        file_name(fn);
        ui_copy(sb, "Save ", sizeof sb); ui_cat(sb, fn);
        fit_text(sb, lay.save.w - 14);
        pill(lay.save, sb, c->accent, c->on_accent);
    }
    pill(lay.codebtn, show_code ? "Hide code" : "Show code", c->accent_soft, c->accent);
    /* preview */
    mui_card(lay.preview, m->r_card, 0);
    if(pv_canvas && lay.preview.w > 24 && lay.preview.h > 24){
        u32 dw = lay.preview.w - 16, dh = (u32)((u64)PV_H * dw / PV_W);
        if(dh > lay.preview.h - 16){ dh = lay.preview.h - 16; dw = (u32)((u64)PV_W * dh / PV_H); }
        u32 x = lay.preview.x + (lay.preview.w - dw) / 2, y = lay.preview.y + (lay.preview.h - dh) / 2 + 8;
        fb_blit_over_scaled((i32)x, (i32)y, dw, dh, PV_W, PV_H, pv_canvas);
        pv_shown = (rect_t){ x, y, dw, dh };
    } else pv_shown.w = 0;
    ui_text(lay.preview.x + 10, lay.preview.y + 6, "Preview", c->text_faint, 1);
    /* generated code (on request) */
    if(show_code){
        mui_card(lay.code, m->r_card, 0);
        int ly = (int)lay.code.y + 8;
        const char *p = code_buf;
        for(int line = 0; line < 40 && *p && ly < (int)(lay.code.y + lay.code.h - 18); line++){
            char ln[128];
            int k = 0;
            while(*p && *p != '\n' && k < 120) ln[k++] = *p++;
            ln[k] = 0;
            if(*p == '\n') p++;
            if(!(pv_broken && line == 0)){
                fit_text(ln, lay.code.w - 20);
                ui_text(lay.code.x + 10, (u32)ly, ln, c->text_dim, 1);
            }
            ly += 17;
        }
        if(pv_broken){
            const char *e = pv_task ? fuss_task_error(pv_task) : "";
            char eb[128];
            ui_copy(eb, e[0] ? e : "preview stopped", sizeof eb);
            fit_text(eb, lay.code.w - 20);
            ui_text(lay.code.x + 10, lay.code.y + 8, eb, C_WARN, 1);
        }
    }
}
static int in_rect(rect_t r, int x, int y){ return ui_contains(r, x, y); }
static void b_click(rect_t b, int x, int y){
    static const int kinds[] = { K_LABEL, K_SECTION, K_BUTTON, K_CHIP, K_SLIDER, K_TOGGLE, K_CHECK,
                                 K_FIELD, K_PROGRESS, K_IMAGE, K_LIST, K_TABS,
                                 K_CARD, K_ROW, K_SEP, K_SPACE, K_END };
    int was_editing = editing;
    editing = -1;
    ui_keyboard_show(0);
    for(int i = 0; i < 4; i++) if(in_rect(lay.tmpl[i], x, y)){ apply_template(i); return; }
    for(int i = 0; i < lay.npal; i++) if(in_rect(lay.pal[i], x, y)){
        if(nnodes < MAXNODES){ push_undo(); node_defaults(&nodes[nnodes], kinds[i]); sel = nnodes++; preview_rebuild(); }
        return;
    }
    if(in_rect(lay.list, x, y)){
        int i = list_scroll + (y - (int)lay.list.y - LISTPAD) / ROWH;
        if(i >= 0 && i < nnodes) sel = i;
        return;
    }
    /* typed property controls first: they live where text fields were */
    if(sel >= 0 && sel < nnodes && nodes[sel].kind == K_BUTTON){
        for(int k = 0; k < 4; k++) if(in_rect(lay.kindp[k], x, y)){
            push_undo();
            nodes[sel].a[0] = (char)('0' + k); nodes[sel].a[1] = 0;
            preview_rebuild(); return;
        }
    }
    if(sel >= 0 && sel < nnodes && bool_a_kind(nodes[sel].kind) && lay.nfield >= 2 && in_rect(lay.fld[1], x, y)){
        push_undo();
        strcpy(nodes[sel].a, nodes[sel].a[0] == '1' ? "0" : "1");
        preview_rebuild(); return;
    }
    for(int f = 0; f < lay.nfield; f++) if(in_rect(lay.fld[f], x, y)){
        editing = sel < 0 ? 3 : f;             /* 3 = the Screen's title field */
        if(was_editing != editing) push_undo();
        ui_keyboard_show(1);
        return;
    }
    if(in_rect(lay.up, x, y) && sel > 0){ push_undo(); Node t = nodes[sel]; nodes[sel] = nodes[sel - 1]; nodes[sel - 1] = t; sel--; preview_rebuild(); return; }
    if(in_rect(lay.down, x, y) && sel >= 0 && sel < nnodes - 1){ push_undo(); Node t = nodes[sel]; nodes[sel] = nodes[sel + 1]; nodes[sel + 1] = t; sel++; preview_rebuild(); return; }
    if(in_rect(lay.dup, x, y) && sel >= 0 && nnodes < MAXNODES){
        push_undo();
        for(int i = nnodes; i > sel + 1; i--) nodes[i] = nodes[i - 1];
        nodes[sel + 1] = nodes[sel]; nnodes++; sel++; preview_rebuild(); return;
    }
    if(in_rect(lay.del, x, y) && sel >= 0 && sel < nnodes){
        push_undo();
        for(int i = sel; i + 1 < nnodes; i++) nodes[i] = nodes[i + 1];
        nnodes--;
        if(sel >= nnodes) sel = nnodes - 1;
        preview_rebuild(); return;
    }
    if(in_rect(lay.undo, x, y)){ do_undo(); preview_rebuild(); ui_redraw(); return; }
    if(in_rect(lay.redo, x, y)){ do_redo(); preview_rebuild(); ui_redraw(); return; }
    if(in_rect(lay.codebtn, x, y)){ show_code = !show_code; ui_redraw(); return; }
    if(in_rect(lay.save, x, y)){
        static char msg[40], msg2[48];
        char fn[16];
        file_name(fn);
        gen_code();
        if(fat32_write_path(fn, (const u8 *)code_buf, code_len) == 0){
            ui_copy(msg, "Saved ", sizeof msg); ui_cat(msg, fn);
            ui_copy(msg2, "Run it with: fuss ", sizeof msg2); ui_cat(msg2, fn);
            ui_notify(-1, msg, msg2);
        } else ui_notify(-1, "Save failed", "Is a disk attached?");
        return;
    }
    (void)b;
}
static int b_key(int c){
    if(editing >= 0){
        char *buf; u32 cap;
        if(editing == 3){ buf = app_title; cap = sizeof app_title; }
        else if(sel >= 0 && sel < nnodes){
            Node *n = &nodes[sel];
            buf = editing == 0 ? n->text : (editing == 1 ? n->a : n->b);
            cap = editing == 0 ? sizeof n->text : sizeof n->a;
        } else { editing = -1; return 1; }
        if(c == 27 || c == '\n' || c == '\r'){ editing = -1; ui_keyboard_show(0); preview_rebuild(); return 1; }
        if(c == 8){ u32 l = ui_len(buf); if(l) buf[l - 1] = 0; }
        else if(c >= 32 && c <= 126){ u32 l = ui_len(buf); if(l + 1 < cap){ buf[l] = (char)c; buf[l + 1] = 0; } }
        return 1;
    }
    if(c == 27) return 0;                     /* Esc closes the builder */
    return 1;
}
static void b_tick(void){
    if(!pv_task || !pv_canvas) return;
    int x = ui_mouse_x(), y = ui_mouse_y(), cx = -1, cy = -1;
    if(pv_shown.w && pv_shown.h && x >= (int)pv_shown.x && x < (int)(pv_shown.x + pv_shown.w) && y >= (int)pv_shown.y && y < (int)(pv_shown.y + pv_shown.h)){
        cx = (int)((u64)(u32)(x - (int)pv_shown.x) * PV_W / pv_shown.w);
        cy = (int)((u64)(u32)(y - (int)pv_shown.y) * PV_H / pv_shown.h);
    }
    fuss_task_mouse(pv_task, cx, cy, ui_mouse_held() & 1);
    /* keys meant for the preview (arrows etc.) are eaten by the builder first;
     * Esc reaches it only when nothing is being edited, which b_key handles */
    int done = fuss_task_run(pv_task);
    if(fuss_task_frame(pv_task)) ui_redraw();
    if(done && fuss_task_code(pv_task) != 0 && !pv_broken){
        pv_broken = 1;
        ui_redraw();
    }
}
static void b_scroll(rect_t b, int x, int y, int dz){
    (void)b; (void)x; (void)y;
    list_scroll += dz > 0 ? 3 : -3;
    if(list_scroll < 0) list_scroll = 0;
    ui_redraw();
}

const app_t app_builder = {
    .name = "Fuss Builder",
    .home = UI_HOME_DEV,               /* a developer tool: only in Developer Mode */
    .icon = UI_ICO_STORE,
    .open = b_open, .close = b_close, .draw = b_draw,
    .key = b_key, .click = b_click, .tick = b_tick, .scroll = b_scroll,
};
