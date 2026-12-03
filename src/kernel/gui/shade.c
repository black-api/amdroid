/* The phone's notifications (the desktop's are in panels.c): a black island that unfolds
 * from a pill at the top of the screen and folds back into it, with the Dynamic Island's
 * easing. Inside: the time, Do Not Disturb, Clear all and one card per notification.
 * Tap a card to open its app, swipe it sideways to dismiss it, swipe up or tap outside
 * to close the island. */
#ifdef PHONE
#include "gui_internal.h"
#include "amdroid/timer.h"
#include "amdroid/fb.h"

#define SH_TOP    8
#define SH_SIDE   10
#define PILL_W    120
#define PILL_H    28
#define HEAD_H    164               /* clock, date and the two buttons */
#define CARD_H    76
#define ROW       (CARD_H + 8)
#define FOOT_H    32                /* the grab handle */
#define EMPTY_H   120
#define TAP_SLOP  10

#define C_SH_CARD 0x1B2126
#define C_SH_HI   0x2A333A

enum { B_NONE, B_DND, B_CLEAR };
enum { F_NONE, F_DOWN, F_LIST, F_SIDE };   /* what the finger is doing */

static int shown = 0;               /* open (or opening) */
static int cw = 0, ch = 0;          /* the island's size now; 0 = gone */
static int settled = 0;             /* it has finished unfolding, so the contents show */
static u64 last_tick = 0;
static int scroll = 0;
static int finger = F_NONE, fx0, fy0, fscroll0, frow = -1, fbtn = B_NONE, slide = 0;

static int rows_fit(void){ return ((int)fb_height() - SH_TOP - HEAD_H - FOOT_H - 40) / ROW; }
static int visible(void){ int n = ui_hist_count(), m = rows_fit(); return n < m ? n : m; }
static int max_scroll(void){ int m = ui_hist_count() - rows_fit(); return m < 0 ? 0 : m; }
static void clamp(void){
    if(scroll > max_scroll()) scroll = max_scroll();
    if(scroll < 0) scroll = 0;
}
static int full_w(u32 sw){ return (int)sw - 2 * SH_SIDE; }
static int full_h(void){ return HEAD_H + (ui_hist_count() ? visible() * ROW : EMPTY_H) + FOOT_H; }
static rect_t box_now(u32 sw){ return (rect_t){ (sw - (u32)cw) / 2, SH_TOP, (u32)cw, (u32)ch }; }

static rect_t dnd_btn(rect_t R){ return (rect_t){ R.x + 16, R.y + 96, (R.w - 44) / 2, 52 }; }
static rect_t clear_btn(rect_t R){ rect_t d = dnd_btn(R); d.x += d.w + 12; return d; }
static rect_t card_rect(rect_t R, int i){ return (rect_t){ R.x + 12, R.y + HEAD_H + (u32)(i * ROW), R.w - 24, CARD_H }; }

int pn_which(void){ return shown ? PN_NC : PN_NONE; }

void pn_close(void){ shown = 0; settled = 0; finger = F_NONE; slide = 0; }

void pn_toggle(int w, u64 now){
    if(w != PN_NC) return;                            /* the phone has no Control Center */
    if(shown){ pn_close(); return; }
    shown = 1; settled = 0; scroll = 0; finger = F_NONE; slide = 0;
    if(!cw){ cw = PILL_W; ch = PILL_H; }              /* start as a pill (or turn round mid-fold) */
    last_tick = now;
    isl_close();
}

void pn_close_outside(u64 now){ (void)now; pn_close(); }

int pn_hit(rect_t bar, u32 sw, int x, int y){
    (void)bar;
    return shown && ui_contains(box_now(sw), x, y);
}

/* A finger went down on the island. What it meant is decided when it moves or lifts. */
int pn_press(rect_t bar, u32 sw, int x, int y, u64 now){
    (void)bar; (void)now;
    rect_t R = box_now(sw);
    finger = F_DOWN; fx0 = x; fy0 = y; fscroll0 = scroll; slide = 0;
    frow = -1; fbtn = B_NONE;
    if(!settled) return -1;
    if(ui_contains(dnd_btn(R), x, y)) fbtn = B_DND;
    else if(ui_hist_count() && ui_contains(clear_btn(R), x, y)) fbtn = B_CLEAR;
    for(int i = 0; i < visible(); i++)
        if(ui_contains(card_rect(R, i), x, y)) frow = scroll + i;
    return -1;
}

int pn_update(rect_t bar, u32 sw, int mx, int my, int held){
    (void)bar;
    if(!shown || finger == F_NONE){ finger = F_NONE; return -1; }
    int dx = mx - fx0, dy = my - fy0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    if(finger == F_DOWN && (adx > TAP_SLOP || ady > TAP_SLOP))
        finger = adx > ady && frow >= 0 ? F_SIDE : F_LIST;
    if(held & 1){
        if(finger == F_SIDE) slide = dx;
        else if(finger == F_LIST){
            scroll = fscroll0 - (dy + (dy > 0 ? ROW / 2 : -ROW / 2)) / ROW;
            clamp();
        }
        return -1;
    }
    int was = finger, app = -1;
    finger = F_NONE; slide = 0;
    if(was == F_DOWN){
        if(fbtn == B_DND){ ui_prefs.dnd = !ui_prefs.dnd; ui_prefs_changed(); }
        else if(fbtn == B_CLEAR){ ui_hist_clear(); scroll = 0; }
        else if(frow >= 0 && ui_hist_get(frow, &app, 0, 0, 0, 0, 0) == 0){
            ui_hist_remove(frow);
            clamp();
            if(app >= 0){ pn_close(); return app; }
        }
    } else if(was == F_SIDE){
        if(adx > full_w(sw) / 3){ ui_hist_remove(frow); clamp(); }
    } else if(dy < -60 && ady > adx && fscroll0 >= max_scroll()) pn_close();   /* nothing left to scroll: swipe up closes */
    return -1;
}

void pn_scroll(int dz){
    if(!shown) return;
    scroll += dz > 0 ? 1 : -1;
    clamp();
}

int pn_key(int c){
    if(!shown) return 0;
    if(c == 27){ pn_close(); return 1; }
    return 0;
}

/* Every GUI turn: moves the island towards its size, and reports what has to be redrawn. */
void pn_damage(rect_t bar, u32 sw, u64 now){
    (void)bar;
    static rect_t sh_box;
    static u32 sh_sig;
    if(cw){
        int tw = shown ? full_w(sw) : PILL_W, th = shown ? full_h() : PILL_H;
        u64 steps = now - last_tick > 8 ? 8 : now - last_tick;
        if(!ui_anim_on){ cw = tw; ch = th; }
        else for(u64 k = 0; k < steps; k++){ cw = isl_step(cw, tw); ch = isl_step(ch, th); }
        int there = cw - tw <= 6 && tw - cw <= 6 && ch - th <= 6 && th - ch <= 6;
        if(shown && there) settled = 1;
        if(!shown && there) cw = ch = 0;              /* folded away */
    }
    last_tick = now;
    rect_t R = cw ? box_now(sw) : (rect_t){ 0, 0, 0, 0 };
    u32 sig = 0;
    if(cw){
        u64 newest = 0;
        ui_hist_get(0, 0, 0, 0, 0, 0, &newest);
        char clk[8]; ui_clock(clk);
        u32 parts[] = { (u32)settled, (u32)ui_hist_count(), (u32)newest, (u32)scroll, (u32)slide, (u32)ui_prefs.dnd,
                        (u32)finger, (u32)frow, (u32)fbtn, (u32)clk[3] << 8 | (u32)clk[4], (u32)(now / 6000),
                        (u32)ui_accent_index() };
        sig = 2166136261u;
        for(unsigned i = 0; i < sizeof parts / sizeof parts[0]; i++){ sig ^= parts[i]; sig *= 16777619u; }
    }
    if(R.x != sh_box.x || R.w != sh_box.w || R.h != sh_box.h || sig != sh_sig){
        if(sh_box.w) gui_damage((int)sh_box.x - 4, (int)sh_box.y - 4, (int)sh_box.w + 10, (int)sh_box.h + 16);
        if(R.w) gui_damage((int)R.x - 4, (int)R.y - 4, (int)R.w + 10, (int)R.h + 16);
        sh_box = R; sh_sig = sig;
    }
}

/* ---- drawing ---- */
static void fit(char *out, u32 cap, const char *s, u32 max){
    if(max + 1 > cap) max = cap - 1;
    u32 n = ui_len(s);
    ui_copy(out, s, max + 1);
    if(n > max && max > 3){ out[max - 2] = '.'; out[max - 1] = '.'; out[max] = 0; }
}

static void button(rect_t b, const char *label, u32 fill, u32 ink){
    ui_rrect(b.x, b.y, b.w, b.h, b.h / 2, fill);
    ui_text(b.x + (b.w - ui_text_w(label, 1)) / 2, b.y + (b.h - 16) / 2, label, ink, 1);
}

/* One notification; dx is how far the finger has dragged it sideways. */
static void card(rect_t c, int dx, int idx, int pressed, u64 now){
    int app; char title[40], body[72]; u64 at;
    if(ui_hist_get(idx, &app, title, sizeof title, body, sizeof body, &at) != 0) return;
    int x = (int)c.x + dx, y = (int)c.y;
    /* a rectangle cannot start left of the screen: cut that part off here */
    ui_rrect(x < 0 ? 0 : (u32)x, c.y, x < 0 ? c.w - (u32)(-x) : c.w, c.h, 22, pressed ? C_SH_HI : C_SH_CARD);
    ui_disc(x + 38, y + 38, 24, ui_accent());
    if(app >= 0 && app < ui_app_count()) ui_icon(ui_apps[app]->icon, (u32)(x + 22), c.y + 22, C_BAR);
    else {                                            /* a bell */
        ui_fill((rect_t){ (u32)(x + 34), c.y + 26, 8, 3 }, C_BAR);
        ui_fill((rect_t){ (u32)(x + 31), c.y + 29, 14, 14 }, C_BAR);
        ui_fill((rect_t){ (u32)(x + 28), c.y + 43, 20, 3 }, C_BAR);
        ui_fill((rect_t){ (u32)(x + 36), c.y + 48, 4, 3 }, C_BAR);
    }
    char age[8], n[12];
    u64 s = now > at ? (now - at) / 100 : 0;
    if(s < 60) ui_copy(age, "now", sizeof age);
    else {
        ui_num((u32)(s < 3600 ? s / 60 : s / 3600), n);
        ui_copy(age, n, sizeof age);
        ui_cat(age, s < 3600 ? "m" : "h");
    }
    u32 aw = ui_text_w(age, 1);
    ui_text((u32)(x + (int)(c.w - 18 - aw)), c.y + 16, age, C_DIM, 1);
    char t[80];
    fit(t, sizeof t, title, (c.w - 76 - aw - 30) / 16);
    ui_text((u32)(x + 76), c.y + (body[0] ? 12 : 22), t, C_TEXT, UI_SCALE);
    if(body[0]){
        fit(t, sizeof t, body, (c.w - 76 - 18) / 8);
        ui_text((u32)(x + 76), c.y + 50, t, C_MUTED, 1);
    }
}

void pn_draw(rect_t bar, u32 sw, u64 now){
    (void)bar;
    if(!cw) return;
    rect_t R = box_now(sw);
    if(!fb_clip_hits((i32)R.x - 4, (i32)R.y - 4, (i32)R.w + 10, (i32)R.h + 16)) return;
    u32 rad = R.h / 2 > 34 ? 34 : R.h / 2;
    ui_rrect(R.x + 2, R.y + 8, R.w, R.h, rad, C_SHADOW);
    ui_rrect(R.x, R.y, R.w, R.h, rad, 0x000000);
    if(!settled) return;                              /* like the island: bare while it changes size */

    char clk[8], date[32];
    ui_clock(clk);
    ui_date_text(date, sizeof date);
    ui_text(R.x + 24, R.y + 20, clk, C_TEXT, 4);
    ui_text(R.x + R.w - 24 - ui_text_w(date, 1), R.y + 46, date, C_MUTED, 1);

    int n = ui_hist_count();
    rect_t d = dnd_btn(R);
    button(d, ui_prefs.dnd ? "Do Not Disturb: on" : "Do Not Disturb",
           ui_prefs.dnd ? ui_accent() : (fbtn == B_DND && finger ? C_SH_HI : C_SH_CARD), ui_prefs.dnd ? 0x0B0F12 : C_TEXT);
    button(clear_btn(R), "Clear all", fbtn == B_CLEAR && finger ? C_SH_HI : C_SH_CARD, n ? C_TEXT : C_DIM);

    if(!n){
        const char *a = "No notifications";
        ui_text(R.x + (R.w - ui_text_w(a, UI_SCALE)) / 2, R.y + HEAD_H + 40, a, C_MUTED, UI_SCALE);
    }
    int vis = visible();
    for(int i = 0; i < vis && scroll + i < n; i++){
        rect_t c = card_rect(R, i);
        if(c.y + c.h > R.y + R.h - FOOT_H + 8) break;     /* still growing to hold a new one */
        int mine = frow == scroll + i;
        fb_set_clip(R.x, c.y, R.w, c.h);              /* a swiped card stays inside the island */
        card(c, finger == F_SIDE && mine ? slide : 0, scroll + i, finger && mine && fbtn == B_NONE, now);
        fb_clear_clip();
    }
    if(n > vis){                                      /* where in the list this is */
        u32 track = (u32)(vis * ROW - 8);
        u32 th = track * (u32)vis / (u32)n;
        ui_rrect(R.x + R.w - 8, R.y + HEAD_H + (track - th) * (u32)scroll / (u32)max_scroll(), 4, th, 2, C_SH_HI);
    }
    ui_rrect(R.x + R.w / 2 - 50, R.y + R.h - 16, 100, 5, 2, C_DIM);
}
#endif
