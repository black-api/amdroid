/* Music: every MP3 on the disk, played through the one shared decoder (amdroid/mp3.h). */
#include "amdroid/ui.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/mp3.h"
#include "amdroid/keyboard.h"

#define MAX_SONGS 64
#define FILE_CAP  (32u * 1024 * 1024)
typedef struct { char name[16]; char folder[24]; u32 size; } song_t;
static song_t songs[MAX_SONGS];
static int nsongs, sel, top;
static rect_t body_r;
static u8 *data;
static u32 data_len;
static char now_name[40];
static int last_permille;

static int is_mp3(const char *n){
    u32 l = ui_len(n);
    if(l < 4) return 0;
    const char *e = n + l - 4;
    char u[4];
    for(int i = 0; i < 4; i++){ char c = e[i]; u[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
    return u[0] == '.' && u[1] == 'M' && u[2] == 'P' && u[3] == '3';
}
static const char *cur_folder;
static void song_cb(const char *name, int is_dir, u32 size){
    if(is_dir || !is_mp3(name) || nsongs >= MAX_SONGS) return;
    song_t *s = &songs[nsongs++];
    ui_copy(s->name, name, sizeof s->name);
    ui_copy(s->folder, cur_folder, sizeof s->folder);
    s->size = size;
}
static void scan(void){
    nsongs = 0;
    cur_folder = ""; fat32_list_path("", song_cb);
    cur_folder = "HOME/DOWNLOAD/MUSIC"; fat32_list_path(cur_folder, song_cb);
    if(sel >= nsongs) sel = 0;
}
static void stop_now(void){
    mp3_stop();
    if(data){ kfree(data); data = NULL; data_len = 0; }
    now_name[0] = 0;
}
static void play_sel(void){
    if(nsongs == 0) return;
    stop_now();
    char full[64] = "";
    if(songs[sel].folder[0]){ ui_copy(full, songs[sel].folder, sizeof full); ui_cat(full, "/"); }
    ui_cat(full, songs[sel].name);
    u32 size = 0;
    if(fat32_read_path(full, NULL, 0, &size) != 0 || !size || size > FILE_CAP){ ui_msg_set("Cannot read that file."); return; }
    data = kmalloc(size);
    if(!data){ ui_msg_set("Out of memory."); return; }
    u32 got = 0;
    if(fat32_read_path(full, data, size, &got) != 0 || !got){ kfree(data); data = NULL; ui_msg_set("Cannot read that file."); return; }
    data_len = got;
    if(mp3_play(data, data_len) != 0){ ui_msg_set("No sound card, or a call is using the speaker."); kfree(data); data = NULL; return; }
    ui_copy(now_name, songs[sel].name, sizeof now_name);
    last_permille = -1;
}

static void m_open(void){ scan(); }
static void m_close(void){ stop_now(); }
static void m_tick(void){
    if(mp3_playing()){
        int p = mp3_progress() / 10;
        if(p != last_permille){ last_permille = p; ui_redraw(); }
    } else if(now_name[0]){ now_name[0] = 0; ui_redraw(); }
}
static void m_draw(rect_t b, int focused){
    (void)focused;
    body_r = b;
    ui_text(b.x + 4, b.y + 4, now_name[0] ? now_name : "Music", C_TEXT, UI_SCALE);
    /* a stop button and the progress bar */
    rect_t sb = { b.x + b.w - 110, b.y, 104, UI_BTN_H };
    ui_rrect(sb.x, sb.y, sb.w, sb.h, 10, mp3_playing() ? 0xC42B1C : C_CARD);
    ui_text(sb.x + (sb.w - ui_text_w(mp3_playing() ? "Stop" : "Play", UI_SCALE)) / 2, sb.y + 4, mp3_playing() ? "Stop" : "Play", C_TEXT, UI_SCALE);
    u32 bw = b.w - 8;
    ui_fill((rect_t){ b.x + 4, b.y + UI_BTN_H + 4, bw, 5 }, C_SEP);
    if(now_name[0] || mp3_playing()){
        u32 w = bw * (u32)(mp3_progress()) / 1000;
        if(w) ui_fill((rect_t){ b.x + 4, b.y + UI_BTN_H + 4, w, 5 }, ui_accent());
    }
    rect_t lb = { b.x, b.y + UI_BTN_H + 16, b.w, b.h - UI_BTN_H - 16 };
    int rows = ui_list_rows(lb);
    for(int i = 0; i < rows; i++){
        int idx = top + i;
        if(idx >= nsongs) break;
        rect_t r = ui_list_row(lb, i);
        int hot = idx == sel;
        if(hot || !(i & 1)) ui_rrect(r.x, r.y + 1, r.w, r.h - 2, 8, hot ? C_CARD_HI : C_CARD);
        ui_icon(UI_ICO_SPEAKER, r.x + 14, r.y + (r.h - 32) / 2, ui_accent());
        ui_text(r.x + 60, r.y + (r.h - UI_CH) / 2, songs[idx].name, hot ? C_TEXT : C_MUTED, UI_SCALE);
        char sz[20] = ""; ui_num(songs[idx].size / 1048576, sz); ui_cat(sz, "."); 
        { char d[8]; ui_num((songs[idx].size % 1048576) * 10 / 1048576, d); ui_cat(sz, d); ui_cat(sz, " MB"); }
        ui_text_right((rect_t){ r.x, r.y, r.w - 16, r.h }, r.y + (r.h - UI_CH) / 2, sz, C_DIM, UI_SCALE);
    }
    if(nsongs == 0){
        const char *m = "No MP3 files on the disk yet";
        ui_text(b.x + (b.w - ui_text_w(m, UI_SCALE)) / 2, b.y + 140, m, C_MUTED, UI_SCALE);
        const char *h = "Download one in the Browser, or copy it to HOME/DOWNLOAD/MUSIC.";
        ui_text(b.x + (b.w - ui_text_w(h, 1)) / 2, b.y + 190, h, C_DIM, 1);
    }
}
static int m_key(int c){
    int rows = ui_list_rows((rect_t){ body_r.x, body_r.y + UI_BTN_H + 16, body_r.w, body_r.h - UI_BTN_H - 16 });
    if(c == '\n'){ if(mp3_playing()) stop_now(); else play_sel(); ui_redraw(); return 1; }
    if(c == ' '){ if(mp3_playing()) stop_now(); else play_sel(); ui_redraw(); return 1; }
    if(c == KEY_UP){ if(sel > 0) sel--; if(sel < top) top = sel; return 1; }
    if(c == KEY_DOWN){ if(sel < nsongs - 1) sel++; if(sel >= top + rows) top = sel - rows + 1; return 1; }
    return 0;
}
static void m_click(rect_t b, int x, int y){
    rect_t sb = { b.x + b.w - 110, b.y, 104, UI_BTN_H };
    if(ui_contains(sb, x, y)){ if(mp3_playing()) stop_now(); else play_sel(); return; }
    rect_t lb = { b.x, b.y + UI_BTN_H + 16, b.w, b.h - UI_BTN_H - 16 };
    int rows = ui_list_rows(lb);
    for(int i = 0; i < rows; i++){
        if(ui_contains(ui_list_row(lb, i), x, y) && top + i < nsongs){
            if(top + i == sel) play_sel();
            else sel = top + i;
            return;
        }
    }
}
static void m_scroll(rect_t b, int x, int y, int dz){
    (void)b; (void)x; (void)y;
    rect_t lb = { b.x, b.y + UI_BTN_H + 16, b.w, b.h - UI_BTN_H - 16 };
    int rows = ui_list_rows(lb);
    top += dz * 3;
    if(top > nsongs - rows) top = nsongs - rows;
    if(top < 0) top = 0;
    if(sel < top) sel = top;
    if(sel >= top + rows) sel = top + rows - 1;
}

const app_t app_music = {
    .name = "Music",
    .icon = UI_ICO_MUSIC,
    .open = m_open,
    .close = m_close,
    .draw = m_draw,
    .key = m_key,
    .click = m_click,
    .tick = m_tick,
    .scroll = m_scroll,
};
