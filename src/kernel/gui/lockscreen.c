/* lockscreen.c — lock methods and the first-boot setup of the touch (phone) shell.
 *
 * Lock methods: Swipe (no security), PIN, Pattern and Password. Nothing is hardcoded: the secret
 * is chosen by the person during the first-boot setup, kept only as a salted PBKDF2-SHA256 hash in
 * LOCK.CFG, and compared in constant time. After 5 wrong tries the screen refuses input for 30 s.
 * With no disk the choice lasts until reboot (like the other settings) and setup runs again.
 *
 * Setup: Welcome > Display & sound > Accent colour > Network > Lock method > set + confirm > Done.
 * phone.c calls lk_input() for every frame while the lock or the setup is up, and lk_draw()
 * to paint it; this file draws its own full-screen pages and takes no part in the desktop build.
 */
#ifdef PHONE
#include "amdroid/logo.h"
#include "amdroid/ui.h"
#include "amdroid/fat32.h"
#include "amdroid/sha256.h"
#include "amdroid/tpm.h"
#include "amdroid/net.h"
#include "amdroid/timer.h"
#include "gui_internal.h"
#include <string.h>

#define LK_MAGIC   0x4B4C0001u
#define LK_FILE    "LOCK.CFG"
#define LK_ITERS   4000
#define MAXSEC     24
#define MAX_FAILS  5
#define LOCKOUT_S  30

enum { M_SWIPE, M_PIN, M_PATTERN, M_PASSWORD };
enum { S_WELCOME, S_DISPLAY, S_LOOK, S_NETWORK, S_METHOD, S_SET, S_CONFIRM, S_DONE };

typedef struct { u32 magic, method, iters, pad; u8 salt[16]; u8 hash[32]; } lockcfg_t;

static lockcfg_t cfg;
static int have_cfg = 0, setup_on = 0, auth_on = 0;
static u32 W = 600, H = 800;
static int step = S_WELCOME, new_method = M_SWIPE;
static char buf[MAXSEC + 1], first[MAXSEC + 1];
static int blen = 0, shift = 0;
static int pat[9], pn = 0, fx = 0, fy = 0;
static int was_down = 0, changing = 0;     /* changing: Settings > Lock > Change lock */
static int fails = 0;
static u64 lock_until = 0;
static const char *msg = "";

/* ---- storage ---- */
static void derive(const char *sec, const u8 salt[16], u8 out[32]){
    pbkdf2_sha256(sec, (u32)strlen(sec), salt, 16, LK_ITERS, out, 32);
}
static void fill_salt(u8 salt[16]){
    u8 seed[64]; u32 n = 0; u16 got = 0;
    if(tpm_present() && tpm_get_random(seed, 32, &got) == 0) n = got;      /* the TPM's RNG when there is one */
    u32 lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    u64 t = timer_ticks();
    memcpy(seed + n, &lo, 4); n += 4;
    memcpy(seed + n, &hi, 4); n += 4;
    memcpy(seed + n, &t, 8);  n += 8;
    u8 h[32]; sha256(seed, n, h); memcpy(salt, h, 16);
}
static void save(void){ if(fat32_ready()) fat32_write_path(LK_FILE, &cfg, sizeof cfg); }
static void load(void){
    lockcfg_t c; u32 sz = 0;
    have_cfg = 0;
    if(fat32_ready() && fat32_read_path(LK_FILE, &c, sizeof c, &sz) == 0 && sz == sizeof c &&
       c.magic == LK_MAGIC && c.method <= M_PASSWORD){ cfg = c; have_cfg = 1; }
    setup_on = !have_cfg;                      /* first boot, or the file was reset: run the setup */
}
static void make_secret(int method, char *out){
    out[0] = (char)('0' + method);
    if(method == M_PATTERN){ for(int i = 0; i < pn; i++) out[1 + i] = (char)('1' + pat[i]); out[1 + pn] = 0; }
    else { memcpy(out + 1, buf, (u32)blen); out[1 + blen] = 0; }
}
static int verify(const char *sec){
    u8 h[32]; derive(sec, cfg.salt, h);
    u8 d = 0; for(int i = 0; i < 32; i++) d |= (u8)(h[i] ^ cfg.hash[i]);   /* constant time */
    return d == 0;
}

int lk_setup_active(void){ return setup_on; }
int lk_auth_active(void){ return auth_on; }
int lk_method(void){ return have_cfg ? (int)cfg.method : M_SWIPE; }
const char *lk_method_hint(void){
    switch(lk_method()){
        case M_PIN: return "Swipe up and enter your PIN";
        case M_PATTERN: return "Swipe up and draw your pattern";
        case M_PASSWORD: return "Swipe up and type your password";
        default: return "Swipe up to unlock";
    }
}
void lk_init(u32 w, u32 h){
    W = w; H = h; load();
#ifdef BYPASS
    /* amdroid-bypass.iso: no setup and no lock at all (for testing); nothing is read or saved */
    setup_on = 0; auth_on = 0; have_cfg = 1; memset(&cfg, 0, sizeof cfg); cfg.method = M_SWIPE;
#endif
}
void lk_reset(void){                           /* the text shell's `lockreset`: forget the lock, run setup again */
    if(fat32_ready()) fat32_delete_path(LK_FILE);
    memset(&cfg, 0, sizeof cfg); have_cfg = 0; setup_on = 1; auth_on = 0; step = S_WELCOME; fails = 0;
}

static void clear_entry(void){ blen = 0; buf[0] = 0; pn = 0; shift = 0; }
void lk_cover(void){ auth_on = 0; changing = 0; clear_entry(); msg = ""; }
const char *lk_method_name(void){
    switch(lk_method()){ case M_PIN: return "PIN"; case M_PATTERN: return "Pattern"; case M_PASSWORD: return "Password"; default: return "Swipe (none)"; }
}
/* Settings > Lock > Change lock: prove the current lock first (unless it is Swipe), then pick a new one. */
void lk_start_change(void){
    clear_entry(); msg = ""; fails = 0; changing = 1;
    if(lk_method() == M_SWIPE){ setup_on = 1; step = S_METHOD; }
    else auth_on = 1;
}
void lk_begin_auth(void){ auth_on = 1; clear_entry(); msg = ""; }

/* ---- small drawing and hit helpers ---- */
static int in(int x, int y, int rx, int ry, int rw, int rh){ return x >= rx && x < rx + rw && y >= ry && y < ry + rh; }
static void btn(int x, int y, int w, int h, const char *t, u32 bg, u32 fg){
    ui_rrect((u32)x, (u32)y, (u32)w, (u32)h, 14, bg);
    u32 tw = ui_text_w(t, 2);
    ui_text((u32)x + ((u32)w > tw ? ((u32)w - tw) / 2 : 0), (u32)(y + (h - 32) / 2), t, fg, 2);
}
static void centered(const char *t, int y, u32 col, u32 scale){
    u32 tw = ui_text_w(t, scale);
    ui_text(W > tw ? (W - tw) / 2 : 0, (u32)y, t, col, scale);
}
static void bg(void){ ui_fill((rect_t){ 0, 0, W, H }, 0x11181D); }
static void dots_row(int n, int total, int y){
    int gap = 34, x0 = (int)W / 2 - (total * gap) / 2 + gap / 2;
    for(int i = 0; i < total; i++)
        ui_rrect((u32)(x0 + i * gap - 9), (u32)y, 18, 18, 9, i < n ? ui_accent() : 0x34424B);
}

/* ---- credential entry: PIN pad, pattern grid, password keyboard ---- */
static const char *krow[4] = { "1234567890", "qwertyuiop", "asdfghjkl@", "zxcvbnm!.-" };
#define PIN_KW 150
#define PIN_KH 84
#define PIN_X0 63
/* phone keyboards sit at the bottom of the screen: anchor to the bottom edge, above the gesture pill */
static int pin_y0(void){ return (int)H - 4 * (PIN_KH + 12) - 40; }
static int kb_y0(void){ return (int)H - 5 * 78 - 40; }
static int pat_cx(int i){ return (int)W / 2 + (i % 3 - 1) * 140; }
static int pat_cy(int i){ return 430 + (i / 3 - 1) * 140; }

static void cred_draw(int method){
    if(method == M_PIN){
        dots_row(blen, 8, 220);
        for(int i = 0; i < 12; i++){
            int c = i % 3, r = i / 3, kx = PIN_X0 + c * (PIN_KW + 12), ky = pin_y0() + r * (PIN_KH + 12);
            char t[3] = { 0, 0, 0 };
            if(i < 9) t[0] = (char)('1' + i); else if(i == 10) t[0] = '0';
            else if(i == 9) { t[0] = '<'; } else { t[0] = 'O'; t[1] = 'K'; }
            int ok = (i == 11);
            btn(kx, ky, PIN_KW, PIN_KH, t, ok ? (blen >= 4 ? ui_accent() : 0x253139) : 0x222B31, ok && blen >= 4 ? 0x0B1014 : C_TEXT);
        }
    } else if(method == M_PATTERN){
        for(int i = 1; i < pn; i++) ui_line(pat_cx(pat[i - 1]), pat_cy(pat[i - 1]), pat_cx(pat[i]), pat_cy(pat[i]), 6, ui_accent());
        if(pn > 0 && was_down) ui_line(pat_cx(pat[pn - 1]), pat_cy(pat[pn - 1]), fx, fy, 4, 0x4A8BA8);
        for(int i = 0; i < 9; i++){
            int used = 0; for(int k = 0; k < pn; k++) if(pat[k] == i) used = 1;
            ui_rrect((u32)(pat_cx(i) - 26), (u32)(pat_cy(i) - 26), 52, 52, 26, used ? 0x253139 : 0x1B242A);
            ui_rrect((u32)(pat_cx(i) - 12), (u32)(pat_cy(i) - 12), 24, 24, 12, used ? ui_accent() : 0x5B6B75);
        }
    } else {
        ui_rrect(24, (u32)(kb_y0() - 110), W - 48, 64, 14, 0x1B242A);
        for(int i = 0; i < blen && i < 22; i++) ui_rrect((u32)(44 + i * 24), (u32)(kb_y0() - 110 + 24), 16, 16, 8, C_TEXT);
        int kw = (int)W / 10;
        for(int r = 0; r < 4; r++)
            for(int c = 0; c < 10; c++){
                char t[2] = { krow[r][c], 0 };
                if(shift && t[0] >= 'a' && t[0] <= 'z') t[0] = (char)(t[0] - 32);
                ui_rrect((u32)(c * kw + 3), (u32)(kb_y0() + r * 78), (u32)(kw - 6), 70, 10, 0x222B31);
                u32 tw = ui_text_w(t, 2);
                ui_text((u32)(c * kw) + ((u32)kw - tw) / 2, (u32)(kb_y0() + r * 78 + 19), t, C_TEXT, 2);
            }
        int y = kb_y0() + 4 * 78;
        ui_rrect(3, (u32)y, (u32)(2 * kw - 6), 70, 10, shift ? ui_accent() : 0x2C373F);
        ui_text(3 + 12, (u32)y + 19, "Aa", shift ? 0x0B1014 : C_TEXT, 2);
        ui_rrect((u32)(2 * kw + 3), (u32)y, (u32)(4 * kw - 6), 70, 10, 0x222B31);
        ui_text((u32)(2 * kw + 3 + 4 * kw / 2 - 28), (u32)y + 19, "space", C_MUTED, 2);
        ui_rrect((u32)(6 * kw + 3), (u32)y, (u32)(2 * kw - 6), 70, 10, 0x2C373F);
        ui_text((u32)(6 * kw + 3 + kw - 8), (u32)y + 19, "<", C_TEXT, 2);
        ui_rrect((u32)(8 * kw + 3), (u32)y, (u32)(2 * kw - 6), 70, 10, blen >= 4 ? ui_accent() : 0x253139);
        ui_text((u32)(8 * kw + 3 + kw - 16), (u32)y + 19, "OK", blen >= 4 ? 0x0B1014 : C_TEXT, 2);
    }
}

/* Returns 1 when a full secret is ready (secret text in `sec`). `edge` = a fresh press, `rel` = a release. */
static int cred_input(int method, int x, int y, int down, int edge, int rel, char *sec){
    (void)down;
    if(method == M_PIN && edge){
        for(int i = 0; i < 12; i++){
            int c = i % 3, r = i / 3, kx = PIN_X0 + c * (PIN_KW + 12), ky = pin_y0() + r * (PIN_KH + 12);
            if(!in(x, y, kx, ky, PIN_KW, PIN_KH)) continue;
            if(i < 9 || i == 10){ if(blen < 8){ buf[blen++] = i == 10 ? '0' : (char)('1' + i); buf[blen] = 0; } }
            else if(i == 9){ if(blen) buf[--blen] = 0; }
            else if(blen >= 4){ make_secret(M_PIN, sec); return 1; }
            else msg = "PIN needs at least 4 digits";
            gui_damage_all(); break;
        }
    } else if(method == M_PATTERN){
        if(was_down || edge){
            fx = x; fy = y;
            for(int i = 0; i < 9; i++){
                int dx = x - pat_cx(i), dy = y - pat_cy(i);
                if(dx * dx + dy * dy > 52 * 52) continue;
                int used = 0; for(int k = 0; k < pn; k++) if(pat[k] == i) used = 1;
                if(!used && pn < 9) pat[pn++] = i;
            }
            gui_damage_all();
        }
        if(rel){
            if(pn >= 4){ make_secret(M_PATTERN, sec); return 1; }
            if(pn > 0) msg = "Connect at least 4 dots";
            pn = 0; gui_damage_all();
        }
    } else if(method == M_PASSWORD && edge){
        int kw = (int)W / 10;
        for(int r = 0; r < 4; r++)
            for(int c = 0; c < 10; c++)
                if(in(x, y, c * kw, kb_y0() + r * 78, kw, 78) && blen < MAXSEC){
                    char ch = krow[r][c];
                    if(shift && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
                    buf[blen++] = ch; buf[blen] = 0; shift = 0; gui_damage_all();
                }
        int ky = kb_y0() + 4 * 78;
        if(in(x, y, 0, ky, 2 * kw, 78)){ shift = !shift; gui_damage_all(); }
        else if(in(x, y, 2 * kw, ky, 4 * kw, 78)){ if(blen < MAXSEC){ buf[blen++] = ' '; buf[blen] = 0; gui_damage_all(); } }
        else if(in(x, y, 6 * kw, ky, 2 * kw, 78)){ if(blen) buf[--blen] = 0; gui_damage_all(); }
        else if(in(x, y, 8 * kw, ky, 2 * kw, 78)){
            if(blen >= 4){ make_secret(M_PASSWORD, sec); return 1; }
            msg = "Password needs at least 4 characters"; gui_damage_all();
        }
    }
    return 0;
}

static const char *method_title(int m, int confirm){
    if(m == M_PIN) return confirm ? "Confirm your PIN" : "Set a PIN";
    if(m == M_PATTERN) return confirm ? "Draw it again" : "Draw a pattern";
    return confirm ? "Confirm your password" : "Create a password";
}

/* ---- the setup pages ---- */
static void slider_draw(const char *label, int y, int v, int lo, int hi){
    ui_text(40, (u32)y, label, C_MUTED, 1);
    ui_rrect(40, (u32)y + 36, W - 80, 10, 5, 0x34424B);
    u32 kx = 40 + (u32)((v - lo) * (int)(W - 80) / (hi - lo));
    ui_rrect(40, (u32)y + 36, kx - 40, 10, 5, ui_accent());
    ui_rrect(kx - 16, (u32)y + 24, 32, 32, 16, C_TEXT);
    char n[8]; ui_num((u32)v, n); ui_text(W - 40 - ui_text_w(n, 1), (u32)y, n, C_TEXT, 1);
}
static int slider_val(int x, int lo, int hi){
    int v = lo + (x - 40) * (hi - lo) / ((int)W - 80);
    return v < lo ? lo : v > hi ? hi : v;
}

static void setup_draw(void){
    bg();
    if(step > S_WELCOME && step != S_DONE){ ui_text(24, 52, "< Back", C_MUTED, 2); }
    if(!changing) dots_row(step + 1, S_DONE + 1, 24);          /* setup progress (not when changing the lock) */
    switch(step){
    case S_WELCOME:
        ui_logo((int)W / 2 - 70, 80, 140);
        centered("Welcome to Am-Droid", 250, C_TEXT, 2);
        centered("Let's set up your phone.", 310, C_MUTED, 1);
        centered("It takes a minute: display, colour, network and a lock.", 340, C_DIM, 1);
        btn(24, (int)H - 120, (int)W - 48, 64, "Get started", ui_accent(), 0x0B1014);
        break;
    case S_DISPLAY:
        centered("Display & sound", 120, C_TEXT, 2);
        slider_draw("Brightness", 250, ui_prefs.brightness, 20, 100);
        slider_draw("Volume", 380, ui_prefs.volume, 0, 100);
        btn(24, (int)H - 120, (int)W - 48, 64, "Continue", ui_accent(), 0x0B1014);
        break;
    case S_LOOK:
        centered("Pick a colour", 120, C_TEXT, 2);
        for(int i = 0; i < UI_NACCENT; i++){
            int x = 40 + i * ((int)W - 80) / UI_NACCENT, w = ((int)W - 80) / UI_NACCENT - 12;
            if(i == ui_accent_index()) ui_rrect((u32)x - 4, 256, (u32)w + 8, 128, 20, C_TEXT);
            ui_rrect((u32)x, 260, (u32)w, 120, 16, ui_accent_color_of(i));
            u32 tw = ui_text_w(ui_accent_name(i), 1);
            ui_text((u32)x + ((u32)w > tw ? ((u32)w - tw) / 2 : 0), 400, ui_accent_name(i), C_MUTED, 1);
        }
        btn(24, (int)H - 120, (int)W - 48, 64, "Continue", ui_accent(), 0x0B1014);
        break;
    case S_NETWORK:
        centered("Network", 120, C_TEXT, 2);
        centered(net_up() ? "Ethernet: connected" : "Ethernet: not connected", 260, net_up() ? C_GOOD : C_WARN, 2);
        centered("Wi-Fi setup is not available yet.", 330, C_DIM, 1);
        btn(24, (int)H - 120, (int)W - 48, 64, "Continue", ui_accent(), 0x0B1014);
        break;
    case S_METHOD: {
        centered("Choose a lock", 120, C_TEXT, 2);
        static const char *names[4] = { "Swipe (no security)", "PIN", "Pattern", "Password" };
        for(int i = 0; i < 4; i++) btn(24, 220 + i * 96, (int)W - 48, 80, names[i], 0x222B31, C_TEXT);
        centered("You can change this later in Settings.", 640, C_DIM, 1);
        break; }
    case S_SET:
    case S_CONFIRM:
        centered(method_title(new_method, step == S_CONFIRM), 120, C_TEXT, 2);
        if(*msg) centered(msg, 170, C_WARN, 1);
        cred_draw(new_method);
        break;
    case S_DONE:
        centered("You're all set", 250, C_TEXT, 2);
        centered(new_method == M_SWIPE ? "No lock: swipe up to unlock." : "Your lock is saved on this device.", 310, C_MUTED, 1);
        if(!fat32_ready()) centered("No disk found: this lasts until you restart.", 340, C_WARN, 1);
        btn(24, (int)H - 120, (int)W - 48, 64, "Start", ui_accent(), 0x0B1014);
        break;
    }
}

/* returns 1 when the setup is finished */
static int setup_input(int x, int y, int down, int edge, int rel){
    char sec[MAXSEC + 3];
    int cont = edge && in(x, y, 24, (int)H - 120, (int)W - 48, 64);
    if(edge && changing && step == S_METHOD && in(x, y, 0, 36, 160, 56)){ changing = 0; setup_on = 0; clear_entry(); gui_damage_all(); return 1; }
    if(edge && step > S_WELCOME && step != S_DONE && in(x, y, 0, 36, 160, 56)){
        step = step == S_CONFIRM ? S_SET : step - 1; clear_entry(); msg = ""; gui_damage_all(); return 0;
    }
    switch(step){
    case S_WELCOME: case S_NETWORK: case S_LOOK:
        if(step == S_LOOK && edge)
            for(int i = 0; i < UI_NACCENT; i++){
                int sx = 40 + i * ((int)W - 80) / UI_NACCENT, sw = ((int)W - 80) / UI_NACCENT - 12;
                if(in(x, y, sx, 260, sw, 120)){ ui_set_accent(i); gui_damage_all(); }
            }
        if(cont){ step++; gui_damage_all(); }
        break;
    case S_DISPLAY:
        if(down && in(x, y, 0, 270, (int)W, 60)){ ui_prefs.brightness = slider_val(x, 20, 100); ui_prefs_live(); gui_damage_all(); }
        if(down && in(x, y, 0, 400, (int)W, 60)){ ui_prefs.volume = slider_val(x, 0, 100); ui_prefs_live(); gui_damage_all(); }
        if(cont){ step++; gui_damage_all(); }
        break;
    case S_METHOD:
        if(edge) for(int i = 0; i < 4; i++) if(in(x, y, 24, 220 + i * 96, (int)W - 48, 80)){
            new_method = i; clear_entry(); msg = "";
            if(i == M_SWIPE){
                memset(&cfg, 0, sizeof cfg); cfg.magic = LK_MAGIC; cfg.method = M_SWIPE; cfg.iters = LK_ITERS;
                have_cfg = 1; save(); step = S_DONE;
            } else step = S_SET;
            gui_damage_all();
        }
        break;
    case S_SET:
        if(cred_input(new_method, x, y, down, edge, rel, sec)){
            memcpy(first, sec, sizeof first > sizeof sec ? sizeof sec : sizeof first);
            first[MAXSEC] = 0; clear_entry(); msg = ""; step = S_CONFIRM; gui_damage_all();
        }
        break;
    case S_CONFIRM:
        if(cred_input(new_method, x, y, down, edge, rel, sec)){
            if(strcmp(sec, first) == 0){
                memset(&cfg, 0, sizeof cfg); cfg.magic = LK_MAGIC; cfg.method = (u32)new_method; cfg.iters = LK_ITERS;
                fill_salt(cfg.salt); derive(sec, cfg.salt, cfg.hash);
                have_cfg = 1; save();
                memset(first, 0, sizeof first); clear_entry(); msg = ""; step = S_DONE;
            } else { clear_entry(); msg = "They did not match: try again"; step = S_SET; }
            gui_damage_all();
        }
        break;
    case S_DONE:
        if(cont){ setup_on = 0; changing = 0; clear_entry(); gui_damage_all(); return 1; }
        break;
    }
    return 0;
}

/* ---- the credential page of the lock screen ---- */
static void auth_draw(void){
    bg();
    ui_text(24, 52, "Cancel", C_MUTED, 2);
    int m = lk_method();
    centered(m == M_PIN ? "Enter PIN" : m == M_PATTERN ? "Draw your pattern" : "Enter password", 120, C_TEXT, 2);
    u64 now = timer_ticks();
    if(now < lock_until){
        char t[40] = "Try again in "; char n[8]; ui_num((u32)((lock_until - now) / 100 + 1), n);
        strcat(t, n); strcat(t, " s");
        centered("Too many wrong tries", 170, C_WARN, 1);
        centered(t, 196, C_WARN, 2);
        return;
    }
    if(*msg) centered(msg, 170, C_WARN, 1);
    cred_draw(m);
}
static int auth_input(int x, int y, int down, int edge, int rel, u64 now){
    if(edge && in(x, y, 0, 36, 160, 56)){ lk_cover(); gui_damage_all(); return 0; }
    if(now < lock_until){ gui_damage_all(); return 0; }            /* locked out: redraw the countdown */
    char sec[MAXSEC + 3];
    if(!cred_input(lk_method(), x, y, down, edge, rel, sec)) return 0;
    if(verify(sec)){
        fails = 0; auth_on = 0; clear_entry(); msg = ""; memset(sec, 0, sizeof sec); gui_damage_all();
        if(changing){ setup_on = 1; step = S_METHOD; return 0; }          /* verified: now choose the new lock */
        return 1;
    }
    clear_entry();
    if(++fails >= MAX_FAILS){ fails = 0; lock_until = now + LOCKOUT_S * 100; msg = ""; }
    else msg = lk_method() == M_PIN ? "Wrong PIN" : lk_method() == M_PATTERN ? "Wrong pattern" : "Wrong password";
    gui_damage_all();
    return 0;
}

void lk_draw(void){ if(setup_on) setup_draw(); else if(auth_on) auth_draw(); }

int lk_input(int x, int y, int down, u64 now){
    int edge = down && !was_down, rel = !down && was_down, r = 0;
    if(setup_on) r = setup_input(x, y, down, edge, rel);
    else if(auth_on) r = auth_input(x, y, down, edge, rel, now);
    was_down = down;
    return r;
}
#endif
