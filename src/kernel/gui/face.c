/* The live ball: what the island shows when it rests on a side of the desktop (and at the top
 * of the standing bar it opens into). At rest it is the wings, which beat now and then. While
 * something is going on it shows that instead, and a click acts on it. With animations off
 * nothing moves by itself; rings and times still keep up, since they are information. */
#include "gui_internal.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"
#include "amdroid/logo.h"
#include "amdroid/appicon.h"
#include "amdroid/tel.h"
#include "amdroid/dictation.h"
#include "amdroid/reel.h"
#include "amdroid/net.h"

#ifndef PHONE
/* in order of importance: the first one that applies is shown */
enum { F_CALL, F_VOICE, F_SHOT, F_VOLUME, F_NET, F_INSTALL, F_VIDEO, F_ALERT, F_BUSY, F_HOUR, F_WINGS };

#define SHOT_TICKS   200
#define VOL_TICKS    150
#define NET_TICKS    300
#define ALERT_TICKS  (120 * 100)          /* an unread alert is not shown for ever */
#define BUSY_PCT10   800                  /* processor use, in tenths of a percent... */
#define BUSY_AFTER   300                  /* ...for this long */
#define HOUR_TICKS   500
#define BEAT_EVERY   500                  /* the wings: one beat every five seconds */
#define BEAT_TICKS   120
#define BOOT_QUIET   (20 * 100)           /* the greetings at start-up are not alerts */

#define RED    0xFF5C5C
#define GREEN  0x3EDC8C
#define TRACK  0x2D343E
#define WHITE  0xF0F3F6

static int kind = F_WINGS;
static u64 tick_now = 0;
static u64 shot_at = 0, vol_at = 0, net_at = 0, hour_at = 0, alert_at = 0, busy_since = 0;
static int last_vol = -1, last_net = -1, last_hour = -1;
static int alert_app = -1;
static int store_app = -1, phone_app = -1;

void face_shot(void){ shot_at = timer_ticks(); }
void face_note(int app){
    if(timer_ticks() < BOOT_QUIET) return;
    alert_app = app;
    alert_at = timer_ticks();
}
void face_seen(void){ alert_at = 0; }
/* On a side, a notification's card waits while the camera flashes: it would cover it. */
int face_holding(void){
    return (lay_edge() == EDGE_LEFT || lay_edge() == EDGE_RIGHT) && shot_at && timer_ticks() - shot_at < SHOT_TICKS;
}

static int app_named(const char *name){
    for(int a = 0; a < ui_app_count(); a++) if(ui_streq(ui_apps[a]->name, name)) return a;
    return -1;
}

static int on_call(void){
    int s = tel_call()->state;
    return s == TEL_DIALING || s == TEL_RINGING || s == TEL_INCOMING || s == TEL_ACTIVE;
}
static int has_video(void){ return reel_alive() && reel_active() && !reel_ended() && reel_time() > 0; }

void face_tick(u64 now){
    tick_now = now;
    if(store_app < 0){ store_app = app_named("App Store"); phone_app = app_named("Phone"); }

    if(last_vol >= 0 && ui_prefs.volume != last_vol) vol_at = now;
    last_vol = ui_prefs.volume;
    int up = net_up() ? 1 : 0;
    if(last_net >= 0 && up != last_net) net_at = now;
    last_net = up;
    char hm[8];
    ui_clock(hm);
    int hour = (hm[0] - '0') * 10 + (hm[1] - '0');
    if(last_hour >= 0 && hour != last_hour) hour_at = now;
    last_hour = hour;
    if(tb_cpu_tenths() < BUSY_PCT10) busy_since = 0;
    else if(!busy_since) busy_since = now;
    if(pn_which() == PN_NC) face_seen();

    int dict = dict_state();
    if(on_call()) kind = F_CALL;
    else if(dict == DICT_LISTEN || dict == DICT_WRITE) kind = F_VOICE;
    else if(shot_at && now - shot_at < SHOT_TICKS) kind = F_SHOT;
    else if(vol_at && now - vol_at < VOL_TICKS) kind = F_VOLUME;
    else if(net_at && now - net_at < NET_TICKS) kind = F_NET;
    else if(store_progress() >= 0 && store_app >= 0 && win_is_open(store_app)) kind = F_INSTALL;
    else if(has_video()) kind = F_VIDEO;
    else if(alert_at && now - alert_at < ALERT_TICKS) kind = F_ALERT;
    else if(busy_since && now - busy_since >= BUSY_AFTER) kind = F_BUSY;
    else if(hour_at && now - hour_at < HOUR_TICKS) kind = F_HOUR;
    else kind = F_WINGS;
}

/* A number that changes whenever the picture has to be drawn again. */
u32 face_sig(void){
    u32 v = 0, frame = ui_anim_on ? (u32)(tick_now / 4) : 0;
    switch(kind){
        case F_CALL:    v = tel_duration_s() << 8 | (u32)tel_call()->state << 4 |
                            (tel_call()->state != TEL_ACTIVE ? frame & 15 : 0); break;
        case F_VOICE:   v = ui_anim_on ? (u32)(tick_now / 4) : (u32)dict_state(); break;
        case F_VOLUME:  v = (u32)ui_prefs.volume; break;
        case F_NET:     v = (u32)last_net; break;
        case F_INSTALL: v = (u32)store_progress(); break;
        case F_VIDEO: {
            i64 d = reel_duration();
            v = (u32)(d > 0 ? reel_time() * 200 / d : 0) << 1 | (u32)(reel_playing() != 0);
            break;
        }
        case F_ALERT:   v = (u32)(alert_app + 2); break;
        case F_BUSY:    v = tb_cpu_tenths() / 20 << 8 | tb_ram_pct(); break;
        case F_HOUR:    v = (u32)last_hour; break;
        case F_WINGS:   v = ui_anim_on && tick_now % BEAT_EVERY < BEAT_TICKS ? 1 + (u32)(tick_now % BEAT_EVERY) / 4 : 0; break;
    }
    return (u32)kind << 27 ^ v ^ (u32)ui_prefs.dnd << 26 ^ (u32)ui_anim_on << 25 ^ (u32)ui_accent_index() << 22;
}

/* ---- drawing ---- */

static int isqrt(int v){
    int r = 0, bit = 1 << 20;
    while(bit > v) bit >>= 2;
    while(bit){
        if(v >= r + bit){ v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* A ring of outer radius r, filled with color clockwise from the top as far as part (of 1024);
 * the rest is a faint track. */
static void ring(int cx, int cy, int r, int wide, int part, u32 color){
    static u8 lit[56 * 56], dim[56 * 56];
    if(r > 27) r = 27;
    int n = 2 * r + 2, c = n * 4;                       /* in eighths of a pixel */
    int out = r * 8, in = (r - wide) * 8;
    for(int y = 0; y < n; y++)
        for(int x = 0; x < n; x++){
            int hit = 0, on = 0;
            for(int sy = 1; sy < 8; sy += 2)
                for(int sx = 1; sx < 8; sx += 2){
                    int dx = x * 8 + sx - c, dy = y * 8 + sy - c;
                    int d = isqrt(dx * dx + dy * dy);
                    if(d > out || d < in) continue;
                    hit++;
                    int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;      /* the angle, near enough */
                    int a = ax * 256 / (ax + ay ? ax + ay : 1);
                    a = dx >= 0 ? (dy < 0 ? a : 512 - a) : (dy >= 0 ? 512 + a : 1024 - a);
                    if(a <= part) on++;
                }
            lit[y * n + x] = (u8)(on * 255 / 16);
            dim[y * n + x] = (u8)((hit - on) * 255 / 16);
        }
    fb_blend_mask(cx - n / 2, cy - n / 2, (u32)n, (u32)n, dim, TRACK);
    fb_blend_mask(cx - n / 2, cy - n / 2, (u32)n, (u32)n, lit, color);
}

static void bar_(int x, int y, int w, int h, u32 c){ ui_rrect((u32)x, (u32)y, (u32)w, (u32)h, (u32)(w < h ? w : h) / 2, c); }

static void words(int cx, int cy, const char *s, u32 c){
    ui_text((u32)(cx - (int)ui_text_w(s, 1) / 2), (u32)(cy - 8), s, c, 1);
}

/* the wings, each beating a little after the one above it */
static void wings(int cx, int cy, int r){
    int dy[3] = { 0, 0, 0 };                            /* in 1/256 pixels */
    int p = (int)(tick_now % BEAT_EVERY);
    if(ui_anim_on && p < BEAT_TICKS)
        for(int k = 0; k < 3; k++){
            int t = p - k * 18;
            if(t > 0 && t < 80) dy[k] = -(4 * t * (80 - t)) * (r * 256 / 7) / 6400;
        }
    int size = r * 3 / 2;
    logo_wings(cx - size / 2, cy - size / 2, size, dy);
}

static void lens(int cx, int cy, int r){
    ui_disc(cx, cy, r * 6 / 10, 0x1C242B);
    ui_disc(cx, cy, r * 4 / 10, 0x05080B);
    ui_disc(cx, cy, r * 2 / 10, ui_lerp(0x0B1822, ui_accent(), 90));
    ui_disc(cx - r / 8, cy - r / 8, r / 12 + 1, 0xC8E6F5);
}

void face_draw(int cx, int cy, int r){                  /* r: the radius of the black round it sits in */
    switch(kind){
        case F_CALL: {
            int state = tel_call()->state, pulse = 1024;
            if(state != TEL_ACTIVE && ui_anim_on) pulse = (int)(tick_now % 100) * 1024 / 100;
            ring(cx, cy, r - 2, 3, pulse, GREEN);
            int ic = r >= 24 ? r * 6 / 10 : r * 8 / 10;               /* room under it for the time */
            ui_icon_scaled(UI_ICO_PHONE, (u32)(cx - ic / 2), (u32)(r >= 24 ? cy - ic - 1 : cy - ic / 2), (u32)ic, GREEN);
            char s[8] = "...";
            if(state == TEL_ACTIVE){
                u32 sec = tel_duration_s();
                u32 m = sec / 60 % 100;
                s[0] = (char)('0' + m / 10); s[1] = (char)('0' + m % 10); s[2] = ':';
                s[3] = (char)('0' + sec % 60 / 10); s[4] = (char)('0' + sec % 10); s[5] = 0;
            }
            if(r >= 24) words(cx, cy + 9, s, WHITE);
            break;
        }
        case F_VOICE: {
            u32 c = dict_state() == DICT_LISTEN ? RED : ui_accent();
            static const int shape[5] = { 4, 8, 12, 9, 5 };
            int loud = (int)(dict_level() >> 9);                  /* 0..63 */
            if(loud > 40) loud = 40;
            for(int k = 0; k < 5; k++){
                int h = shape[k];
                if(ui_anim_on) h = h / 2 + (int)((tick_now / 4 + (u64)k * 3) % 7) + loud * shape[k] / 40;
                h = h * r / 13;
                if(h > r * 3 / 2) h = r * 3 / 2;
                if(h < 4) h = 4;
                bar_(cx - r * 6 / 10 + k * r * 3 / 10 - 2, cy - h / 2, 4, h, c);
            }
            break;
        }
        case F_SHOT: lens(cx, cy, r); break;
        case F_VOLUME: {
            ring(cx, cy, r - 2, 3, ui_prefs.volume * 1024 / 100, ui_accent());
            ui_icon_scaled(UI_ICO_SPEAKER, (u32)(cx - r / 2), (u32)(cy - r / 2), (u32)r, WHITE);
            break;
        }
        case F_NET: {
            u32 c = last_net ? GREEN : RED;
            for(int k = 0; k < 4; k++){
                int h = (k + 1) * r / 4;
                bar_(cx - r / 2 + k * r * 5 / 16, cy + r / 2 - h, 4, h, last_net || !k ? c : TRACK);
            }
            if(!last_net) bar_(cx - r / 2, cy - r / 8, r, 3, RED);
            break;
        }
        case F_INSTALL: {
            ring(cx, cy, r - 2, 3, store_progress() * 1024 / 100, ui_accent());
            int a = r * 4 / 10;
            ui_fill((rect_t){ (u32)(cx - 2), (u32)(cy - a), 4, (u32)(a + 2) }, WHITE);
            for(int k = 0; k <= a * 6 / 10; k++) ui_fill((rect_t){ (u32)(cx - k), (u32)(cy + a - k), (u32)(2 * k + 1), 1 }, WHITE);
            break;
        }
        case F_VIDEO: {
            i64 d = reel_duration();
            ring(cx, cy, r - 2, 3, d > 0 ? (int)(reel_time() * 1024 / d) : 0, RED);
            int a = r * 4 / 10;
            if(reel_playing()){                                    /* a click pauses */
                bar_(cx - a * 3 / 4, cy - a, a / 2 + 1, 2 * a, WHITE);
                bar_(cx + a / 4, cy - a, a / 2 + 1, 2 * a, WHITE);
            } else {
                for(int k = 0; k < 2 * a; k++){                    /* ...and plays again */
                    int h = k < a ? k : 2 * a - 1 - k;
                    ui_fill((rect_t){ (u32)(cx - a / 2), (u32)(cy - a + k), (u32)(h * 3 / 2 + 1), 1 }, WHITE);
                }
            }
            break;
        }
        case F_ALERT: {
            int s = r * 6 / 5;
            if(alert_app >= 0 && alert_app < ui_app_count()) ui_app_icon(ui_apps[alert_app]->icon, cx - s / 2, cy - s / 2, s);
            else {                                                 /* a bell, from the system */
                ui_disc(cx, cy - r / 10, r * 3 / 10, WHITE);
                ui_fill((rect_t){ (u32)(cx - r * 3 / 10), (u32)(cy - r / 10), (u32)(r * 6 / 10 + 1), (u32)(r * 4 / 10) }, WHITE);
                bar_(cx - r / 2, cy + r * 3 / 10, r, 3, WHITE);
                ui_disc(cx, cy + r / 2, 2, WHITE);
            }
            ui_disc(cx + s / 2, cy - s / 2, r / 6 + 1, RED);
            break;
        }
        case F_BUSY:
            ring(cx, cy, r - 2, 3, (int)(tb_cpu_tenths() * 1024 / 1000), ui_accent());
            ring(cx, cy, r - 8, 3, (int)(tb_ram_pct() * 1024 / 100), GREEN);
            break;
        case F_HOUR: {
            char hm[8];
            ui_clock(hm);
            words(cx, cy, hm, WHITE);
            break;
        }
        default: wings(cx, cy, r); break;
    }
    if(ui_prefs.dnd) ui_disc(cx + r * 6 / 10, cy + r * 6 / 10, 3, C_WARN);
}

/* A click on it: does what suits what it shows. An app to open, FACE_DONE, or FACE_CARD to
 * open the island's card as usual. */
int face_click(void){
    switch(kind){
        case F_CALL:    return phone_app >= 0 ? phone_app : FACE_CARD;
        case F_VOICE:   dict_toggle(); return FACE_DONE;
        case F_VIDEO:   if(reel_playing()) reel_pause(); else reel_play(); return FACE_DONE;
        case F_INSTALL: return store_app >= 0 ? store_app : FACE_CARD;
        case F_ALERT: {
            int a = alert_app;
            face_seen();
            return a >= 0 && a < ui_app_count() ? a : FACE_CARD;
        }
    }
    return FACE_CARD;
}
#else
/* The phone has no island on an edge, so no live ball: nothing to show, nothing to hold. */
void face_tick(u64 now){ (void)now; }
u32  face_sig(void){ return 0; }
void face_draw(int cx, int cy, int r){ (void)cx; (void)cy; (void)r; }
int  face_click(void){ return FACE_DONE; }
void face_shot(void){}
void face_note(int app){ (void)app; }
void face_seen(void){}
int  face_holding(void){ return 0; }
#endif
