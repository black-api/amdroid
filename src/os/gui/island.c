/* Dynamic Island: a pill that floats on the desktop.
 *  - Idle, it shows the system name, the clock or CPU/RAM (Settings picks), or shrinks to a
 *    thin handle.
 *  - A notification (ui_notify) grows it into a card with the app's icon, a title, a line
 *    of text and a bar that runs down while it stays. Several queue up and show one after
 *    another. Clicking a notification opens its app. With Do Not Disturb on, notifications
 *    go to the Notification Center only.
 *  - Clicked while idle, it opens to show memory, uptime, network and the last notifications.
 *  - Dragged to a screen edge it becomes the taskbar (taskbar.c draws it): a notch along the
 *    top or bottom, a live ball (face.c) that opens into a standing bar on a side. This file then only shows
 *    its cards, which grow out of that bar. "Reset island position" puts it back. */
#include "gui_internal.h"
#include "amdroid/nlog.h"
#include "amdroid/pmm.h"
#include "amdroid/net.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"

#define ISL_TOP     14
#define NOTE_QUEUE  8
#define NOTE_KEEP   3                  /* shown in the open island */
#define DRAG_SLOP   6                  /* pixels the pointer must travel before a press is a drag */
#define SLIDE_REACH 100                /* a drag this close to its side slides it along */

typedef struct { int app; char title[40]; char body[72]; u64 at; } note_t;

static note_t queue[NOTE_QUEUE];
static int nqueue = 0;
static note_t cur;                     /* the notification on show */
static int showing = 0;
static u64 shown_at = 0;
static note_t hist[UI_HIST_MAX];       /* everything announced, newest first */
static int nhist = 0;

static int isl_w = 240, isl_h = 46;
static int isl_open = 0;
static rect_t box;
static u64 last_now = 0;
static int tgt_w = 240, tgt_h = 46;
static int scr_w = 0, scr_h = 0;

/* ---- the notification history (also read by the Notification Center) ---- */
int ui_hist_count(void){ return nhist; }
int ui_hist_get(int i, int *app, char *title, u32 tcap, char *body, u32 bcap, u64 *at){
    if(i < 0 || i >= nhist) return -1;
    if(app) *app = hist[i].app;
    if(title) ui_copy(title, hist[i].title, tcap);
    if(body) ui_copy(body, hist[i].body, bcap);
    if(at) *at = hist[i].at;
    return 0;
}
void ui_hist_remove(int i){
    if(i < 0 || i >= nhist) return;
    for(int k = i + 1; k < nhist; k++) hist[k - 1] = hist[k];
    nhist--;
}
void ui_hist_clear(void){ nhist = 0; }

void ui_notify(int app, const char *title, const char *body){
    note_t n;
    n.app = app;
    ui_copy(n.title, title ? title : "", sizeof n.title);
    ui_copy(n.body, body ? body : "", sizeof n.body);
    n.at = timer_ticks();
    nlog_add(app, n.title, n.body);                  /* the history on the disk, whatever happens to this list */
    if(nhist == UI_HIST_MAX) nhist--;                /* full: the oldest one goes */
    for(int i = nhist; i > 0; i--) hist[i] = hist[i - 1];
    hist[0] = n;
    nhist++;
    if(ui_prefs.dnd) return;                         /* Do Not Disturb: listed, not shown */
#ifndef PHONE
    face_note(app);                                  /* the live ball keeps it until it is seen */
#endif
    if(nqueue == NOTE_QUEUE){                        /* full: the oldest waiting one goes */
        for(int i = 1; i < NOTE_QUEUE; i++) queue[i - 1] = queue[i];
        nqueue--;
    }
    queue[nqueue++] = n;
}

/* ---- a download as a live activity: ball flight, progress card, check morph ---- */
#define DL_FLY_TICKS 120                /* 1.2 s of flight from the click to the island */
#define DL_DONE_TICKS 300               /* how long the check stays before the island reverts */
#define DL_MIN_ACTIVE_TICKS 100         /* a fast (local) download still shows its card ~1 s */
enum { DL_NONE, DL_FLY, DL_ACTIVE, DL_DONE, DL_FAILED };
static int dl_state;
static int dl_pend = -1;                /* a done/block waiting for the flight (or the minimum card time) to finish */
static char dl_name[48], dl_path[72], dl_pend_path[72];
static int dl_pct = -1;
static u32 dl_bytes;
static u64 dl_at, dl_done_at;
static int fly_x0, fly_y0;

void ui_download_begin(const char *name, int from_x, int from_y){
    dl_state = DL_FLY;
    ui_copy(dl_name, name && name[0] ? name : "download", sizeof dl_name);
    dl_path[0] = 0; dl_pct = -1; dl_bytes = 0;
    fly_x0 = from_x; fly_y0 = from_y;
    dl_at = timer_ticks(); dl_done_at = 0;
    dl_pend = -1; dl_pend_path[0] = 0;
}
static void dl_apply_done(int ok, const char *path){
    dl_state = ok ? DL_DONE : DL_FAILED;
    dl_pct = 100;
    ui_copy(dl_path, path ? path : "", sizeof dl_path);
    dl_done_at = timer_ticks();
}
void ui_download_progress(int pct, u32 bytes){
    if(dl_state == DL_NONE || dl_state == DL_DONE || dl_state == DL_FAILED) return;
    if(pct > 100) pct = 100;
    dl_pct = pct; dl_bytes = bytes;
}
void ui_download_done(int ok, const char *path){
    if(dl_state == DL_NONE) return;
    /* a file generated on the device is done before the ball lands: let the flight
     * finish (and the card show briefly) instead of cutting the animation short */
    if(dl_state == DL_FLY || (dl_state == DL_ACTIVE && timer_ticks() - dl_at < DL_MIN_ACTIVE_TICKS)){
        dl_pend = ok ? 1 : 0;
        ui_copy(dl_pend_path, path ? path : "", sizeof dl_pend_path);
        return;
    }
    dl_apply_done(ok, path);
}
int ui_download_active(void){ return dl_state != DL_NONE; }

/* where the island is right now (its box may still be easing); the ball lands on its centre */
static void dl_ball_pos(u64 now, int *x, int *y){
    int x2 = box.w ? (int)(box.x + box.w / 2) : (scr_w ? scr_w / 2 : 320);
    int y2 = box.h ? (int)(box.y + box.h / 2) : 30;
    u64 el = now - dl_at;
    int t = el >= DL_FLY_TICKS ? 1000 : (int)(el * 1000 / DL_FLY_TICKS);
    int dist = x2 > fly_x0 ? x2 - fly_x0 : fly_x0 - x2;
    int dy = y2 > fly_y0 ? y2 - fly_y0 : fly_y0 - y2;
    if(dy > dist) dist = dy;
    int cx = (fly_x0 + x2) / 2, cy = (fly_y0 < y2 ? fly_y0 : y2) - dist / 3 - 20;   /* the arc bows upward */
    int u = 1000 - t;
    *x = (u * u * fly_x0 + 2 * u * t * cx + t * t * x2) / 1000000;
    *y = (u * u * fly_y0 + 2 * u * t * cy + t * t * y2) / 1000000;
}

/* the island's tick for downloads, both builds: flight ends, the done check expires */
static void dl_tick(u64 now){
    if(dl_state == DL_FLY && now - dl_at >= DL_FLY_TICKS){ dl_state = DL_ACTIVE; dl_at = now; }
    if(dl_pend >= 0 && dl_state == DL_ACTIVE && now - dl_at >= DL_MIN_ACTIVE_TICKS){
        dl_apply_done(dl_pend, dl_pend_path);
        dl_pend = -1;
    }
    if((dl_state == DL_DONE || dl_state == DL_FAILED) && dl_done_at && now - dl_done_at >= DL_DONE_TICKS){
        dl_state = DL_NONE; dl_pct = -1; dl_bytes = 0; dl_path[0] = 0;
    }
}
static int dl_card(void){ return dl_state == DL_ACTIVE || dl_state == DL_DONE || dl_state == DL_FAILED; }

/* a thick white check (or cross) inside the download disc */
static void dl_mark(u32 cx, u32 cy, u32 col, int check){
    if(check){
        static const int seg[][2] = { { -9, 0 }, { -3, 6 }, { 9, -7 } };
        for(int s = 0; s < 2; s++)
            for(int i = 0; i <= 24; i++){
                int x = seg[s][0] + (seg[s + 1][0] - seg[s][0]) * i / 24;
                int y = seg[s][1] + (seg[s + 1][1] - seg[s][1]) * i / 24;
                ui_fill((rect_t){ cx + (u32)(x - 2), cy + (u32)(y - 2), 4, 4 }, col);
            }
    } else {
        for(int i = -8; i <= 8; i++){
            ui_fill((rect_t){ cx + (u32)(i - 2), cy + (u32)(i - 2), 4, 4 }, col);
            ui_fill((rect_t){ cx + (u32)(i - 2), cy + (u32)(-i - 2), 4, 4 }, col);
        }
    }
}

/* ---- looks, from the preferences ---- */
static const int __attribute__((unused)) IDLE_W[3] = { 190, 240, 300 }, IDLE_H[3] = { 40, 46, 54 }, CARD_W[3] = { 560, 640, 720 };
static int note_ticks(void){ return ui_prefs.isl_secs * 100; }
static int __attribute__((unused)) card_w(void){ return CARD_W[ui_prefs.isl_size]; }
/* The resting pill's width: the stats face needs room for its longest text ("CPU 100%  RAM 100%"). */
static int __attribute__((unused)) idle_w(void){
    int w = IDLE_W[ui_prefs.isl_size];
    if(ui_prefs.isl_idle == ISL_IDLE_STATS && w < 340) w = 340;
    return w;
}

typedef struct { u32 fill, edge, fg, muted, dim, rule, bar_back; int has_edge; } look_t;
#ifdef PHONE
#define ISL_STYLE ISL_STYLE_BLACK        /* the phone has no island settings: always the black one */
#else
#define ISL_STYLE ui_prefs.isl_style
#endif
static look_t look(void){
    if(ISL_STYLE == ISL_STYLE_ACCENT)
        return (look_t){ ui_accent(), 0, 0x0B0F12, 0x1E2A33, 0x34444F, 0x2B3944, 0x4A6B7E, 0 };
    look_t l = { 0x000000, ui_accent(), C_TEXT, C_MUTED, C_DIM, 0x2A2F33, 0x22282C, 0 };
    if(ISL_STYLE == ISL_STYLE_OUTLINE) l.has_edge = 1;
    return l;
}

/* The words on the resting pill. */
static void idle_text(char *out, u32 cap){
    out[0] = 0;
    if(ui_prefs.isl_idle == ISL_IDLE_CLOCK){ ui_clock(out); return; }
    if(ui_prefs.isl_idle == ISL_IDLE_STATS){
        char n[12], s[32] = "CPU ";
        ui_num(tb_cpu_tenths() / 10, n); ui_cat(s, n); ui_cat(s, "%  RAM ");
        ui_num(tb_ram_pct(), n); ui_cat(s, n); ui_cat(s, "%");
        ui_copy(out, s, cap);
        return;
    }
    if(ui_prefs.isl_idle == ISL_IDLE_NAME) ui_copy(out, "am-droid", cap);
}

/* One timer tick of easing towards the target size (the phone's shade uses it too). */
int isl_step(int cur_v, int target){
    int d = target - cur_v;
    if(d == 0) return cur_v;
    int s = d / 6;
    if(s == 0) s = d > 0 ? 1 : -1;
    return cur_v + s;
}

static int __attribute__((unused)) open_height(void){ return 128 + 24 + (nhist ? (nhist > NOTE_KEEP ? NOTE_KEEP : nhist) * 56 : 40); }

static int near(int a, int b){ return (a > b ? a - b : b - a) <= 6; }

/* ---- dragging ---- */
static int pressing = 0, dragging = 0;
static int press_x, press_y;
static int from_bar = 0;               /* the press was on the one-piece taskbar */
static int sliding = 0;                /* the drag is moving it up or down its own side */
static int off_bar = 0;                /* docked: showing a card, or still shrinking back into the bar */
static rect_t drop_box;                /* where it was let go after a drag */
static int drop_new = 0;

int isl_drop_take(rect_t *r){
    if(!drop_new) return 0;
    drop_new = 0;
    *r = drop_box;
    return 1;
}

#ifdef PHONE
/* On the phone there is no resting island: a pill appears at the top, grows into the
 * notification's card, folds back into a pill and is gone. */
#define PH_PILL_W 120
#define PH_PILL_H 28
void isl_update(u32 sw, u64 now, int animate){
    scr_w = (int)sw;
    scr_h = (int)fb_height();
    u64 steps = now - last_now > 8 ? 8 : now - last_now;
    last_now = now;
    dl_tick(now);
    int call = phone_call_wants_screen();
    if(call || pn_which()){ nqueue = 0; showing = 0; }      /* both already say it; it is in the list */
    if(call || ph_locked()){                                /* locked: queued ones wait for the unlock */
        showing = 0; pressing = 0; isl_w = isl_h = 0;
        box = (rect_t){ 0, 0, 0, 0 };
        return;
    }
    if(pressing) shown_at = now;                            /* it stays while a finger is on it */
    if(showing && now - shown_at >= (u64)note_ticks()) showing = 0;
    if(!showing && nqueue > 0 && !pn_which()){
        cur = queue[0];
        for(int i = 1; i < nqueue; i++) queue[i - 1] = queue[i];
        nqueue--;
        showing = 1;
        shown_at = now;
    }
    int want = showing || dl_state != DL_NONE;
    tgt_w = want ? scr_w - 20 : PH_PILL_W;
    tgt_h = want ? 92 : PH_PILL_H;
    if(!isl_w && want){ isl_w = PH_PILL_W; isl_h = PH_PILL_H; }
    if(isl_w){
        if(!animate){ isl_w = tgt_w; isl_h = tgt_h; }
        else for(u64 k = 0; k < steps; k++){
            isl_w = isl_step(isl_w, tgt_w);
            isl_h = isl_step(isl_h, tgt_h);
        }
        if(!want && isl_w <= PH_PILL_W + 6 && isl_h <= PH_PILL_H + 6) isl_w = isl_h = 0;
    }
    box = isl_w ? (rect_t){ (u32)(scr_w - isl_w) / 2, 8, (u32)isl_w, (u32)isl_h } : (rect_t){ 0, 0, 0, 0 };
}
#else
static int isl_x = -1, isl_y = 0;      /* where it is now; it eases towards its place */

/* The edge a pointer at (x, y) is nearest to. */
static int nearest_edge(int x, int y){
    int d = y, e = EDGE_TOP;
    if(scr_h - y < d){ d = scr_h - y; e = EDGE_BOTTOM; }
    if(x < d){ d = x; e = EDGE_LEFT; }
    if(scr_w - x < d){ e = EDGE_RIGHT; }
    return e;
}

void isl_update(u32 sw, u64 now, int animate){
    scr_w = (int)sw;
    if(!scr_h) scr_h = (int)fb_height();
    u64 steps = now - last_now > 8 ? 8 : now - last_now;      /* ticks since the last frame */
    last_now = now;
    dl_tick(now);
    if(showing && dl_card()) shown_at += steps ? steps : 1;   /* a download interrupts a notification: its time does not run out unseen */
    if(showing && now - shown_at >= (u64)note_ticks()) showing = 0;
    if(isl_open) face_seen();                         /* the card lists the notifications */
    if(!showing && nqueue > 0 && !isl_open && !face_holding() && !dl_card()){
        cur = queue[0];
        for(int i = 1; i < nqueue; i++) queue[i - 1] = queue[i];
        nqueue--;
        showing = 1;
        shown_at = now;
    }
    int sz = ui_prefs.isl_size, e = lay_edge();
    int side = e == EDGE_LEFT || e == EDGE_RIGHT;
    int card = isl_open || showing || dl_card() || dl_state == DL_FLY;
    int tw = idle_w(), th = IDLE_H[sz];
    int pill = dragging && !sliding;                  /* carried away under the pointer */
    if(ui_prefs.isl_idle == ISL_IDLE_HIDDEN){ tw = 64; th = 10; }
    if(card){
        tw = card_w();
        if(tw > scr_w - 16) tw = scr_w - 16;
        th = isl_open ? open_height() : 88;
    }
    /* docked with nothing to show, it is the taskbar: only its shape is followed, so that a
     * card grows out of the bar and shrinks back into it */
    rect_t bar = tb_notch_rect();
    int is_bar = e != EDGE_NONE && !card && !pill;
    if(card || pill) off_bar = e != EDGE_NONE || pill;
    if(is_bar && bar.w){ tw = (int)bar.w; th = (int)bar.h; }
    if(pill){ tw = idle_w(); th = IDLE_H[sz]; }

    /* where that size belongs */
    int x = (scr_w - tw) / 2, y = ISL_TOP;
    if(e == EDGE_TOP) y = 0;                          /* cards sit against the bar's edge */
    if(e == EDGE_BOTTOM) y = scr_h - th;
    if(side){
        x = e == EDGE_LEFT ? 0 : scr_w - tw;
        int along = ui_prefs.isl_along ? ui_prefs.isl_along * scr_h / 1000 : scr_h / 2;
        y = along - th / 2;                           /* beside where the ball rests */
        if(y > scr_h - th - 8) y = scr_h - th - 8;
        if(y < 8) y = 8;
    }
    if(is_bar && bar.w){ x = (int)bar.x; y = (int)bar.y; }
    if(pill){ x = ui_mouse_x() - isl_w / 2; y = ui_mouse_y() - isl_h / 2; }
    if(e == EDGE_NONE){
        if(x < 8) x = 8;
        if(x > scr_w - tw - 8 && !pill) x = scr_w - tw - 8;
        if(y > scr_h - th - 6) y = scr_h - th - 6;
        if(y < 6) y = 6;
    }

    tgt_w = tw; tgt_h = th;
    if(isl_x < 0 || !animate){ isl_w = tw; isl_h = th; isl_x = x; isl_y = y; }
    else for(u64 k = 0; k < steps; k++){
        isl_w = isl_step(isl_w, tw);
        isl_h = isl_step(isl_h, th);
        isl_x = isl_step(isl_x, x);
        isl_y = isl_step(isl_y, y);
    }
    if(pill){ isl_x = x; isl_y = y; }                 /* it stays under the pointer */
    int left = isl_x, top = isl_y;
    if(left > scr_w - isl_w) left = scr_w - isl_w;
    if(left < 0) left = 0;
    if(top > scr_h - isl_h) top = scr_h - isl_h;
    if(top < 0) top = 0;
    box = (rect_t){ (u32)left, (u32)top, (u32)isl_w, (u32)isl_h };
    /* While it is simply the bar, the taskbar draws it, however the bar's shape changes
     * (a side bar opening, an app arriving): the island only keeps pace, unseen. */
    if(is_bar && (!off_bar || (near(isl_w, tw) && near(isl_h, th)))){
        off_bar = 0;
        isl_w = tw; isl_h = th; isl_x = x; isl_y = y;
        box = (rect_t){ 0, 0, 0, 0 };
    }
}

/* While it is dragged, a strip along the edge it would go to. */
static rect_t hint_rect(int e){
    u32 w = (u32)scr_w, h = (u32)scr_h;
    if(e == EDGE_TOP) return (rect_t){ 0, 0, w, 5 };
    if(e == EDGE_BOTTOM) return (rect_t){ 0, h - 5, w, 5 };
    if(e == EDGE_LEFT) return (rect_t){ 0, 0, 5, h };
    return (rect_t){ w - 5, 0, 5, h };
}
static int hint_edge(void){ return dragging && !sliding ? nearest_edge(ui_mouse_x(), ui_mouse_y()) : EDGE_NONE; }
void isl_damage_hint(void){
    static int shown = EDGE_NONE;
    int e = hint_edge();
    if(e == shown) return;
    rect_t r;
    if(shown){ r = hint_rect(shown); gui_damage((int)r.x, (int)r.y, (int)r.w, (int)r.h); }
    if(e){ r = hint_rect(e); gui_damage((int)r.x, (int)r.y, (int)r.w, (int)r.h); }
    shown = e;
}
void isl_draw_hint(void){
    int e = hint_edge();
    if(e) ui_fill(hint_rect(e), ui_accent());
}
#endif

/* The icon of a notification: its app's, or a bell. */
static void note_icon(int app, u32 x, u32 y, u32 size, u32 tile, u32 glyph){
    ui_rrect(x, y, size, size, size / 2, tile);
    u32 ix = x + (size - 32) / 2, iy = y + (size - 32) / 2;
    if(app >= 0 && app < ui_app_count()) ui_icon(ui_apps[app]->icon, ix, iy, glyph);
    else {
        /* a bell */
        ui_fill((rect_t){ ix + 11, iy + 5, 10, 3 }, glyph);
        ui_fill((rect_t){ ix + 9, iy + 8, 14, 12 }, glyph);
        ui_fill((rect_t){ ix + 6, iy + 20, 20, 3 }, glyph);
        ui_fill((rect_t){ ix + 14, iy + 24, 4, 3 }, glyph);
    }
}

/* s cut to at most max characters (with ".." when cut), into out of cap bytes. */
static void fit(char *out, u32 cap, const char *s, u32 max){
    if(max + 1 > cap) max = cap - 1;
    u32 n = ui_len(s);
    ui_copy(out, s, max + 1);
    if(n > max && max > 3){ out[max - 2] = '.'; out[max - 1] = '.'; out[max] = 0; }
}

/* What the island shows: 0 nothing yet (it is changing size), 1 its resting face, 2 a
 * notification, 3 the open panel. */
static int mode(void){
    int settled = near(isl_w, tgt_w) && near(isl_h, tgt_h);
    if(!settled) return 0;
    if(isl_open) return 3;
    if(dl_card()) return 5;
    if(showing) return 2;
    return 1;
}
/* The part of a notification's time bar that is left, in pixels. */
static u32 note_left(u64 now){
    u64 el = now - shown_at;
    u32 full = box.w - 120;
    u64 total = (u64)note_ticks();
    return el >= total ? 0 : (u32)((u64)full * (total - el) / total);
}

/* Redraw when the pill moves or grows, or when what it says changes. */
void isl_damage(u64 now){
    static rect_t sh_box;
    static int sh_mode = -1, sh_nhist = -1;
    static u32 sh_left;
    static u64 sh_sec, sh_note;
    static char sh_idle[32];
    int m = mode();
    u32 left = m == 2 ? note_left(now) : 0;
    u64 dl_sig = dl_state == DL_FLY ? 0xFFFFu : ((u64)(dl_state * 101) << 40) | ((u64)(dl_pct + 2) << 16) | (dl_bytes >> 10);
    if(m == 5 && dl_pct < 0) dl_sig |= now / 10;     /* the indeterminate sweep moves */
    u64 sec = m == 3 ? now / 100 : 0;                /* the open panel shows the uptime */
    char idle[32];
    if(m == 1) idle_text(idle, sizeof idle); else idle[0] = 0;
    /* while the ball flies the damage is the whole screen (1.2 s): the ball's rect alone would
     * need the same bezier maths here, and a missed pixel would leave a trail */
    if(dl_state == DL_FLY){ gui_damage_all(); sh_box = box; sh_mode = m; sh_left = left; sh_sec = sec; sh_nhist = nhist; sh_note = shown_at; ui_copy(sh_idle, idle, sizeof sh_idle); return; }
    { static u64 sh_dl;
      if(box.x != sh_box.x || box.y != sh_box.y || box.w != sh_box.w || box.h != sh_box.h || m != sh_mode ||
         left != sh_left || sec != sh_sec || nhist != sh_nhist || shown_at != sh_note || !ui_streq(idle, sh_idle) || dl_sig != sh_dl){
        gui_damage((int)sh_box.x - 4, (int)sh_box.y - 4, (int)sh_box.w + 10, (int)sh_box.h + 14);
        gui_damage((int)box.x - 4, (int)box.y - 4, (int)box.w + 10, (int)box.h + 14);
        sh_box = box; sh_mode = m; sh_left = left; sh_sec = sec; sh_nhist = nhist; sh_note = shown_at; sh_dl = dl_sig;
        ui_copy(sh_idle, idle, sizeof sh_idle);
      } }
}

void isl_draw(u64 now){
    rect_t b = box;
    if(!b.w) return;                                  /* the phone's, when nothing is announced */
    /* Hidden in a screen-filling app (isl_fs): mode 1 reappears under the
     * pointer (hover), mode 2 stays gone. Cards always show. */
    if(isl_fs_suppressed() && !isl_card_showing() && !dragging){
        int reveal = ui_prefs.isl_fs == 1 && ui_contains(b, ui_mouse_x(), ui_mouse_y());
        if(!reveal) return;
    }
    if(!fb_clip_hits((i32)b.x - 4, (i32)b.y - 4, (i32)b.w + 10, (i32)b.h + 14)) return;
    look_t lk = look();
    u32 rad = b.h / 2 > 30 ? 30 : b.h / 2;
    int on_edge = 0;
#ifndef PHONE
    on_edge = lay_edge() != EDGE_NONE && !(dragging && !sliding);
#endif
    if(!on_edge) ui_rrect(b.x + 2, b.y + 6, b.w, b.h, rad, C_SHADOW);
    if(lk.has_edge){
        ui_rrect(b.x, b.y, b.w, b.h, rad, lk.edge);
        if(b.w > 8 && b.h > 8) ui_rrect(b.x + 2, b.y + 2, b.w - 4, b.h - 4, rad > 2 ? rad - 2 : rad, lk.fill);
    } else ui_rrect(b.x, b.y, b.w, b.h, rad, lk.fill);
#ifndef PHONE
    if(lay_edge() != EDGE_NONE && !dragging){        /* out of the bar's edge: square against it */
        u32 sw = (u32)scr_w, sh = (u32)scr_h;
        if(lay_edge() == EDGE_TOP && b.y == 0) ui_fill((rect_t){ b.x, 0, b.w, rad }, lk.fill);
        if(lay_edge() == EDGE_BOTTOM && b.y + b.h == sh) ui_fill((rect_t){ b.x, sh - rad, b.w, rad }, lk.fill);
        if(lay_edge() == EDGE_LEFT && b.x == 0) ui_fill((rect_t){ 0, b.y, rad, b.h }, lk.fill);
        if(lay_edge() == EDGE_RIGHT && b.x + b.w == sw) ui_fill((rect_t){ sw - rad, b.y, rad, b.h }, lk.fill);
    }
#endif
    u32 tile = ISL_STYLE == ISL_STYLE_ACCENT ? 0x0B0F12 : ui_accent();
    u32 glyph = ISL_STYLE == ISL_STYLE_ACCENT ? ui_accent() : C_BAR;

    int m = mode();
    if(m == 3){
        char up[12] = "", l1[64] = "", l2[64] = "", n[12];
        ui_uptime(up, now);
        u64 total = pmm_total_pages(), freep = pmm_free_pages();
        u32 pct = total ? (u32)((total - freep) * 100 / total) : 0;
        ui_cat(l1, "Memory "); ui_num(pct, n); ui_cat(l1, n); ui_cat(l1, "%   Up "); ui_cat(l1, up);
        if(net_up()){
            u32 ip = 0, gw = 0; u8 mac[6];
            net_info(&ip, &gw, mac);
            char s[24];
            ui_ip(s, ip);
            ui_cat(l2, "Net "); ui_cat(l2, s);
        } else {
            ui_cat(l2, "Network offline");
        }
        ui_text(b.x + (b.w - ui_text_w(l1, UI_SCALE)) / 2, b.y + 18, l1, lk.fg, UI_SCALE);
        ui_text(b.x + (b.w - ui_text_w(l2, UI_SCALE)) / 2, b.y + 60, l2, lk.muted, UI_SCALE);
        ui_fill((rect_t){ b.x + 32, b.y + 108, b.w - 64, 1 }, lk.rule);
        u32 y = b.y + 124;
        int shown = nhist > NOTE_KEEP ? NOTE_KEEP : nhist;
        if(!shown) ui_text(b.x + 32, y, ui_prefs.dnd ? "Do Not Disturb is on" : "No notifications", lk.dim, 1);
        u32 maxc = (b.w - 88 - 32) / 8;
        for(int i = 0; i < shown; i++){
            note_icon(hist[i].app, b.x + 32, y, 40, tile, glyph);
            char t[80];
            fit(t, sizeof t, hist[i].title, maxc);
            ui_text(b.x + 88, y + 2, t, lk.fg, 1);
            fit(t, sizeof t, hist[i].body, maxc);
            ui_text(b.x + 88, y + 22, t, lk.muted, 1);
            y += 56;
        }
    } else if(m == 5){
        /* the download: a disc that is a down-arrow while it runs and a check when it lands */
        u32 disc_col = dl_state == DL_FAILED ? 0xD64545 : dl_state == DL_DONE ? 0x2FA84F : tile;
        ui_disc((int)b.x + 48, (int)b.y + 44, 20, disc_col);
        if(dl_state == DL_DONE) dl_mark(b.x + 48, b.y + 44, 0xFFFFFF, 1);
        else if(dl_state == DL_FAILED) dl_mark(b.x + 48, b.y + 44, 0xFFFFFF, 0);
        else {   /* a down arrow */
            ui_fill((rect_t){ b.x + 46, b.y + 32, 4, 16 }, glyph);
            ui_fill((rect_t){ b.x + 40, b.y + 44, 16, 4 }, glyph);
            ui_fill((rect_t){ b.x + 42, b.y + 48, 12, 3 }, glyph);
            ui_fill((rect_t){ b.x + 44, b.y + 51, 8, 3 }, glyph);
        }
        char t[64];
        fit(t, sizeof t, dl_name, (b.w - 92 - 28) / 16);
        ui_text(b.x + 92, b.y + 12, t, lk.fg, UI_SCALE);
        char sub[96] = "", n[16];
        if(dl_state == DL_DONE){ ui_copy(sub, dl_path[0] ? dl_path : "Saved", sizeof sub); }
        else if(dl_state == DL_FAILED){ ui_copy(sub, "Failed", sizeof sub); if(dl_path[0]){ ui_cat(sub, ": "); ui_cat(sub, dl_path); } }
        else if(dl_pct >= 0){ ui_num((u32)dl_pct, n); ui_copy(sub, "Downloading ", sizeof sub); ui_cat(sub, n); ui_cat(sub, "%  ("); ui_num(dl_bytes / 1024, n); ui_cat(sub, n); ui_cat(sub, " KB)"); }
        else { ui_num(dl_bytes / 1024, n); ui_copy(sub, "Downloading (", sizeof sub); ui_cat(sub, n); ui_cat(sub, " KB so far)"); }
        { char f2[96]; fit(f2, sizeof f2, sub, (b.w - 92 - 28) / 8); ui_text(b.x + 92, b.y + 50, f2, lk.muted, 1); }
        u32 full = b.w - 140;
        ui_fill((rect_t){ b.x + 92, b.y + b.h - 10, full, 2 }, lk.bar_back);
        if(dl_state == DL_DONE || dl_state == DL_FAILED){
            if(full > 4) ui_fill((rect_t){ b.x + 92, b.y + b.h - 10, full, 2 }, dl_state == DL_DONE ? 0x2FA84F : 0xD64545);
        } else if(dl_pct >= 0){
            u32 w = full * (u32)dl_pct / 100;
            if(w) ui_fill((rect_t){ b.x + 92, b.y + b.h - 11, w, 4 }, tile);
        } else {   /* unknown total: a segment sweeps */
            int seg = (int)full / 3, pos = (int)((now * 3) % (u64)(full + (u32)seg)) - seg;
            int x0 = pos < 0 ? 0 : pos, x1 = pos + seg > (int)full ? (int)full : pos + seg;
            if(x1 > x0) ui_fill((rect_t){ b.x + 92 + (u32)x0, b.y + b.h - 11, (u32)(x1 - x0), 4 }, tile);
        }
    } else if(m == 2){
        note_icon(cur.app, b.x + 20, b.y + 16, 56, tile, glyph);
        char t[48];
        fit(t, sizeof t, cur.title, (b.w - 92 - 28) / 16);
        ui_text(b.x + 92, b.y + (cur.body[0] ? 12 : 28), t, lk.fg, UI_SCALE);
        if(cur.body[0]){
            char bd[80];
            fit(bd, sizeof bd, cur.body, (b.w - 92 - 28) / 8);
            ui_text(b.x + 92, b.y + 50, bd, lk.muted, 1);
        }
        /* the time it has left, as a bar that shrinks */
        u32 full = b.w - 120;
        u32 left = note_left(now);
        ui_fill((rect_t){ b.x + 92, b.y + b.h - 10, full - 20, 2 }, lk.bar_back);
        if(left > 20) ui_fill((rect_t){ b.x + 92, b.y + b.h - 10, left - 20, 2 },
                              ISL_STYLE == ISL_STYLE_ACCENT ? 0x0B0F12 : ui_accent());
    } else if(m == 1 && ui_prefs.isl_idle != ISL_IDLE_HIDDEN){
        char t[32];
        idle_text(t, sizeof t);
        u32 tw = ui_text_w(t, UI_SCALE);
        u32 scale = b.h < 40 ? 1 : UI_SCALE;
        if(scale == 1) tw = ui_text_w(t, 1);
        ui_text(b.x + (b.w - tw) / 2, b.y + (b.h - (scale == 1 ? UI_CH / 2 : UI_CH)) / 2, t, lk.fg, scale);
        if(ui_prefs.dnd){                             /* a small moon: Do Not Disturb */
            u32 mx = b.x + 20, my = b.y + b.h / 2;
            ui_disc((int)mx, (int)my, 7, lk.fg);
            ui_disc((int)mx + 4, (int)my - 3, 6, lk.fill);
        }
    }
    if(dl_state == DL_FLY){                            /* the ball, on its way from the click to the island */
        int bx, by; dl_ball_pos(now, &bx, &by);
        u32 col = tile;
        ui_disc(bx, by, 15, C_SHADOW);
        ui_disc(bx, by, 17, col);
        ui_fill((rect_t){ bx - 2, by - 7, 4, 11 }, glyph);
        ui_fill((rect_t){ bx - 7, by + 2, 14, 4 }, glyph);
        ui_fill((rect_t){ bx - 5, by + 5, 10, 3 }, glyph);
    }
}

rect_t isl_box(void){ return box; }   /* where the island is now (0-size while it is the docked bar) */

/* The resting island/ball gets out of the way of a screen-filling app when
 * the pref says so (mode 1: hide + hover reveals, mode 2: hidden fully).
 * A showing card always overrides: it pops in front, then hides again. */
int isl_card_showing(void){ return isl_open || showing || dl_card() || dl_state == DL_FLY; }
int isl_fs_suppressed(void){
    if(ui_prefs.isl_fs == 0) return 0;
    return win_is_screen_filling(win_top_app());
}

int isl_hit(int x, int y){
    if(ui_prefs.isl_fs == 2 && isl_fs_suppressed() && !isl_card_showing()) return 0;
    rect_t r = box;
    if(!r.w) return 0;
    if(r.h < 14){ r.y -= 4; r.h += 8; }              /* the thin handle is hard to hit */
    return ui_contains(r, x, y);
}

/* A press on the island: it may turn into a drag, or a click when released. */
void isl_press(int x, int y){
    pressing = 1; dragging = 0; sliding = 0; from_bar = 0;
    press_x = x; press_y = y;
}
/* A press on the one-piece taskbar: a drag takes the island away, a click is the taskbar's. */
void isl_press_bar(int x, int y){ isl_press(x, y); from_bar = 1; }

/* Every GUI turn: follows the pointer while it is dragged and, when the button comes up,
 * finishes the click or the drag. Returns the app a clicked notification opens, or -1. */
int isl_drag(int mx, int my, int held){
    if(!pressing) return -1;
#ifdef PHONE
    if(held) return -1;                               /* decided when the finger lifts */
    pressing = 0;
    int dx = mx - press_x, dy = my - press_y;
    if(dl_card() && dy < 24 && dx < 80 && dx > -80){ for(int i = 0; i < ui_app_count(); i++) if(ui_streq(ui_apps[i]->name, "Browser")) return i; return -1; }
    if(!showing) return -1;
    if(dy > 40){ showing = 0; pn_toggle(PN_NC, timer_ticks()); return -1; }   /* pulled down: the whole list */
    if(dy < -24 || dx > 80 || dx < -80){ showing = 0; return -1; }            /* flicked away */
    if(dx > DRAG_SLOP || dx < -DRAG_SLOP || dy > DRAG_SLOP || dy < -DRAG_SLOP) return -1;
    showing = 0;
    return cur.app;                                   /* a tap opens its app */
#endif
    if(held){
        int dx = mx - press_x, dy = my - press_y;
        int slop = from_bar ? 2 * DRAG_SLOP : DRAG_SLOP;
        if(!dragging && (dx > slop || dx < -slop || dy > slop || dy < -slop)) dragging = 1;
#ifndef PHONE
        if(dragging){
            /* docked on a side, staying close to it slides the ball up and down; pulling
             * away picks it up, to go to another edge */
            int e = lay_edge();
            sliding = (e == EDGE_LEFT && mx < SLIDE_REACH) || (e == EDGE_RIGHT && mx >= scr_w - SLIDE_REACH);
            if(sliding){ isl_open = 0; off_bar = 0; }
        }
#endif
        return -1;
    }
    pressing = 0;
    if(dragging){
        dragging = 0;
#ifndef PHONE
        int slid = sliding;
        sliding = 0;
        if(!slid) ui_prefs.isl_dock = nearest_edge(mx, my);     /* layout.c moves everything */
        int along = my * 1000 / (scr_h ? scr_h : 1);
        ui_prefs.isl_along = along < 1 ? 1 : (along > 1000 ? 1000 : along);
        isl_open = 0;
        prefs_touch();
        if(!slid){ drop_box = box; drop_new = 1; off_bar = 0; }   /* the bar grows from there */
#endif
        return -1;
    }
    if(from_bar) return ISL_BAR_CLICK;
    return isl_click();
}
int isl_dragging(void){ return dragging && !sliding; }
int isl_sliding(void){ return dragging && sliding; }
int isl_pressing(void){ return pressing; }

/* Back to the top centre, with the taskbar at the bottom. */
void isl_reset_position(void){
    ui_prefs.isl_dock = 0;
    ui_prefs.isl_along = 0;
}

/* A click on the island. Returns the app to open (a clicked notification), or -1. */
int isl_click(void){
    if(dl_card() && !isl_open){                        /* tapped the download: the Browser, on its downloads */
        for(int i = 0; i < ui_app_count(); i++) if(ui_streq(ui_apps[i]->name, "Browser")) return i;
        return -1;
    }
    if(showing && !isl_open){
        showing = 0;                                  /* dismissed */
        return cur.app;
    }
    isl_open = !isl_open;
    return -1;
}

void isl_close(void){ isl_open = 0; }
void isl_toggle_open(void){ isl_open = !isl_open; }
