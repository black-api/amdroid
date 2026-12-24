/* Settings: a list of pages on the left, the page's controls on the right (scrolls when the
 * window is short). The phone build instead starts on a full-width list; tapping a row opens
 * that page, and the back arrow returns to the list. The desktop-only pages (island, dock,
 * widgets) are not in the phone's list. Every control is described once, in page_body(), which is run three
 * ways: to draw, to handle a click and to follow a slider that is being dragged - so what
 * you see is always what you hit. */
#include "amdroid/ui.h"
#include "amdroid/logo.h"
#include "amdroid/devinfo.h"
#include "amdroid/version.h"
#include "amdroid/fetch.h"
#include "amdroid/img.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "string.h"
#include "amdroid/net.h"
#include "amdroid/hda.h"
#include "amdroid/fb.h"
#include "amdroid/keyboard.h"
#include "amdroid/phwidgets.h"
#include "amdroid/amd.h"
#include "amdroid/ident.h"
#include "amdroid/tel.h"
#include "amdroid/clipboard.h"
#include "amdroid/fuss.h"
#include "amdroid/nlog.h"
#include "amdroid/rtc.h"
#include "amdroid/wifi.h"
#include "amdroid/wifidrv.h"
#include "amdroid/update.h"
#include "amdroid/netclock.h"

extern int browser_adblock, browser_sort_downloads;     /* apps/browser.c */

/* P_DEVELOPER must stay last: it is shown only when Developer Mode is on. */
enum { P_APPEARANCE, P_ISLAND, P_DOCK, P_WIDGETS, P_SOUND, P_BROWSER, P_NETWORK, P_ABOUT, P_LOCK, P_CALLS, P_NOTIFLOG, P_CLIP, P_DEVELOPER, P_N };
#ifndef PHONE
/* The desktop's page list. Only pages that do something on the desktop are in it:
 * the Lock screen page is phone-only (a lock screen on a desktop with a keyboard
 * login is the login screen's job), so it is not here. Developer is last and is
 * shown only when Developer Mode is on. */
static const struct { int page; const char *name; } DK_ROW[] = {
    { P_APPEARANCE, "Appearance" }, { P_ISLAND, "Dynamic Island" }, { P_DOCK, "Dock" },
    { P_WIDGETS, "Widgets" }, { P_SOUND, "Sound & screen" }, { P_BROWSER, "Browser" },
    { P_NETWORK, "Network" }, { P_ABOUT, "About" }, { P_CALLS, "Calls" },
    { P_NOTIFLOG, "Notification history" }, { P_CLIP, "Clipboard" },
    { P_DEVELOPER, "Developer" },
};
#define DK_NROW ((int)(sizeof DK_ROW / sizeof DK_ROW[0]))
static int dk_rows(void){ return ui_prefs.dev_mode ? DK_NROW : DK_NROW - 1; }   /* hide Developer unless unlocked */
static int dk_index(int p){ for(int i = 0; i < DK_NROW; i++) if(DK_ROW[i].page == p) return i; return -1; }
#endif

static int page = P_APPEARANCE;
static int scroll = 0, content_h = 0;
static int drag_id = -1;                     /* the slider being dragged */
static int next_id = 0;
#ifdef PHONE
static int in_list = 1;                      /* the list of pages, or one page */
static const struct { int page; const char *name, *sub; } PH_ROW[] = {
    { P_APPEARANCE, "Appearance",     "Colour, wallpaper, glass, motion" },
    { P_WIDGETS,    "Widgets",        "Weather, clock and more" },
    { P_SOUND,      "Sound & screen", "Volume and brightness" },
    { P_LOCK,       "Lock screen",    "PIN, pattern or password" },
    { P_NETWORK,    "Network",        "Connection, address and DNS" },
    { P_BROWSER,    "Browser",        "Ad blocking and downloads" },
    { P_ABOUT,      "About phone",    "Version, device and ID" },
    { P_CALLS,      "Calls",          "Your number and recovery code" },
    { P_NOTIFLOG,   "Notification history", "Everything that was announced" },
    { P_CLIP,       "Clipboard",      "What you copied" },
    { P_DEVELOPER,  "Developer",      "Root and OEM unlock" },      /* last: only in Developer Mode */
};
#define PH_NROW ((int)(sizeof PH_ROW / sizeof PH_ROW[0]))
static int ph_rows(void){ return ui_prefs.dev_mode ? PH_NROW : PH_NROW - 1; }
/* The rows share the height, but never get too short for their two lines: then the list scrolls. */
#define PH_STEP_MIN 64
static int list_scroll = 0;
static int ph_step(rect_t b){
    int step = ((int)b.h - 8) / ph_rows();
    return step > 88 ? 88 : step < PH_STEP_MIN ? PH_STEP_MIN : step;
}
static void ph_list_scroll(rect_t b, int by){
    int max = ph_rows() * ph_step(b) + 8 - (int)b.h;
    list_scroll += by;
    if(list_scroll > max) list_scroll = max;
    if(list_scroll < 0) list_scroll = 0;
}
static rect_t ph_row(rect_t b, int i){
    int step = ph_step(b);
    return (rect_t){ b.x + 8, b.y + (u32)(8 + i * step - list_scroll), b.w - 16, (u32)step - 8 };
}
#define PH_TITLE_H 68
#endif

enum { M_DRAW, M_CLICK, M_DRAG };
typedef struct {
    rect_t pane;
    int y;                                   /* the next control's top, from the top of the content */
    int mode, cx, cy, hit;
} ctx_t;

void ui_settings_page(int p){
    if(p >= 0 && p < P_N){ page = p; scroll = 0; }
#ifdef PHONE
    in_list = 0;
#endif
}

#ifndef PHONE
static int side_w(rect_t b){ return b.w < 560 ? 150 : 190; }
#endif

/* ---- the pieces ---- */
static rect_t take(ctx_t *c, int h){
    rect_t r = { c->pane.x, (u32)((int)c->pane.y + c->y - scroll), c->pane.w, (u32)h };
    c->y += h;
    return r;
}
static int seen(ctx_t *c, rect_t r){ return (int)(r.y + r.h) > (int)c->pane.y && (int)r.y < (int)(c->pane.y + c->pane.h); }
/* This control was clicked (the click is used up). */
static int pressed(ctx_t *c, rect_t r){
    if(c->mode != M_CLICK || c->hit) return 0;
    if(!ui_contains(c->pane, c->cx, c->cy) || !ui_contains(r, c->cx, c->cy)) return 0;
    c->hit = 1;
    return 1;
}

static void heading(ctx_t *c, const char *t){
    if(c->y > 0) c->y += 14;
    rect_t r = take(c, 30);
    if(c->mode == M_DRAW && seen(c, r)) ui_text(r.x, r.y + 8, t, ui_accent(), 1);
}
/* a line of explanation, wrapped to the pane (a phone's is narrow) */
static void note(ctx_t *c, const char *t){
    char line[96];
    u32 cpl = c->pane.w / ui_text_w("m", 1);
    if(cpl < 8) cpl = 8;
    if(cpl > sizeof line - 1) cpl = sizeof line - 1;
    do{
        u32 n = 0, cut = 0;
        while(n < cpl && t[n]){ if(t[n] == ' ') cut = n; n++; }
        if(t[n] && t[n] != ' ' && cut) n = cut;            /* break between words */
        for(u32 i = 0; i < n; i++) line[i] = t[i];
        line[n] = 0;
        t += n;
        while(*t == ' ') t++;
        rect_t r = take(c, *t ? 20 : 28);
        if(c->mode == M_DRAW && seen(c, r)) ui_text(r.x, r.y + 6, line, C_MUTED, 1);
    }while(*t);
}
static void gap(ctx_t *c, int h){ c->y += h; }

/* a switch with its label; 1 when it was clicked */
static int toggle(ctx_t *c, const char *label, int on){
    rect_t r = take(c, 44);
    if(c->mode == M_DRAW && seen(c, r)){
        ui_text(r.x, r.y + 14, label, on ? C_TEXT : C_MUTED, 1);
        u32 sx = r.x + r.w - 64;
        ui_rrect(sx, r.y + 6, 64, 32, 16, on ? ui_accent() : C_CARD_HI);
        ui_rrect(on ? sx + 36 : sx + 4, r.y + 10, 24, 24, 12, C_TEXT);
    }
    return pressed(c, r);
}

/* a row of choices; returns the chosen index when one was clicked, else -1 */
static int segmented(ctx_t *c, const char *label, const char *const *opts, int n, int cur){
    if(label){ rect_t l = take(c, 22); if(c->mode == M_DRAW && seen(c, l)) ui_text(l.x, l.y + 2, label, C_MUTED, 1); }
    rect_t r = take(c, 40);
    gap(c, 10);
    int res = -1;
    u32 w = r.w / (u32)n;
    for(int i = 0; i < n; i++){
        rect_t o = { r.x + (u32)i * w, r.y, i == n - 1 ? r.w - (u32)i * w : w - 4, r.h };
        if(c->mode == M_DRAW && seen(c, r)){
            ui_rrect(o.x, o.y, o.w, o.h, 12, i == cur ? ui_accent() : C_CARD);
            u32 tw = ui_text_w(opts[i], 1);
            ui_text(o.x + (o.w - tw) / 2, o.y + 12, opts[i], i == cur ? 0x0B0F12 : C_TEXT, 1);
        }
        if(pressed(c, o)) res = i;
    }
    return res;
}

/* a slider from lo to hi; returns the new value while it is clicked or dragged, else -1 */
static int slider(ctx_t *c, const char *label, int val, int lo, int hi, const char *unit){
    int id = next_id++;
    rect_t l = take(c, 22);
    char v[16], txt[24];
    ui_num((u32)val, v); ui_copy(txt, v, sizeof txt); ui_cat(txt, unit);
    if(c->mode == M_DRAW && seen(c, l)){
        ui_text(l.x, l.y + 2, label, C_MUTED, 1);
        ui_text(l.x + l.w - ui_text_w(txt, 1), l.y + 2, txt, C_TEXT, 1);
    }
    rect_t r = take(c, 32);
    gap(c, 12);
    int a = (int)r.x + 12, b = (int)(r.x + r.w) - 12;
    if(c->mode == M_DRAW && seen(c, r)){
        int cy = (int)r.y + 16, kx = a + (b - a) * (val - lo) / (hi - lo);
        ui_rrect((u32)a - 8, (u32)cy - 6, (u32)(b - a) + 16, 12, 6, C_CARD_HI);
        ui_rrect((u32)a - 8, (u32)cy - 6, (u32)(kx - a) + 8, 12, 6, ui_accent());
        ui_disc(kx, cy, drag_id == id ? 14 : 12, C_TEXT);
    }
    int px = -1;
    if(c->mode == M_CLICK && pressed(c, r)){ drag_id = id; px = c->cx; }
    else if(c->mode == M_DRAG && drag_id == id) px = c->cx;
    if(px < 0) return -1;
    int v2 = lo + (px - a) * (hi - lo) / (b - a);
    return v2 < lo ? lo : v2 > hi ? hi : v2;
}

static int button(ctx_t *c, const char *label, u32 w){
    rect_t r = take(c, 40);
    gap(c, 10);
    rect_t b = { r.x, r.y, w, r.h };
    if(c->mode == M_DRAW && seen(c, r)){
        ui_rrect(b.x, b.y, b.w, b.h, 12, C_CARD_HI);
        ui_text(b.x + (b.w - ui_text_w(label, 1)) / 2, b.y + 12, label, C_TEXT, 1);
    }
    return pressed(c, b);
}

static void changed(void){ ui_prefs_changed(); }

/* ---- the wallpaper: the built-in ones, and the user's own picture ---- */
#define WP_FILES 24
#define WP_PIC_MAX (8u * 1024 * 1024)
static struct { char path[64]; u32 w, h; } wp_file[WP_FILES];
static int wp_nfiles = 0, wp_list = 0;       /* the list of pictures on the disk is open */
static int wp_typing = 0;                    /* the link field has the keyboard */
static int wp_pending = 0;                   /* ticks until the download starts */
static int upd_pending = 0;                  /* ticks until the update check runs */
static char wp_url[256];
static char wp_msg[96];

static int ends_pic(const char *n){
    static const char *ext[] = { ".PNG", ".JPG", ".JPE", ".BMP", ".GIF", ".WEB", ".SVG" };
    u32 l = ui_len(n);
    if(l < 5) return 0;
    for(u32 e = 0; e < sizeof ext / sizeof ext[0]; e++){
        int same = 1;
        for(int i = 0; i < 4; i++){
            char a = n[l - 4 + i];
            if(a >= 'a' && a <= 'z') a = (char)(a - 32);
            if(a != ext[e][i]) same = 0;
        }
        if(same) return 1;
    }
    return 0;
}

static const char *wp_dir = "";
static void wp_add(const char *name, int is_dir, u32 size){
    if(is_dir || !size || wp_nfiles >= WP_FILES || !ends_pic(name)) return;
    char *p = wp_file[wp_nfiles].path;
    ui_copy(p, wp_dir, sizeof wp_file[0].path);
    if(wp_dir[0]) ui_cat(p, "/");
    if(ui_len(p) + ui_len(name) + 1 >= sizeof wp_file[0].path) return;
    ui_cat(p, name);
    wp_nfiles++;
}

/* finds the pictures on the disk and reads each one's resolution from its headers */
static void wp_scan(void){
    static const char *dirs[] = { "PICTURES", "HOME/DOWNLOAD/PICTURES", "HOME/DOWNLOAD" };
    wp_nfiles = 0;
    wp_dir = "";
    fat32_list_root(wp_add);
    for(u32 i = 0; i < sizeof dirs / sizeof dirs[0]; i++){ wp_dir = dirs[i]; fat32_list_path(wp_dir, wp_add); }
    u8 *head = kmalloc(131072);
    for(int i = 0; i < wp_nfiles; i++){
        wp_file[i].w = wp_file[i].h = 0;
        fat32_file_t f;
        if(!head || fat32_open(wp_file[i].path, &f) != 0) continue;
        int got = fat32_read_at(&f, 0, head, f.size < 131072 ? f.size : 131072);
        if(got > 0) img_probe(head, (u32)got, &wp_file[i].w, &wp_file[i].h);
        fat32_close(&f);
    }
    if(head) kfree(head);
}

static int dns_typing = 0;                   /* the DNS address field has the keyboard */
static int city_typing = 0;                  /* the weather city field has the keyboard */
static int rec_typing = 0;                   /* the recovery code field has the keyboard */
static int wf_typing = 0;                    /* the Wi-Fi password field has the keyboard */
static char rec_text[48];
static char city_text[48];
static char dns_text[16];
static const char *dns_msg = "";

static void wp_stop_typing(void){            /* whichever field has the keyboard */
    if(!wp_typing && !dns_typing && !city_typing && !rec_typing && !wf_typing) return;
    wp_typing = dns_typing = city_typing = rec_typing = wf_typing = 0;
    ui_keyboard_show(0);
}

static void wp_result(const char *why){
    if(!why) ui_copy(wp_msg, "That is your wallpaper now.", sizeof wp_msg);
    else { ui_copy(wp_msg, "Not used: ", sizeof wp_msg); ui_copy(wp_msg + ui_len(wp_msg), why, sizeof wp_msg - ui_len(wp_msg)); }
}

/* fetches the link, keeps the file on the disk and uses it */
static void wp_download(void){
    u8 *data = 0;
    u32 len = 0;
    const char *why = net_fetch(wp_url, &data, &len, WP_PIC_MAX);
    if(why){ wp_result(why); return; }
    const char *name = "WALL.SVG";
    if(len > 4 && data[0] == 0x89) name = "WALL.PNG";
    else if(len > 4 && data[0] == 0xFF) name = "WALL.JPG";
    else if(len > 4 && data[0] == 'G') name = "WALL.GIF";
    else if(len > 4 && data[0] == 'B') name = "WALL.BMP";
    else if(len > 4 && data[0] == 'R') name = "WALL.WEB";
    int saved = fat32_ready() && fat32_write_path(name, data, len) == 0;
    why = ui_wall_use(data, len, saved ? name : 0);
    wp_result(why);
    if(!why && !saved) ui_copy(wp_msg, "In use. No disk, so it is gone after a restart.", sizeof wp_msg);
    kfree(data);
}

#define SW_W 108
#define SW_H 64
#define SW_CW 124
#define SW_CH 110
static void wallpaper_section(ctx_t *c){
    heading(c, "WALLPAPER");
    int cols = (int)(c->pane.w + SW_CW - SW_W) / SW_CW;
    if(cols < 1) cols = 1;
    int count = ui_wall_count(), rows = (count + cols - 1) / cols;
    rect_t w = take(c, rows * SW_CH);
    for(int i = 0; i < count; i++){
        rect_t t = { w.x + 4 + (u32)(i % cols) * SW_CW, w.y + 6 + (u32)(i / cols) * SW_CH, SW_W, SW_H };
        if(c->mode == M_DRAW && seen(c, w)){
            if(ui_wall_index() == i) ui_rrect(t.x - 4, t.y - 4, t.w + 8, t.h + 8, 12, C_TEXT);
            ui_rrect(t.x, t.y, t.w, t.h, 8, ui_wall_swatch(i));
            if(i == 3) ui_logo((int)(t.x + t.w / 2) - 24, (int)t.y + 8, 48);
            u32 nw = ui_text_w(ui_wall_name(i), 1);
            ui_text(t.x + (t.w - nw) / 2, t.y + t.h + 10, ui_wall_name(i), ui_wall_index() == i ? C_TEXT : C_MUTED, 1);
        }
        if(pressed(c, t)){ ui_wall_set(i); wp_msg[0] = 0; }
    }

    heading(c, "YOUR OWN PICTURE");
    u32 pw = 0, ph = 0;
    if(ui_wall_custom(&pw, &ph)){
        char m[64] = "Picture: ", n[12];
        ui_num(pw, n); ui_cat(m, n); ui_cat(m, " x "); ui_num(ph, n); ui_cat(m, n); ui_cat(m, " pixels");
        note(c, m);
        static const char *fits[] = { "Fill the screen", "Whole picture" };
        int r;
        if((r = segmented(c, 0, fits, 2, ui_wall_fit())) >= 0) ui_wall_set_fit(r);
    }
    u32 bw = c->pane.w < 300 ? c->pane.w - 4 : 296;
    if(button(c, wp_list ? "Close the list" : "Choose from your files", bw)){
        wp_stop_typing();
        wp_list = !wp_list;
        if(wp_list) wp_scan();
    }
    if(wp_list){
        if(!wp_nfiles) note(c, "No pictures on the disk. Put PNG or JPEG files in PICTURES, or download one in the Browser.");
        for(int i = 0; i < wp_nfiles; i++){
            rect_t r = take(c, 52);
            if(c->mode == M_DRAW && seen(c, r)){
                ui_rrect(r.x, r.y, r.w - 4, 46, 12, C_CARD);
                char res[32] = "", n[12];
                if(wp_file[i].w){ ui_num(wp_file[i].w, n); ui_cat(res, n); ui_cat(res, " x "); ui_num(wp_file[i].h, n); ui_cat(res, n); }
                ui_text(r.x + 14, r.y + 8, wp_file[i].path, C_TEXT, 1);
                ui_text(r.x + 14, r.y + 28, res[0] ? res : "size not in the file", C_DIM, 1);
            }
            if(pressed(c, (rect_t){ r.x, r.y, r.w - 4, 46 })) wp_result(ui_wall_use_file(wp_file[i].path));
        }
        gap(c, 6);
    }

    rect_t l = take(c, 22);
    if(c->mode == M_DRAW && seen(c, l)) ui_text(l.x, l.y + 4, "Or from a link (http or https)", C_MUTED, 1);
    rect_t f = take(c, 44);
    gap(c, 10);
    rect_t box = { f.x, f.y, f.w - 4, 44 };
    if(c->mode == M_DRAW && seen(c, f)){
        ui_rrect(box.x, box.y, box.w, box.h, 12, wp_typing ? ui_accent() : C_CARD_HI);
        ui_rrect(box.x + 2, box.y + 2, box.w - 4, box.h - 4, 10, C_CARD);
        u32 fit = (box.w - 32) / ui_text_w("m", 1), n = ui_len(wp_url);
        const char *shown = n > fit ? wp_url + n - fit : wp_url;
        if(n) ui_text(box.x + 14, box.y + 14, shown, C_TEXT, 1);
        else if(!wp_typing) ui_text(box.x + 14, box.y + 14, "example.com/picture.png", C_DIM, 1);
        if(wp_typing) ui_fill((rect_t){ box.x + 14 + ui_text_w(shown, 1), box.y + 12, 2, 20 }, ui_accent());
    }
    if(pressed(c, box)){
        wp_typing = 1;
        ui_keyboard_show(1);
        scroll += (int)box.y - (int)c->pane.y - 80;          /* above the keyboard */
    }
    if(button(c, wp_pending ? "Getting it..." : "Get the picture", bw) && !wp_pending && wp_url[0]){
        wp_stop_typing();
        ui_copy(wp_msg, "Getting the picture...", sizeof wp_msg);
        wp_pending = 3;                                      /* after the screen has said so */
    }
    if(wp_msg[0]) note(c, wp_msg);
}

/* ---- the pages ---- */
static void page_appearance(ctx_t *c){
    heading(c, "ACCENT COLOR");
    rect_t r = take(c, 104);
    for(int i = 0; i < UI_NACCENT; i++){
        rect_t s = { r.x + (u32)i * 92, r.y + 6, 64, 64 };
        if(c->mode == M_DRAW && seen(c, r)){
            if(ui_accent_index() == i) ui_rrect(s.x - 5, s.y - 5, s.w + 10, s.h + 10, 14, C_TEXT);
            ui_rrect(s.x, s.y, s.w, s.h, 10, ui_accent_color_of(i));
            u32 nw = ui_text_w(ui_accent_name(i), 1);
            ui_text(s.x + (s.w - nw) / 2, s.y + s.h + 10, ui_accent_name(i), ui_accent_index() == i ? C_TEXT : C_MUTED, 1);
        }
        if(pressed(c, s)){ ui_set_accent(i); changed(); }
    }
    wallpaper_section(c);
    heading(c, "LIQUID GLASS");
    {
        static const char *mat[] = { "Off", "Classic", "Liquid", "Liquid Clear" };
        int r;
        if((r = segmented(c, "Material", mat, 4, ui_prefs.glass_mode)) >= 0){ ui_prefs.glass_mode = r; changed(); }
    }
    if(ui_prefs.glass_mode){
        /* Every knob the glass renderer has (glass.c/ui.c). Each percentage scales
         * one constant the renderer used to hardcode; 100% is that old look. */
        static const char *tint[] = { "Clear", "Frosted", "Dark" };
        int r, v;
        if((v = slider(c, "Blur", ui_prefs.glass_blur_pct, 0, 100, "%")) >= 0){ ui_prefs.glass_blur_pct = v; changed(); }
        if((v = slider(c, "Opacity", ui_prefs.glass_opacity, 0, 100, "%")) >= 0){ ui_prefs.glass_opacity = v; changed(); }
        if((r = segmented(c, "Tint", tint, 3, ui_prefs.glass_tint)) >= 0){ ui_prefs.glass_tint = r; changed(); }
        if((v = slider(c, "Tint colour (accent mix)", ui_prefs.glass_tintmix, 0, 100, "%")) >= 0){ ui_prefs.glass_tintmix = v; changed(); }
        if((v = slider(c, "Highlight", ui_prefs.glass_sheen, 0, 100, "%")) >= 0){ ui_prefs.glass_sheen = v; changed(); }
        if((v = slider(c, "Edge light", ui_prefs.glass_edge, 0, 100, "%")) >= 0){ ui_prefs.glass_edge = v; changed(); }
        if((v = slider(c, "Corners (extra roundness)", ui_prefs.glass_corner, 0, 24, "px")) >= 0){ ui_prefs.glass_corner = v; changed(); }
        if(ui_prefs.glass_mode == 2 && toggle(c, ui_prefs.glass_adapt ? "Adapt tint to what's behind: on" : "Adapt tint to what's behind: off", ui_prefs.glass_adapt)){ ui_prefs.glass_adapt = !ui_prefs.glass_adapt; changed(); }
        if(ui_prefs.glass_mode == 3 && (v = slider(c, "Dimming behind the glass", ui_prefs.glass_dim, 0, 100, "%")) >= 0){ ui_prefs.glass_dim = v; changed(); }
        if(toggle(c, ui_prefs.glass_reduce ? "Reduce transparency: on" : "Reduce transparency: off", ui_prefs.glass_reduce)){ ui_prefs.glass_reduce = !ui_prefs.glass_reduce; changed(); }
    }
    note(c, "Liquid Glass bends light at its edges, adapts its tint to what is behind it and catches a specular highlight from above. Clear stays transparent over a dimming layer; Classic is plain frosted glass.");
    heading(c, "MOTION");
    if(toggle(c, ui_anim_on ? "Animations: on" : "Animations: off", ui_anim_on)){ ui_anim_on = !ui_anim_on; ui_prefs.anim_on = ui_anim_on; changed(); }
#ifndef PHONE
    /* Desktop only: the phone has no taskbar or island strip (layout.c pins those
     * sizes there), so px sliders for them would do nothing. Not shown on the phone. */
    {
        int v;
        if((v = slider(c, "Window curve radius", ui_prefs.curve_rad, 8, 32, "px")) >= 0){ ui_prefs.curve_rad = v; changed(); }
        if((v = slider(c, "Island strip height", ui_prefs.strip_h, 40, 80, "px")) >= 0){ ui_prefs.strip_h = v; changed(); win_relayout(1); }
        if((v = slider(c, "Island strip width", ui_prefs.strip_w, 40, 80, "px")) >= 0){ ui_prefs.strip_w = v; changed(); win_relayout(1); }
    }
    note(c, "The curve is the one shared radius: windows bend with it on the island side, and the island pill rounds with it, so they read as one shape.");
#endif
}

static void page_island(ctx_t *c){
    static const char *idle[] = { "Name", "Clock", "CPU & RAM", "Hidden" };
    static const char *size[] = { "Small", "Medium", "Large" };
    static const char *style[] = { "Black", "Accent", "Outline" };
    static const char *secs[] = { "2 s", "4 s", "8 s", "12 s" };
    static const char *fsm[] = { "Front", "Hide + hover", "Hidden" };
    static const int secv[] = { 2, 4, 8, 12 };
    int r;
#ifndef PHONE
    heading(c, "LOOK");
    if((r = segmented(c, "Resting face", idle, 4, ui_prefs.isl_idle)) >= 0){ ui_prefs.isl_idle = r; changed(); }
    if((r = segmented(c, "Size", size, 3, ui_prefs.isl_size)) >= 0){ ui_prefs.isl_size = r; changed(); }
    if((r = segmented(c, "Style", style, 3, ui_prefs.isl_style)) >= 0){ ui_prefs.isl_style = r; changed(); }
#endif
    heading(c, "NOTIFICATIONS");
    int cur = 1;
    for(int i = 0; i < 4; i++) if(secv[i] == ui_prefs.isl_secs) cur = i;
    if((r = segmented(c, "A notification stays for", secs, 4, cur)) >= 0){ ui_prefs.isl_secs = secv[r]; changed(); }
    if((r = segmented(c, "In fullscreen apps", fsm, 3, ui_prefs.isl_fs)) >= 0){ ui_prefs.isl_fs = r; changed(); }
    if(toggle(c, ui_prefs.dnd ? "Do Not Disturb: on" : "Do Not Disturb: off", ui_prefs.dnd)){ ui_prefs.dnd = !ui_prefs.dnd; changed(); }
    if(button(c, "Send a test notification", 240)){
        int set = -1;
        for(int a = 0; a < ui_app_count(); a++) if(ui_apps[a]->icon == UI_ICO_SETTINGS) set = a;
        ui_notify(set, "Test notification", "This is how the island looks now");
    }
#ifndef PHONE
    heading(c, "POSITION");
    note(c, "Drag the island to an edge: it is the taskbar.");
    {
        int v;
        if((v = slider(c, "Position along the edge", ui_prefs.isl_along / 10, 0, 100, "%")) >= 0){ ui_prefs.isl_along = v * 10; changed(); }
    }
    if(button(c, "Put them back", 240)){ ui_prefs.isl_dock = 0; ui_prefs.isl_along = 0; changed(); }
#else
    (void)size; (void)style; (void)idle;
#endif
}

static void page_dock(ctx_t *c){
    static const char *edge[] = { "Right", "Left", "Bottom" };
    static const char *size[] = { "Small", "Medium", "Large" };
    static const char *zoom[] = { "Off", "Low", "High" };
    int r;
    heading(c, "DOCK");
    if(toggle(c, ui_prefs.dock_on ? "Show the dock: on" : "Show the dock: off", ui_prefs.dock_on)){ ui_prefs.dock_on = !ui_prefs.dock_on; changed(); }
    if((r = segmented(c, "Edge of the screen", edge, 3, ui_prefs.dock_edge)) >= 0){ ui_prefs.dock_edge = r; changed(); }
    if((r = segmented(c, "Icon size", size, 3, ui_prefs.dock_size)) >= 0){ ui_prefs.dock_size = r; changed(); }
    if((r = segmented(c, "Magnification under the pointer", zoom, 3, ui_prefs.dock_zoom)) >= 0){ ui_prefs.dock_zoom = r; changed(); }
    note(c, "Right-click a dock icon for more.");
}

#ifdef PHONE
/* The phone's widgets: which are on the home screen, and the city for the weather. */
static void page_widgets(ctx_t *c){
    u32 w = c->pane.w - 4;
    heading(c, "WEATHER CITY");
    rect_t f = take(c, 44);
    gap(c, 10);
    rect_t box = { f.x, f.y, w, 44 };
    if(c->mode == M_DRAW && seen(c, f)){
        ui_rrect(box.x, box.y, box.w, box.h, 12, city_typing ? ui_accent() : C_CARD_HI);
        ui_rrect(box.x + 2, box.y + 2, box.w - 4, box.h - 4, 10, C_CARD);
        const char *shown = city_typing || city_text[0] ? city_text : wx_city();
        if(shown[0]) ui_text(box.x + 14, box.y + 14, shown, C_TEXT, 1);
        else if(!city_typing) ui_text(box.x + 14, box.y + 14, "Type your city", C_DIM, 1);
        if(city_typing) ui_fill((rect_t){ box.x + 14 + ui_text_w(city_text, 1), box.y + 12, 2, 20 }, ui_accent());
    }
    if(pressed(c, box)){ city_typing = 1; ui_keyboard_show(1); }
    if(button(c, "Get the weather", w < 296 ? w : 296)){
        wp_stop_typing();
        if(city_text[0]){ wx_set_city(city_text); city_text[0] = 0; }
        else wx_refresh();
    }
    if(wx_status()[0]) note(c, wx_status());
    note(c, "From Open-Meteo.com, which is sent the city.");
    heading(c, "ON THE HOME SCREEN");
    for(int i = 0; i < PHW_N; i++){
        int on = (phw_mask() >> i) & 1;
        if(toggle(c, phw_name(i), on)) phw_toggle(i);
    }
}
#else
static void page_widgets(ctx_t *c){
    static const char *names[UI_NWIDGETS] = { "Clock", "System", "Calendar", "Network", "Notes" };
    heading(c, "WIDGETS");
    if(toggle(c, ui_prefs.wid_on ? "Show widgets: on" : "Show widgets: off", ui_prefs.wid_on)){ ui_prefs.wid_on = !ui_prefs.wid_on; changed(); }
    gap(c, 6);
    for(int i = 0; i < UI_NWIDGETS; i++){
        int on = (ui_prefs.wid_mask >> i) & 1;
        if(toggle(c, names[i], on)){ ui_prefs.wid_mask ^= 1 << i; changed(); }
    }
    note(c, "Drag a widget to move it. Right-click it to remove it.");
    if(button(c, "Reset places", 200)){
        for(int i = 0; i < UI_NWIDGETS; i++) ui_prefs.wid_x[i] = ui_prefs.wid_y[i] = -1;
        changed();
    }
}

#endif

static void page_sound(ctx_t *c){
    int v;
    heading(c, "SOUND");
    if((v = slider(c, "Volume", ui_prefs.volume, 0, 100, "%")) >= 0){ ui_prefs.volume = v; ui_prefs_live(); }
    if(hda_present()){
        if(button(c, "Play a test sound", 220)) hda_play_tone(660, 250);
    } else note(c, "No sound card found.");
    heading(c, "SCREEN");
    if((v = slider(c, "Brightness", ui_prefs.brightness, 20, 100, "%")) >= 0){ ui_prefs.brightness = v; ui_prefs_live(); }
}

static void page_browser(ctx_t *c){
    heading(c, "BROWSER");
    if(toggle(c, browser_adblock ? "Block ads: on" : "Block ads: off", browser_adblock)) browser_adblock = !browser_adblock;
    if(toggle(c, browser_sort_downloads ? "Sort downloads: on" : "Sort downloads: off", browser_sort_downloads)) browser_sort_downloads = !browser_sort_downloads;
    note(c, "Sorted downloads go into folders by type.");
}

static void network_status(ctx_t *c){
    heading(c, "NETWORK");
    rect_t r = take(c, 120);
    gap(c, 8);
    if(c->mode != M_DRAW || !seen(c, r)) return;
    if(net_up()){
        u32 ip = 0, gw = 0; u8 mac[6];
        net_info(&ip, &gw, mac);
        char s[40], l[64];
        ui_disc((int)r.x + 8, (int)r.y + 14, 6, C_GOOD);
        ui_text(r.x + 26, r.y + 4, "Connected", C_TEXT, UI_SCALE);
        if(net_nic() && net_nic() == wifi_nic()){
            char wl[56] = "over Wi-Fi: ";
            ui_cat(wl, wifi_ssid());
            ui_text(r.x + 26 + ui_text_w("Connected", UI_SCALE) + 16, r.y + 12, wl, C_MUTED, 1);
        }
        ui_ip(s, ip); ui_copy(l, "Address  ", sizeof l); ui_cat(l, s);
        ui_text(r.x, r.y + 44, l, C_MUTED, 1);
        ui_ip(s, gw); ui_copy(l, "Gateway  ", sizeof l); ui_cat(l, s);
        ui_text(r.x, r.y + 68, l, C_MUTED, 1);
        static const char hx[] = "0123456789abcdef";
        char m[24]; int k = 0;
        for(int i = 0; i < 6; i++){ m[k++] = hx[mac[i] >> 4]; m[k++] = hx[mac[i] & 15]; if(i < 5) m[k++] = ':'; }
        m[k] = 0;
        ui_copy(l, "MAC      ", sizeof l); ui_cat(l, m);
        ui_text(r.x, r.y + 92, l, C_MUTED, 1);
    } else {
        ui_disc((int)r.x + 8, (int)r.y + 14, 6, C_WARN);
        ui_text(r.x + 26, r.y + 4, "Not connected", C_TEXT, UI_SCALE);
    }
}


/* ---- Wi-Fi: switch the radio on, see the networks around, join one ---- */
static int textbox(ctx_t *c, const char *text, const char *hint, int typing);
static char wf_sel[33];                      /* the network that was tapped */
static char wf_pass[64];
static int  wf_show;                         /* show the password */
static int  wf_pending;                      /* 1: switch the radio on at the next tick (it takes seconds), 2: off */
static u64  wf_scan_at;
static const char *wf_msg = "";
static char wf_fw_msg[160];                  /* how fetching the Wi-Fi chip's firmware went */

static int wf_bars(int rssi){ return rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1; }

static void wf_join(const char *ssid, const char *pass){
    wp_stop_typing();
    int r = wifi_connect(ssid, pass && pass[0] ? pass : 0);
    wf_msg = r == -2 ? "Type the password first." : "";
    if(r == 0) wf_pass[0] = 0;
    ui_redraw();
}

static void page_wifi(ctx_t *c){
    int st = wifi_state();
    if(st == WS_NONE && !wifidrv_count()) return;
    heading(c, "WI-FI");
    note(c, wifidrv_summary());                                      /* the chip found and whether a driver runs it */
    if(st == WS_NONE) return;
    int on = st != WS_OFF;
    if(wf_pending == 3){ note(c, "Downloading the firmware (about 450 KB)..."); return; }
    if(!on && wifi_missing()){                                       /* the chip needs a file it does not have: where to get it */
        if(net_up()){
            note(c, "The network is up, so the file can be downloaded now:");
            if(button(c, "Download the firmware", c->pane.w - 4 < 280 ? c->pane.w - 4 : 280)){ wf_pending = 3; wf_fw_msg[0] = 0; ui_redraw(); }
        } else note(c, "Connect a network cable to download it here, or copy the file onto the SD card.");
    }
    if(!on && wf_fw_msg[0]) note(c, wf_fw_msg);                      /* how the download went (it stays after a good one: the block above is gone then) */
    if(toggle(c, wf_pending == 1 ? "Wi-Fi: starting..." : on ? "Wi-Fi: on" : "Wi-Fi: off", on || wf_pending == 1) && !wf_pending){
        wf_pending = on ? 2 : 1;
        wf_fw_msg[0] = 0;
        ui_redraw();
    }
    if(wf_pending == 1){ note(c, "Starting the Wi-Fi card: loading its firmware, a few seconds."); return; }
    if(!on){
        if(!ui_streq(wifi_text(), "Wi-Fi is off.")) note(c, wifi_text());   /* why it did not start, when it did not */
        note(c, "Switch it on to see the networks around you.");
        return;
    }
    note(c, wifi_text());
    if(wifi_store_name()[0]){
        char sn[80] = "Networks you join are remembered on the ";
        ui_cat(sn, wifi_store_name()); ui_cat(sn, " and joined again at start-up.");
        note(c, sn);
    } else note(c, "There is no disk to keep networks on: they are forgotten when you turn the computer off.");

    u32 w = c->pane.w - 4;
    if(st == WS_UP){
        char l[64] = "Signal ", n[12];
        int dbm = -wifi_rssi();
        ui_cat(l, "-"); ui_num((u32)dbm, n); ui_cat(l, n); ui_cat(l, " dBm   Speed "); ui_num((u32)wifi_rate(), n); ui_cat(l, n); ui_cat(l, " Mbit/s");
        note(c, l);
    }
    if(st == WS_SCANNING) note(c, "Looking for networks...");
    else if(st != WS_JOINING && button(c, "Look for networks", w < 260 ? w : 260)){ wifi_scan(); wf_scan_at = timer_ticks(); ui_redraw(); }

    static wifi_net_t nets[WIFI_MAX_NETS];
    int n = wifi_nets(nets, WIFI_MAX_NETS);
    if(n > 12) n = 12;
    if(!n && st != WS_SCANNING) note(c, "No networks heard yet.");
    const wifi_net_t *sel = 0;
    for(int i = 0; i < n; i++){
        const wifi_net_t *a = &nets[i];
        int mine = (st == WS_UP || st == WS_JOINING) && ui_streq(wifi_ssid(), a->ssid);
        int chosen = ui_streq(wf_sel, a->ssid);
        if(chosen) sel = a;
        rect_t r = take(c, 52);
        if(c->mode == M_DRAW && seen(c, r)){
            ui_rrect(r.x, r.y, w, 46, 12, chosen ? C_CARD_HI : C_CARD);
            int b = wf_bars(a->rssi);
            for(int k = 0; k < 4; k++){ u32 bh = 5 + (u32)k * 5; ui_fill((rect_t){ r.x + 14 + (u32)k * 7, r.y + 34 - bh, 5, bh }, k < b ? (mine ? C_GOOD : C_TEXT) : C_SEP); }
            const char *tag = mine ? (st == WS_UP ? "Connected" : "Connecting...") : a->sec == WIFI_SEC_OTHER ? "Not supported" : a->saved ? "Saved" : a->sec == WIFI_SEC_OPEN ? "Open" : "Password";
            u32 tc = mine ? C_GOOD : a->sec == WIFI_SEC_OTHER ? C_DIM : C_MUTED;
            u32 tw = ui_text_w(tag, 1);
            char nm[40]; u32 room = (w - 50 - tw - 28) / 8;
            if(room > sizeof nm - 1) room = sizeof nm - 1;
            ui_copy(nm, a->ssid, room + 1);
            if(ui_len(a->ssid) > room && room > 2){ nm[room - 1] = '.'; nm[room - 2] = '.'; }
            ui_text(r.x + 50, r.y + 15, nm, a->sec == WIFI_SEC_OTHER ? C_DIM : C_TEXT, 1);
            ui_text(r.x + w - 14 - tw, r.y + 15, tag, tc, 1);
        }
        if(pressed(c, (rect_t){ r.x, r.y, w, 46 })){
            wp_stop_typing();
            ui_copy(wf_sel, a->ssid, sizeof wf_sel);
            wf_pass[0] = 0; wf_msg = "";
        }
    }
    if(!sel) return;

    gap(c, 6);
    int mine = (st == WS_UP || st == WS_JOINING) && ui_streq(wifi_ssid(), sel->ssid);
    char head[48]; ui_copy(head, sel->ssid, 40);
    heading(c, head);
    if(mine){
        if(button(c, "Disconnect", w < 220 ? w : 220)){ wifi_disconnect(); ui_redraw(); }
    } else if(sel->sec == WIFI_SEC_OTHER){
        note(c, "This OS cannot join WEP, WPA1, WPA3 or company (enterprise) networks.");
    } else if(sel->sec == WIFI_SEC_WPA2 && !sel->saved){
        char shown[64]; u32 pl = ui_len(wf_pass);
        if(wf_show) ui_copy(shown, wf_pass, sizeof shown);
        else { for(u32 i = 0; i < pl; i++) shown[i] = '*'; shown[pl] = 0; }
        if(textbox(c, shown, "Password", wf_typing)){ wp_stop_typing(); wf_typing = 1; ui_keyboard_show(1); }
        if(toggle(c, wf_show ? "Show password: on" : "Show password: off", wf_show)) wf_show = !wf_show;
        if(button(c, "Connect", w < 220 ? w : 220)) wf_join(sel->ssid, wf_pass);
        if(wf_typing) gap(c, 300);
    } else {
        if(button(c, "Connect", w < 220 ? w : 220)) wf_join(sel->ssid, 0);
    }
    if(sel->saved && !mine && button(c, "Forget this network", w < 260 ? w : 260)){ wifi_forget(sel->ssid); ui_redraw(); }
    if(wf_msg[0]) note(c, wf_msg);
}

/* the radio is switched on or off from here, a tick after the tap, so the screen can say what is happening first;
 * while the Network page is open, the list refreshes by itself */
static void wf_tick(void){
    if(wf_pending){
        int p = wf_pending; wf_pending = 0;
        if(p == 3){
            const char *e = wifi_get_firmware();                     /* a download: the screen said so first */
            if(e){ ui_copy(wf_fw_msg, "Not done: ", sizeof wf_fw_msg); ui_cat(wf_fw_msg, e); }
            else { ui_copy(wf_fw_msg, "Done. The firmware is on the ", sizeof wf_fw_msg); ui_cat(wf_fw_msg, wifi_store_name()[0] ? wifi_store_name() : "disk"); ui_cat(wf_fw_msg, ": switch Wi-Fi on."); }
            wf_scan_at = 0;
            ui_redraw();
            return;
        }
        if(p == 1) wifi_start(); else wifi_stop();
        wf_scan_at = 0;
        ui_redraw();
    }
    if(page != P_NETWORK){ wf_scan_at = 0; return; }
    int st = wifi_state();
    {   /* why a join did not work: copied, because the next scan overwrites the line wifi_text() gives */
        static int prev; static char why[112];
        if(prev == WS_JOINING && st == WS_READY){ ui_copy(why, wifi_text(), sizeof why); wf_msg = why; ui_redraw(); }
        prev = st;
    }
    if(st < WS_READY) return;
    u64 now = timer_ticks();
    if(st == WS_READY && now - wf_scan_at >= 1500){ wifi_scan(); wf_scan_at = now; }
    static u64 sec;
    if(now / 50 != sec){ sec = now / 50; ui_redraw(); }            /* progress and signal move on their own */
}

/* Which server turns site names into addresses. Some networks' servers refuse some sites. */
static void dns_apply(void){
    u32 ip = 0;
    if(net_parse_ip(dns_text, &ip) != 0 || !ip){ dns_msg = "That is not an address like 1.1.1.1"; return; }
    net_dns_choose(ip);
    dns_msg = "Using your address now.";
}

static void page_network(ctx_t *c){
    network_status(c);
    page_wifi(c);
    heading(c, "DNS SERVER");
    static const char *name[] = { "Automatic", "Cloudflare", "Google", "AdGuard unfiltered" };
    u32 addr[4] = { 0, IP(1,1,1,1), IP(8,8,8,8), IP(94,140,14,140) };
    u32 chosen = net_dns_chosen(), w = c->pane.w - 4;
    int listed = 0;
    for(int i = 0; i < 4; i++){
        rect_t r = take(c, 52);
        int on = chosen == addr[i];
        listed |= on;
        if(c->mode == M_DRAW && seen(c, r)){
            char ip[40] = "";
            if(addr[i]) ui_ip(ip, addr[i]);
            else if(net_dns_auto()) ui_ip(ip, net_dns_auto());
            ui_rrect(r.x, r.y, w, 46, 12, on ? C_CARD_HI : C_CARD);
            ui_disc((int)r.x + 20, (int)r.y + 23, 7, on ? ui_accent() : C_SEP);
            ui_text(r.x + 38, r.y + 15, name[i], C_TEXT, 1);
            ui_text(r.x + w - 14 - ui_text_w(ip, 1), r.y + 15, ip, C_MUTED, 1);
        }
        if(pressed(c, (rect_t){ r.x, r.y, w, 46 })){ net_dns_choose(addr[i]); dns_msg = ""; }
    }
    if(!listed){
        char m[64] = "Using your own: ", ip[40];
        ui_ip(ip, chosen);
        ui_cat(m, ip);
        note(c, m);
    }

    rect_t l = take(c, 22);
    if(c->mode == M_DRAW && seen(c, l)) ui_text(l.x, l.y + 4, "Or type another one", C_MUTED, 1);
    rect_t f = take(c, 44);
    gap(c, 10);
    rect_t box = { f.x, f.y, w, 44 };
    if(c->mode == M_DRAW && seen(c, f)){
        ui_rrect(box.x, box.y, box.w, box.h, 12, dns_typing ? ui_accent() : C_CARD_HI);
        ui_rrect(box.x + 2, box.y + 2, box.w - 4, box.h - 4, 10, C_CARD);
        if(dns_text[0]) ui_text(box.x + 14, box.y + 14, dns_text, C_TEXT, 1);
        else if(!dns_typing) ui_text(box.x + 14, box.y + 14, "9.9.9.9", C_DIM, 1);
        if(dns_typing) ui_fill((rect_t){ box.x + 14 + ui_text_w(dns_text, 1), box.y + 12, 2, 20 }, ui_accent());
    }
    if(pressed(c, box)){
        dns_typing = 1;
        ui_keyboard_show(1);
        content_h += 320;                                    /* so the next draw keeps the scroll */
        scroll += (int)box.y - (int)c->pane.y - 80;          /* above the keyboard */
    }
    if(button(c, "Use this address", w < 296 ? w : 296) && dns_text[0]){ wp_stop_typing(); dns_apply(); }
    if(dns_msg[0]) note(c, dns_msg);
    if(dns_typing) gap(c, 320);                             /* room to scroll above the keyboard */
}

/* About: laid out like Android's "About phone": the logo and name, then cards of facts.
 * Tapping the build number 7x unlocks Developer Mode (as on Android). */
static int dev_taps = 0;
#define FACT_H 52

/* one card of label/value rows; returns the row that was clicked, else -1 */
static int card(ctx_t *c, const char *const *label, const char *const *value, int n){
    u32 w = c->pane.w - 4, cw = ui_text_w("m", 1);
    int h = 8, tall[8];
    for(int i = 0; i < n; i++){
        tall[i] = ui_text_w(label[i], 1) + ui_text_w(value[i], 1) + 56 > w;     /* too long: two lines */
        h += tall[i] ? FACT_H + 12 : FACT_H;
    }
    rect_t r = take(c, h);
    gap(c, 12);
    if(c->mode == M_DRAW && seen(c, r)) ui_rrect(r.x, r.y, w, r.h, 16, C_CARD);
    int hit = -1;
    u32 y = r.y + 4;
    for(int i = 0; i < n; i++){
        u32 rh = tall[i] ? FACT_H + 12 : FACT_H;
        rect_t row = { r.x, y, w, rh };
        if(c->mode == M_DRAW && seen(c, row)){
            if(i) ui_fill((rect_t){ r.x + 16, y, w - 32, 1 }, C_SEP);
            if(tall[i]){
                char v[64];
                u32 fit = (w - 32) / cw;
                if(fit > sizeof v - 1) fit = sizeof v - 1;
                ui_copy(v, value[i], fit + 1);
                if(ui_len(value[i]) > fit && fit > 2){ v[fit - 1] = '.'; v[fit - 2] = '.'; }
                ui_text(r.x + 16, y + 12, label[i], C_MUTED, 1);
                ui_text(r.x + 16, y + 36, v, C_TEXT, 1);
            } else {
                ui_text(r.x + 16, y + 18, label[i], C_MUTED, 1);
                ui_text(r.x + w - 16 - ui_text_w(value[i], 1), y + 18, value[i], C_TEXT, 1);
            }
        }
        if(pressed(c, row)) hit = i;
        y += rh;
    }
    return hit;
}

static void centred(ctx_t *c, const char *t, u32 color, u32 scale, int h){
    rect_t r = take(c, h);
    if(c->mode == M_DRAW && seen(c, r)) ui_text(r.x + (r.w - ui_text_w(t, scale)) / 2, r.y + 4, t, color, scale);
}

static void page_about(ctx_t *c){
    int size = c->pane.h < 520 ? 80 : 112;
    rect_t top = take(c, size + 8);
    if(c->mode == M_DRAW && seen(c, top)) ui_logo((int)(top.x + (top.w - (u32)size) / 2), (int)top.y + 4, size);
    centred(c, "Am-Droid", C_TEXT, 3, 52);
    centred(c, ui_portrait() ? "Am-Droid Phone" : "Am-Droid Desktop", C_MUTED, 1, 32);

    {
        const char *l[] = { "OS version", "Device ID" };
        const char *v[] = { AMDROID_VERSION, dev_id() };
        card(c, l, v, 2);
    }
    {
        const char *l[] = { "Processor", "Memory", "Storage", "Screen" };
        const char *v[] = { dev_cpu(), dev_memory(), dev_storage(), dev_screen() };
        card(c, l, v, 4);
    }
    {
        char up[12];
        ui_uptime(up, timer_ticks());
        const char *l[] = { "Build number", "Up time" };
        const char *v[] = { ui_prefs.dev_mode ? AMDROID_VERSION " (developer)" : AMDROID_VERSION, up };
        if(card(c, l, v, 2) == 0){
            if(ui_prefs.dev_mode){ /* already on */ }
            else if(++dev_taps >= 7){ ui_prefs.dev_mode = 1; dev_taps = 0; changed(); }
            else changed();
        }
    }
    heading(c, "SYSTEM UPDATE");
    { char uv[32];
      if(update_available(uv, sizeof uv)){ char m[96] = "Version "; ui_cat(m, uv); ui_cat(m, " is ready to download."); note(c, m); }
      else note(c, update_status()); }
    gap(c, 6);
    if(toggle(c, update_auto() ? "Automatic updates: on" : "Automatic updates: off", update_auto())){ update_set_auto(!update_auto()); changed(); }
    gap(c, 6);
    if(button(c, "Check for updates now", 240)) upd_pending = 2;
    note(c, "Checks GitHub once a day and when the network comes up. A new kernel is staged on the USB stick's update volume and boots at the next restart.");
    gap(c, 8);
    if(ui_prefs.dev_mode) note(c, "Developer Mode is on. See the Developer page.");
    else if(dev_taps >= 4) note(c, "You are now close to being a developer!");
    else if(dev_taps > 0){ char m[48] = "Tap Build number "; char n[8]; ui_num((u32)(7 - dev_taps), n); ui_cat(m, n); ui_cat(m, " more times."); note(c, m); }
    note(c, "A phone and desktop OS written from scratch. 64-bit kernel.");
}

#ifdef PHONE
const char *lk_method_name(void); void lk_start_change(void); void ph_lock_now(void);   /* lockscreen.c / phone.c */
#endif
/* Lock: the touch build's lock screen (PIN, pattern, password) */
static void page_lock(ctx_t *c){
    heading(c, "LOCK SCREEN");
#ifdef PHONE
    char m[48] = "Current lock: "; ui_cat(m, lk_method_name());
    note(c, m);
    gap(c, 8);
    if(button(c, "Change lock", 200)) lk_start_change();
    note(c, "You confirm your current lock first.");
    gap(c, 10);
    if(button(c, "Lock now", 200)) ph_lock_now();
#else
    note(c, "Only the touch build has a lock screen.");
#endif
}

/* Developer: the Android-style root / unlock toggles that reveal the Terminal. */
static void page_developer(ctx_t *c){
    heading(c, "DEVELOPER OPTIONS");
    note(c, "Developer Mode is on. Tasks is on the home screen.");
    gap(c, 6);
    if(toggle(c, ui_prefs.dev_root ? "Rooted: on" : "Rooted: off", ui_prefs.dev_root)){ ui_prefs.dev_root = !ui_prefs.dev_root; changed(); }
    if(toggle(c, ui_prefs.dev_unlock ? "OEM unlocked: on" : "OEM unlocked: off", ui_prefs.dev_unlock)){ ui_prefs.dev_unlock = !ui_prefs.dev_unlock; changed(); }
    note(c, (ui_prefs.dev_root && ui_prefs.dev_unlock) ? "Terminal is now on the home screen."
                                                       : "Turn on Rooted + OEM unlocked to show the Terminal.");
    gap(c, 10);
    /* AMD, the debug bridge (like Android's USB debugging): a computer on the network may ask to control this device */
    if(toggle(c, amd_enabled() ? "AMD debugging: on" : "AMD debugging: off", amd_enabled())) amd_set_enabled(!amd_enabled());
    note(c, amd_enabled() ? "A computer can connect on port 5555. It has to prove its key, and this screen asks first."
                          : "Lets a computer on the network use the amd tool (shell, screenshots, files). Off by default.");
    if(amd_keys() > 0 && button(c, "Revoke debugging authorizations", 330)) amd_revoke_all();
    gap(c, 14);
    {
        static const char *arena[] = { "2 MB", "8 MB", "16 MB", "32 MB", "64 MB", "90 MB" };
        static const int arenav[] = { 2, 8, 16, 32, 64, 90 };
        int cur = 5;
        for(int i = 0; i < 6; i++) if(arenav[i] == ui_prefs.arena_mb) cur = i;
        int r;
        if((r = segmented(c, "Fuss app heap", arena, 6, cur)) >= 0){ ui_prefs.arena_mb = arenav[r]; fz_task_arena_mb = arenav[r]; changed(); }
        note(c, "Heap given to each windowed Fuss app. A bigger heap stops 'out of memory' in large apps; it applies to apps opened after the change.");
    }
    gap(c, 14);
    if(button(c, "Turn off Developer Mode", 230)){ ui_prefs.dev_mode = ui_prefs.dev_root = ui_prefs.dev_unlock = 0; page = P_ABOUT; scroll = 0; changed(); }
}


/* a one-line text box; 1 when it was tapped (the caller gives it the keyboard) */
static int textbox(ctx_t *c, const char *text, const char *hint, int typing){
    rect_t f = take(c, 44);
    gap(c, 10);
    u32 w = c->pane.w - 4;
    rect_t box = { f.x, f.y, w, 44 };
    if(c->mode == M_DRAW && seen(c, f)){
        ui_rrect(box.x, box.y, box.w, box.h, 12, typing ? ui_accent() : C_CARD_HI);
        ui_rrect(box.x + 2, box.y + 2, box.w - 4, box.h - 4, 10, C_CARD);
        u32 room = (box.w - 28) / 8, n = ui_len(text);
        const char *shown = text + (n > room ? n - room : 0);        /* the end, where the cursor is */
        if(text[0]) ui_text(box.x + 14, box.y + 14, shown, C_TEXT, 1);
        else if(!typing) ui_text(box.x + 14, box.y + 14, hint, C_DIM, 1);
        if(typing) ui_fill((rect_t){ box.x + 14 + ui_text_w(shown, 1), box.y + 12, 2, 20 }, ui_accent());
    }
    if(pressed(c, box)){
        scroll += (int)f.y - (int)c->pane.y - 60;        /* lift it clear of the keyboard that is about to open */
        if(scroll < 0) scroll = 0;
        return 1;
    }
    return 0;
}

/* ---- Calls: this device's number, the recovery code, blocked numbers ---- */
static int rec_show = 0;                     /* the recovery code is on screen */
static int forget_ask = 0;                   /* "make a new number" was tapped once */
static char calls_msg[96];
static void calls_say(const char *m){ ui_copy(calls_msg, m, sizeof calls_msg); }

static void page_calls(ctx_t *c){
    u32 bw = c->pane.w < 300 ? c->pane.w - 4 : 296;
    char num[16];
    ident_number_text(num);
    heading(c, "YOUR NUMBER");
    rect_t big = take(c, 48);
    if(c->mode == M_DRAW && seen(c, big)){
        int none = ident_number() == 0;
        ui_text(big.x + 2, big.y + 8, none ? "No number yet" : num, none ? C_MUTED : C_TEXT, none ? 2 : 3);
    }
    note(c, tel_service_text());
    if(!tel_service_configured()) note(c, "This build has no calling server. Put yours in config/services.conf and rebuild, or type: amtel server <host>");
    if(!ident_persistent()) note(c, "This is a guest: there is no disk to keep your number on, so it is lost when you turn off.");
    if(ident_number() && button(c, "Copy number", bw)){
        char d[10];
        u32 n = ident_number();
        for(int i = 8; i >= 0; i--){ d[i] = (char)('0' + n % 10); n /= 10; }
        d[9] = 0;
        clip_set(d, 9);
        calls_say("Number copied.");
    }
    note(c, "People call you on this number. The calls are private: only the two phones can hear them.");
    {
        const char *l[] = { "Device ID" };
        const char *v[] = { ident_id() };
        card(c, l, v, 1);
    }

    heading(c, "RECOVERY CODE");
    note(c, "If this phone is lost or wiped, the code gives you the same number back on a new one. Keep it somewhere safe and private: anyone who has it can be you.");
    if(!rec_show){
        if(button(c, "Show recovery code", bw)) rec_show = 1;
    } else {
        char code[48];
        ident_recovery_code(code);
        rect_t r = take(c, 78);
        if(c->mode == M_DRAW && seen(c, r)){
            ui_rrect(r.x, r.y, r.w - 4, r.h, 12, C_CARD);
            char l1[24], l2[24];
            for(int i = 0; i < 19; i++){ l1[i] = code[i]; l2[i] = code[20 + i]; }
            l1[19] = l2[19] = 0;
            ui_text(r.x + 14, r.y + 14, l1, C_TEXT, 2);
            ui_text(r.x + 14, r.y + 44, l2, C_TEXT, 2);
        }
        gap(c, 10);
        if(button(c, "Copy code", bw)){ clip_set(code, ui_len(code)); calls_say("Recovery code copied. It stays on the clipboard until you copy something else or restart."); }
        if(button(c, "Hide code", bw)) rec_show = 0;
    }

    heading(c, "USE ANOTHER NUMBER");
    note(c, "Type or paste a recovery code to take over that number on this phone. This phone's own number is replaced.");
    if(textbox(c, rec_text, "XXXX-XXXX-XXXX-...", rec_typing)){ rec_typing = 1; ui_keyboard_show(1); }
    if(button(c, "Restore", 140)){
        wp_stop_typing();
        if(ident_recover(rec_text) == 0){
            rec_text[0] = 0; rec_show = 0;
            tel_identity_changed();
            calls_say("Restored. Signing in again to get the number back...");
        } else calls_say("That is not a recovery code. Check it and try again.");
    }
    if(rec_typing) gap(c, 300);

    heading(c, "BLOCKED NUMBERS");
    int nb = tel_blocked_count();
    if(!nb) note(c, "No one is blocked. Block a number from its call in the Phone app.");
    for(int i = 0; i < nb; i++){
        rect_t r = take(c, 52);
        const char *b = tel_blocked(i), *name = tel_name_for(b);
        char f[16];
        for(int k = 0, o = 0; k < 9; k++){ if(k == 3 || k == 6) f[o++] = '-'; f[o++] = b[k]; f[o] = 0; }
        rect_t un = { r.x + r.w - 128, r.y + 6, 120, 40 };
        if(c->mode == M_DRAW && seen(c, r)){
            ui_rrect(r.x, r.y + 2, r.w - 4, 48, 12, C_CARD);
            ui_text(r.x + 14, r.y + (name[0] ? 8 : 18), f, C_TEXT, 1);
            if(name[0]) ui_text(r.x + 14, r.y + 28, name, C_MUTED, 1);
            ui_rrect(un.x, un.y, un.w, un.h, 10, C_CARD_HI);
            ui_text(un.x + (un.w - ui_text_w("Unblock", 1)) / 2, un.y + 12, "Unblock", C_TEXT, 1);
        }
        if(pressed(c, un)){ tel_unblock(b); calls_say("Unblocked. Their calls come through again."); return; }
    }

    heading(c, "START OVER");
    note(c, "A new number: this phone gets a new identity and a new number. The old one is gone for good unless you wrote its recovery code down.");
    if(button(c, forget_ask ? "Tap again to confirm" : "Make a new number", bw)){
        if(!forget_ask) forget_ask = 1;
        else {
            forget_ask = 0; rec_show = 0;
            ident_forget();
            tel_identity_changed();
            calls_say("Done. Signing in as a new number...");
        }
    }
    if(calls_msg[0]) note(c, calls_msg);
}

/* ---- Notification history ---- */
static int nh_filter = 0;                    /* 0 all, 1 calls, 2 everything else */
static int nh_confirm = 0;
static const char *MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static int dig(const char *s, int n){ int v = 0; while(n--) v = v * 10 + (*s++ - '0'); return v; }
/* "Today", "Yesterday" or "6 Dec 2026" for a YYYYMMDD... stamp */
static void day_label(const char *w, char *out, u32 cap){
    rtc_time_t t;
    clock_display_time(&t);
    int y = dig(w, 4), m = dig(w + 4, 2), d = dig(w + 6, 2);
    if(y == t.year && m == t.month && d == t.day){ ui_copy(out, "Today", cap); return; }
    static const int dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int py = t.year, pm = t.month, pd = t.day - 1;
    if(pd < 1){ pm--; if(pm < 1){ pm = 12; py--; } pd = dim[pm - 1] + (pm == 2 && py % 4 == 0 ? 1 : 0); }
    if(y == py && m == pm && d == pd){ ui_copy(out, "Yesterday", cap); return; }
    char n[8];
    ui_num((u32)d, n); ui_copy(out, n, cap); ui_cat(out, " ");
    ui_cat(out, MON[(m >= 1 && m <= 12 ? m : 1) - 1]);
    ui_cat(out, " "); ui_num((u32)y, n); ui_cat(out, n);
}
static int nh_match(const nlog_t *e){
    int call = ui_streq(e->app, "Phone");
    return nh_filter == 0 || (nh_filter == 1 && call) || (nh_filter == 2 && !call);
}

static void page_notiflog(ctx_t *c){
    static const char *flt[] = { "All", "Calls", "Other" };
    int r;
    note(c, "Everything that was announced, kept after a restart. Clearing the notification panel does not remove it from here.");
    if((r = segmented(c, 0, flt, 3, nh_filter)) >= 0) nh_filter = r;
    int total = nlog_count(), shown = 0;
    char last_day[9] = "";
    for(int i = 0; i < total; i++){
        const nlog_t *e = nlog_at(i);
        if(!e || !nh_match(e)) continue;
        shown++;
        char day[9];
        for(int k = 0; k < 8; k++) day[k] = e->when[k];
        day[8] = 0;
        if(!ui_streq(day, last_day)){
            ui_copy(last_day, day, sizeof last_day);
            char lab[24];
            day_label(e->when, lab, sizeof lab);
            rect_t h = take(c, 30);
            if(c->mode == M_DRAW && seen(c, h)) ui_text(h.x + 2, h.y + 12, lab, ui_accent(), 1);
        }
        rect_t row = take(c, 66);
        if(c->mode == M_DRAW && seen(c, row)){
            ui_rrect(row.x, row.y + 2, row.w - 4, 62, 12, C_CARD);
            u32 room = (row.w - 28) / 8;
            char line[80], tm[8] = { e->when[8], e->when[9], ':', e->when[10], e->when[11], 0 };
            ui_text(row.x + row.w - 4 - 14 - ui_text_w(tm, 1), row.y + 10, tm, C_DIM, 1);
            ui_copy(line, e->app, sizeof line);
            ui_text(row.x + 14, row.y + 10, line, C_MUTED, 1);
            ui_copy(line, e->title, sizeof line);
            if(ui_len(line) > room){ line[room - 2] = '.'; line[room - 1] = '.'; line[room] = 0; }
            ui_text(row.x + 14, row.y + 28, line, C_TEXT, 1);
            ui_copy(line, e->body, sizeof line);
            if(ui_len(line) > room){ line[room - 2] = '.'; line[room - 1] = '.'; line[room] = 0; }
            ui_text(row.x + 14, row.y + 46, line, C_MUTED, 1);
        }
    }
    if(!shown){ gap(c, 6); note(c, total ? "Nothing of that kind." : "No notifications yet."); }
    if(total){
        gap(c, 10);
        if(button(c, nh_confirm ? "Tap again to clear" : "Clear history", 220)){
            if(!nh_confirm) nh_confirm = 1; else { nlog_clear(); ui_hist_clear(); nh_confirm = 0; }
        }
    }
}

/* ---- Clipboard ---- */
static void page_clip(ctx_t *c){
    note(c, "Copy with Ctrl+C or the keyboard's Copy key, paste with Ctrl+V or Paste. It is only on this phone and is emptied when it restarts.");
    int n = clip_count();
    if(!n) note(c, "Nothing copied yet.");
    for(int i = 0; i < n; i++){
        rect_t row = take(c, 56);
        rect_t del = { row.x + row.w - 52, row.y + 8, 44, 40 };
        if(c->mode == M_DRAW && seen(c, row)){
            ui_rrect(row.x, row.y + 2, row.w - 4, 52, 12, i == 0 ? C_CARD_HI : C_CARD);
            const char *t = clip_get(i);
            u32 room = (row.w - 80) / 8;
            char line[80];
            u32 k = 0;
            for(; t[k] && k < room && k + 1 < sizeof line; k++) line[k] = t[k] == '\n' ? ' ' : t[k];
            line[k] = 0;
            if(t[k] && k >= 2){ line[k - 1] = '.'; line[k - 2] = '.'; }
            ui_text(row.x + 14, row.y + 12, line, C_TEXT, 1);
            ui_text(row.x + 14, row.y + 32, i == 0 ? "Pasted next" : "Tap to put on top", C_DIM, 1);
            ui_text(del.x + 14, del.y + 12, "x", C_MUTED, 1);
        }
        if(pressed(c, del)){ clip_remove(i); return; }
        if(pressed(c, row)){ clip_use(i); return; }
    }
    if(n){ gap(c, 10); if(button(c, "Clear clipboard", 220)) clip_clear(); }
}

static void page_body(ctx_t *c){
    next_id = 0;
    c->y = 0;
    switch(page){
        case P_APPEARANCE: page_appearance(c); break;
        case P_ISLAND: page_island(c); break;
        case P_DOCK: page_dock(c); break;
        case P_WIDGETS: page_widgets(c); break;
        case P_SOUND: page_sound(c); break;
        case P_BROWSER: page_browser(c); break;
        case P_NETWORK: page_network(c); break;
        case P_ABOUT: page_about(c); break;
        case P_LOCK: page_lock(c); break;
        case P_CALLS: page_calls(c); break;
        case P_NOTIFLOG: page_notiflog(c); break;
        case P_CLIP: page_clip(c); break;
        case P_DEVELOPER: page_developer(c); break;
    }
}

static rect_t pane_of(rect_t b){
#ifdef PHONE
    return (rect_t){ b.x + 12, b.y + PH_TITLE_H, b.w - 32, b.h - PH_TITLE_H };   /* under the page's name */
#else
    u32 sw = (u32)side_w(b);
    return (rect_t){ b.x + sw + 20, b.y, b.w - sw - 20 - 10, b.h };
#endif
}
#ifndef PHONE
/* the rows close up in a short window (800x600), so the last pages stay reachable */
static rect_t page_rect(rect_t b, int i){
    u32 step = b.h / (u32)dk_rows();
    if(step > 46) step = 46;
    return (rect_t){ b.x, b.y + (u32)i * step, (u32)side_w(b) - 6, step - 4 };
}
#endif

static void clamp_scroll(rect_t pane){
    int max = content_h - (int)pane.h + 8;
    if(max < 0) max = 0;
    if(scroll > max) scroll = max;
    if(scroll < 0) scroll = 0;
}

static void s_draw(rect_t b, int focused){
    (void)focused;
#ifdef PHONE
    if(in_list){
        ph_list_scroll(b, 0);
        fb_set_clip(b.x, b.y, b.w, b.h);
        for(int i = 0; i < ph_rows(); i++){
            rect_t r = ph_row(b, i);
            ui_rrect(r.x, r.y, r.w, r.h, 16, C_CARD);
            u32 pad = r.h >= 76 ? 14 : (r.h - 52) / 2;
            ui_text(r.x + 22, r.y + pad, PH_ROW[i].name, C_TEXT, UI_SCALE);
            ui_text(r.x + 22, r.y + r.h - pad - 16, PH_ROW[i].sub, C_MUTED, 1);
            int cx = (int)(r.x + r.w) - 32, cy = (int)(r.y + r.h / 2);     /* the > */
            ui_line(cx, cy - 9, cx + 9, cy, 3, C_DIM);
            ui_line(cx + 9, cy, cx, cy + 9, 3, C_DIM);
        }
        return;
    }
    for(int i = 0; i < PH_NROW; i++)
        if(PH_ROW[i].page == page) ui_text(b.x + 12, b.y + 12, PH_ROW[i].name, C_TEXT, 3);
    if(page == P_ISLAND) ui_text(b.x + 12, b.y + 12, "Notifications", C_TEXT, 3);   /* the panel's Manage */
#else
    /* the page list */
    for(int i = 0; i < dk_rows(); i++){
        rect_t r = page_rect(b, i);
        if(DK_ROW[i].page == page){
            ui_rrect(r.x, r.y, r.w, r.h, 12, C_CARD_HI);
            ui_rrect(r.x + 6, r.y + (r.h - 20) / 2, 4, 20, 2, ui_accent());
        }
        ui_text(r.x + 20, r.y + (r.h - 16) / 2, DK_ROW[i].name, DK_ROW[i].page == page ? C_TEXT : C_MUTED, 1);
    }
    ui_fill((rect_t){ b.x + (u32)side_w(b) + 6, b.y, 1, b.h }, C_SEP);
#endif

    ctx_t c = { .pane = pane_of(b), .mode = M_DRAW };
    clamp_scroll(c.pane);
    fb_set_clip(c.pane.x - 4, c.pane.y, c.pane.w + 14, c.pane.h);       /* the page scrolls inside its pane */
    page_body(&c);
    content_h = c.y;
    clamp_scroll(c.pane);
    if(content_h > (int)c.pane.h){                                       /* the scroll bar */
        u32 th = (u32)((int)c.pane.h * (int)c.pane.h / content_h);
        if(th < 24) th = 24;
        int max = content_h - (int)c.pane.h + 8;
        u32 ty = max > 0 ? (u32)(((int)c.pane.h - (int)th) * scroll / max) : 0;
        ui_rrect(c.pane.x + c.pane.w + 2, c.pane.y + ty, 4, th, 2, C_CARD_HI);
    }
    fb_set_clip(b.x, b.y, b.w, b.h);
}

static void s_click(rect_t b, int x, int y){
    wp_stop_typing();                       /* a click in the field raises it again */
#ifdef PHONE
    if(in_list){
        for(int i = 0; i < ph_rows(); i++)
            if(ui_contains(ph_row(b, i), x, y)){ page = PH_ROW[i].page; scroll = 0; in_list = 0; ui_redraw(); }
        return;
    }
#else
    for(int i = 0; i < dk_rows(); i++)
        if(ui_contains(page_rect(b, i), x, y)){ if(page != DK_ROW[i].page){ page = DK_ROW[i].page; scroll = 0; } return; }
#endif
    ctx_t c = { .pane = pane_of(b), .mode = M_CLICK, .cx = x, .cy = y };
    page_body(&c);
}

/* The pointer moved over the window: a slider that is held follows it. */
static void s_move(rect_t b, int x, int y){
    if(drag_id < 0) return;
    if(!(ui_mouse_held() & 1) || x < 0){ drag_id = -1; ui_redraw(); return; }
    ctx_t c = { .pane = pane_of(b), .mode = M_DRAG, .cx = x, .cy = y };
    page_body(&c);
    ui_redraw();
}

static void s_scroll(rect_t b, int x, int y, int dz){
    (void)x; (void)y;
#ifdef PHONE
    if(in_list){ ph_list_scroll(b, dz * 48); return; }
#endif
    scroll += dz * 48;
    clamp_scroll(pane_of(b));
}

/* A finger: the pane follows it pixel for pixel. */
static void s_scroll_px(rect_t b, int x, int y, int dy){
    (void)x; (void)y;
#ifdef PHONE
    if(in_list){ ph_list_scroll(b, dy); return; }
#endif
    scroll += dy;
    clamp_scroll(pane_of(b));
}

#ifdef PHONE
static int s_back(void){
    if(in_list) return 0;
    in_list = 1; drag_id = -1; rec_show = forget_ask = nh_confirm = 0; calls_msg[0] = 0;
    wp_stop_typing();
    ui_redraw();
    return 1;
}
/* closed from the open-apps screen: the next visit starts at the list */
static void s_close(void){ in_list = 1; drag_id = -1; scroll = 0; rec_show = forget_ask = nh_confirm = 0; wp_stop_typing(); wp_list = 0; }
#endif

static int s_key(int c){
    if(rec_typing && page == P_CALLS){
        u32 n = ui_len(rec_text);
        if(c == 27) wp_stop_typing();
        else if(c == '\n' || c == '\r'){ wp_stop_typing(); }
        else if(c == '\b' || c == 0x7F){ if(n) rec_text[n - 1] = 0; }
        else if(((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-') && n + 1 < sizeof rec_text){ rec_text[n] = (char)c; rec_text[n + 1] = 0; }
        return 1;
    }
#ifdef PHONE
    if(city_typing && page == P_WIDGETS){
        u32 n = ui_len(city_text);
        if(c == 27) wp_stop_typing();
        else if(c == '\n' || c == '\r'){ wp_stop_typing(); if(city_text[0]){ wx_set_city(city_text); city_text[0] = 0; } }
        else if(c == '\b' || c == 0x7F){ if(n) city_text[n - 1] = 0; }
        else if(c >= 32 && c < 127 && n + 1 < sizeof city_text){ city_text[n] = (char)c; city_text[n + 1] = 0; }
        return 1;
    }
#endif
    if(wf_typing && page == P_NETWORK){
        u32 n = ui_len(wf_pass);
        if(c == 27) wp_stop_typing();
        else if(c == '\n' || c == '\r'){ wp_stop_typing(); if(wf_sel[0]) wf_join(wf_sel, wf_pass); }
        else if(c == '\b' || c == 0x7F){ if(n) wf_pass[n - 1] = 0; }
        else if(c >= 32 && c < 127 && n + 1 < sizeof wf_pass){ wf_pass[n] = (char)c; wf_pass[n + 1] = 0; }
        return 1;
    }
    if(dns_typing && page == P_NETWORK){
        u32 n = ui_len(dns_text);
        if(c == 27) wp_stop_typing();
        else if(c == '\n' || c == '\r'){ wp_stop_typing(); if(dns_text[0]) dns_apply(); }
        else if(c == '\b' || c == 0x7F){ if(n) dns_text[n - 1] = 0; }
        else if(((c >= '0' && c <= '9') || c == '.') && n + 1 < sizeof dns_text){ dns_text[n] = (char)c; dns_text[n + 1] = 0; }
        return 1;
    }
    if(wp_typing && page == P_APPEARANCE){
        u32 n = ui_len(wp_url);
        if(c == 27) wp_stop_typing();
        else if(c == '\n' || c == '\r'){
            wp_stop_typing();
            if(wp_url[0]){ ui_copy(wp_msg, "Getting the picture...", sizeof wp_msg); wp_pending = 3; }
        }
        else if(c == '\b' || c == 0x7F){ if(n) wp_url[n - 1] = 0; }
        else if(c > 32 && c < 127 && n + 1 < sizeof wp_url){ wp_url[n] = (char)c; wp_url[n + 1] = 0; }
        return 1;
    }
#ifdef PHONE
    if(c == 27) return s_back();
#else
    if(c == KEY_DOWN){ int i = dk_index(page); if(i >= 0 && i < dk_rows() - 1){ page = DK_ROW[i + 1].page; scroll = 0; } return 1; }
    if(c == KEY_UP){ int i = dk_index(page); if(i > 0){ page = DK_ROW[i - 1].page; scroll = 0; } return 1; }
#endif
    if(c == KEY_PGDN){ scroll += 240; return 1; }
    if(c == KEY_PGUP){ scroll -= 240; if(scroll < 0) scroll = 0; return 1; }
    if(c == 'a' || c == 'A'){ ui_anim_on = !ui_anim_on; ui_prefs.anim_on = ui_anim_on; ui_prefs_changed(); return 1; }
    if(c == 'w' || c == 'W'){ ui_wall_set((ui_wall_index() + 1) % ui_wall_count()); return 1; }
    return 0;
}

/* the download that was asked for, and the up time ticking on the About page */
static void s_tick(void){
    static u64 second = 0;
    wf_tick();
    if(upd_pending && --upd_pending == 0){ update_cmd("now"); ui_redraw(); }
    if(wp_pending && --wp_pending == 0){ wp_download(); ui_redraw(); }
    u64 now = timer_ticks() / 100;
    if(now != second){ second = now; if(page == P_ABOUT || page == P_WIDGETS) ui_redraw(); }
}

/* Copy and paste in whichever field has the keyboard */
static int s_clip(int op, char *buf, u32 cap){
    char *f = 0;
    if(rec_typing && page == P_CALLS) f = rec_text;
    else if(wf_typing && page == P_NETWORK) f = wf_pass;
    else if(dns_typing && page == P_NETWORK) f = dns_text;
    else if(wp_typing && page == P_APPEARANCE) f = wp_url;
#ifdef PHONE
    else if(city_typing && page == P_WIDGETS) f = city_text;
#endif
    if(!f) return 0;
    if(op == CLIP_CAN_PASTE) return 1;
    u32 n = ui_len(f);
    if(!n) return 0;
    if(n > cap - 1) n = cap - 1;
    for(u32 i = 0; i < n; i++) buf[i] = f[i];
    buf[n] = 0;
    if(op == CLIP_CUT) f[0] = 0;
    return (int)n;
}

const app_t app_settings = {
    .clip = s_clip,
    .name = "Settings",
    .icon = UI_ICO_SETTINGS,
    .open = NULL,
#ifdef PHONE
    .close = s_close,
    .back = s_back,
#else
    .close = wp_stop_typing,
#endif
    .draw = s_draw,
    .key = s_key,
    .click = s_click,
    .move = s_move,
    .scroll = s_scroll,
    .scroll_px = s_scroll_px,
    .tick = s_tick,
};
