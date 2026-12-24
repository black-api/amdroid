/* Files: browse the disk, open folders, read text files, look at pictures. */
#include "amdroid/ui.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/keyboard.h"
#include "amdroid/fb.h"
#include "amdroid/img.h"
#include "amdroid/usb.h"
#include "amdroid/mp3.h"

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

/* ---- Explorer state: view, sort, search, prompts, status ---- */
static int view_icon;                       /* 0 list, 1 icons grid */
static int sort_mode;                       /* 0 name, 1 size, 2 type */
static int disp[FILE_MAX]; static int ndisp;
static char search[32]; static int search_len, search_on;
static int prompt_kind;                     /* 0 none, 1 rename, 2 new folder */
static char prompt[40]; static int prompt_len;
static char status_msg[128];
static u32 free_cache; static int free_dirty = 1;
static int scan_on;                        /* the chunked free-space scan is running */
static rect_t seg_rects[16]; static int seg_ends[16], nsegs;

static int ci_cmp(const char *a, const char *b){
    for(;; a++, b++){
        char ca = *a, cb = *b;
        if(ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if(cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if(ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if(!ca) return 0;
    }
}
static int name_has(const char *n, const char *q){
    if(!q || !q[0]) return 1;
    for(; *n; n++){
        const char *a = n, *b = q;
        while(*a && *b){
            char ca = *a, cb = *b;
            if(ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
            if(cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
            if(ca != cb) break;
            a++; b++;
        }
        if(!*b) return 1;
    }
    return 0;
}
static const char *ext_of(const char *n){
    const char *d = 0;
    for(; *n; n++) if(*n == '.') d = n;
    return d ? d : "";
}
/* the glyph a file wears: by kind, not one page for everything */
static int ext_is(const char *x, const char *want){
    while(*x && *want){
        char a = *x, b = *want;
        if(a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if(b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if(a != b) return 0;
        x++; want++;
    }
    return !*x && !*want;
}
static int file_icon_of(entry_t *e){
    if(e->is_dir) return UI_ICO_FILES;
    const char *x = ext_of(e->name);
    if(!x[0]) return UI_ICO_NOTES;
    x++;
    if(ext_is(x, "png") || ext_is(x, "jpg") || ext_is(x, "jpeg") || ext_is(x, "gif") ||
       ext_is(x, "webp") || ext_is(x, "bmp") || ext_is(x, "svg") || ext_is(x, "ppm")) return UI_ICO_IMAGE;
    if(ext_is(x, "mp3") || ext_is(x, "wav") || ext_is(x, "ogg") || ext_is(x, "flac")) return UI_ICO_MUSIC;
    if(ext_is(x, "zip") || ext_is(x, "tar") || ext_is(x, "gz") || ext_is(x, "adp")) return UI_ICO_ARCHIVE;
    if(ext_is(x, "elf") || ext_is(x, "bin")) return UI_ICO_EXE;
    if(ext_is(x, "fas") || ext_is(x, "c") || ext_is(x, "h") || ext_is(x, "js") ||
       ext_is(x, "py") || ext_is(x, "sh") || ext_is(x, "asm")) return UI_ICO_CODE;
    return UI_ICO_NOTES;   /* txt, md, log, cfg and anything else is a document */
}
static int ent_before(const entry_t *a, const entry_t *b){
    if(a->is_dir != b->is_dir) return a->is_dir;
    if(sort_mode == 1) return a->size > b->size;
    if(sort_mode == 2){
        int c = ci_cmp(ext_of(a->name), ext_of(b->name));
        if(c) return c < 0;
    }
    return ci_cmp(a->name, b->name) < 0;
}
static void do_sort(void){
    for(int i = 1; i < nents; i++){
        entry_t tmp = ents[i];
        int j = i - 1;
        while(j >= 0 && ent_before(&tmp, &ents[j])){ ents[j + 1] = ents[j]; j--; }
        ents[j + 1] = tmp;
    }
}
static void rebuild_disp(void){
    ndisp = 0;
    for(int i = 0; i < nents; i++) if(name_has(ents[i].name, search)) disp[ndisp++] = i;
    if(sel >= ndisp) sel = ndisp - 1;
    if(sel < 0) sel = 0;
    if(top > sel) top = sel;
    if(top < 0) top = 0;
}
static void set_status(const char *s){ ui_copy(status_msg, s, sizeof status_msg); }
static void load(void){
    nents = 0; sel = 0; top = 0;
    fat32_list_path(path, ent_cb);
    do_sort();
    rebuild_disp();
    /* the free-space scan walks the whole FAT: on a polled SD reader that froze the GUI for
     * seconds on open. It now runs chunked from f_tick instead (free_dirty restarts it). */
    if(free_dirty && !scan_on && fat32_ready()){ fat32_free_scan_begin(); scan_on = 1; free_dirty = 0; }
}

static void move(int d, int rows){
    if(ndisp == 0) return;
    sel += d;
    if(sel < 0) sel = 0;
    if(sel > ndisp - 1) sel = ndisp - 1;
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
    for(int i = 0; i < ndisp; i++)
        if(ui_streq(ents[disp[i]].name, child)){
            sel = i;
            top = i >= ui_list_rows(last_body) ? i - ui_list_rows(last_body) + 1 : 0;
            break;
        }
}

static u8 *mp3buf; static int vmp3;          /* an MP3 playing in the viewer (shared decoder) */
static void viewer_close(void){
    if(mp3buf){ mp3_stop(); kfree(mp3buf); mp3buf = NULL; vmp3 = 0; }
    if(vbuf) kfree(vbuf);
    vbuf = NULL; vlen = 0; vnlines = 0; vtop = 0;
    if(vpic) kfree(vpic);
    vpic = NULL;
}
static int is_mp3name(const char *name){
    u32 l = ui_len(name);
    if(l < 4) return 0;
    const char *e = name + l - 3;
    return (e[-1] == '.' ) && (e[0] == 'M' || e[0] == 'm') && (e[1] == 'P' || e[1] == 'p') && (e[2] == '3');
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
    if(is_mp3name(name)){
        fat32_file_t f;
        if(fat32_open(full, &f) != 0){ ui_msg_set("Cannot read that file."); return; }
        u32 size = f.size;
        mp3buf = (size && size <= 32u * 1024 * 1024) ? kmalloc(size) : NULL;
        int ok = mp3buf && fat32_read_at(&f, 0, mp3buf, size) == (int)size;
        fat32_close(&f);
        if(!ok){ if(mp3buf){ kfree(mp3buf); mp3buf = NULL; } ui_msg_set("Cannot read that MP3."); return; }
        if(mp3_play(mp3buf, size) != 0){ kfree(mp3buf); mp3buf = NULL; ui_msg_set("No sound card, or a call is using the speaker."); return; }
        vmp3 = 1;
        ui_copy(vname, name, sizeof vname);
        return;
    }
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

static void full_path(const char *name, char *out, u32 cap){
    out[0] = 0;
    if(path[0]){ ui_copy(out, path, cap); ui_cat(out, "/"); }
    ui_cat(out, name);
}
static int count_kids;
static void count_cb(const char *name, int is_dir, u32 size){ (void)name; (void)is_dir; (void)size; count_kids++; }
static void activate(void){
    if(ndisp == 0) return;
    entry_t *e = &ents[disp[sel]];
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

/* ---- Explorer operations ---- */
static void prompt_open(int kind){
    if(fat32_read_only()){ set_status("This volume is read-only."); return; }
    prompt_kind = kind; prompt_len = 0; prompt[0] = 0;
    if(kind == 1){
        if(ndisp == 0) return;
        ui_copy(prompt, ents[disp[sel]].name, sizeof prompt);
        prompt_len = (int)ui_len(prompt);
    }
    ui_keyboard_show(1);
}
static void prompt_apply(void){
    char full[PATH_LEN + NAME_LEN + 2];
    if(prompt_kind == 2){
        full_path(prompt, full, sizeof full);
        if(fat32_mkdir(full) == 0){ set_status("Folder created."); free_dirty = 1; }
        else set_status("Could not create the folder (name taken, or no disk).");
    } else if(prompt_kind == 1 && ndisp){
        char old[NAME_LEN + 1];
        ui_copy(old, ents[disp[sel]].name, sizeof old);
        full_path(old, full, sizeof full);
        if(fat32_rename_path(full, prompt) == 0){
            set_status("Renamed.");
            prompt_kind = 0; load();
            for(int i = 0; i < ndisp; i++) if(ui_streq(ents[disp[i]].name, prompt)){ sel = i; break; }
            return;
        }
        set_status("Could not rename (that name is taken, or 8.3 names only).");
    }
    prompt_kind = 0;
    load();
}
static void delete_selected(void){
    if(ndisp == 0) return;
    entry_t *e = &ents[disp[sel]];
    if(fat32_read_only()){ set_status("This volume is read-only."); return; }
    char full[PATH_LEN + NAME_LEN + 2];
    full_path(e->name, full, sizeof full);
    if(e->is_dir){
        count_kids = 0;
        fat32_list_path(full, count_cb);
        if(count_kids){ set_status("That folder is not empty."); return; }
    }
    char nm[NAME_LEN + 1]; ui_copy(nm, e->name, sizeof nm);
    if(sel > 0) sel--;
    if(fat32_delete_path(full) == 0){ set_status("Deleted "); ui_cat(status_msg, nm); ui_cat(status_msg, "."); free_dirty = 1; }
    else set_status("Could not delete that.");
    load();
}
static void show_properties(void){
    if(ndisp == 0){ set_status("Nothing selected."); return; }
    entry_t *e = &ents[disp[sel]];
    char sz[32] = "";
    if(e->is_dir) ui_copy(sz, "a folder", sizeof sz);
    else { ui_num(e->size, sz); ui_cat(sz, " bytes"); }
    set_status(e->name);
    ui_cat(status_msg, " - "); ui_cat(status_msg, sz);
    ui_cat(status_msg, " - /"); ui_cat(status_msg, path);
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
    if(vmp3){
        rect_t bb = back_btn(b);
        ui_rrect(bb.x, bb.y, bb.w, bb.h, 10, C_CARD_HI);
        ui_text(bb.x + (bb.w - ui_text_w("Back", UI_SCALE)) / 2, bb.y + 4, "Back", C_TEXT, UI_SCALE);
        ui_text(b.x, b.y + 4, vname, C_TEXT, UI_SCALE);
        const char *m = mp3_playing() ? "Playing MP3" : "Finished";
        ui_text(b.x + 16, b.y + 70, m, C_MUTED, UI_SCALE);
        u32 bw = b.w - 32;
        ui_fill((rect_t){ b.x + 16, b.y + 120, bw, 6 }, C_SEP);
        u32 w = bw * (u32)mp3_progress() / 1000;
        if(w) ui_fill((rect_t){ b.x + 16, b.y + 120, w, 6 }, ui_accent());
        ui_text(b.x + 16, b.y + 140, "Press Back to stop.", C_DIM, 1);
        return;
    }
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

/* Explorer layout: navigation pane (places) | path breadcrumbs + toolbar | list | status bar */
#define NAV_W 150
#define TB_ROW_H 38
static const struct { const char *label, *path; } places[] = {
    { "Disk", "" }, { "Home", "HOME" }, { "Downloads", "HOME/DOWNLOAD" },
    { "Pictures", "HOME/DOWNLOAD/PICTURES" }, { "Videos", "HOME/DOWNLOAD/VIDEOS" },
    { "Music", "HOME/DOWNLOAD/MUSIC" }, { "Docs", "HOME/DOWNLOAD/DOCS" },
};
#define NPLACES (int)(sizeof places / sizeof places[0])
static rect_t nav_rect(rect_t b, int i){ return (rect_t){ b.x + 2, b.y + 44 + (u32)i * 34, NAV_W - 6, 30 }; }
#define BAR2_Y 52
static rect_t tool_btn(rect_t b, int i){
    /* six buttons share the row: they shrink on a narrow window instead of running off it */
    u32 nav = b.w >= 560 ? NAV_W : 0;
    u32 avail = b.w > nav + 8 ? b.w - nav - 8 : 0;
    u32 bw = avail / 6 - 4;
    if(bw > 102) bw = 102;
    if(bw < 60) bw = 60;
    return (rect_t){ b.x + nav + 4 + (u32)i * (bw + 4), b.y + BAR2_Y, bw, 32 };
}
static rect_t search_box(rect_t b){
    u32 w = 170;
    return (rect_t){ b.x + b.w - w - 126, b.y + BAR2_Y, w, 32 };
}
static rect_t list_area(rect_t b){
    u32 x = b.w >= 560 ? NAV_W : 0;
    u32 y = BAR2_Y + TB_ROW_H + 4;
    rect_t r = { b.x + x + 2, b.y + y, b.w - x - 6, b.h - y - 28 };
    return r;
}

static void f_draw(rect_t b, int focused){
    (void)focused;
    last_body = b;
    if(vpic){ draw_picture(b); return; }
    if(vbuf || vmp3){ draw_viewer(b); return; }
    int wide = b.w >= 560;

    /* breadcrumbs: "/" then each folder segment, clickable */
    nsegs = 0;
    u32 bx = b.x + (wide ? NAV_W : 0) + 8, by = b.y + 8;
    seg_rects[nsegs] = (rect_t){ bx, by, 22, 26 }; seg_ends[nsegs] = 0; nsegs++;
    ui_text(bx, by + 4, "/", ui_accent(), UI_SCALE);
    bx += 22;
    { int start = 0;
      for(int i = 0; path[i] && nsegs < 16; i++){
          if(path[i] != '/') continue;
          char seg[NAME_LEN + 1]; int k = 0;
          for(int j = start; j < i && k < NAME_LEN; j++) seg[k++] = path[j];
          seg[k] = 0;
          u32 wdt = ui_text_w(seg, UI_SCALE) + 16;
          seg_rects[nsegs] = (rect_t){ bx, by, wdt, 26 }; seg_ends[nsegs] = i; nsegs++;
          ui_rrect(bx, by, wdt, 26, 7, C_CARD);
          ui_text(bx + 8, by + 3, seg, C_TEXT, UI_SCALE);
          bx += wdt + 4; start = i + 1;
      }
      if(path[start]){
          char seg[NAME_LEN + 1]; int k = 0;
          for(int j = start; path[j] && k < NAME_LEN; j++) seg[k++] = path[j];
          seg[k] = 0;
          u32 wdt = ui_text_w(seg, UI_SCALE) + 16;
          seg_rects[nsegs] = (rect_t){ bx, by, wdt, 26 }; seg_ends[nsegs] = (int)ui_len(path); nsegs++;
          ui_rrect(bx, by, wdt, 26, 7, C_CARD_HI);
          ui_text(bx + 8, by + 3, seg, ui_accent(), UI_SCALE);
      }
    }
    /* Up + volume switch, top right */
    rect_t upb = ui_button(b, 110);
    upb.y = b.y + 4;
    int can_up = path[0] != 0;
    ui_rrect(upb.x, upb.y, upb.w, upb.h, 10, can_up ? ui_accent() : C_CARD);
    ui_text(upb.x + (upb.w - ui_text_w("Up", UI_SCALE)) / 2, upb.y + 2, "Up", can_up ? 0x0A0E12 : C_DIM, UI_SCALE);
    rect_t ub = usb_btn(b); ub.y = b.y + 4;
    const char *ul = fat32_usb_mounted() ? "Disk" : "USB";
    if(b.w >= 360 && ub.x >= b.x + NAV_W){
        ui_rrect(ub.x, ub.y, ub.w, ub.h, 10, C_CARD_HI);
        ui_text(ub.x + (ub.w - ui_text_w(ul, UI_SCALE)) / 2, ub.y + 2, ul, C_TEXT, UI_SCALE);
    }

    /* navigation pane */
    if(wide){
        ui_fill((rect_t){ b.x + NAV_W - 5, b.y + 40, 1, b.h - 66 }, C_SEP);   /* a rule, not a slab: the glass shows through */
        ui_text(b.x + 12, b.y + 48, "Places", C_MUTED, 1);
        for(int i = 0; i < NPLACES; i++){
            rect_t r = nav_rect(b, i);
            int on = ui_streq(path, places[i].path);
            if(on) ui_rrect(r.x, r.y, r.w, r.h, 8, C_CARD_HI);
            ui_icon(i == 0 ? UI_ICO_FILES : UI_ICO_NOTES, r.x + 6, r.y + (r.h - 32) / 2, on ? ui_accent() : C_MUTED);
            ui_text(r.x + 38, r.y + 7, places[i].label, on ? C_TEXT : C_MUTED, 1);
        }
        if(fat32_usb_mounted())
            ui_text(b.x + 12, b.y + 48 + (u32)NPLACES * 34, "USB stick (read-only)", C_DIM, 1);
    }

    /* toolbar row */
    static const char *tools[] = { "New folder", "Rename", "Delete", "Properties", "Sort: name", "View: list" };
    const char *sorts[] = { "name", "size", "type" };
    for(int i = 0; i < 4; i++){
        rect_t r = tool_btn(b, i);
        if(r.x + r.w > b.x + b.w - 180 && search_box(b).x > r.x) { /* still draw; search gives way below */ }
        ui_rrect(r.x, r.y, r.w, r.h, 9, C_CARD);
        ui_text(r.x + (r.w - ui_text_w(tools[i], 1)) / 2, r.y + 8, tools[i], C_TEXT, 1);
    }
    { rect_t r = tool_btn(b, 4);
      char lb[24] = "Sort: "; ui_cat(lb, sorts[sort_mode]);
      ui_rrect(r.x, r.y, r.w, r.h, 9, C_CARD);
      ui_text(r.x + (r.w - ui_text_w(lb, 1)) / 2, r.y + 8, lb, C_TEXT, 1); }
    { rect_t r = tool_btn(b, 5);
      const char *lb = view_icon ? "View: icons" : "View: list";
      ui_rrect(r.x, r.y, r.w, r.h, 9, C_CARD);
      ui_text(r.x + (r.w - ui_text_w(lb, 1)) / 2, r.y + 8, lb, C_TEXT, 1); }
    if(b.w >= 900){
        rect_t sb = search_box(b);
        ui_rrect(sb.x, sb.y, sb.w, sb.h, 9, search_on ? ui_accent() : C_CARD);
        ui_rrect(sb.x + 2, sb.y + 2, sb.w - 4, sb.h - 4, 8, search_on ? C_CARD_HI : C_CARD);
        const char *st = search_len ? search : "Search files";
        ui_text(sb.x + 10, sb.y + 8, st, search_len ? C_TEXT : C_DIM, 1);
    }

    /* rename / new-folder prompt row */
    if(prompt_kind){
        rect_t la = list_area(b);
        ui_rrect(la.x, b.y + BAR2_Y + TB_ROW_H + 2, la.w, 32, 9, C_CARD_HI);
        const char *lb = prompt_kind == 1 ? "Rename to: " : "New folder name: ";
        ui_text(la.x + 10, b.y + BAR2_Y + TB_ROW_H + 10, lb, C_MUTED, 1);
        ui_text(la.x + 10 + ui_text_w(lb, 1) + 6, b.y + BAR2_Y + TB_ROW_H + 10, prompt, C_TEXT, 1);
    }

    rect_t la = list_area(b);
    if(prompt_kind) la.y += 36, la.h -= 36;
    rect_t hd = ui_list_head(la);
    if(!view_icon){
        ui_text(hd.x + 60, hd.y + 4, "Name", C_MUTED, UI_SCALE);
        ui_text(hd.x + hd.w / 2 + 60, hd.y + 4, "Type", C_MUTED, UI_SCALE);
        ui_text_right((rect_t){ hd.x, hd.y, hd.w - 20, hd.h }, hd.y + 4, "Size", C_MUTED, UI_SCALE);
        ui_fill((rect_t){ hd.x, hd.y + hd.h - 2, hd.w, 1 }, C_SEP);
    }
    int rows = ui_list_rows(la);
    if(view_icon){
        int cols = (int)la.w / 124; if(cols < 1) cols = 1;
        int cells = ((int)la.h - 40) / 104; if(cells < 1) cells = 1;
        rows = cols * cells;
        for(int vi = 0; vi < rows; vi++){
            int idx = top + vi;
            if(idx >= ndisp) break;
            int cx = (int)la.x + (vi % cols) * 124, cy = (int)hd.y + 8 + (vi / cols) * 104;
            rect_t cr = { (u32)cx, (u32)cy, 116, 96 };
            entry_t *e = &ents[disp[idx]];
            if(idx == sel || !(vi & 1)) ui_rrect(cr.x, cr.y, cr.w, cr.h, 10, idx == sel ? C_CARD_HI : C_CARD);
            ui_icon(file_icon_of(e), cr.x + (cr.w - 32) / 2, cr.y + 10, e->is_dir ? ui_accent() : C_MUTED);
            char nm[20]; ui_copy(nm, e->name, sizeof nm);
            int mc = (int)(cr.w - 8) / 8;
            if((int)ui_len(nm) > mc){ nm[mc] = 0; if(mc > 2){ nm[mc - 1] = '.'; nm[mc - 2] = '.'; } }
            ui_text(cr.x + (cr.w - ui_text_w(nm, 1)) / 2, cr.y + 52, nm, idx == sel ? C_TEXT : C_MUTED, 1);
        }
    }
    for(int i = 0; !view_icon && i < rows; i++){
        int idx = top + i;
        if(idx >= ndisp) break;
        rect_t r = ui_list_row(la, i);
        entry_t *e = &ents[disp[idx]];
        int hot = idx == sel;
        if(hot || !(i & 1)) ui_rrect(r.x, r.y + 1, r.w, r.h - 2, 8, hot ? C_CARD_HI : C_CARD);
        if(hot) ui_fill((rect_t){ r.x, r.y + 8, 4, r.h - 16 }, ui_accent());
        u32 ty = r.y + (r.h - UI_CH) / 2;
        ui_icon(file_icon_of(e), r.x + 14, r.y + (r.h - 32) / 2,
                e->is_dir ? ui_accent() : C_MUTED);
        char nm[20]; ui_copy(nm, e->name, sizeof nm);
        int mc = (int)(r.w / 2 - 70) / 16;
        if(mc > 3 && (int)ui_len(nm) > mc){ nm[mc] = 0; nm[mc - 1] = '.'; nm[mc - 2] = '.'; }
        ui_text(r.x + 60, ty, nm, e->is_dir ? ui_accent() : C_TEXT, UI_SCALE);
        const char *tp = e->is_dir ? "folder" : ext_of(e->name)[0] ? ext_of(e->name) + 1 : "file";
        ui_text(r.x + r.w / 2 + 60, ty, tp, C_MUTED, UI_SCALE);
        char sz[16] = "";
        if(e->is_dir) ui_cat(sz, "-");
        else fmt_size(e->size, sz);
        ui_text_right((rect_t){ r.x, r.y, r.w - 20, r.h }, ty, sz, C_MUTED, UI_SCALE);
    }
    if(ndisp == 0){
        rect_t first = ui_list_row(la, 0);
        u32 cx = la.x + la.w / 2, cy = first.y + 70;
        ui_icon(UI_ICO_FILES, cx - 16, cy, C_DIM);
        const char *m = search_len ? "No files match the search" : "This folder is empty";
        ui_text(cx - ui_text_w(m, UI_SCALE) / 2, cy + 48, m, C_MUTED, UI_SCALE);
        if(!path[0] && !search_len){
            const char *h = "No disk files here yet.";
            ui_text(cx - ui_text_w(h, 1) / 2, cy + 88, h, C_DIM, 1);
        }
    }
    if(ndisp > rows){
        rect_t first = ui_list_row(la, 0);
        u32 track_h = (u32)rows * (view_icon ? 104 : UI_ROW_H);
        u32 th = track_h * (u32)rows / (u32)ndisp;
        if(th < 24) th = 24;
        u32 ty = first.y + (track_h - th) * (u32)top / (u32)(ndisp - rows > 0 ? ndisp - rows : 1);
        ui_fill((rect_t){ la.x + la.w - 5, first.y, 3, track_h }, C_SEP);
        ui_rrect(la.x + la.w - 6, ty, 5, th, 2, C_MUTED);
    }
    /* status bar */
    { char sb[160] = "", n[16];
      ui_num((u32)ndisp, n); ui_cat(sb, n); ui_cat(sb, ndisp == 1 ? " item" : " items");
      if(ndisp){
          entry_t *e = &ents[disp[sel]];
          ui_cat(sb, "  |  "); ui_cat(sb, e->name);
          ui_cat(sb, e->is_dir ? " (folder)" : "");
      }
      if(free_cache){ char f2[20] = ""; fmt_size(free_cache, f2); ui_cat(sb, "  |  "); ui_cat(sb, f2); ui_cat(sb, " free"); }
      ui_text(b.x + (wide ? NAV_W : 0) + 6, b.y + b.h - 22, sb, C_DIM, 1);
      if(status_msg[0]){
          int mc = (int)(b.w / 2) / 8;
          char mm[160]; ui_copy(mm, status_msg, sizeof mm);
          if((int)ui_len(mm) > mc && mc > 2){ mm[mc] = 0; mm[mc - 1] = '.'; mm[mc - 2] = '.'; }
          ui_text_right((rect_t){ b.x, b.y + b.h - 22, b.w - 6, 20 }, b.y + b.h - 22, mm, ui_accent(), 1);
      }
    }
}

static int f_key(int c){
    if(prompt_kind){
        if(c == 27){ prompt_kind = 0; ui_keyboard_show(0); return 1; }
        if(c == '\n'){ prompt_apply(); ui_keyboard_show(0); return 1; }
        if(c == '\b'){ if(prompt_len) prompt[--prompt_len] = 0; return 1; }
        if(c >= 32 && c <= 126 && prompt_len < (int)sizeof prompt - 1){ prompt[prompt_len++] = (char)c; prompt[prompt_len] = 0; }
        return 1;
    }
    int rows = ui_list_rows(list_area(last_body));
    if(vpic){
        if(c == 27 || c == '\b'){ viewer_close(); return 1; }
        return 0;
    }
    if(vmp3){
        if(c == 27 || c == '\b' || c == ' '){ viewer_close(); return 1; }
        return 1;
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
    if(search_on){
        if(c == 27 || c == '\n'){ search_on = 0; ui_keyboard_show(0); return 1; }
        if(c == '\b'){
            if(search_len) search[--search_len] = 0;
            sel = 0; top = 0; rebuild_disp();
            return 1;
        }
        if(c >= KEY_UP) { /* arrows still navigate below */ }
        else if(c >= 32 && c <= 126 && search_len < (int)sizeof search - 1){
            search[search_len++] = (char)c; search[search_len] = 0;
            sel = 0; top = 0; rebuild_disp();
            return 1;
        }
    }
    if(c == '\b'){ up(); return 1; }
    if(c == '\n'){ activate(); return 1; }
    if(c == KEY_DEL){ delete_selected(); return 1; }
    if(c == KEY_UP)   { move(-1, rows); return 1; }
    if(c == KEY_DOWN) { move(1, rows); return 1; }
    if(c == KEY_PGUP) { move(-rows, rows); return 1; }
    if(c == KEY_PGDN) { move(rows, rows); return 1; }
    if(c == KEY_HOME) { sel = 0; top = 0; return 1; }
    if(c == KEY_END)  { move(ndisp, rows); return 1; }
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
    if(vbuf || vmp3){
        if(ui_contains(back_btn(b), x, y)) viewer_close();
        return;
    }
    if(prompt_kind) return;                       /* the prompt row takes keys, not clicks */
    /* navigation pane */
    if(b.w >= 560)
        for(int i = 0; i < NPLACES; i++)
            if(ui_contains(nav_rect(b, i), x, y)){
                ui_copy(path, places[i].path, sizeof path);
                search_on = 0;
                load();
                ui_redraw();
                return;
            }
    /* breadcrumbs */
    for(int i = 0; i < nsegs; i++)
        if(ui_contains(seg_rects[i], x, y)){
            path[seg_ends[i]] = 0;
            load();
            ui_redraw();
            return;
        }
    /* toolbar */
    for(int i = 0; i < 6; i++){
        if(!ui_contains(tool_btn(b, i), x, y)) continue;
        if(i == 0) prompt_open(2);
        else if(i == 1) prompt_open(1);
        else if(i == 2) delete_selected();
        else if(i == 3) show_properties();
        else if(i == 4){ sort_mode = (sort_mode + 1) % 3; do_sort(); rebuild_disp(); }
        else view_icon = !view_icon;
        ui_redraw();
        return;
    }
    if(b.w >= 900 && ui_contains(search_box(b), x, y)){
        search_on = 1;
        ui_keyboard_show(1);
        ui_redraw();
        return;
    }
    search_on = 0;
    { rect_t upb = ui_button(b, 110); upb.y = b.y + 4;
      if(ui_contains(upb, x, y)){ up(); return; } }
    { rect_t ub = usb_btn(b); ub.y = b.y + 4;
      if(b.w >= 360 && ui_contains(ub, x, y)){ switch_volume(); return; } }
    rect_t la = list_area(b);
    if(prompt_kind){ la.y += 36; la.h -= 36; }
    rect_t hd = ui_list_head(la);
    if(view_icon){
        int cols = (int)la.w / 124; if(cols < 1) cols = 1;
        int cx = x - (int)la.x, cy = y - (int)hd.y - 8;
        if(cx >= 0 && cy >= 0){
            int idx = top + (cy / 104) * cols + (cx / 124);
            if(idx >= 0 && idx < ndisp){
                if(idx == sel) activate();
                else sel = idx;
                ui_redraw();
            }
        }
        return;
    }
    int rows = ui_list_rows(la);
    for(int i = 0; i < rows; i++){
        if(ui_contains(ui_list_row(la, i), x, y) && top + i < ndisp){
            if(top + i == sel) activate();
            else sel = top + i;
            ui_redraw();
            return;
        }
    }
}

/* A finger: the list moves a row for every row's height it is dragged. */
static void f_scroll_px(rect_t b, int x, int y, int dy){
    (void)x; (void)y;
    static int acc = 0;
    if(vpic) return;
    int rows = ui_list_rows(list_area(b));
    if(view_icon) rows *= (int)list_area(b).w / 124;
    int step = vbuf ? 18 : (view_icon ? 104 : UI_ROW_H);
    acc += dy;
    int n = acc / step;
    if(view_icon && n) n = (n > 0 ? 1 : -1) * ((int)list_area(b).w / 124 < 1 ? 1 : (int)list_area(b).w / 124);
    acc -= n * step;
    if(!n) return;
    if(vbuf){ viewer_scroll(n); return; }
    top += n;
    if(top > ndisp - rows) top = ndisp - rows;
    if(top < 0) top = 0;
    if(sel < top) sel = top;
    if(sel >= top + rows) sel = top + rows - 1;
}

/* The wheel: three lines of a file, or three rows of the list. */
static void f_scroll(rect_t b, int x, int y, int dz){
    (void)b; (void)x; (void)y;
    if(vpic) return;
    if(vbuf){ viewer_scroll(dz * 3); return; }
    int unit = view_icon ? ((int)list_area(b).w / 124 < 1 ? 1 : (int)list_area(b).w / 124) : 1;
    int rows = ui_list_rows(list_area(b));
    if(view_icon) rows *= unit;
    top += dz * 3 * unit;
    if(top > ndisp - rows) top = ndisp - rows;
    if(top < 0) top = 0;
    if(sel < top) sel = top;
    if(sel >= top + rows) sel = top + rows - 1;
}

static void f_tick(void){
    if(scan_on){
        u32 fb = 0;
        if(fat32_free_scan_step(2048, &fb)){   /* ~16 FAT sectors a frame: spread thin so the scan never pegs the CPU while Files is open */
            scan_on = 0;
            if(fb != free_cache){ free_cache = fb; ui_redraw(); }
        }
    }
    if(vmp3){
        static int lp = -1;
        int p = mp3_progress() / 20;
        if(p != lp){ lp = p; ui_redraw(); }
    }
}

const app_t app_files = {
    .name = "Files",
    .icon = UI_ICO_FILES,
    .open = f_open,
    .close = f_close,
    .draw = f_draw,
    .key = f_key,
    .click = f_click,
    .tick = f_tick,
    .scroll = f_scroll,
    .scroll_px = f_scroll_px,
};
