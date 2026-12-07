/* Files: browse the disk, open folders, read text files, look at pictures. */
#include "amdroid/ui.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/keyboard.h"
#include "amdroid/fb.h"
#include "amdroid/img.h"
#include "amdroid/usb.h"

#define NAME_LEN   15
#define PATH_LEN   120
#define FILE_MAX   64
#define VIEW_LINES 4096
#define VIEW_BYTES (64 * 1024)

typedef struct { char name[NAME_LEN + 1]; u32 size; int is_dir; } entry_t;

static char path[PATH_LEN];          /* current folder, "" is the root */
static entry_t ents[FILE_MAX];
static int nents = 0, sel = 0, top = 0;
static rect_t last_body;            /* the body from the last draw, for key handling */

static void viewer_close(void);
static void load(void);

/* The boot disk and a stick the user brought share the one mounted volume; this switches
   between them. A stick is always mounted read-only, so browsing cannot change it. */
static void switch_volume(void){
    if(fat32_usb_mounted()){
        if(fat32_mount_boot() != 0){ ui_msg_set("Cannot go back to the disk."); return; }
    } else {
        viewer_close();
        if(fat32_mount_usb_any(1) != 0){
            ui_msg_set("No USB stick with a FAT32 volume is plugged in.");
            return;
        }
    }
    path[0] = 0;
    load();
}

/* viewer */
static char *vbuf = NULL;
static u32 vlen = 0, vsize = 0;
static u32 vstarts[VIEW_LINES];
static int vnlines = 0, vtop = 0, vbinary = 0;
static char vname[NAME_LEN + 1];

/* picture viewer: the picture scaled down to the window */
#define PIC_BYTES (8u * 1024 * 1024)
static u32 *vpic = NULL;
static u32 pic_w, pic_h, pic_fw, pic_fh;     /* the preview's size, and the file's */
static char pic_path[PATH_LEN + NAME_LEN + 2];

static void ent_cb(const char *name, int is_dir, u32 size){
    if(nents >= FILE_MAX) return;
    entry_t *e = &ents[nents++];
    ui_copy(e->name, name, NAME_LEN + 1);
    e->is_dir = is_dir;
    e->size = size;
}

static void load(void){
    nents = 0; sel = 0; top = 0;
    fat32_list_path(path, ent_cb);
}

static void move(int d, int rows){
    if(nents == 0) return;
    sel += d;
    if(sel < 0) sel = 0;
    if(sel > nents - 1) sel = nents - 1;
    if(sel < top) top = sel;
    if(sel >= top + rows) top = sel - rows + 1;
}

static void up(void){
    int n = (int)ui_len(path);
    if(n == 0) return;
    int start = n;
    while(start > 0 && path[start - 1] != '/') start--;
    char child[NAME_LEN + 1];
    ui_copy(child, path + start, sizeof child);
    if(start > 0) start--;
    path[start] = 0;
    load();
    for(int i = 0; i < nents; i++)
        if(ui_streq(ents[i].name, child)){
            sel = i;
            top = i >= ui_list_rows(last_body) ? i - ui_list_rows(last_body) + 1 : 0;
            break;
        }
}

static void viewer_close(void){
    if(vbuf) kfree(vbuf);
    vbuf = NULL; vlen = 0; vnlines = 0; vtop = 0;
    if(vpic) kfree(vpic);
    vpic = NULL;
}

static int is_picture(const char *name){
    static const char *ext[] = { ".PNG", ".JPG", ".JPE", ".BMP", ".GIF", ".WEB", ".SVG" };
    u32 l = ui_len(name);
    for(u32 e = 0; l > 4 && e < sizeof ext / sizeof ext[0]; e++){
        int same = 1;
        for(int i = 0; i < 4; i++){
            char a = name[l - 4 + i];
            if(a >= 'a' && a <= 'z') a = (char)(a - 32);
            if(a != ext[e][i]) same = 0;
        }
        if(same) return 1;
    }
    return 0;
}

static void picture_open(const char *full, const char *name){
    fat32_file_t f;
    if(fat32_open(full, &f) != 0){ ui_msg_set("Cannot read that file."); return; }
    u32 size = f.size;
    u8 *data = size && size <= PIC_BYTES ? kmalloc(size) : NULL;
    int ok = data && fat32_read_at(&f, 0, data, size) == (int)size;
    fat32_close(&f);
    if(!ok){
        if(data) kfree(data);
        ui_msg_set(size > PIC_BYTES ? "That picture is too large (8 MB at most)." : "Cannot read that file.");
        return;
    }
    u32 aw = last_body.w, ah = last_body.h > 2 * UI_BTN_H + 40 ? last_body.h - 2 * UI_BTN_H - 40 : 64;
    u32 *px = NULL, w = 0, h = 0;
    const char *why = img_decode(data, size, aw, ah, &px, &w, &h, &pic_fw, &pic_fh);
    kfree(data);
    if(why){ ui_notify(-1, "Cannot show that picture", why); return; }
    /* as large as fits the window, never larger than it is */
    u32 tw = w, th = h;
    if(tw > aw){ th = (u32)((u64)th * aw / tw); tw = aw; }
    if(th > ah){ tw = (u32)((u64)tw * ah / th); th = ah; }
    if(!tw) tw = 1;
    if(!th) th = 1;
    vpic = kmalloc((u64)tw * th * 4);
    if(vpic){ img_scale(px, w, h, vpic, tw, th, 1, 0x0E1215); pic_w = tw; pic_h = th; }
    kfree(px);
    if(!vpic){ ui_msg_set("Out of memory."); return; }
    ui_copy(pic_path, full, sizeof pic_path);
    ui_copy(vname, name, sizeof vname);
}

static void viewer_open(const char *name){
    char full[PATH_LEN + NAME_LEN + 2] = "";
    if(path[0]){ ui_cat(full, path); ui_cat(full, "/"); }
    ui_cat(full, name);

    viewer_close();
    if(is_picture(name)){ picture_open(full, name); return; }
    vbuf = kmalloc(VIEW_BYTES + 1);
    if(!vbuf){ ui_msg_set("Out of memory."); return; }
    u32 size = 0;
    if(fat32_read_path(full, vbuf, VIEW_BYTES, &size) != 0){
        kfree(vbuf); vbuf = NULL;
        ui_msg_set("Cannot read that file.");
        return;
    }
    ui_copy(vname, name, sizeof vname);
    vsize = size;
    vlen = size < VIEW_BYTES ? size : VIEW_BYTES;
    vbinary = 0;
    for(u32 i = 0; i < vlen && i < 512; i++){
        u8 c = (u8)vbuf[i];
        if(c < 9 || (c > 13 && c < 32)){ vbinary = 1; break; }
    }
    vnlines = 0;
    if(!vbinary && vlen > 0){
        vstarts[vnlines++] = 0;
        for(u32 i = 0; i < vlen && vnlines < VIEW_LINES; i++)
            if(vbuf[i] == '\n' && i + 1 < vlen) vstarts[vnlines++] = i + 1;
    }
    vtop = 0;
}

static int viewer_rows(rect_t b){ return ((int)b.h - 64 - UI_BTN_H - 8) / UI_CH; }
static rect_t back_btn(rect_t b){ return ui_button(b, 150); }
static rect_t wall_btn(rect_t b){
    u32 w = b.w < 320 ? b.w : 320;
    return (rect_t){ b.x + (b.w - w) / 2, b.y + b.h - UI_BTN_H, w, UI_BTN_H };
}

/* Moves the viewer by d lines, as far as the text goes. */
static void viewer_scroll(int d){
    int m = vnlines - viewer_rows(last_body);
    vtop += d;
    if(vtop > m) vtop = m;
    if(vtop < 0) vtop = 0;
}

static void activate(void){
    if(nents == 0) return;
    entry_t *e = &ents[sel];
    if(e->is_dir){
        u32 n = ui_len(path);
        if(n + 1 + ui_len(e->name) + 1 > PATH_LEN){
            ui_msg_set("Path is too deep.");
            return;
        }
        if(n > 0) ui_cat(path, "/");
        ui_cat(path, e->name);
        load();
    } else {
        viewer_open(e->name);
    }
}

/* ---- the app interface ---- */

static void f_open(void){
    /* the stick was taken out while Files was closed: go back to the disk */
    if(fat32_usb_mounted() && !usb_disk_present()){
        fat32_mount_boot();
        path[0] = 0;
    }
    load();
}

static void f_close(void){
    viewer_close();
}

static void draw_viewer(rect_t b){
    rect_t bb = back_btn(b);
    ui_rrect(bb.x, bb.y, bb.w, bb.h, 10, C_CARD_HI);
    ui_text(bb.x + (bb.w - ui_text_w("Back", UI_SCALE)) / 2, bb.y + 4, "Back", C_TEXT, UI_SCALE);
    ui_text(b.x, b.y + 4, vname, C_TEXT, UI_SCALE);
    b.y += UI_BTN_H + 8; b.h -= UI_BTN_H + 8;        /* the text goes under that row */
    if(vbinary){
        char m[48] = "(binary file, ", n[12];
        ui_num(vsize, n); ui_cat(m, n); ui_cat(m, " bytes)");
        ui_text(b.x + 16, b.y + 16, m, C_MUTED, UI_SCALE);
    } else if(vnlines == 0){
        ui_text(b.x + 16, b.y + 16, "(empty file)", C_MUTED, UI_SCALE);
    }
    int cols = (int)(b.w - 32) / (int)UI_CW;
    if(cols > 120) cols = 120;
    int rows = viewer_rows(last_body);
    for(int i = 0; i < rows && !vbinary; i++){
        int ln = vtop + i;
        if(ln >= vnlines) break;
        u32 s = vstarts[ln];
        u32 e = (ln + 1 < vnlines) ? vstarts[ln + 1] : vlen;
        char t[124];
        int k = 0;
        for(u32 j = s; j < e && k < cols; j++){
            char c = vbuf[j];
            if(c == '\n' || c == '\r') break;
            if(c == '\t') c = ' ';
            if((u8)c < 32 || (u8)c > 126) c = '.';
            t[k++] = c;
        }
        t[k] = 0;
        ui_text(b.x + 16, b.y + 16 + i * UI_CH, t, C_TEXT, UI_SCALE);
    }
    if(!vbinary && vnlines > 0){
        char foot[80] = "", a[12], c2[12], c3[12];
        ui_num((u32)vtop + 1, a);
        u32 last = (u32)vtop + (u32)rows;
        if(last > (u32)vnlines) last = (u32)vnlines;
        ui_num(last, c2); ui_num((u32)vnlines, c3);
        ui_cat(foot, "Lines "); ui_cat(foot, a);
        ui_cat(foot, "-"); ui_cat(foot, c2); ui_cat(foot, " of "); ui_cat(foot, c3);
        if(vsize > VIEW_BYTES) ui_cat(foot, "  (the first 64 KB of the file)");
        ui_text(b.x, b.y + b.h - 24, foot, C_DIM, 1);
    }
}

/* 1234 -> "1.2 KB" */
static void fmt_size(u32 n, char *out){
    out[0] = 0;
    if(n < 1024){ ui_num(n, out); ui_cat(out, " B"); return; }
    u32 unit = n < 1024 * 1024 ? 1024 : 1024 * 1024;
    u32 whole = n / unit, tenth = (n % unit) * 10 / unit;
    char t[12];
    ui_num(whole, t); ui_cat(out, t);
    if(whole < 100){ ui_cat(out, "."); ui_num(tenth, t); ui_cat(out, t); }
    ui_cat(out, unit == 1024 ? " KB" : " MB");
}

static void draw_picture(rect_t b){
    rect_t bb = back_btn(b);
    ui_rrect(bb.x, bb.y, bb.w, bb.h, 10, C_CARD_HI);
    ui_text(bb.x + (bb.w - ui_text_w("Back", UI_SCALE)) / 2, bb.y + 4, "Back", C_TEXT, UI_SCALE);
    ui_text(b.x, b.y + 4, vname, C_TEXT, UI_SCALE);
    char res[40] = "", n[12];
    ui_num(pic_fw, n); ui_cat(res, n); ui_cat(res, " x "); ui_num(pic_fh, n); ui_cat(res, n); ui_cat(res, " pixels");
    ui_text(b.x, b.y + 36, res, C_MUTED, 1);
    fb_blit_over((i32)(b.x + (b.w - pic_w) / 2), (i32)(b.y + UI_BTN_H + 20), pic_w, pic_h, vpic);
    rect_t w = wall_btn(b);
    ui_rrect(w.x, w.y, w.w, w.h, 10, ui_accent());
    ui_text(w.x + (w.w - ui_text_w("Set as wallpaper", 1)) / 2, w.y + 12, "Set as wallpaper", 0x0A0E12, 1);
}

static rect_t usb_btn(rect_t b){
    rect_t up = ui_button(b, 110);
    return (rect_t){ up.x - 118, up.y, 110, up.h };
}

static void f_draw(rect_t b, int focused){
    (void)focused;
    last_body = b;
    if(vpic){ draw_picture(b); return; }
    if(vbuf){ draw_viewer(b); return; }

    /* where we are, and how much is here */
    char p[PATH_LEN + 4] = "/";
    ui_cat(p, path);
    ui_text(b.x, b.y + 4, p, ui_accent(), UI_SCALE);
    char cnt[24] = "";
    ui_num((u32)nents, cnt);
    ui_cat(cnt, nents == 1 ? " item" : " items");
    ui_text(b.x + ui_text_w(p, UI_SCALE) + 20, b.y + 14, cnt, C_MUTED, 1);
    /* Up: lit when there is a folder above. USB/Disk: show the other volume. */
    rect_t upb = ui_button(b, 110);
    int can_up = path[0] != 0;
    ui_rrect(upb.x, upb.y, upb.w, upb.h, 10, can_up ? ui_accent() : C_CARD);
    ui_text(upb.x + (upb.w - ui_text_w("Up", UI_SCALE)) / 2, upb.y + 4, "Up", can_up ? 0x0A0E12 : C_DIM, UI_SCALE);
    rect_t ub = usb_btn(b);
    const char *ul = fat32_usb_mounted() ? "Disk" : "USB";
    int show_usb = b.w >= 360 && ub.x >= 0;
    if(show_usb){
        ui_rrect(ub.x, ub.y, ub.w, ub.h, 10, C_CARD_HI);
        ui_text(ub.x + (ub.w - ui_text_w(ul, UI_SCALE)) / 2, ub.y + 4, ul, C_TEXT, UI_SCALE);
    }
    if(fat32_usb_mounted())
        ui_text(b.x, b.y + UI_BTN_H + 6, "USB stick (read-only)", C_MUTED, 1);

    rect_t hd = ui_list_head(b);
    ui_text(hd.x + 60, hd.y + 4, "Name", C_MUTED, UI_SCALE);
    ui_text_right((rect_t){ hd.x, hd.y, hd.w - 20, hd.h }, hd.y + 4, "Size", C_MUTED, UI_SCALE);
    ui_fill((rect_t){ hd.x, hd.y + hd.h - 2, hd.w, 1 }, C_SEP);

    int rows = ui_list_rows(b);
    for(int i = 0; i < rows; i++){
        int idx = top + i;
        if(idx >= nents) break;
        rect_t r = ui_list_row(b, i);
        int hot = idx == sel;
        ui_rrect(r.x, r.y + 1, r.w, r.h - 2, 8, hot ? C_CARD_HI : (i & 1) ? 0x1F282E : C_CARD);
        if(hot) ui_fill((rect_t){ r.x, r.y + 8, 4, r.h - 16 }, ui_accent());
        u32 ty = r.y + (r.h - UI_CH) / 2;
        ui_icon(ents[idx].is_dir ? UI_ICO_FILES : UI_ICO_NOTES, r.x + 14, r.y + (r.h - 32) / 2,
                ents[idx].is_dir ? ui_accent() : C_MUTED);
        ui_text(r.x + 60, ty, ents[idx].name, ents[idx].is_dir ? ui_accent() : C_TEXT, UI_SCALE);
        char sz[16] = "";
        if(ents[idx].is_dir) ui_cat(sz, "folder");
        else fmt_size(ents[idx].size, sz);
        ui_text_right((rect_t){ r.x, r.y, r.w - 20, r.h }, ty, sz, C_MUTED, UI_SCALE);
    }
    if(nents == 0){
        /* an empty folder: a big icon and a line, in the middle of the list */
        rect_t first = ui_list_row(b, 0);
        u32 cx = b.x + b.w / 2, cy = first.y + 70;
        ui_icon(UI_ICO_FILES, cx - 16, cy, C_DIM);
        const char *m = "This folder is empty";
        ui_text(cx - ui_text_w(m, UI_SCALE) / 2, cy + 48, m, C_MUTED, UI_SCALE);
        if(!path[0]){
            const char *h = "No disk files here yet.";
            ui_text(cx - ui_text_w(h, 1) / 2, cy + 88, h, C_DIM, 1);
        }
    }
    if(nents > rows){
        /* a scrollbar: where the visible rows sit in the whole list */
        rect_t first = ui_list_row(b, 0);
        u32 track_h = (u32)rows * UI_ROW_H;
        u32 th = track_h * (u32)rows / (u32)nents;
        if(th < 24) th = 24;
        u32 ty = first.y + (track_h - th) * (u32)top / (u32)(nents - rows);
        ui_fill((rect_t){ b.x + b.w - 5, first.y, 3, track_h }, C_SEP);
        ui_rrect(b.x + b.w - 6, ty, 5, th, 2, C_MUTED);
    }
}

static int f_key(int c){
    int rows = ui_list_rows(last_body);
    if(vpic){
        if(c == 27 || c == '\b'){ viewer_close(); return 1; }
        return 0;
    }
    if(vbuf){
        if(c == 27 || c == '\b'){ viewer_close(); return 1; }
        if(c == KEY_UP)   { viewer_scroll(-1); return 1; }
        if(c == KEY_DOWN) { viewer_scroll(1); return 1; }
        if(c == KEY_PGUP) { viewer_scroll(-viewer_rows(last_body)); return 1; }
        if(c == KEY_PGDN) { viewer_scroll(viewer_rows(last_body)); return 1; }
        if(c == KEY_HOME) { viewer_scroll(-vnlines); return 1; }
        if(c == KEY_END)  { viewer_scroll(vnlines); return 1; }
        return 0;
    }
    if(c == '\b'){ up(); return 1; }
    if(c == '\n'){ activate(); return 1; }
    if(c == KEY_UP)   { move(-1, rows); return 1; }
    if(c == KEY_DOWN) { move(1, rows); return 1; }
    if(c == KEY_PGUP) { move(-rows, rows); return 1; }
    if(c == KEY_PGDN) { move(rows, rows); return 1; }
    return 0;
}

static void f_click(rect_t b, int x, int y){
    if(vpic){
        if(ui_contains(back_btn(b), x, y)) viewer_close();
        else if(ui_contains(wall_btn(b), x, y)){
            const char *why = ui_wall_use_file(pic_path);
            ui_notify(-1, why ? "Wallpaper not changed" : "Wallpaper changed", why ? why : vname);
        }
        return;
    }
    if(vbuf){
        if(ui_contains(back_btn(b), x, y)) viewer_close();
        return;
    }
    if(b.w >= 360 && ui_contains(usb_btn(b), x, y)){ switch_volume(); return; }
    if(ui_contains(ui_button(b, 110), x, y)){ up(); return; }
    int rows = ui_list_rows(b);
    for(int i = 0; i < rows; i++){
        if(ui_contains(ui_list_row(b, i), x, y) && top + i < nents){
            if(top + i == sel) activate();
            else sel = top + i;
            return;
        }
    }
}

/* A finger: the list moves a row for every row's height it is dragged. */
static void f_scroll_px(rect_t b, int x, int y, int dy){
    (void)x; (void)y;
    static int acc = 0;
    if(vpic) return;
    int step = vbuf ? 18 : UI_ROW_H;
    acc += dy;
    int n = acc / step;
    acc -= n * step;
    if(!n) return;
    if(vbuf){ viewer_scroll(n); return; }
    int rows = ui_list_rows(b);
    top += n;
    if(top > nents - rows) top = nents - rows;
    if(top < 0) top = 0;
    if(sel < top) sel = top;
    if(sel >= top + rows) sel = top + rows - 1;
}

/* The wheel: three lines of a file, or three rows of the list. */
static void f_scroll(rect_t b, int x, int y, int dz){
    (void)x; (void)y;
    if(vpic) return;
    if(vbuf){ viewer_scroll(dz * 3); return; }
    int rows = ui_list_rows(b);
    top += dz * 3;
    if(top > nents - rows) top = nents - rows;
    if(top < 0) top = 0;
    if(sel < top) sel = top;                          /* the selection stays among the rows shown */
    if(sel >= top + rows) sel = top + rows - 1;
}

const app_t app_files = {
    .name = "Files",
    .icon = UI_ICO_FILES,
    .open = f_open,
    .close = f_close,
    .draw = f_draw,
    .key = f_key,
    .click = f_click,
    .scroll = f_scroll,
    .scroll_px = f_scroll_px,
};
