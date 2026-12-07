/* wifisetup.c — the start-up Wi-Fi step.
 *
 * What an installer does when it finds a Wi-Fi chip: say which chip it found and which driver runs it, list the networks around, take
 * the password, join, and remember the network so the next start joins it by itself. main.c shows this once, before the login, when
 * wifi_setup_wanted() says so (a chip with a driver, no network saved, no cable network, and nobody said "not now"). The radio was
 * started under the boot guard while the machine started; this screen only runs it. */
#include "amdroid/logo.h"
#include "amdroid/gui.h"
#include "amdroid/fb.h"
#include "amdroid/mouse.h"
#include "amdroid/keyboard.h"
#include "amdroid/timer.h"
#include "amdroid/bootguard.h"
#include "amdroid/wifi.h"
#include "amdroid/wifidrv.h"
#include "gui_internal.h"

#define PW_MAX   63
#define ROW_H    44
#define ROW_GAP  6
#define BTN_H    46

typedef struct { rect_t card, chip, list, pwbox, conn, skip, show; int rows; u32 x, w; } wl_t;

static char sel[33];                        /* the network picked, by name (the list moves as signals change) */
static char pass[PW_MAX + 1];
static int  pass_len, show_pass, typing;    /* typing: the password field has the keyboard */
static char msg[120];                       /* what went wrong, or what to do */

static const wifi_net_t *find_sel(const wifi_net_t *nets, int n){
    for(int i = 0; i < n; i++) if(ui_streq(nets[i].ssid, sel)) return &nets[i];
    return 0;
}

static int needs_pass(const wifi_net_t *a){ return a && a->sec == WIFI_SEC_WPA2 && !a->saved; }

/* where everything goes. The card shrinks above the keyboard when it is up. */
static void layout(u32 sw, u32 sh, int need_pw, wl_t *L){
    u32 cw = sw > 752 ? 720 : sw - 32;
    u32 top = sh >= 700 ? 28 : 10;
    u32 bottom = osk_visible() ? (u32)osk_top() : sh;
    if(bottom > sh) bottom = sh;
    if(bottom < top + 300) bottom = top + 300;
    u32 ch = bottom - top - (osk_visible() ? 6 : 20);
    L->card = (rect_t){ (sw - cw) / 2, top, cw, ch };
    L->x = L->card.x + 24; L->w = cw - 48;
    L->chip = (rect_t){ L->x, L->card.y + 74, L->w, 40 };
    u32 by = L->card.y + ch - 20 - BTN_H;
    u32 bw = 200;
    L->skip = (rect_t){ L->x, by, bw, BTN_H };
    L->conn = (rect_t){ L->x + L->w - bw, by, bw, BTN_H };
    u32 list_y = L->card.y + 146;
    u32 list_end = by - 14;
    L->pwbox = (rect_t){ 0, 0, 0, 0 };
    L->show = (rect_t){ 0, 0, 0, 0 };
    if(need_pw){
        L->pwbox = (rect_t){ L->x, by - 14 - 44, L->w - 150, 44 };
        L->show = (rect_t){ L->x + L->w - 140, by - 14 - 44, 140, 44 };
        list_end = L->pwbox.y - 26;
    }
    u32 lh = list_end > list_y ? list_end - list_y : 0;
    L->rows = (int)((lh + ROW_GAP) / (ROW_H + ROW_GAP));
    if(L->rows < 1) L->rows = 1;
    if(L->rows > 12) L->rows = 12;
    L->list = (rect_t){ L->x, list_y, L->w, (u32)L->rows * (ROW_H + ROW_GAP) };
}
static rect_t row_rect(const wl_t *L, int i){ return (rect_t){ L->x, L->list.y + (u32)i * (ROW_H + ROW_GAP), L->w, ROW_H }; }

static void button(rect_t r, const char *label, int on, int hot){
    ui_rrect(r.x, r.y, r.w, r.h, 12, on ? ui_accent() : C_CARD);
    if(hot) ui_rrect(r.x, r.y + r.h - 3, r.w, 3, 0, on ? C_BAR : ui_accent());
    u32 tw = ui_text_w(label, UI_SCALE);
    ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + (r.h - UI_CH) / 2, label, on ? C_BAR : C_TEXT, UI_SCALE);
}

/* text broken at spaces into lines that fit w pixels (at most `max` lines); returns the y below the last one */
static u32 wrap(u32 x, u32 y, const char *t, u32 w, u32 color, int max){
    u32 per = w / ui_text_w("M", 1);
    if(per < 8) per = 8;
    char line[120];
    if(per > sizeof line - 1) per = sizeof line - 1;
    while(*t && max-- > 0){
        u32 i = 0, last = 0;
        while(t[i] && i < per){ if(t[i] == ' ') last = i; i++; }
        u32 n = (!t[i] || !last) ? i : last;
        for(u32 k = 0; k < n; k++) line[k] = t[k];
        line[n] = 0;
        ui_text(x, y, line, color, 1);
        y += 20;
        t += n;
        while(*t == ' ') t++;
    }
    return y;
}

static const char *state_line(int st){
    return st == WS_NONE ? "No Wi-Fi card." : wifi_text();
}

static void draw(u32 sw, u32 sh, const wl_t *L, const wifi_net_t *nets, int n, int first, int hover, int hover_btn, int up_secs){
    wall_draw();
    ui_rrect(L->card.x + 6, L->card.y + 10, L->card.w, L->card.h, 20, C_SHADOW);
    ui_rrect(L->card.x, L->card.y, L->card.w, L->card.h, 20, C_WIN);
    int st = wifi_state();
    if(sh >= 500) ui_logo((int)L->x, (int)L->card.y + 18, 44);
    ui_text(L->x + (sh >= 500 ? 58 : 0), L->card.y + 24, "Set up Wi-Fi", C_TEXT, 3);

    /* what was found, and what runs it */
    char l1[160];
    ui_copy(l1, wifidrv_summary(), sizeof l1);
    for(u32 i = 0; l1[i]; i++) if(l1[i] == ',' && l1[i + 1] == ' ' && l1[i + 2] == 'b' && l1[i + 3] == 'u' && l1[i + 4] == 't' && l1[i + 5] == ' '){   /* "..., but <what is missing>": that is said below, in full */
        l1[i] = 0; ui_cat(l1, ": needs a file"); break;
    }
    ui_text(L->chip.x, L->chip.y, l1, wifi_drv && wifidrv_state() >= WD_READY ? C_MUTED : C_WARN, 1);
    char l2[120] = "Driver: ";
    ui_cat(l2, wifi_drv ? wifi_drv->name : "none");
    ui_text(L->chip.x, L->chip.y + 20, l2, C_DIM, 1);
    if(msg[0] && st != WS_UP && st != WS_JOINING) ui_text(L->x, L->card.y + 122, msg, C_WARN, 1);
    else ui_text(L->x, L->card.y + 122, state_line(st), st == WS_UP ? C_GOOD : C_TEXT, 1);

    const wifi_net_t *picked = find_sel(nets, n);
    if(st == WS_UP){
        /* joined: say what was kept, then carry on */
        char l[100] = "Connected to ";
        ui_cat(l, wifi_ssid());
        ui_text(L->x, L->list.y + 8, l, C_GOOD, UI_SCALE);
        const char *kept = wifi_remembered() > 0 ? "It is remembered, and joined again by itself when the computer starts."
                                                 : "There is no disk to keep it on: it has to be entered again after a restart.";
        ui_text(L->x, L->list.y + 52, kept, wifi_remembered() > 0 ? C_MUTED : C_WARN, 1);
        char c[48] = "Continuing in ";
        char d[12]; ui_num((u32)up_secs, d); ui_cat(c, d); ui_cat(c, " ...");
        ui_text(L->x, L->list.y + 80, c, C_DIM, 1);
    } else if(st == WS_NONE || st == WS_OFF){
        const char *miss = st == WS_OFF ? wifi_missing() : 0;
        if(miss){                                               /* the chip is here, but the file it runs on is not */
            ui_text(L->x, L->list.y + 8, "The card needs a firmware file.", C_WARN, UI_SCALE);
            char why[160], how[200];
            ui_copy(why, miss, sizeof why);
            if(why[0] >= 'a' && why[0] <= 'z') why[0] = (char)(why[0] - 32);      /* it is the end of a sentence elsewhere ("driver ready, but ...") */
            u32 y = wrap(L->x, L->list.y + 52, why, L->w, C_MUTED, 3);
            ui_copy(how, "Put that file on the ", sizeof how);
            ui_cat(how, wifi_store_name()[0] ? wifi_store_name() : "SD card");
            ui_cat(how, ", then press Check again. On a PC, tools/dell/get-wifi-firmware.sh gets it.");
            y = wrap(L->x, y + 6, how, L->w, C_DIM, 3);
            wrap(L->x, y + 6, "With a network cable plugged in, Settings > Network can download it.", L->w, C_DIM, 2);
        } else {
            ui_text(L->x, L->list.y + 8, st == WS_NONE ? "There is no Wi-Fi card to set up." : "The Wi-Fi radio is off.", C_WARN, UI_SCALE);
            ui_text(L->x, L->list.y + 52, "Wi-Fi can also be switched on later in Settings > Network.", C_DIM, 1);
        }
    } else {
        if(!n) ui_text(L->x, L->list.y + 8, st == WS_SCANNING ? "Looking for networks..." : "No networks heard yet.", C_MUTED, UI_SCALE);
        for(int i = 0; i < L->rows && first + i < n; i++){
            const wifi_net_t *a = &nets[first + i];
            rect_t r = row_rect(L, i);
            int chosen = ui_streq(sel, a->ssid), hot = hover == i;
            ui_rrect(r.x, r.y, r.w, r.h, 12, chosen ? C_CARD_HI : (hot ? C_HOVER : C_CARD));
            if(chosen){ ui_rrect(r.x, r.y, 4, r.h, 0, ui_accent()); ui_rrect(r.x + r.w - 4, r.y, 4, r.h, 0, ui_accent()); }
            int bars = a->rssi >= -55 ? 4 : a->rssi >= -65 ? 3 : a->rssi >= -75 ? 2 : 1;
            for(int k = 0; k < 4; k++){ u32 bh = 5 + (u32)k * 5; ui_fill((rect_t){ r.x + 16 + (u32)k * 7, r.y + 34 - bh, 5, bh }, k < bars ? C_TEXT : C_SEP); }
            const char *tag = a->sec == WIFI_SEC_OTHER ? "Not supported" : a->saved ? "Saved" : a->sec == WIFI_SEC_OPEN ? "Open" : "Password";
            u32 tw = ui_text_w(tag, 1);
            char nm[40]; u32 room = (r.w - 60 - tw - 30) / 8;
            if(room > sizeof nm - 1) room = sizeof nm - 1;
            ui_copy(nm, a->ssid, room + 1);
            if(ui_len(a->ssid) > room && room > 2){ nm[room - 1] = '.'; nm[room - 2] = '.'; }
            ui_text(r.x + 52, r.y + 14, nm, a->sec == WIFI_SEC_OTHER ? C_DIM : C_TEXT, 1);
            ui_text(r.x + r.w - 16 - tw, r.y + 14, tag, a->sec == WIFI_SEC_OTHER ? C_DIM : C_MUTED, 1);
        }
        if(n > L->rows){
            char more[40]; char d[12]; ui_num((u32)n, d);
            ui_copy(more, "Up/Down for more: ", sizeof more); ui_cat(more, d); ui_cat(more, " networks");
            ui_text(L->x + L->w - ui_text_w(more, 1), L->card.y + 122, more, C_DIM, 1);
        }
        if(L->pwbox.w){
            ui_text(L->pwbox.x, L->pwbox.y - 20, "Password", C_MUTED, 1);
            ui_rrect(L->pwbox.x, L->pwbox.y, L->pwbox.w, L->pwbox.h, 10, C_CARD_HI);
            ui_rrect(L->pwbox.x, L->pwbox.y, L->pwbox.w, 2, 0, typing ? ui_accent() : C_SEP);
            char shown[PW_MAX + 2];
            for(int k = 0; k < pass_len; k++) shown[k] = show_pass ? pass[k] : '*';
            shown[pass_len] = 0;
            u32 room = (L->pwbox.w - 28) / UI_CW;
            const char *vis = pass_len > (int)room ? shown + (pass_len - (int)room) : shown;
            ui_text(L->pwbox.x + 14, L->pwbox.y + (L->pwbox.h - UI_CH) / 2, vis, C_TEXT, UI_SCALE);
            if(typing && (timer_ticks() / 50) % 2 == 0){
                u32 cx = L->pwbox.x + 14 + (u32)ui_len(vis) * UI_CW;
                ui_fill((rect_t){ cx, L->pwbox.y + 8, 3, UI_CH + 4 }, ui_accent());
            }
            button(L->show, show_pass ? "Hide" : "Show", 0, hover_btn == 3);
        }
    }

    if(st != WS_UP) button(L->skip, "Not now", 0, hover_btn == 1);
    int can = st == WS_UP || (st == WS_OFF) || (picked && picked->sec != WIFI_SEC_OTHER && st != WS_JOINING && st != WS_NONE);
    const char *cl = st == WS_UP ? "Continue" : st == WS_OFF ? (wifi_missing() ? "Check again" : "Turn on") : st == WS_JOINING ? "Joining..." : "Connect";
    if(can) button(L->conn, cl, 1, hover_btn == 2);
    else { ui_rrect(L->conn.x, L->conn.y, L->conn.w, L->conn.h, 12, C_CARD); u32 tw = ui_text_w(cl, UI_SCALE); ui_text(L->conn.x + (L->conn.w > tw ? (L->conn.w - tw) / 2 : 0), L->conn.y + (L->conn.h - UI_CH) / 2, cl, C_DIM, UI_SCALE); }
    if(st != WS_UP){
        const char *hint = "Not now: Wi-Fi stays off until you switch it on in Settings.";
        u32 room = L->conn.x > L->skip.x + L->skip.w + 32 ? L->conn.x - (L->skip.x + L->skip.w) - 32 : 0;
        if(ui_text_w(hint, 1) > room) hint = "Not now: Wi-Fi stays off.";
        if(ui_text_w(hint, 1) <= room) ui_text(L->skip.x + L->skip.w + 16, L->skip.y + 15, hint, C_DIM, 1);
    }
    (void)sw;
}

/* join the network picked (the password typed, or the saved one) */
static void do_connect(const wifi_net_t *picked){
    msg[0] = 0;
    if(!picked) return;
    int r = wifi_connect(picked->ssid, pass_len ? pass : 0);
    if(r == -2){ ui_copy(msg, "Type the password of this network first.", sizeof msg); typing = 1; }
    else if(r == -3) ui_copy(msg, "A Wi-Fi password has 8 to 63 characters.", sizeof msg);
    else if(r != 0) ui_copy(msg, wifi_text(), sizeof msg);
}

int gui_wifi_setup(void){
    if(!fb_ready()) return 0;
    u32 sw = fb_width(), sh = fb_height();
    wall_init(sw, sh);
    osk_init(sw, sh);
    mouse_init();
    sel[0] = 0; pass[0] = 0; pass_len = 0; show_pass = 0; typing = 0; msg[0] = 0;

    static wifi_net_t nets[WIFI_MAX_NETS];
    int n = 0, first = 0, hover = -1, hover_btn = 0;
    int mx = (int)sw / 2, my = (int)sh / 2, held = 0, redraw = 1;
    u64 last_scan = 0, up_at = 0, last_draw = 0;
    int result = -1, want_start = 0, prev_st = wifi_state();
    if(wifi_state() == WS_READY){ wifi_scan(); last_scan = timer_ticks(); }

    while(result < 0){
        u64 now = timer_ticks();
        wifi_tick();                                           /* frames in, the join, and a radio that waits for its switch */
        int st = wifi_state();
        if(prev_st == WS_JOINING && st == WS_READY){ ui_copy(msg, wifi_text(), sizeof msg); redraw = 1; }   /* why it did not work: kept until the next try */
        prev_st = st;
        n = wifi_nets(nets, WIFI_MAX_NETS);
        if(st == WS_READY && now - last_scan >= 800){ wifi_scan(); last_scan = now; }
        const wifi_net_t *picked = find_sel(nets, n);
        if(sel[0] && !picked && st != WS_JOINING && st != WS_UP && n){ /* it went out of range */ }
        int need_pw = (st == WS_READY || st == WS_SCANNING) && needs_pass(picked);
        wl_t L; layout(sw, sh, need_pw, &L);
        if(first > 0 && first + L.rows > n) first = n > L.rows ? n - L.rows : 0;

        mouse_event_t ev;
        if(mouse_poll(&ev)){
            redraw = 1;
            if(ev.abs){ mx = (int)((long)ev.ax * (long)(sw - 1) / 32767); my = (int)((long)ev.ay * (long)(sh - 1) / 32767); }
            else {
                mx = mx + ev.dx < 0 ? 0 : (mx + ev.dx >= (int)sw ? (int)sw - 1 : mx + ev.dx);
                my = my + ev.dy < 0 ? 0 : (my + ev.dy >= (int)sh ? (int)sh - 1 : my + ev.dy);
            }
            if(ev.pressed & 1){
                if(!osk_press(mx, my)){
                    if(st != WS_UP && ui_contains(L.skip, mx, my)) result = 0;
                    else if(ui_contains(L.conn, mx, my)){
                        if(st == WS_UP) result = 1;
                        else if(st == WS_OFF){ want_start = 1; ui_copy(msg, wifi_missing() ? "Looking for the firmware file..." : "Starting the Wi-Fi card (loading its firmware), a few seconds...", sizeof msg); redraw = 1; }
                        else if(picked && st != WS_JOINING) do_connect(picked);
                    }
                    else if(L.show.w && ui_contains(L.show, mx, my)) show_pass = !show_pass;
                    else if(L.pwbox.w && ui_contains(L.pwbox, mx, my)){
                        typing = 1;
#ifdef PHONE
                        osk_show(1);
#endif
                    }
                    else if(st == WS_READY || st == WS_SCANNING){
                        for(int i = 0; i < L.rows && first + i < n; i++)
                            if(ui_contains(row_rect(&L, i), mx, my)){
                                const wifi_net_t *a = &nets[first + i];
                                if(!ui_streq(sel, a->ssid)){ ui_copy(sel, a->ssid, sizeof sel); pass[0] = 0; pass_len = 0; msg[0] = 0; }
                                if(a->sec == WIFI_SEC_OTHER) ui_copy(msg, "This OS cannot join WEP, WPA1, WPA3 or company (enterprise) networks.", sizeof msg);
                                typing = needs_pass(a);
#ifdef PHONE
                                osk_show(typing);                   /* a finger needs keys for the password */
#endif
                            }
                    }
                }
            }
            held = ev.btns;
        }
        osk_update(mx, my, 0);
        osk_tick(timer_ticks());
        if(!(held & 1)) osk_release();

        hover = -1; hover_btn = 0;
        if(ui_contains(L.skip, mx, my)) hover_btn = 1;
        else if(ui_contains(L.conn, mx, my)) hover_btn = 2;
        else if(L.show.w && ui_contains(L.show, mx, my)) hover_btn = 3;
        for(int i = 0; i < L.rows && first + i < n; i++) if(ui_contains(row_rect(&L, i), mx, my)) hover = i;

        while(keyboard_has_input()){
            int c = keyboard_getchar();
            redraw = 1;
            if(st == WS_UP){ if(c == '\n' || c == 27 || c == ' ') result = 1; continue; }
            if(c == 27){
                if(typing && pass_len){ pass[0] = 0; pass_len = 0; }
                else result = 0;                               /* Esc: not now */
            }
            else if(c == KEY_UP || c == KEY_DOWN){
                if(st == WS_JOINING || !n) continue;
                int at = -1;
                for(int i = 0; i < n; i++) if(ui_streq(nets[i].ssid, sel)) at = i;
                at = c == KEY_UP ? (at <= 0 ? 0 : at - 1) : (at < 0 ? 0 : (at < n - 1 ? at + 1 : at));
                if(!ui_streq(sel, nets[at].ssid)){ ui_copy(sel, nets[at].ssid, sizeof sel); pass[0] = 0; pass_len = 0; msg[0] = 0; }
                if(nets[at].sec == WIFI_SEC_OTHER) ui_copy(msg, "This OS cannot join WEP, WPA1, WPA3 or company (enterprise) networks.", sizeof msg);
                typing = needs_pass(&nets[at]);
                if(at < first) first = at;
                if(at >= first + L.rows) first = at - L.rows + 1;
            }
            else if(c == '\n'){
                if(st == WS_OFF){ want_start = 1; ui_copy(msg, wifi_missing() ? "Looking for the firmware file..." : "Starting the Wi-Fi card (loading its firmware), a few seconds...", sizeof msg); redraw = 1; }
                else if(!picked && n && st != WS_JOINING){ ui_copy(sel, nets[0].ssid, sizeof sel); typing = needs_pass(&nets[0]); }
                else if(picked && st != WS_JOINING) do_connect(picked);
            }
            else if(c == '\b'){ if(typing && pass_len) pass[--pass_len] = 0; }
            else if(c >= 32 && c <= 126 && picked && needs_pass(picked) && st != WS_JOINING){
                typing = 1;
                if(pass_len < PW_MAX){ pass[pass_len++] = (char)c; pass[pass_len] = 0; }
            }
        }

        /* joined: show what was kept for a moment, then go on */
        if(st == WS_UP){
            if(!up_at){ up_at = now; pass[0] = 0; pass_len = 0; redraw = 1; }
            if(now - up_at >= 400) result = 1;                 /* four seconds */
        } else up_at = 0;
        if(result >= 0) break;

        if(wifi_state() != st || now - last_draw >= 20) redraw = 1;
        if(redraw){
            int secs = up_at ? (int)((400 - (now - up_at) + 99) / 100) : 0;
            draw(sw, sh, &L, nets, n, first, hover, hover_btn, secs);
            osk_draw();
            ui_cursor(mx, my);
            fb_swap();
            redraw = 0; last_draw = now;
        }
        if(want_start){                                         /* the frame saying so is on the screen: now the slow part, inside the boot guard */
            want_start = 0;
            int r = bg_run(BG_WIFI, wifi_start);
            if(r == BG_SKIPPED) ui_copy(msg, "Wi-Fi was left out because it stopped an earlier start. In the shell: hw retry", sizeof msg);
            else if(r == BG_FAILED) ui_copy(msg, "The Wi-Fi card stopped while starting, so it is left out.", sizeof msg);
            else if(r != 0) ui_copy(msg, wifi_text(), sizeof msg);
            else msg[0] = 0;
            last_scan = 0; redraw = 1;
        }
        timer_sleep(10);
    }
    osk_show(0);
    if(result == 0) wifi_setup_skip();                         /* "not now": the radio goes off and stays off */
    mouse_disable();
    return result > 0;
}
