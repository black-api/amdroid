/* amd.c — AMD, the Am-Droid debug bridge (see amdroid/amd.h).
 *
 * Wire format, both ways:  [type u8][length u32 big-endian][payload]   (payload at most 64 KB)
 *
 *   host -> device                          device -> host
 *   H  "AMD1" + public key (65) + name      C  nonce (32)
 *   S  signature over the nonce (64)        W  (waiting: the screen is asking the user)
 *                                           A  [1 allowed | 0 refused] + text
 *   then requests:
 *   X  shell command line                   O  text / output       B  binary data (PNG, file)
 *   P  screenshot (PNG)                     E  [0 ok | 1 failed] + text      (ends every request)
 *   T  "x y"    D  "x1 y1 x2 y2 ms"
 *   K  key name Y  text to type
 *   I  info     G  path (pull)    F "size path" then f chunks then e (push)    Q  quit
 *
 * The host proves itself with an ECDSA P-256 signature (context "amd-auth") over a fresh nonce. A key
 * that is not in AMDKEYS.DB makes the screen ask first; "Always allow" writes it there. */
#include "gui_internal.h"
#include "amdroid/amd.h"
#include "amdroid/net.h"
#include "amdroid/ident.h"
#include "amdroid/rand.h"
#include "amdroid/sha256.h"
#include "amdroid/fat32.h"
#include "amdroid/fb.h"
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/font.h"
#include "amdroid/mouse.h"
#include "amdroid/keyboard.h"
#include "amdroid/console.h"
#include "amdroid/screenshot.h"
#include "amdroid/devinfo.h"
#include "amdroid/version.h"
#include "amdroid/timer.h"
#include "amdroid/heap.h"
#include <string.h>

#define MAX_KEYS   16
#define RXMAX      (65536 + 8)
#define CHUNK      16384
#define FILE_MAX   (8u * 1024 * 1024)
#define POP_TICKS  6000                      /* the popup gives up after a minute */

enum { S_OFF, S_LISTEN, S_HELLO, S_CHAL, S_WAIT, S_READY };

static int st = S_OFF, lsock = -1, csock = -1, gui_on = 0;
static int cfg_loaded = 0, enabled = 0;
static u8  trusted[MAX_KEYS][65]; static int ntrusted = 0;
static u8  rx[RXMAX]; static u32 rxn = 0;
static u64 began = 0;
static u8  peer_pub[65], nonce[32];
static char peer_name[40];
static u32 peer_ip = 0;
static char *push_buf = 0; static u32 push_n = 0, push_cap = 0; static char push_path[64];

/* ---- settings and the allowed keys ---- */
static void keys_save(void){
    if(!fat32_ready()) return;
    fat32_write_path("AMDKEYS.DB", trusted, (u32)ntrusted * 65);
}
static void load_cfg(void){
    cfg_loaded = 1; enabled = 0; ntrusted = 0;
    if(!fat32_ready()) return;
    char b[16]; u32 n = 0;
    if(fat32_read_path("AMD.CFG", b, sizeof b, &n) == 0 && n >= 2 && b[0] == 'o' && b[1] == 'n') enabled = 1;
    static u8 kb[MAX_KEYS * 65]; u32 kn = 0;
    if(fat32_read_path("AMDKEYS.DB", kb, sizeof kb, &kn) == 0){
        ntrusted = (int)(kn / 65);
        if(ntrusted > MAX_KEYS) ntrusted = MAX_KEYS;
        memcpy(trusted, kb, (size_t)ntrusted * 65);
    }
}
static int is_trusted(const u8 pub[65]){
    for(int i = 0; i < ntrusted; i++) if(!memcmp(trusted[i], pub, 65)) return 1;
    return 0;
}
int amd_enabled(void){ if(!cfg_loaded) load_cfg(); return enabled; }
int amd_keys(void){ if(!cfg_loaded) load_cfg(); return ntrusted; }
void amd_revoke_all(void){ if(!cfg_loaded) load_cfg(); ntrusted = 0; keys_save(); }

/* ---- frames ---- */
#define FS(type, lit) fsend(type, lit, (u32)sizeof(lit) - 1)
static int fsend(u8 type, const void *p, u32 n){
    if(csock < 0) return -1;
    u8 h[5] = { type, (u8)(n >> 24), (u8)(n >> 16), (u8)(n >> 8), (u8)n };
    if(tcp_send(csock, h, 5) != 0) return -1;
    if(n && tcp_send(csock, p, n) != 0) return -1;
    return 0;
}
static int fdata(u8 type, const void *p, u32 n){          /* any size, in pieces */
    const u8 *b = p;
    while(n){
        u32 k = n < CHUNK ? n : CHUNK;
        if(fsend(type, b, k) != 0) return -1;
        b += k; n -= k;
    }
    return 0;
}
static void fend(int fail, const char *msg){
    u8 m[96]; u32 k = 0;
    m[k++] = (u8)(fail ? 1 : 0);
    while(msg && *msg && k < sizeof m - 1) m[k++] = (u8)*msg++;
    fsend('E', m, k);
}

static void drop(void){
    if(csock >= 0){ tcp_close(csock); csock = -1; }
    if(push_buf){ kfree(push_buf); push_buf = 0; }
    push_n = push_cap = 0;
    rxn = 0;
    st = lsock >= 0 ? S_LISTEN : S_OFF;
}
static void shutdown_all(void){
    drop();
    if(lsock >= 0){ tcp_close(lsock); lsock = -1; }
    st = S_OFF;
}
void amd_set_enabled(int on){
    if(!cfg_loaded) load_cfg();
    enabled = on ? 1 : 0;
    if(fat32_ready()) fat32_write_path("AMD.CFG", on ? "on\n" : "off\n", on ? 3 : 4);
    if(!on) shutdown_all();
}
const char *amd_state(void){
    if(!amd_enabled()) return "off";
    switch(st){
        case S_OFF:    return "starting";
        case S_LISTEN: return "waiting for a computer";
        case S_HELLO: case S_CHAL: return "a computer is connecting";
        case S_WAIT:   return "asking you";
        default:       return "connected";
    }
}

/* ---- the popup ---- */
static int pop = 0, pop_always = 0;
static u64 pop_at = 0;
static u32 *snap = 0;
static char pop_fp[2][16];

static void hex2(char *o, u8 v){ static const char h[] = "0123456789ABCDEF"; o[0] = h[v >> 4]; o[1] = h[v & 15]; }
static void pop_show(void){
    u8 d[32]; sha256(peer_pub, 65, d);
    for(int r = 0; r < 2; r++){
        char *o = pop_fp[r];
        for(int i = 0; i < 4; i++){ hex2(o, d[r * 4 + i]); o += 2; if(i < 3) *o++ = ':'; }
        *o = 0;
    }
    /* freeze what is on screen: blurred when Glass is on, only dimmed when it is off */
    u32 w = fb_width(), h = fb_height();
    const u32 *now = fb_backbuffer();
    if(snap){ kfree(snap); snap = 0; }
    if(now && w && h){
        int save = heap_owner; heap_owner = 0;
        snap = kmalloc(w * h * 4);
        heap_owner = save;
        if(snap){
            memcpy(snap, now, (size_t)w * h * 4);
            if(ui_prefs.glass) glass_blur_picture(snap, 6);
            for(u32 i = 0; i < w * h; i++) snap[i] = (snap[i] >> 1) & 0x7F7F7F;
        }
    }
    pop = 1; pop_always = 0; pop_at = timer_ticks();
    gui_damage_all();
}
static void pop_hide(void){
    pop = 0;
    if(snap){ kfree(snap); snap = 0; }
    gui_damage_all();
}
static void pop_answer(int allow){
    pop_hide();
    if(!allow){ FS('A', "\0Refused on the device"); drop(); return; }
    if(pop_always && !is_trusted(peer_pub)){
        if(ntrusted == MAX_KEYS){ memmove(trusted[0], trusted[1], (size_t)(MAX_KEYS - 1) * 65); ntrusted--; }
        memcpy(trusted[ntrusted++], peer_pub, 65);
        keys_save();
    }
    FS('A', "\1Allowed");
    st = S_READY;
}
int amd_ui_active(void){ return pop; }

typedef struct { rect_t card, row, cancel, allow; } pop_geo_t;
static pop_geo_t geo(void){
    u32 sw = fb_width(), sh = fb_height();
    u32 w = sw - 32 < 460 ? sw - 32 : 460, h = 436;
    pop_geo_t g;
    g.card = (rect_t){ (sw - w) / 2, (sh - h) / 2, w, h };
    g.row = (rect_t){ g.card.x + 20, g.card.y + h - 150, w - 40, 44 };
    u32 bw = (w - 60) / 2;
    g.cancel = (rect_t){ g.card.x + 20, g.card.y + h - 84, bw, 56 };
    g.allow = (rect_t){ g.card.x + 40 + bw, g.card.y + h - 84, bw, 56 };
    return g;
}
void amd_ui_draw(void){
    if(!pop) return;
    u32 sw = fb_width(), sh = fb_height();
    if(snap) fb_blit(snap);
    mui_begin((rect_t){ 0, 0, sw, sh });
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    pop_geo_t g = geo();
    if(!ui_glass_panel(g.card.x, g.card.y, g.card.w, g.card.h, 28)) ui_rrect(g.card.x, g.card.y, g.card.w, g.card.h, 28, c->surface);
    u32 y = g.card.y + 22;
    mui_text(g.card, y, "Allow debugging?", c->text, m->t_title, MUI_CENTER);
    y += FONT_H * m->t_title + 10;
    mui_text(g.card, y, "This computer wants to control this device", c->text_dim, m->t_label, MUI_CENTER);
    y += FONT_H * m->t_label + 16;
    char who[80]; u32 k = 0;
    for(const char *s = peer_name[0] ? peer_name : "unknown"; *s && k < 40; s++) who[k++] = *s;
    if(peer_ip){
        const char *p = " (";
        while(*p) who[k++] = *p++;
        u32 ip = peer_ip; u32 oct[4] = { ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255 };
        for(int i = 0; i < 4; i++){
            char t[4]; int n = 0; u32 v = oct[i];
            if(v >= 100) t[n++] = (char)('0' + v / 100);
            if(v >= 10) t[n++] = (char)('0' + v / 10 % 10);
            t[n++] = (char)('0' + v % 10);
            for(int j = 0; j < n; j++) who[k++] = t[j];
            if(i < 3) who[k++] = '.';
        }
        who[k++] = ')';
    }
    who[k] = 0;
    mui_text(g.card, y, who, c->text, m->t_body, MUI_CENTER);
    y += FONT_H * m->t_body + 18;
    mui_text(g.card, y, "Key fingerprint", c->text_dim, m->t_label, MUI_CENTER);
    y += FONT_H * m->t_label + 6;
    mui_text(g.card, y, pop_fp[0], c->accent, m->t_body, MUI_CENTER);
    y += FONT_H * m->t_body + 4;
    mui_text(g.card, y, pop_fp[1], c->accent, m->t_body, MUI_CENTER);
    mui_text_fit(g.row.x, g.row.y + (g.row.h - FONT_H * m->t_body) / 2, g.row.w - 80, "Always allow", c->text, m->t_body);
    mui_switch((rect_t){ g.row.x + g.row.w - 68, g.row.y + 6, 64, 32 }, pop_always);
    mui_button(g.cancel, "Cancel", MUI_TONAL, 0);
    mui_button(g.allow, "Allow", MUI_FILLED, 0);
}
void amd_ui_click(int x, int y){
    if(!pop) return;
    pop_geo_t g = geo();
    if(ui_contains(g.allow, x, y)) pop_answer(1);
    else if(ui_contains(g.cancel, x, y)) pop_answer(0);
    else if(ui_contains(g.row, x, y)){ pop_always = !pop_always; gui_damage_all(); }
}
void amd_ui_key(int c){
    if(!pop) return;
    if(c == '\n' || c == '\r') pop_answer(1);
    else if(c == 27) pop_answer(0);
    else if(c == ' '){ pop_always = !pop_always; gui_damage_all(); }
}

/* ---- touches and keys we make up ---- */
typedef struct { u64 at; int x, y, down; } ev_t;
static ev_t evq[128]; static int evn = 0;
static int ev_add(u64 at, int x, int y, int down){
    if(evn >= 128) return -1;
    evq[evn++] = (ev_t){ at, x, y, down };
    return 0;
}
static void ev_pump(void){
    u64 now = timer_ticks();
    int keep = 0;
    for(int i = 0; i < evn; i++){
        if(evq[i].at > now){ evq[keep++] = evq[i]; continue; }
        u32 w = fb_width(), h = fb_height();
        int ax = w > 1 ? (int)((long)evq[i].x * 32767 / (long)(w - 1)) : 0;
        int ay = h > 1 ? (int)((long)evq[i].y * 32767 / (long)(h - 1)) : 0;
        mouse_abs_inject(ax, ay, evq[i].down ? 1 : 0);
    }
    evn = keep;
}

static u32 num(const char **p){
    while(**p == ' ') (*p)++;
    u32 v = 0;
    for(; **p >= '0' && **p <= '9'; (*p)++) v = v * 10 + (u32)(**p - '0');
    return v;
}
static int req_tap(const char *a){
    int x = (int)num(&a), y = (int)num(&a);
    if(x >= (int)fb_width() || y >= (int)fb_height()) return -1;
    u64 t = timer_ticks();
    if(ev_add(t, x, y, 1) || ev_add(t + 7, x, y, 0)) return -1;
    return 0;
}
static int req_swipe(const char *a){
    int x1 = (int)num(&a), y1 = (int)num(&a), x2 = (int)num(&a), y2 = (int)num(&a);
    u32 ms = num(&a); if(ms < 60) ms = 300; if(ms > 5000) ms = 5000;
    int steps = (int)(ms / 25); if(steps < 4) steps = 4; if(steps > 100) steps = 100;
    u64 t = timer_ticks();
    for(int i = 0; i <= steps; i++){
        int x = x1 + (x2 - x1) * i / steps, y = y1 + (y2 - y1) * i / steps;
        if(ev_add(t + (u64)i * (ms / 10) / (u64)steps, x, y, 1)) return -1;
    }
    return ev_add(t + ms / 10 + 3, x2, y2, 0);
}
static int key_code(const char *n){
    static const struct { const char *n; int c; } names[] = {
        { "enter", '\n' }, { "esc", 27 }, { "escape", 27 }, { "backspace", 8 }, { "tab", 9 }, { "space", ' ' },
        { "up", KEY_UP }, { "down", KEY_DOWN }, { "left", KEY_LEFT }, { "right", KEY_RIGHT },
        { "home", KEY_HOME }, { "end", KEY_END }, { "del", KEY_DEL }, { "delete", KEY_DEL },
        { "pgup", KEY_PGUP }, { "pgdn", KEY_PGDN }, { "screenshot", KEY_SCREENSHOT }, { "record", KEY_RECORD },
    };
    for(u32 i = 0; i < sizeof names / sizeof names[0]; i++) if(!strcmp(names[i].n, n)) return names[i].c;
    if(n[0] && !n[1]) return (unsigned char)n[0];
    return -1;
}

/* ---- the shell, behind the bridge ---- */
static char *cap_buf; static u32 cap_n, cap_max;
static void cap_sink(char c){ if(cap_n < cap_max) cap_buf[cap_n++] = c; }
static int first_word_is(const char *s, const char *w){
    while(*s == ' ') s++;
    u32 n = (u32)strlen(w);
    return !strncmp(s, w, n) && (s[n] == 0 || s[n] == ' ');
}
static void req_shell(char *line){
    if(first_word_is(line, "gui") || first_word_is(line, "listen")){ fend(1, "that command does not work through the bridge"); return; }
    cap_max = 256 * 1024;
    cap_buf = kmalloc(cap_max);
    if(!cap_buf){ fend(1, "out of memory"); return; }
    cap_n = 0;
    console_capture(cap_sink);
    shell_exec(line);
    console_capture(0);
    int r = fdata('O', cap_buf, cap_n);
    kfree(cap_buf); cap_buf = 0;
    if(r == 0) fend(0, "");
}

static void req_info(void){
    char t[200]; u32 k = 0;
    const char *parts[] = { "Am-Droid ", AMDROID_VERSION, "\ndevice ", dev_id(), "\nnumber ", 0, "\nscreen ", 0, "\n" };
    char num9[16]; ident_number_text(num9);
    char scr[24]; u32 w = fb_width(), h = fb_height(), q = 0;
    { char a[12]; int n = 0; u32 v = w; do { a[n++] = (char)('0' + v % 10); v /= 10; } while(v); while(n) scr[q++] = a[--n]; }
    scr[q++] = 'x';
    { char a[12]; int n = 0; u32 v = h; do { a[n++] = (char)('0' + v % 10); v /= 10; } while(v); while(n) scr[q++] = a[--n]; }
    scr[q] = 0;
    parts[5] = num9; parts[7] = scr;
    for(u32 i = 0; i < sizeof parts / sizeof parts[0]; i++)
        for(const char *s = parts[i]; s && *s && k < sizeof t - 1; s++) t[k++] = *s;
    fdata('O', t, k);
    fend(0, "");
}

static void req_pull(const char *path){
    u8 *b = kmalloc(FILE_MAX);
    if(!b){ fend(1, "out of memory"); return; }
    u32 n = 0;
    if(!fat32_ready() || fat32_read_path(path, b, FILE_MAX, &n) != 0){ kfree(b); fend(1, "no such file"); return; }
    int r = fdata('B', b, n);
    kfree(b);
    if(r == 0) fend(0, "");
}

static void request(u8 type, const u8 *p, u32 n){
    char line[256];
    u32 k = n < sizeof line - 1 ? n : (u32)sizeof line - 1;
    memcpy(line, p, k); line[k] = 0;
    switch(type){
        case 'X': req_shell(line); break;
        case 'P': {
            u32 size = 0; u8 *png = shot_png(&size);
            if(!png){ fend(1, "could not take a picture"); break; }
            int r = fdata('B', png, size);
            kfree(png);
            if(r == 0) fend(0, "");
            break;
        }
        case 'T': if(req_tap(line) == 0) fend(0, ""); else fend(1, "outside the screen, or busy"); break;
        case 'D': if(req_swipe(line) == 0) fend(0, ""); else fend(1, "busy"); break;
        case 'K': { int c = key_code(line); if(c < 0) fend(1, "unknown key"); else { keyboard_inject(c); fend(0, ""); } break; }
        case 'Y': for(u32 i = 0; i < k; i++) keyboard_inject((unsigned char)line[i] == '\r' ? '\n' : (unsigned char)line[i]); fend(0, ""); break;
        case 'I': req_info(); break;
        case 'G': req_pull(line); break;
        case 'F': {                                        /* "size path" */
            const char *a = line; u32 size = num(&a);
            while(*a == ' ') a++;
            if(!size || size > FILE_MAX || !*a || strlen(a) >= sizeof push_path){ fend(1, "bad size or path"); break; }
            if(push_buf) kfree(push_buf);
            push_buf = kmalloc(size);
            if(!push_buf){ fend(1, "out of memory"); break; }
            push_cap = size; push_n = 0; strcpy(push_path, a);
            fend(0, "");
            break;
        }
        case 'f':
            if(!push_buf || push_n + n > push_cap){ fend(1, "unexpected data"); break; }
            memcpy(push_buf + push_n, p, n); push_n += n;
            break;                                         /* no reply per chunk */
        case 'e': {
            int ok = push_buf && push_n == push_cap && fat32_ready() && fat32_write_path(push_path, push_buf, push_n) == 0;
            if(push_buf){ kfree(push_buf); push_buf = 0; }
            if(ok) fend(0, ""); else fend(1, "could not write the file");
            break;
        }
        case 'Q': drop(); break;
        default: fend(1, "unknown request");
    }
}

/* ---- one frame from the host ---- */
static void frame(u8 type, const u8 *p, u32 n){
    switch(st){
    case S_HELLO:
        if(type != 'H' || n < 69 || memcmp(p, "AMD1", 4)){ drop(); return; }
        memcpy(peer_pub, p + 4, 65);
        u32 k = 0;
        for(u32 i = 69; i < n && k < sizeof peer_name - 1; i++) if(p[i] >= 32 && p[i] < 127) peer_name[k++] = (char)p[i];
        peer_name[k] = 0;
        rand_fill(nonce, 32);
        if(fsend('C', nonce, 32) != 0){ drop(); return; }
        st = S_CHAL; began = timer_ticks();
        return;
    case S_CHAL:
        if(type != 'S' || n != 64 || ident_verify(peer_pub, "amd-auth", nonce, 32, p) != 0){
            FS('A', "\0Bad signature"); drop(); return;
        }
        if(is_trusted(peer_pub)){ FS('A', "\1Allowed"); st = S_READY; return; }
        if(!gui_on){ FS('A', "\0Allow this computer on the device's screen first"); drop(); return; }
        fsend('W', "", 0);
        st = S_WAIT;
        pop_show();
        return;
    case S_WAIT: return;                                   /* it waits for the answer */
    case S_READY: request(type, p, n); return;
    default: return;
    }
}

void amd_tick(int gui){
    gui_on = gui;
    ev_pump();
    if(!cfg_loaded) load_cfg();
    if(pop && timer_ticks() - pop_at > POP_TICKS){ pop_hide(); FS('A', "\0Nobody answered"); drop(); }
    if(!enabled || !net_up()){ if(st != S_OFF || lsock >= 0) shutdown_all(); return; }
    if(lsock < 0){ lsock = tcp_listen(AMD_PORT); if(lsock >= 0) st = S_LISTEN; return; }
    if(st == S_LISTEN){
        int c = tcp_accept(lsock, 0);
        if(c >= 0){ csock = c; peer_ip = tcp_peer_ip(c); st = S_HELLO; rxn = 0; began = timer_ticks(); }
        return;
    }
    if(csock < 0){ st = S_LISTEN; return; }
    if(tcp_closed(csock)){ if(pop) pop_hide(); drop(); return; }
    if((st == S_HELLO || st == S_CHAL) && timer_ticks() - began > 1500){ drop(); return; }
    int got = tcp_recv(csock, rx + rxn, RXMAX - rxn, 0);
    if(got > 0) rxn += (u32)got;
    while(rxn >= 5 && csock >= 0){
        u32 len = ((u32)rx[1] << 24) | ((u32)rx[2] << 16) | ((u32)rx[3] << 8) | rx[4];
        if(len > 65536){ drop(); return; }
        if(rxn < 5 + len) break;
        u8 type = rx[0];
        static u8 body[65536 + 1];
        memcpy(body, rx + 5, len);
        rxn -= 5 + len;
        memmove(rx, rx + 5 + len, rxn);
        frame(type, body, len);
    }
}
