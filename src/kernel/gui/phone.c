/* phone.c — the phone shell used by the touch build.
 *
 * A phone is portrait, has no title bars, and starts on an app grid rather than a
 * desktop. This module draws that home screen (status bar, app grid, dock, gesture
 * bar) and the small amount of input that belongs to the shell: launching an app,
 * going home with a swipe up from the bottom, pulling notifications down from the
 * top, and the back arrow in an app. The windows and apps themselves are the same
 * ones the desktop uses, resized to fill the screen.
 */
#ifdef PHONE
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/net.h"
#include "gui_internal.h"

#define STATUS_H  40
#define NAV_H     16
#define GRID_Y    76
#define GRID_COLS 3
#define CELL_W    190
#define CELL_H    122
#define DOCK_H    72

enum { PH_NONE = -1, PH_BACK = -2, PH_NOTIF = -3 };
static u32 sw = 0, sh = 0;
static int scroll = 0, scroll_max = 0;
static int scroll_tgt = 0;
static int px = -1, py = -1, pending = PH_NONE, swiping = 0;
static int home_dirty = 1;

void ph_init(u32 w, u32 h){ sw = w; sh = h; scroll = scroll_tgt = 0; home_dirty = 1; }

static int rows(void){ int n = ui_app_count(); return (n + GRID_COLS - 1) / GRID_COLS; }
static void clamp_scroll(void){
    int used = rows() * CELL_H;
    int room = (int)sh - GRID_Y - DOCK_H - NAV_H - 8;
    scroll_max = used > room ? used - room : 0;
    if(scroll_tgt < 0) scroll_tgt = 0;
    if(scroll_tgt > scroll_max) scroll_tgt = scroll_max;
    if(scroll < 0) scroll = 0;
    if(scroll > scroll_max) scroll = scroll_max;
}

static rect_t grid_cell(int i){
    int col = i % GRID_COLS, row = i / GRID_COLS;
    int w = (int)sw / GRID_COLS;
    return (rect_t){ (u32)(col * w), (u32)(GRID_Y + row * CELL_H - scroll),
                     (u32)w, CELL_H };
}
static rect_t dock_rect(void){ return (rect_t){ 16, sh - DOCK_H - NAV_H - 8, sw - 32, DOCK_H }; }
static rect_t dock_icon(int i, int n){
    rect_t d = dock_rect();
    int step = (int)d.w / n, size = 48;
    return (rect_t){ d.x + (u32)(i * step + (step - size) / 2), d.y + 12, size, size };
}
static rect_t back_btn(void){ return (rect_t){ 64, 44, 48, 44 }; }

/* ---- hit testing: app index, or one of the shell actions ---- */
int ph_hit(int x, int y){
    if(back_btn().x && ui_contains(back_btn(), x, y)) return PH_BACK;
    if(y < STATUS_H) return PH_NOTIF;
    if(ui_contains(dock_rect(), x, y)){
        int n = ui_app_count() < 5 ? ui_app_count() : 5;
        for(int i = 0; i < n; i++) if(ui_contains(dock_icon(i, n), x, y)) return i;
        int nearest = 0, best = 1 << 29;           /* anywhere on the dock picks an app */
        for(int i = 0; i < n; i++){
            rect_t t = dock_icon(i, n);
            int d = (x > (int)t.x + (int)t.w/2 ? x - ((int)t.x + (int)t.w/2) : (int)t.x + (int)t.w/2 - x);
            if(d < best){ best = d; nearest = i; }
        }
        return nearest;
    }
    for(int a = 0; a < ui_app_count(); a++){
        rect_t c = grid_cell(a);
        if(ui_contains(c, x, y)) return a;
    }
    return PH_NONE;
}

/* Returns 1 when the press belongs to the shell. The action is taken on release,
 * so a swipe that starts on an icon never launches it. */
int ph_press(int x, int y, u64 now, int top_app){
    (void)now;
    int h = ph_hit(x, y);
    if(top_app >= 0) return h == PH_BACK;     /* only the back arrow belongs to the shell */
    if(h == PH_BACK || h == PH_NOTIF || h >= 0) return 1;
    return y >= STATUS_H;                     /* empty home: consume it, nothing to do */
}

enum { PH_A_NONE = 0, PH_A_HOME, PH_A_NOTIF, PH_A_BACK, PH_A_SCROLL };

/* Swipe up from the nav bar goes home; down from the status bar opens notifications;
 * swiping over the grid scrolls it. Returns the action to take. */
int ph_update(int x, int y, int down, u64 now, int top_app){
    (void)now;
    clamp_scroll();
    int action = PH_A_NONE;
    static u64 last_t = 0;
    if(down && px >= 0 && now - last_t > 80){ px = py = -1; pending = PH_NONE; }
    if(down) last_t = now;
    if(down && px < 0){ px = x; py = y; swiping = 0; pending = ph_hit(x, y); }
    if(down && px >= 0){
        int d = (x > px ? x - px : px - x) + (y > py ? y - py : py - y);
        if(d > 8) swiping = 1;
    }
    if(!down && px >= 0){
        int dx = x - px, dy = y - py;
        if(py >= (int)sh - NAV_H - 28 && dy < -50) action = PH_A_HOME;
        else if(py < STATUS_H + 20 && dy > 50) action = PH_A_NOTIF;
        else if(pending == PH_BACK && !swiping) action = PH_A_BACK;
        else if(dy < -8 && dy > -300 && py > STATUS_H + 24 && py < (int)sh - DOCK_H){
            scroll_tgt += -dy; clamp_scroll(); action = PH_A_SCROLL;
        }
        else if(!swiping && pending >= 0 && py >= STATUS_H && top_app < 0){
            action = pending + 100;             /* 100 + the app index */
        }
        px = py = -1; swiping = 0; pending = PH_NONE;
    }
    return action;
}

void ph_tick(void){
    clamp_scroll();
    if(scroll != scroll_tgt){
        int d = scroll_tgt - scroll;
        scroll += d > 12 ? 12 : d < -12 ? -12 : d;
        home_dirty = 1;
    }
}

void ph_damage(void){ if(home_dirty){ gui_damage_all(); home_dirty = 0; } }

static void icon_tile(int a, rect_t c, int selected){
    if(c.y + c.h < GRID_Y || c.y > (int)sh - DOCK_H) return;
    if(selected) ui_rrect(c.x + 6, c.y + 4, c.w - 12, c.h - 8, 14, 0x2C373F);
    int size = 64;
    u32 ix = c.x + (c.w - size) / 2, iy = c.y + 10;
    ui_rrect(ix + 1, iy + 2, size, size, 14, C_SHADOW);
    ui_rrect(ix, iy, size, size, 14, 0x253139);
    ui_rrect(ix + 1, iy + 1, size - 2, size - 2, 13, 0x1F2A31);
    ui_icon_scaled(ui_apps[a]->icon, ix + (size - 44) / 2, iy + (size - 44) / 2, 44, ui_accent());
    char name[16];
    ui_copy(name, ui_apps[a]->name, sizeof name);
    if(ui_len(name) > 14){ name[12] = '.'; name[13] = '.'; name[14] = 0; }
    u32 tw = ui_text_w(name, 1);
    ui_text(c.x + (c.w - tw) / 2 + 1, iy + size + 12 + 1, name, 0, 1);
    ui_text(c.x + (c.w - tw) / 2, iy + size + 12, name, C_TEXT, 1);
}

void ph_draw_home(int sel){
    for(int a = 0; a < ui_app_count(); a++) icon_tile(a, grid_cell(a), a == sel);
    if(scroll_max){
        int y = (int)sh - DOCK_H - NAV_H - 4;
        ui_fill((rect_t){ sw / 2 - 30, y, 60, 2 }, 0x44525B);
        ui_fill((rect_t){ sw / 2 - 30 + (u32)(scroll * 60 / scroll_max), y, 16, 2 }, C_TEXT);
    }
}

void ph_draw_dock(void){
    rect_t d = dock_rect();
    int n = ui_app_count() < 5 ? ui_app_count() : 5;
    ui_rrect(d.x + 1, d.y + 2, d.w, d.h, 24, C_SHADOW);
    ui_rrect(d.x, d.y, d.w, d.h, 24, 0x2A343C);
    ui_rrect(d.x + 1, d.y + 1, d.w - 2, d.h - 2, 23, 0x1B242A);
    static const int which[5] = { UI_ICO_BROWSER, UI_ICO_FILES, UI_ICO_NOTES, UI_ICO_SETTINGS, UI_ICO_STORE };
    for(int i = 0; i < n; i++){
        rect_t t = dock_icon(i, n);
        ui_icon_scaled(which[i], t.x, t.y, t.w, ui_accent());
    }
    /* the gesture pill: swipe up from here to go home */
    ui_rrect(sw / 2 - 36, sh - 10, 72, 4, 2, 0x77909E);
}

void ph_draw_status(void){
    ui_fill((rect_t){ 0, 0, sw, STATUS_H }, 0x11181D);
    char clk[8] = "";
    ui_clock(clk);
    ui_text(16, 10, clk, C_TEXT, 2);
    /* Ethernet link icon: drawn from the NIC the drivers actually claimed (net_up).
       No card has been claimed yet? Draw it dim — there is no network to show. */
    {
        int bx = (int)sw - 120, by = 10;
        u32 col = net_up() ? C_GOOD : C_DIM;
        /* connector body with eight pins */
        ui_rrect((u32)bx, (u32)by + 5, 22, 16, 3, col);
        for(int i = 0; i < 4; i++){
            ui_fill((rect_t){ (u32)(bx + 3 + i * 5), (u32)(by + 8), 2, 6 }, 0x11181D);
        }
        /* the cable running up-right from the plug */
        ui_line(bx + 22, by + 13, bx + 29, by + 13, 2, col);
        ui_line(bx + 29, by + 13, bx + 29, by + 4, 2, col);
    }
    ui_text(sw - 40, 10, "am", ui_accent(), 2);
    ui_fill((rect_t){ 0, STATUS_H, sw, 1 }, C_SEP);
}

void ph_draw_app_bar(int a){
    ui_fill((rect_t){ 0, STATUS_H, sw, 56 }, 0x151D23);
    ui_fill((rect_t){ 0, STATUS_H + 56, sw, 1 }, C_SEP);
    if(a >= 0){
        /* back: a chevron made of two thick segments */
        ui_line(back_btn().x + 26, back_btn().y + 14, back_btn().x + 14, back_btn().y + 22, 3, C_TEXT);
        ui_line(back_btn().x + 14, back_btn().y + 22, back_btn().x + 26, back_btn().y + 30, 3, C_TEXT);
        u32 tw = ui_text_w(ui_apps[a]->name, 2);
        ui_text((sw - tw) / 2, STATUS_H + 12, ui_apps[a]->name, C_TEXT, 2);
        ui_icon(ui_apps[a]->icon, sw - 44, STATUS_H + 10, C_MUTED);
    }
    ui_rrect(sw / 2 - 36, sh - 6, 72, 4, 2, 0x77909E);
}
#endif
