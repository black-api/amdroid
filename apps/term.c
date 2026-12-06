/* Terminal: a shell in a window, for touch devices that never leave the GUI.
 *
 * This is a small, safe command line, not the blocking VT shell (shell.c uses the
 * VGA text console and cannot repaint a window). It implements the commands that
 * make sense in a window and never sleeps or blocks the GUI: help, echo, clear,
 * date, uptime, whoami, free, pwd, ls and cat. The on-screen keyboard types into
 * it like any other app.
 *
 * Everything else is handed to the text shell's own command runner with its output captured into this window, so the
 * hardware commands (dmesg, hw, wifi, ifconfig, dhcp, ping, dig, lspci ...) work here too. Commands that wait for a
 * long time (wifi scan, wifi connect) are done in steps so the desktop keeps moving. */
#include "amdroid/ui.h"
#include "amdroid/font.h"
#include "amdroid/timer.h"
#include "amdroid/rtc.h"
#include "amdroid/auth.h"
#include "amdroid/pmm.h"
#include "amdroid/fat32.h"
#include "amdroid/keyboard.h"
#include "amdroid/pkg.h"
#include "amdroid/console.h"
#include "amdroid/amd.h"
#include "amdroid/wifi.h"

#define NCOLS 100
#define ROWS  300

static char lines[ROWS][NCOLS + 1];
static int head = 0, count = 0;        /* ring of output lines */
static char input[128];
static int ilen = 0, cur = 0;
static char hist[16][128];
static int nhist = 0, hist_at = 0;
static int scroll_back = 0;
static int dirty = 1;

static u32 fw_cols(void){ return (u32)FONT_W ? (u32)FONT_W : 8u; }
static int wrap_cols = 80;             /* characters that fit the window (set when it is drawn): longer lines are continued on the next row */

static void push_line(const char *s, int n){
    for(;;){
        int k = n > wrap_cols ? wrap_cols : n;
        char *d = lines[(head + count) % ROWS];
        for(int i = 0; i < k; i++) d[i] = s[i];
        d[k] = 0;
        if(count < ROWS) count++;
        else head = (head + 1) % ROWS;
        dirty = 1;
        if(k >= n) break;
        s += k; n -= k;
    }
}

static void print(const char *s){
    for(;;){
        int n = 0;
        while(s[n] && s[n] != '\n' && n < NCOLS) n++;
        push_line(s, n);
        s += n;
        if(*s == '\n') s++;
        if(!*s) break;
    }
}

static void printn(u32 v){
    char b[16]; ui_num(v, b); print(b);
}

static void ls_cb(const char *name, int is_dir, u32 size){
    char b[NCOLS + 1];
    ui_copy(b, name, sizeof b);
    if(is_dir) ui_cat(b, "/");
    else { ui_cat(b, "  "); ui_cat(b, " "); char n[16]; ui_num(size, n); ui_cat(b, n); }
    print(b);
}


/* ---- the text shell's commands, output captured into this window ---- */
static char outl[NCOLS + 1];
static int outn;
static void sink(char c){
    if(c == '\r') return;
    if(c == '\b'){ if(outn) outn--; return; }
    if(c == '\n' || outn >= NCOLS){
        push_line(outl, outn); outn = 0;
        if(c == '\n') return;
    }
    if(c == '\t') c = ' ';
    if(c >= 32 && c < 127) outl[outn++] = c;
}
static void run_shell(const char *cmd){
    static char line[128];
    ui_copy(line, cmd, sizeof line);
    outn = 0;
    /* what the commands print is kept in the log ring (so `dmesg` shows it later) - except `dmesg` itself, whose own
     * output would otherwise be logged again and every run would show the previous one too */
    if((line[0] == 'd' && line[1] == 'm' && line[2] == 'e' && line[3] == 's' && line[4] == 'g') ||
       (line[0] == 'w' && line[1] == 'i' && line[2] == 'f' && line[3] == 'i' && line[4] == ' ' && line[5] == 'l' && line[6] == 'o' && line[7] == 'g')) console_capture(sink);   /* dmesg and wifi log only show the ring: not logged again */
    else console_capture_logged(sink);
    shell_exec(line);
    console_capture(0);
    if(outn){ push_line(outl, outn); outn = 0; }
}

static char pend_cmd[128];
static int pend_wait;                          /* ticks until pend_cmd runs (so the screen shows the command first) */
enum { P_NONE, P_SCAN, P_JOIN };
static int pend_kind;                          /* a Wi-Fi step in progress */

static int denied(const char *w){              /* commands that need the whole screen or the keyboard to themselves */
    static const char *const no[] = { "gui", "listen", "login", "passwd", "adduser", "screen", "dictate", "record",
                                      "userdemo", "memtest", "run", "fuss", "hussertest", 0 };
    for(int i = 0; no[i]; i++) if(ui_streq(w, no[i])) return 1;
    return 0;
}

/* "name" or name, then the rest of the line as the second word */
static int words2(char *s, char **v){
    int n = 0;
    while(*s == ' ') s++;
    if(!*s) return 0;
    if(*s == '"'){ v[n++] = ++s; while(*s && *s != '"') s++; if(*s) *s++ = 0; }
    else { v[n++] = s; while(*s && *s != ' ') s++; if(*s) *s++ = 0; }
    while(*s == ' ') s++;
    if(*s) v[n++] = s;
    return n;
}

/* wifi scan / wifi connect without waiting: the desktop's loop moves the join along, t_tick reports the end */
static int wifi_async(const char *arg){
    char a[121]; ui_copy(a, arg, sizeof a);
    char *p = a; while(*p == ' ') p++;
    char *sub = p; while(*p && *p != ' ') p++;
    if(*p){ *p++ = 0; while(*p == ' ') p++; }
    int st = wifi_state();
    if(ui_streq(sub, "scan")){
        if(st == WS_NONE){ print("No Wi-Fi card."); return 1; }
        if(st == WS_OFF){ print("The Wi-Fi radio is off: type  wifi up  first (a few seconds)."); return 1; }
        wifi_scan();
        print("looking for networks...");
        pend_kind = P_SCAN;
        return 1;
    }
    if(ui_streq(sub, "connect")){
        char *v[2]; int n = words2(p, v);
        if(n < 1){ print("usage: wifi connect NUMBER password   (the number from  wifi scan)"); print("   or: wifi connect \"network name\" password"); return 1; }
        if(st == WS_NONE){ print("No Wi-Fi card."); return 1; }
        if(st == WS_OFF){ print("The Wi-Fi radio is off: type  wifi up  first (a few seconds)."); return 1; }
        char name[33];
        wifi_resolve(v[0], name);                      /* a list number, or the start of the name, is enough */
        int r = wifi_connect(name, n > 1 ? v[1] : 0);
        if(r == -2){ print("That network needs a password:  wifi connect NUMBER password"); return 1; }
        if(r != 0){ print(wifi_text()); return 1; }
        print(wifi_text());
        pend_kind = P_JOIN;
        return 1;
    }
    return 0;
}

static void run(const char *cmd){
    if(nhist == 16){ for(int i = 1; i < 16; i++) ui_copy(hist[i - 1], hist[i], 128); nhist = 15; }   /* the oldest falls out; the order stays right */
    if(!(nhist > 0 && ui_streq(hist[nhist - 1], cmd))){ ui_copy(hist[nhist], cmd, 128); nhist++; }   /* the same command twice in a row is kept once */
    hist_at = nhist;
    scroll_back = 0;
    char line[NCOLS + 1];
    ui_copy(line, cmd, sizeof line);
    {
        char full[NCOLS + 1];
        ui_copy(full, "am-droid$ ", sizeof full);
        ui_cat(full, line);
        print(full);
    }

    char word[32], arg[121];
    int i = 0;
    while(line[i] == ' ') i++;
    int k = 0;
    while(line[i] && line[i] != ' ' && k < 31) word[k++] = line[i++];
    word[k] = 0;
    while(line[i] == ' ') i++;
    k = 0;
    while(line[i] && k < 120) arg[k++] = line[i++];
    arg[k] = 0;

    if(!word[0]) return;
    if(ui_streq(word, "help")){
        if(ui_streq(arg, "all")){ ui_copy(pend_cmd, "help", sizeof pend_cmd); pend_wait = 2; }
        else {
            print("help  echo  clear  date  uptime  whoami  free  pwd  ls  cat  pkg");
            print("hardware: dmesg [text]  hw  hw perf  wifi  ifconfig  dhcp  ping  dig  lspci  uname  reboot  shutdown");
            print("wifi: wifi up | scan | list | connect NUMBER [password] | disconnect | forget \"name\" | saved | off | log");
            print("keys: Left/Right/Home/End move, Delete/Backspace erase, Up/Down recall, Ctrl+A/E start/end, Ctrl+U/K/W erase before/after/word");
            print("help all  lists every command of the text shell. PgUp / PgDn scroll.");
        }
    } else if(ui_streq(word, "echo")){
        print(arg);
    } else if(ui_streq(word, "clear")){
        head = count = 0;
    } else if(ui_streq(word, "date")){
        rtc_time_t t; rtc_read(&t);
        char b[64];
        ui_num(t.year, b); ui_cat(b, "-"); char m[8]; ui_num(t.month, m); ui_cat(b, m);
        ui_cat(b, "-"); ui_num(t.day, m); ui_cat(b, m); ui_cat(b, " ");
        ui_num(t.hour, m); ui_cat(b, m); ui_cat(b, ":"); ui_num(t.min, m); ui_cat(b, m);
        print(b);
    } else if(ui_streq(word, "uptime")){
        u64 ticks = timer_ticks();
        print("up "); printn((u32)(ticks / 360000)); print("h ");
        printn((u32)(ticks / 6000) % 60); print("m");
    } else if(ui_streq(word, "whoami")){
        print(auth_name()[0] ? auth_name() : "nobody");
    } else if(ui_streq(word, "free")){
        print("pages total "); printn((u32)pmm_total_pages());
        print(" free "); printn((u32)pmm_free_pages());
    } else if(ui_streq(word, "pwd")){
        print("/");
    } else if(ui_streq(word, "ls")){
        fat32_list_root(ls_cb);
    } else if(ui_streq(word, "cat")){
        print("cat: use Files to open a document");
    } else if(ui_streq(word, "pkg")){
        char sub[16], p1[48];
        int si = 0, pi = 0;
        int ai = 0;
        while(arg[ai] == ' ') ai++;
        while(arg[ai] && arg[ai] != ' ' && si < 15) sub[si++] = arg[ai++];
        sub[si] = 0;
        while(arg[ai] == ' ') ai++;
        while(arg[ai] && pi < 47) p1[pi++] = arg[ai++];
        p1[pi] = 0;

        if(!sub[0] || ui_streq(sub, "help")){
            print("usage: pkg <list|available|info|install|remove>");
            print("  pkg list               - list installed packages");
            print("  pkg available          - list .adp files on disk");
            print("  pkg info <ID>          - inspect package metadata");
            print("  pkg install <FILE.ADP> - install from disk root");
            print("  pkg remove <ID>        - delete installed app");
        } else if(ui_streq(sub, "list")){
            static pkg_meta_t list[PKG_MAX_APPS];
            int n = pkg_list(list, PKG_MAX_APPS);
            if(n == 0) print("no packages installed");
            for(int j = 0; j < n; j++){
                char row[NCOLS];
                ui_copy(row, list[j].id, sizeof row);
                ui_cat(row, "  v"); ui_cat(row, list[j].version);
                ui_cat(row, "  "); ui_cat(row, list[j].name);
                print(row);
            }
        } else if(ui_streq(sub, "available")){
            char names[PKG_MAX_APPS][16];
            int n = pkg_available(names, PKG_MAX_APPS);
            if(n == 0) print("no .adp files on disk root");
            for(int j = 0; j < n; j++) print(names[j]);
        } else if(ui_streq(sub, "info")){
            if(!p1[0]){ print("usage: pkg info <ID>"); }
            else {
                for(int j = 0; p1[j]; j++) if(p1[j] >= 'a' && p1[j] <= 'z') p1[j] = (char)(p1[j] - 32);
                static pkg_meta_t list[PKG_MAX_APPS];
                int n = pkg_list(list, PKG_MAX_APPS);
                int found = -1;
                for(int j = 0; j < n; j++) if(ui_streq(list[j].id, p1)){ found = j; break; }
                if(found < 0){ print("not installed"); }
                else {
                    char r[NCOLS];
                    ui_copy(r, "Name: ", sizeof r); ui_cat(r, list[found].name); print(r);
                    ui_copy(r, "Version: ", sizeof r); ui_cat(r, list[found].version);
                    ui_cat(r, "  By: "); ui_cat(r, list[found].author); print(r);
                    ui_copy(r, "Perms: ", sizeof r); ui_cat(r, list[found].perms[0] ? list[found].perms : "none"); print(r);
                    ui_copy(r, "Entry: ", sizeof r); ui_cat(r, list[found].entry); print(r);
                }
            }
        } else if(ui_streq(sub, "install")){
            if(!p1[0]){ print("usage: pkg install <FILE.ADP>"); }
            else {
                for(int j = 0; p1[j]; j++) if(p1[j] >= 'a' && p1[j] <= 'z') p1[j] = (char)(p1[j] - 32);
                pkg_meta_t out; char err[104] = "";
                print("installing...");
                if(pkg_install_file(p1, &out, err, sizeof err) != 0){
                    char e[NCOLS]; ui_copy(e, "failed: ", sizeof e); ui_cat(e, err[0] ? err : "error"); print(e);
                } else {
                    char m[NCOLS]; ui_copy(m, "installed ", sizeof m); ui_cat(m, out.id); ui_cat(m, " successfully"); print(m);
                }
            }
        } else if(ui_streq(sub, "remove")){
            if(!p1[0]){ print("usage: pkg remove <ID>"); }
            else {
                for(int j = 0; p1[j]; j++) if(p1[j] >= 'a' && p1[j] <= 'z') p1[j] = (char)(p1[j] - 32);
                if(!pkg_installed(p1)){ print("not installed"); }
                else if(pkg_remove(p1) != 0){ print("could not remove"); }
                else { char m[NCOLS]; ui_copy(m, "removed ", sizeof m); ui_cat(m, p1); print(m); }
            }
        } else {
            print("pkg: unknown subcommand (try 'pkg help')");
        }
    } else if(ui_streq(word, "wifi") && wifi_async(arg)){
        /* started; the rest happens in t_tick */
    } else if(denied(word)){
        char msg[NCOLS + 1];
        ui_copy(msg, word, sizeof msg);
        ui_cat(msg, ": needs the whole screen: use the text shell (Ctrl+Alt+2)");
        print(msg);
    } else {
        ui_copy(pend_cmd, line, sizeof pend_cmd);       /* the shell's own command runner, a moment later */
        pend_wait = 3;
    }
    dirty = 1;
}

static void t_open(void){
    head = count = ilen = cur = 0;
    pend_wait = pend_kind = 0; outn = 0;
    nhist = hist_at = scroll_back = 0;
    input[0] = 0;
    print("am-droid terminal. Type help and press Enter (OK).");
}

static void t_close(void){ ui_keyboard_show(0); }

static void t_draw(rect_t b, int focused){
    (void)focused;
    ui_fill(b, 0x0B1014);
    u32 fw = (u32)FONT_W, fh = (u32)FONT_H;
    { int w = (int)((b.w - 6) / fw_cols()); wrap_cols = w < 30 ? 30 : w > NCOLS ? NCOLS : w; }
    int rows = (int)(b.h / fh);
    if(rows < 1) rows = 1;
    int vis = count - scroll_back;
    if(vis < 0) vis = 0;
    int start = vis > rows - 1 ? vis - (rows - 1) : 0;
    u32 y = b.y;
    for(int r = 0; r < rows - 1 && start + r < count; r++){
        char *ln = lines[(head + start + r) % ROWS];
        int is_prompt = (ln[0] == 'a' && ln[1] == 'm' && ln[2] == '-' && ln[3] == 'd' &&
                         ln[4] == 'r' && ln[5] == 'o' && ln[6] == 'i' && ln[7] == 'd' &&
                         ln[8] == '$' && ln[9] == ' ');
        ui_text(b.x + 2, y, ln, is_prompt ? C_GOOD : C_TEXT, 1);
        y += fh;
    }
    /* the prompt and the line being typed, with a caret where the next letter will go (not always at the end: Left/Right/Home move it) */
    char prompt[10 + sizeof input + 1];
    ui_copy(prompt, "am-droid$ ", sizeof prompt);
    ui_cat(prompt, input);
    ui_text(b.x + 2, y, prompt, C_GOOD, 1);
    char before[10 + sizeof input + 1];                    /* the prompt and the typed text up to the caret: its width is where the caret sits */
    ui_copy(before, "am-droid$ ", sizeof before);
    { char t[sizeof input]; int k = cur < (int)sizeof t - 1 ? cur : (int)sizeof t - 1; for(int i = 0; i < k; i++) t[i] = input[i]; t[k] = 0; ui_cat(before, t); }
    u32 cw = ui_text_w(before, 1);
    u32 bar = cur >= ilen ? (u32)(fw > 2 ? fw / 2 : 2) : 2;   /* a block after the text, a thin bar between letters */
    ui_fill((rect_t){ b.x + 2 + cw, y, bar, fh - 2 }, C_TEXT);
}

/* remove input[from .. to) and put the caret where the gap was */
static void erase(int from, int to){
    if(from < 0) from = 0;
    if(to > ilen) to = ilen;
    if(from >= to) return;
    for(int i = to; i <= ilen; i++) input[i - (to - from)] = input[i];       /* includes the end mark */
    ilen -= to - from;
    cur = from;
    dirty = 1;
}

static int t_key(int c){
    if(c == 27) return 0;                         /* Esc closes the window */
    if(c == '\n' || c == '\r'){
        input[ilen] = 0;
        if(ilen) run(input);
        ilen = cur = 0; input[0] = 0;
        dirty = 1;
        return 1;
    }
    if(c == '\b' || c == 127 || c == 8){ erase(cur - 1, cur); return 1; }      /* Backspace: the letter before the caret */
    if(c == KEY_DEL){ erase(cur, cur + 1); return 1; }                          /* Delete: the letter under it */
    if(c == KEY_LEFT){ if(cur > 0) cur--; dirty = 1; return 1; }
    if(c == KEY_RIGHT){ if(cur < ilen) cur++; dirty = 1; return 1; }
    if(c == KEY_PGUP){ scroll_back += 10; if(scroll_back > count) scroll_back = count; dirty = 1; return 1; }
    if(c == KEY_PGDN){ scroll_back -= 10; if(scroll_back < 0) scroll_back = 0; dirty = 1; return 1; }
    if(c == KEY_HOME || c == 1){ cur = 0; dirty = 1; return 1; }                /* Home, or Ctrl+A */
    if(c == KEY_END || c == 5){ cur = ilen; dirty = 1; return 1; }              /* End, or Ctrl+E */
    if(c == 11){ erase(cur, ilen); return 1; }                                  /* Ctrl+K: everything from the caret on */
    if(c == 21){ erase(0, cur); return 1; }                                     /* Ctrl+U: everything before the caret */
    if(c == 23){                                                                /* Ctrl+W: the word before the caret */
        int j = cur;
        while(j > 0 && input[j - 1] == ' ') j--;
        while(j > 0 && input[j - 1] != ' ') j--;
        erase(j, cur);
        return 1;
    }
    if(c == KEY_UP){
        if(nhist && hist_at > 0){ hist_at--; ui_copy(input, hist[hist_at], sizeof input); ilen = cur = (int)ui_len(input); }
        dirty = 1; return 1;
    }
    if(c == KEY_DOWN){
        if(hist_at < nhist - 1){ hist_at++; ui_copy(input, hist[hist_at], sizeof input); ilen = cur = (int)ui_len(input); }
        else { hist_at = nhist; ilen = cur = 0; input[0] = 0; }
        dirty = 1; return 1;
    }
    if(c >= 32 && c < 127 && ilen < 120){
        for(int i = ilen; i > cur; i--) input[i] = input[i - 1];
        input[cur++] = (char)c;
        ilen++; input[ilen] = 0;
        dirty = 1;
        return 1;
    }
    return 1;
}

static void t_click(rect_t b, int x, int y){
    (void)b; (void)x; (void)y;
    ui_keyboard_show(1);
}

static void t_scroll(rect_t b, int x, int y, int dz){
    (void)b; (void)x; (void)y;
    scroll_back += dz > 0 ? 2 : -2;
    if(scroll_back < 0) scroll_back = 0;
    if(scroll_back > count) scroll_back = count;
    dirty = 1;
}

/* A finger: the text follows it, line by line. */
static void t_scroll_px(rect_t b, int x, int y, int dy){
    (void)b; (void)x; (void)y;
    static int acc = 0;
    acc += dy;
    int n = acc / 16;
    acc -= n * 16;
    if(!n) return;
    scroll_back -= n;
    if(scroll_back < 0) scroll_back = 0;
    if(scroll_back > count) scroll_back = count;
    dirty = 1;
}

static void t_tick(void){
    if(pend_wait && --pend_wait == 0){ run_shell(pend_cmd); pend_cmd[0] = 0; }
    if(pend_kind == P_SCAN && !wifi_scanning()){
        pend_kind = P_NONE;
        run_shell("wifi list");
    } else if(pend_kind == P_JOIN && wifi_state() != WS_JOINING){
        pend_kind = P_NONE;
        print(wifi_text());
        if(wifi_state() == WS_UP) print("joined: the address comes from the router in a moment (ifconfig).");
        else run_shell("wifi log");                    /* what happened, in one screen: no typing needed for the photo */
    }
    if(dirty){ ui_redraw(); dirty = 0; }
}

static int t_clip(int op, char *buf, u32 cap){
    if(op == CLIP_CAN_PASTE) return 1;
    if(!ilen) return 0;
    u32 n = (u32)ilen < cap - 1 ? (u32)ilen : cap - 1;
    for(u32 i = 0; i < n; i++) buf[i] = input[i];
    buf[n] = 0;
    if(op == CLIP_CUT){ ilen = cur = 0; input[0] = 0; dirty = 1; }
    return (int)n;
}

const app_t app_term = {
    .clip = t_clip,
    .name = "Terminal",
    .home = UI_HOME_ROOT,          /* only when Developer Mode is on and the device is rooted + unlocked */
    .icon = UI_ICO_TERM,
    .open = t_open,
    .close = t_close,
    .draw = t_draw,
    .key = t_key,
    .click = t_click,
    .scroll = t_scroll,
    .scroll_px = t_scroll_px,
    .tick = t_tick,
};
