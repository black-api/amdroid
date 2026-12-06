/* The phone's notification panel (the desktop's is in panels.c), laid out like Android's:
 * it is pulled down over the whole screen, with the time, the quick tiles (Internet, Do Not
 * Disturb, Screenshot, Brightness), the notifications as one group of cards, then Manage
 * and Clear all. Tap a card to open its app, its arrow to open or close it, swipe it
 * sideways to dismiss it. The panel follows the finger both ways: drag it down or up (from
 * the bottom, or past the end of the list), change your mind half way, let go; a flick
 * decides, otherwise the nearer side. It can be caught while it is still gliding. */
#ifdef PHONE
#include "gui_internal.h"
#include "amdroid/screenshot.h"
#include "amdroid/recorder.h"
#include "amdroid/appicon.h"
#include "amdroid/timer.h"
#include "amdroid/fb.h"
#include "amdroid/net.h"

#define HEAD_H    64
#define TILE_H    64
#define GAP       12
#define SIDE      16
#define CARD_OPEN 104
#define CARD_SHUT 60
#define CARD_GAP  3
#define FOOT_H    92                /* Manage, Clear all and the grab handle */
#define TAP_SLOP  10
#define NTOG      16

#define C_SH_BG   0x0E1317
#define C_SH_TILE 0x252E35
#define C_SH_CARD 0x1C242A
#define C_SH_HI   0x313D46
#define C_SH_INK  0x0B0F12          /* on the accent colour */

enum { T_NET, T_DND, T_SHOT, T_REC, T_BRIGHT, NTILE };
enum { B_NONE, B_TILE, B_ARROW, B_MANAGE, B_CLEAR };
enum { F_NONE, F_DOWN, F_LIST, F_SIDE, F_BRIGHT, F_PANEL };   /* what the finger is doing */
#define FLICK 25                    /* pixels per tenth of a second */
/* where "Manage" goes: the Notifications page of Settings (its number in apps/settings.c) */
#define SETTINGS_NOTIFICATIONS 1
#define SETTINGS_NETWORK       6

static int shown = 0;               /* open (or opening) */
static int pos = 0;                 /* how far down the panel is, in pixels; 0 = gone */
static u64 last_tick = 0;
static int scroll = 0;              /* pixels */
static int finger = F_NONE, fx0, fy0, fscroll0, frow = -1, fbtn = B_NONE, ftile = -1, slide = 0;
static u64 toggled[NTOG];           /* notifications (by their time) whose arrow was tapped */
static int ntog = 0, tog_count = 0;
static int pos0 = 0;                /* where the panel was when the finger took hold of it */
static int list_v = 0, list_acc = 0;/* the list gliding after a flick: 1/64 px a tick */
static u64 gone_at = 0;             /* the card sliding away or back (its time) ... */
static int gliding = 0, slide_to = 0;   /* ... and where it is going */

static int sw_(void){ return (int)fb_width(); }
static int sh_(void){ return (int)fb_height(); }
static int wide(void){ return sw_() > sh_(); }       /* sideways: the tiles fit in one row */
static int cols(void){ return wide() ? 4 : 2; }
static int list_top(void){ return HEAD_H + ((T_BRIGHT + cols() - 1) / cols() + 1) * (TILE_H + GAP) + 4; }   /* the brightness slider has a row of its own */
static int list_bot(void){ return sh_() - FOOT_H; }

static rect_t tile_rect(int i){
    int n = cols(), w = (sw_() - 2 * SIDE - (n - 1) * GAP) / n;
    if(i == T_BRIGHT) return (rect_t){ SIDE, (u32)(HEAD_H + ((T_BRIGHT + n - 1) / n) * (TILE_H + GAP)), (u32)(sw_() - 2 * SIDE), TILE_H };
    return (rect_t){ (u32)(SIDE + (i % n) * (w + GAP)), (u32)(HEAD_H + (i / n) * (TILE_H + GAP)), (u32)w, TILE_H };
}
static rect_t manage_btn(void){ return (rect_t){ SIDE, (u32)(sh_() - 76), 140, 44 }; }
static rect_t clear_btn(void){ return (rect_t){ (u32)(sw_() - SIDE - 140), (u32)(sh_() - 76), 140, 44 }; }

static u64 when_of(int i){
    u64 at = 0;
    ui_hist_get(i, 0, 0, 0, 0, 0, &at);
    return at;
}
static int tog_find(u64 at){
    for(int k = 0; k < ntog; k++) if(toggled[k] == at) return k;
    return -1;
}
/* the newest is open to start with, the rest closed; the arrow turns that round */
static int is_open(int i){ return (i == 0) != (tog_find(when_of(i)) >= 0); }
static void flip(int i){
    u64 at = when_of(i);
    int k = tog_find(at);
    if(k >= 0) toggled[k] = toggled[--ntog];
    else {
        if(ntog == NTOG){ for(int j = 1; j < NTOG; j++) toggled[j - 1] = toggled[j]; ntog--; }
        toggled[ntog++] = at;
    }
    tog_count++;
}
static int card_h(int i){ return is_open(i) ? CARD_OPEN : CARD_SHUT; }
static int card_y(int i){                            /* on the screen, with the scroll applied */
    int y = list_top() - scroll;
    for(int k = 0; k < i; k++) y += card_h(k) + CARD_GAP;
    return y;
}
static int max_scroll(void){
    int n = ui_hist_count(), total = 0;
    for(int i = 0; i < n; i++) total += card_h(i) + CARD_GAP;
    int over = total - (list_bot() - list_top());
    return over > 0 ? over : 0;
}
static void clamp(void){
    if(scroll > max_scroll()) scroll = max_scroll();
    if(scroll < 0) scroll = 0;
}
static int card_at(int x, int y){
    if(x < SIDE || x >= sw_() - SIDE || y < list_top() || y >= list_bot()) return -1;
    for(int i = 0; i < ui_hist_count(); i++){
        int t = card_y(i);
        if(y >= t && y < t + card_h(i)) return i;
    }
    return -1;
}

static int settings_app(void){
    for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == UI_ICO_SETTINGS) return a;
    return -1;
}

/* up, or still on its way */
int pn_which(void){ return shown || pos > 0 ? PN_NC : PN_NONE; }
int pn_depth(void){ return pos; }                   /* how far down it is, in pixels */

static int index_of(u64 at){
    for(int i = 0; i < ui_hist_count(); i++) if(when_of(i) == at) return i;
    return -1;
}
/* the card that was sliding is where it was going: gone, or back in its place */
static void glide_done(void){
    if(!gliding) return;
    int i = index_of(gone_at);
    if(slide_to && i >= 0){ ui_hist_remove(i); clamp(); }
    gliding = 0; slide = 0; frow = -1; tog_count++;
}

void pn_close(void){ glide_done(); shown = 0; finger = F_NONE; slide = 0; list_v = 0; }

static void open_panel(u64 now){
    shown = 1; scroll = 0; finger = F_NONE; slide = 0; list_v = 0; gliding = 0;
    last_tick = now;
    isl_close();
}

void pn_toggle(int w, u64 now){
    if(w != PN_NC) return;                            /* the phone has no Control Center */
    if(shown) pn_close();
    else open_panel(now);
}

/* A finger came down from the status bar: from here the panel follows it. */
void pn_grab(int y, u64 now){
    int at = pos;
    open_panel(now);
    finger = F_PANEL; frow = -1; fbtn = B_NONE; ftile = -1;
    fy0 = y;
    pos0 = at > y ? at : y;
}

void pn_close_outside(u64 now){ (void)now; pn_close(); }

int pn_hit(rect_t bar, u32 sw, int x, int y){
    (void)bar; (void)sw; (void)x; (void)y;
    return pn_which() != PN_NONE;                     /* it covers the screen */
}

static void set_brightness(int x){
    rect_t r = tile_rect(T_BRIGHT);
    int v = 20 + (x - (int)r.x) * 80 / (int)r.w;
    ui_prefs.brightness = v < 20 ? 20 : v > 100 ? 100 : v;
    ui_prefs_live();
}

/* A finger went down on the panel. What it meant is decided when it moves or lifts. */
int pn_press(rect_t bar, u32 sw, int x, int y, u64 now){
    (void)bar; (void)sw; (void)now;
    int caught_list = list_v != 0;
    list_v = 0;
    glide_done();
    finger = F_DOWN; fx0 = x; fy0 = y; fscroll0 = scroll; slide = 0;
    frow = -1; fbtn = B_NONE; ftile = -1;
    if(pos < sh_() - 24){                             /* caught on its way: it is the finger's now */
        finger = F_PANEL; pos0 = pos; shown = 1;
        return -1;
    }
    pos = sh_();
    if(caught_list){ finger = F_LIST; return -1; }    /* stopping a glide presses nothing */
    for(int i = 0; i < NTILE; i++)
        if(ui_contains(tile_rect(i), x, y)){ fbtn = B_TILE; ftile = i; }
    if(ftile == T_BRIGHT){ finger = F_BRIGHT; set_brightness(x); return -1; }
    if(ui_contains(manage_btn(), x, y)) fbtn = B_MANAGE;
    else if(ui_hist_count() && ui_contains(clear_btn(), x, y)) fbtn = B_CLEAR;
    frow = card_at(x, y);
    if(frow >= 0 && x >= sw_() - SIDE - 56 && y < card_y(frow) + CARD_SHUT) fbtn = B_ARROW;
    return -1;
}

int pn_update(rect_t bar, u32 sw, int mx, int my, int held){
    (void)bar;
    if(finger == F_NONE) return -1;
    if(finger == F_BRIGHT){
        if(held & 1) set_brightness(mx);
        else finger = F_NONE;
        return -1;
    }
    int dx = mx - fx0, dy = my - fy0, H = sh_();
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    if(finger == F_DOWN && (adx > TAP_SLOP || ady > TAP_SLOP)){
        if(adx > ady && frow >= 0) finger = F_SIDE;
        else if(fy0 >= list_top() && fy0 < list_bot() && max_scroll() > 0) finger = F_LIST;
        else { finger = F_PANEL; pos0 = H; }
        fbtn = B_NONE;
    }
    int moved = finger != F_DOWN;
    if(finger == F_SIDE) slide = dx;
    else if(finger == F_PANEL){
        int p = pos0 + dy;
        pos = p < 0 ? 0 : p > H ? H : p;
    } else if(finger == F_LIST){
        /* the list scrolls, and past its end the same drag pushes the panel up (and back) */
        int ns = fscroll0 - dy, m = max_scroll();
        scroll = ns < 0 ? 0 : ns > m ? m : ns;
        int p = ns > m ? H - (ns - m) : H;
        pos = p < 0 ? 0 : p;
    }
    if(held & 1) return -1;

    int was = finger, app = -1, vx, vy;
    gui_velocity(&vx, &vy);
    finger = F_NONE;
    if(!moved){                                       /* a tap */
        if(fbtn == B_TILE && ftile == T_NET){
            app = settings_app();
            if(app >= 0){ ui_settings_page(SETTINGS_NETWORK); pn_close(); return app; }
        }
        else if(fbtn == B_TILE && ftile == T_DND){ ui_prefs.dnd = !ui_prefs.dnd; ui_prefs_changed(); }
        else if(fbtn == B_TILE && ftile == T_SHOT){ pn_close(); shot_request(100); }     /* once the panel has gone */
        else if(fbtn == B_TILE && ftile == T_REC){ gui_rec_toggle(); pn_close(); }
        else if(fbtn == B_MANAGE){
            app = settings_app();
            if(app >= 0){ ui_settings_page(SETTINGS_NOTIFICATIONS); pn_close(); return app; }
        }
        else if(fbtn == B_CLEAR){ ui_hist_clear(); scroll = 0; ntog = 0; }
        else if(fbtn == B_ARROW){ flip(frow); clamp(); }
        else if(frow >= 0 && ui_hist_get(frow, &app, 0, 0, 0, 0, 0) == 0){
            ui_hist_remove(frow);
            clamp();
            if(app >= 0){ pn_close(); return app; }
        }
    } else if(was == F_SIDE){
        /* far enough, or flicked on its way: it leaves; otherwise it springs back */
        int away = adx > (int)sw / 3 || (dx > 0 ? vx > FLICK : vx < -FLICK);
        slide_to = away ? (dx > 0 ? (int)sw : -(int)sw) : 0;
        gone_at = when_of(frow);
        gliding = 1;
    } else if(pos < H){
        shown = vy > FLICK ? 1 : vy < -FLICK ? 0 : pos > H / 2;
    } else if(was == F_LIST){
        if(vy > FLICK || vy < -FLICK){ list_v = -vy * 64 / 10; list_acc = 0; }
    }
    return -1;
}

void pn_scroll(int dz){
    if(!shown) return;
    scroll += dz > 0 ? 40 : -40;
    clamp();
}

int pn_key(int c){
    if(!shown) return 0;
    if(c == 27){ pn_close(); return 1; }
    return 0;
}

/* Every GUI turn: moves the panel towards open or shut, and reports what has to be redrawn. */
void pn_damage(rect_t bar, u32 sw, u64 now){
    (void)bar;
    static int drawn = 0;                             /* how far down it was last drawn */
    static u32 drawn_sig;
    int target = shown ? sh_() : 0;
    u64 steps = now - last_tick > 8 ? 8 : now - last_tick;
    int held = finger == F_PANEL || (finger == F_LIST && pos < sh_());     /* the finger has it */
    if(held){ }
    else if(!ui_anim_on) pos = target;
    else for(u64 k = 0; k < steps && pos != target; k++){
        int d = target - pos, s = d / 6;
        if(s > -4 && s < 4) s = d > 0 ? 4 : -4;
        pos = (d > 0 ? d <= 4 : d >= -4) ? target : pos + s;
    }
    if(gliding){
        if(!ui_anim_on) slide = slide_to;
        for(u64 k = 0; k < steps && slide != slide_to; k++){
            int d = slide_to - slide, st = d / 5;
            if(st > -6 && st < 6) st = d > 0 ? 6 : -6;
            slide = (d > 0 ? d <= 6 : d >= -6) ? slide_to : slide + st;
        }
        if(slide == slide_to) glide_done();
    }
    if(list_v){
        for(u64 k = 0; k < steps; k++){
            list_acc += list_v;
            scroll += list_acc / 64;
            list_acc %= 64;
            list_v = list_v * 244 / 256;
        }
        int at = scroll;
        clamp();
        if(at != scroll || (list_v > -64 && list_v < 64)) list_v = 0;
    }
    last_tick = now;
    u32 sig = 0;
    if(pos){
        u64 newest = when_of(0);
        char clk[8]; ui_clock(clk);
        u32 parts[] = { (u32)ui_hist_count(), (u32)newest, (u32)scroll, (u32)slide, (u32)ui_prefs.dnd,
                        (u32)finger, (u32)frow, (u32)fbtn, (u32)ftile, (u32)clk[3] << 8 | (u32)clk[4], (u32)(now / 6000),
                        (u32)ui_accent_index(), (u32)ui_prefs.brightness, (u32)net_up(), (u32)tog_count };
        sig = 2166136261u;
        for(unsigned i = 0; i < sizeof parts / sizeof parts[0]; i++){ sig ^= parts[i]; sig *= 16777619u; }
    }
    if(pos != drawn || sig != drawn_sig){
        int h = pos > drawn ? pos : drawn;
        if(h) gui_damage(0, 0, (int)sw, bd_panel() ? sh_() : h);   /* the dimming under it changes too */
        drawn = pos; drawn_sig = sig;
    }
}

/* ---- drawing ---- */
static void fit(char *out, u32 cap, const char *s, u32 max){
    if(max + 1 > cap) max = cap - 1;
    u32 n = ui_len(s);
    ui_copy(out, s, max + 1);
    if(n > max && max > 3){ out[max - 2] = '.'; out[max - 1] = '.'; out[max] = 0; }
}

static void chevron(int x, int y, int up, u32 c){
    int d = up ? -4 : 4;
    ui_line(x - 6, y - d / 2, x, y + d / 2, 2, c);
    ui_line(x, y + d / 2, x + 6, y - d / 2, 2, c);
}

static void tile_icon(int which, int x, int y, u32 c){      /* centred on (x, y) */
    if(which == T_NET) ui_icon_scaled(UI_ICO_NET, (u32)(x - 10), (u32)(y - 10), 20, c);
    else if(which == T_DND){
        ui_line(x - 8, y, x + 8, y, 3, c);
    } else if(which == T_REC){                              /* a record button: a ring and a dot */
        ui_ring(x, y, 10, 2, c);
        ui_disc(x, y, 5, c);
    } else if(which == T_SHOT){                             /* the corners of a frame */
        for(int sx = -1; sx <= 1; sx += 2) for(int sy = -1; sy <= 1; sy += 2){
            ui_line(x + 9 * sx, y + 8 * sy, x + 4 * sx, y + 8 * sy, 2, c);
            ui_line(x + 9 * sx, y + 8 * sy, x + 9 * sx, y + 3 * sy, 2, c);
        }
    } else {                                                /* a sun */
        ui_disc(x, y, 5, c);
        ui_line(x, y - 11, x, y - 8, 2, c);  ui_line(x, y + 8, x, y + 11, 2, c);
        ui_line(x - 11, y, x - 8, y, 2, c);  ui_line(x + 8, y, x + 11, y, 2, c);
        ui_line(x - 8, y - 8, x - 6, y - 6, 2, c);  ui_line(x + 6, y + 6, x + 8, y + 8, 2, c);
        ui_line(x + 6, y - 6, x + 8, y - 8, 2, c);  ui_line(x - 8, y + 8, x - 6, y + 6, 2, c);
    }
}

static void tile(int i){
    static const char *name[NTILE] = { "Internet", "Do Not Disturb", "Screenshot", "Record", "Brightness" };
    rect_t r = tile_rect(i);
    int on = (i == T_NET && net_up()) || (i == T_DND && ui_prefs.dnd) || (i == T_REC && rec_active());
    int down = (finger == F_DOWN || finger == F_BRIGHT) && ftile == i;
    u32 fill = on ? ui_accent() : down && i != T_BRIGHT ? C_SH_HI : C_SH_TILE;
    u32 ink = on ? C_SH_INK : C_TEXT, soft = on ? C_SH_INK : C_MUTED;
    ui_rrect(r.x, r.y, r.w, r.h, 28, fill);
    if(i == T_BRIGHT){                                      /* the tile is the slider */
        u32 w = r.w * (u32)(ui_prefs.brightness - 20) / 80;
        if(w < 56) w = 56;                                  /* a round end under the icon */
        ui_rrect(r.x, r.y, w, r.h, 28, C_SH_HI);
    }
    tile_icon(i, (int)r.x + 28, (int)(r.y + r.h / 2), ink);
    char sub[16] = "";
    if(i == T_NET) ui_copy(sub, net_up() ? "Connected" : "Off", sizeof sub);
    else if(i == T_DND) ui_copy(sub, ui_prefs.dnd ? "On" : "Off", sizeof sub);
    else if(i == T_BRIGHT){ ui_num((u32)ui_prefs.brightness, sub); ui_cat(sub, "%"); }
    else if(i == T_REC && rec_active()){
        char n[12]; u32 s = rec_seconds();
        ui_num(s / 60, n); ui_copy(sub, n, sizeof sub); ui_cat(sub, ":");
        if(s % 60 < 10) ui_cat(sub, "0");
        ui_num(s % 60, n); ui_cat(sub, n);
    }
    if(sub[0]){
        ui_text(r.x + 50, r.y + 14, name[i], ink, 1);
        ui_text(r.x + 50, r.y + 36, sub, soft, 1);
    } else ui_text(r.x + 50, r.y + 24, name[i], ink, 1);
    if(i == T_NET) chevron((int)(r.x + r.w) - 18, (int)(r.y + r.h / 2), 0, soft);
}

/* the cards read as one group: round at its ends, nearly square where they meet */
static void card_back(int x, int y, int w, int h, int first, int last, u32 fill){
    int x0 = x < 0 ? 0 : x;
    w -= x0 - x;
    if(w <= 48) return;
    u32 top = first ? 24 : 6, bot = last ? 24 : 6;
    ui_rrect((u32)x0, (u32)y, (u32)w, (u32)h, top, fill);
    if(top != bot) ui_rrect((u32)x0, (u32)(y + h / 2 - 6), (u32)w, (u32)(h - h / 2 + 6), bot, fill);
}

static void card(int idx, int y, int dx, int pressed, u64 now){
    int app; char title[40], body[72]; u64 at;
    if(ui_hist_get(idx, &app, title, sizeof title, body, sizeof body, &at) != 0) return;
    int x = SIDE + dx, w = sw_() - 2 * SIDE, h = card_h(idx), open = is_open(idx);
    card_back(x, y, w, h, idx == 0, idx == ui_hist_count() - 1, pressed ? C_SH_HI : C_SH_CARD);

    int icy = open ? y + 22 : y + h / 2;
    if(x + 14 >= 0){
        if(app >= 0 && app < ui_app_count()) ui_app_icon(ui_apps[app]->icon, x + 14, icy - 14, 28);
        else { ui_disc(x + 28, icy, 14, ui_accent()); ui_disc(x + 28, icy, 4, C_SH_INK); }
    }
    char head[48], n[12];
    ui_copy(head, app >= 0 && app < ui_app_count() ? ui_apps[app]->name : "System", 24);
    ui_cat(head, " - ");
    u64 s = now > at ? (now - at) / 100 : 0;
    if(s < 60) ui_cat(head, "now");
    else {
        ui_num((u32)(s < 3600 ? s / 60 : s / 3600), n);
        ui_cat(head, n);
        ui_cat(head, s < 3600 ? "m" : "h");
    }
    if(x + 52 < 0) return;                            /* mostly swiped away: no text */
    char t[80];
    if(open){
        ui_text((u32)(x + 52), (u32)(y + 14), head, C_MUTED, 1);
        fit(t, sizeof t, title, (u32)(w - 52 - 16) / 16);
        ui_text((u32)(x + 52), (u32)(y + 40), t, C_TEXT, UI_SCALE);
        fit(t, sizeof t, body, (u32)(w - 52 - 16) / 8);
        ui_text((u32)(x + 52), (u32)(y + 78), t, C_MUTED, 1);
    } else {
        fit(t, sizeof t, title, (u32)(w - 52 - 56) / 8);
        ui_text((u32)(x + 52), (u32)(y + 13), t, C_TEXT, 1);
        ui_text((u32)(x + 52), (u32)(y + 34), head, C_MUTED, 1);
    }
    if(x + w - 28 < sw_() - 8) chevron(x + w - 28, y + (open ? 22 : h / 2), open, C_MUTED);
}

static void pill(rect_t b, const char *label, int down, u32 ink){
    ui_rrect(b.x, b.y, b.w, b.h, b.h / 2, down ? C_SH_HI : C_SH_TILE);
    ui_text(b.x + (b.w - ui_text_w(label, 1)) / 2, b.y + (b.h - 16) / 2, label, ink, 1);
}

void pn_draw(rect_t bar, u32 sw, u64 now){
    (void)bar;
    if(pos <= 0) return;
    if(!fb_clip_hits(0, 0, (i32)sw, pos)) return;
    fb_set_clip(0, 0, sw, (u32)pos);                  /* only as far as it has been pulled down */
    if(!bd_panel()) ui_fill((rect_t){ 0, 0, sw, (u32)pos }, C_SH_BG);   /* else the blur is already there */

    char clk[8], date[32];
    ui_clock(clk);
    ui_date_text(date, sizeof date);
    ui_text(SIDE + 4, 14, clk, C_TEXT, 3);
    ui_text(SIDE + 4 + ui_text_w(clk, 3) + 16, 28, date, C_MUTED, 1);

    for(int i = 0; i < NTILE; i++) tile(i);

    int n = ui_hist_count(), top = list_top(), bot = list_bot() < pos ? list_bot() : pos;
    if(bot > top){
        fb_set_clip(0, (u32)top, sw, (u32)(bot - top));
        if(!n){
            const char *a = "No notifications";
            ui_text((sw - ui_text_w(a, UI_SCALE)) / 2, (u32)top + 40, a, C_MUTED, UI_SCALE);
        }
        for(int i = 0; i < n; i++){
            int y = card_y(i);
            if(y + card_h(i) <= top) continue;
            if(y >= bot) break;
            int mine = finger != F_NONE && frow == i;
            int sliding = (finger == F_SIDE && mine) || (gliding && when_of(i) == gone_at);
            card(i, y, sliding ? slide : 0, finger == F_DOWN && frow == i && fbtn == B_NONE, now);
        }
        fb_set_clip(0, 0, sw, (u32)pos);
    }

    pill(manage_btn(), "Manage", finger == F_DOWN && fbtn == B_MANAGE, C_TEXT);
    pill(clear_btn(), "Clear all", finger == F_DOWN && fbtn == B_CLEAR, n ? C_TEXT : C_DIM);
    if(pos > 24) ui_rrect(sw / 2 - 50, (u32)pos - 14, 100, 5, 2, C_DIM);
    fb_clear_clip();
}
#endif
