/* Terminal: a shell in a window, for touch devices that never leave the GUI.
 *
 * This is a small, safe command line, not the blocking VT shell (shell.c uses the
 * VGA text console and cannot repaint a window). It implements the commands that
 * make sense in a window and never sleeps or blocks the GUI: help, echo, clear,
 * date, uptime, whoami, free, pwd, ls and cat. The on-screen keyboard types into
 * it like any other app. */
#include "amdroid/ui.h"
#include "amdroid/font.h"
#include "amdroid/timer.h"
#include "amdroid/rtc.h"
#include "amdroid/auth.h"
#include "amdroid/pmm.h"
#include "amdroid/fat32.h"
#include "amdroid/keyboard.h"
#include "amdroid/pkg.h"

#define NCOLS 100
#define ROWS  40

static char lines[ROWS][NCOLS + 1];
static int head = 0, count = 0;        /* ring of output lines */
static char input[128];
static int ilen = 0, cur = 0;
static char hist[16][128];
static int nhist = 0, hist_at = 0;
static int scroll_back = 0;
static int dirty = 1;

static void print(const char *s){
    while(*s){
        int slot = (head + count) % ROWS;
        char *d = lines[slot];
        int i = 0;
        while(*s && *s != '\n' && i < NCOLS) d[i++] = *s++;
        d[i] = 0;
        if(*s == '\n') s++;
        if(count < ROWS) count++;
        else head = (head + 1) % ROWS;
        if(!*s) break;
    }
    dirty = 1;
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

static void run(const char *cmd){
    ui_copy(hist[nhist % 16], cmd, 128);
    nhist++; if(nhist > 16) nhist = 16;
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
        print("help  echo  clear  date  uptime  whoami  free  pwd  ls  cat  pkg");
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
    } else {
        char msg[NCOLS + 1];
        ui_copy(msg, word, sizeof msg);
        ui_cat(msg, ": unknown command (try help)");
        print(msg);
    }
    dirty = 1;
}

static void t_open(void){
    head = count = ilen = cur = 0;
    nhist = hist_at = scroll_back = 0;
    input[0] = 0;
    print("am-droid terminal. Type help and press Enter (OK).");
}

static void t_close(void){ ui_keyboard_show(0); }

static void t_draw(rect_t b, int focused){
    (void)focused;
    ui_fill(b, 0x0B1014);
    u32 fw = (u32)FONT_W, fh = (u32)FONT_H;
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
    /* the prompt and the line being typed, with a caret */
    char prompt[NCOLS + 1];
    ui_copy(prompt, "am-droid$ ", sizeof prompt);
    ui_cat(prompt, input);
    ui_text(b.x + 2, y, prompt, C_GOOD, 1);
    u32 cw = ui_text_w(prompt, 1);
    ui_fill((rect_t){ b.x + 2 + cw, y, (u32)(fw > 2 ? fw / 2 : 2), fh - 2 }, C_TEXT);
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
    if(c == '\b' || c == 127 || c == 8){
        if(cur > 0){ cur--; for(int i = cur; i < ilen; i++) input[i] = input[i + 1]; ilen--; input[ilen] = 0; }
        dirty = 1; return 1;
    }
    if(c == KEY_LEFT){ if(cur > 0) cur--; return 1; }
    if(c == KEY_RIGHT){ if(cur < ilen) cur++; return 1; }
    if(c == KEY_HOME){ cur = 0; return 1; }
    if(c == KEY_END){ cur = ilen; return 1; }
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
