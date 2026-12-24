/* Desktop icons: a tile for each app, built in or installed, on a grid down the left of
 * the screen. An icon is a number: a built-in app's index, or PH_PKG + n for a package.
 * Click selects one, double-click opens it, and dragging moves it to another grid cell
 * (swapping with an icon already there). Positions last for the session. */
#include "gui_internal.h"
#include "amdroid/fb.h"
#include "amdroid/appicon.h"
#include "amdroid/pkg.h"

#define DK_X0     28
#define DK_Y0     20          /* from the top of the free area */
#define DK_CELL_W 128
#define DK_CELL_H 124
#define DK_TILE   64

#define DK_IDS (PH_PKG + PKG_MAX_APPS)
static int cell_of[DK_IDS];           /* grid cell of each icon */
static int rows = 6;
static u32 scr_w, scr_h;
static int sel = -1;                  /* selected icon (an app index) */
static int press_app = -1;            /* pressed, maybe about to be dragged */
static int press_x, press_y;
static int dragging = 0;
static int last_app = -1;             /* for double-clicks */
static u64 last_at = 0;
static int hov = -1;                  /* the icon under the pointer */
static int sh_cells[DK_IDS];          /* where each icon was last drawn */

static pkg_meta_t pkgs[PKG_MAX_APPS];
static int npkgs = 0;
static char cell_id[DK_IDS - PH_PKG][PKG_ID_MAX];      /* whose cell_of[PH_PKG + n] that is */

/* the n-th icon on the desktop, and how many there are: built-ins in registry order,
 * minus any the desktop does not show (Fuss Builder outside Developer Mode) */
static int builtins_visible(void){
    int n = 0;
    for(int a = 0; a < ui_app_count(); a++) if(app_dev_visible(a)) n++;
    return n;
}
static int icon_count(void){ return builtins_visible() + npkgs; }
static int icon_id(int n){
    int nb = builtins_visible();
    if(n < nb){
        for(int a = 0; a < ui_app_count(); a++){
            if(!app_dev_visible(a)) continue;
            if(n-- == 0) return a;
        }
    }
    return PH_PKG + n - nb;
}
static int cell_used(int c, int upto){                 /* by a built-in or one of the first 'upto' packages */
    for(int a = 0; a < ui_app_count(); a++) if(cell_of[a] == c) return 1;
    for(int k = 0; k < upto; k++) if(cell_of[PH_PKG + k] == c) return 1;
    return 0;
}
/* After an install or a removal: each package keeps its place, a new one takes the first free. */
static void pkg_sync(void){
    static u32 seen = 0;
    if(seen == pkg_generation()) return;
    seen = pkg_generation();
    static char old_id[PKG_MAX_APPS][PKG_ID_MAX];
    static int old_cell[PKG_MAX_APPS];
    int nold = npkgs;
    for(int k = 0; k < nold; k++){ ui_copy(old_id[k], cell_id[k], PKG_ID_MAX); old_cell[k] = cell_of[PH_PKG + k]; }
    npkgs = pkg_list(pkgs, PKG_MAX_APPS);
    for(int k = 0; k < npkgs; k++){
        ui_copy(cell_id[k], pkgs[k].id, PKG_ID_MAX);
        cell_of[PH_PKG + k] = -1;
        for(int j = 0; j < nold; j++) if(ui_streq(old_id[j], pkgs[k].id)) cell_of[PH_PKG + k] = old_cell[j];
    }
    for(int k = 0; k < npkgs; k++){
        if(cell_of[PH_PKG + k] >= 0) continue;
        int c = 0;
        while(cell_used(c, npkgs)) c++;
        cell_of[PH_PKG + k] = c;
    }
    for(int k = 0; k < PKG_MAX_APPS; k++) sh_cells[PH_PKG + k] = -1;
    gui_damage_all();
}
const char *desk_pkg_id(int a){ return a >= PH_PKG && a - PH_PKG < npkgs ? pkgs[a - PH_PKG].id : 0; }
const char *desk_pkg_name(int a){
    if(a < PH_PKG || a - PH_PKG >= npkgs) return "";
    return pkgs[a - PH_PKG].name[0] ? pkgs[a - PH_PKG].name : pkgs[a - PH_PKG].id;
}

void desk_set_hover(int a){ hov = a; }

void desk_sort(void){
    /* pack only the visible icons, in order: a hidden app's old index cell would
     * waste a grid slot and push the last icons clean off the right edge */
    int v = 0;
    for(int a = 0; a < UI_MAX_APPS; a++) cell_of[a] = app_dev_visible(a) ? v++ : -1;
    for(int k = 0; k < npkgs; k++) cell_of[PH_PKG + k] = v + k;
}

void desk_init(u32 sw, u32 sh){
    scr_w = sw; scr_h = sh;
    for(int a = 0; a < DK_IDS; a++) sh_cells[a] = -1;
    static int done = 0;
    if(!done){ desk_sort(); done = 1; }     /* keep the arrangement across sign-ins */
    pkg_sync();
}

/* The icon grid lies in the free area, clear of a dock on the left and above one along the
 * bottom. */
static int grid_x0(void){ return (int)lay_work_to().x + DK_X0 + dk_reserve_left(); }
static int grid_y0(void){ return (int)lay_work_to().y + DK_Y0; }
static int grid_rows(void){
    rect_t w = lay_work_to();
    int r = ((int)(w.y + w.h) - grid_y0() - 8 - dk_reserve_bottom()) / DK_CELL_H;
    return r < 1 ? 1 : r;
}

/* The grid's right edge: the work area's right side (clear of a docked island/
 * taskbar strip), less what a right-edge dock takes. Icons used to run under
 * the island pill docked on the right because the fit below used the full
 * screen width. */
static int grid_right(void){
    rect_t w = lay_work_to();
    int r = (int)(w.x + w.w) - dk_reserve_right();
    return r > grid_x0() ? r : grid_x0();
}

/* The cell width: DK_CELL_W while the icons fit across the work area, then
 * narrower so every icon is on the screen (800x600 with a dozen installed
 * apps needs seven columns, which is 110 px each, not a seventh column off
 * the right edge). */
static int cell_w(void){
    int r = grid_rows(), n = icon_count();
    if(scr_w == 0 || r < 1 || n < 1) return DK_CELL_W;
    int cols = (n + r - 1) / r, fit = grid_right() - grid_x0();
    if(fit < DK_CELL_W) return DK_CELL_W;
    int w = fit / cols;
    return w < DK_CELL_W ? (w < 72 ? 72 : w) : DK_CELL_W;
}
static rect_t cell_rect(int c){
    rows = grid_rows();
    return (rect_t){ (u32)(grid_x0() + (c / rows) * cell_w()), (u32)(grid_y0() + (c % rows) * DK_CELL_H), (u32)cell_w(), DK_CELL_H };
}

/* Where app a's icon is: its cell, or on the way there while the bars move. */
static rect_t from_rect[DK_IDS];
static rect_t app_rect(int a){ return lay_mix_rect(from_rect[a], cell_rect(cell_of[a])); }
void desk_relayout_begin(void){
    for(int i = 0; i < icon_count(); i++) from_rect[icon_id(i)] = app_rect(icon_id(i));
}

static rect_t hit_rect(int a){
    rect_t r = app_rect(a);
    return (rect_t){ r.x + 8, r.y + 4, r.w - 16, r.h - 12 };
}

/* The cell under (x, y), or -1. */
static int cell_at(int x, int y){
    rows = grid_rows();
    if(x < grid_x0() || y < grid_y0()) return -1;
    int cw = cell_w();
    int col = (x - grid_x0()) / cw, row = (y - grid_y0()) / DK_CELL_H;
    if(row >= rows) return -1;
    if(grid_x0() + (col + 1) * cw > grid_right()) return -1;
    return col * rows + row;
}

int desk_hit(int x, int y){
    pkg_sync();
    for(int i = 0; i < icon_count(); i++)
        if(ui_contains(hit_rect(icon_id(i)), x, y)) return icon_id(i);
    return -1;
}

void desk_select(int a){ sel = a; }

/* A press on the desktop. Returns the app to open (a double-click), or -1. */
int desk_press(int x, int y, u64 now){
    int a = desk_hit(x, y);
    sel = a;
    if(a < 0){ last_app = -1; return -1; }
    if(a == last_app && now - last_at < 40){ last_app = -1; press_app = -1; sel = -1; return a; }   /* opened: no highlight left behind */
    last_app = a;
    last_at = now;
    press_app = a;
    press_x = x; press_y = y;
    dragging = 0;
    return -1;
}

/* The pointer and button each frame: drags an icon, and drops it on release. */
void desk_update(int x, int y, int down){
    if(press_app < 0) return;
    if(down){
        int d = (x > press_x ? x - press_x : press_x - x) + (y > press_y ? y - press_y : press_y - y);
        if(d > 8) dragging = 1;
        return;
    }
    if(dragging){
        int c = cell_at(x, y);
        if(c >= 0 && c != cell_of[press_app]){
            for(int i = 0; i < icon_count(); i++){
                int b = icon_id(i);
                if(b != press_app && cell_of[b] == c){ cell_of[b] = cell_of[press_app]; break; }   /* swap */
            }
            cell_of[press_app] = c;
        }
        last_app = -1;                  /* a drag is not half of a double-click */
    }
    press_app = -1;
    dragging = 0;
}

static void tile(int a, u32 x, u32 y, int selected, int hover){
    int cw = cell_w();
    if(!fb_clip_hits((i32)x, (i32)y, cw, DK_CELL_H)) return;
    /* the cell's highlight */
    if(selected || hover){
        u32 bg = selected ? ui_lerp(0x1A2026, ui_accent(), 70) : 0x252E35;
        ui_rrect(x + 8, y + 4, (u32)cw - 16, DK_CELL_H - 12, 14, bg);
    }
    /* the icon on a rounded tile with a shadow */
    u32 tx = x + (u32)(cw - DK_TILE) / 2, ty = y + 12;
    ui_rrect(tx + 2, ty + 4, DK_TILE, DK_TILE, 19, C_SHADOW);
    const char *full = a < PH_PKG ? ui_apps[a]->name : desk_pkg_name(a);
    if(a < PH_PKG) ui_app_icon(ui_apps[a]->icon, (int)tx, (int)ty, DK_TILE);
    else ui_pkg_tile(full, pkgs[a - PH_PKG].art, pkg_color(&pkgs[a - PH_PKG]), (int)tx, (int)ty, DK_TILE);
    /* the name under it, with a shadow so it reads on any wallpaper, cut to fit the cell */
    int maxch = (cw - 16) / 8;
    if(maxch < 4) maxch = 4;
    char name[20];
    ui_copy(name, full, 20);
    if(ui_len(full) > (u32)maxch){ name[maxch - 2] = '.'; name[maxch - 1] = '.'; name[maxch] = 0; }
    u32 w = ui_text_w(name, 1);
    u32 lx = x + (u32)(cw - (int)w) / 2, ly = ty + DK_TILE + 12;
    ui_text(lx + 1, ly + 1, name, 0x000000, 1);
    ui_text(lx, ly, name, C_TEXT, 1);
}

/* While an icon is dragged: the cell it would land in, and where it floats. */
static int drag_x, drag_y, drag_cell;
static void drag_place(int mx, int my){
    drag_cell = cell_at(mx, my);
    drag_x = mx - cell_w() / 2; drag_y = my - 40;
    if(drag_x < 0) drag_x = 0;
    if(drag_y < 0) drag_y = 0;
}

/* What was last drawn, to tell what changed. */
static int sh_hov = -1, sh_sel = -1;
static int sh_drag = -1, sh_drag_x, sh_drag_y, sh_drag_cell = -1;

static void damage_cell(int c){
    if(c < 0) return;
    rect_t r = cell_rect(c);
    gui_damage((int)r.x, (int)r.y, (int)r.w, (int)r.h);
}

void desk_damage(int mx, int my){
    pkg_sync();
    int n = icon_count(), moved = 0;
    for(int i = 0; i < n; i++){
        int a = icon_id(i);
        if(sh_cells[a] != cell_of[a]){ damage_cell(sh_cells[a]); damage_cell(cell_of[a]); moved = 1; }
    }
    if(moved) for(int i = 0; i < n; i++) sh_cells[icon_id(i)] = cell_of[icon_id(i)];
    int h = dragging ? -1 : hov;
    if(h != sh_hov){
        if(sh_hov >= 0) damage_cell(cell_of[sh_hov]);
        if(h >= 0) damage_cell(cell_of[h]);
        sh_hov = h;
    }
    if(sel != sh_sel){
        if(sh_sel >= 0) damage_cell(cell_of[sh_sel]);
        if(sel >= 0) damage_cell(cell_of[sel]);
        sh_sel = sel;
    }
    int drag = dragging && press_app >= 0 ? press_app : -1;
    if(drag >= 0) drag_place(mx, my);
    if(drag != sh_drag || (drag >= 0 && (drag_x != sh_drag_x || drag_y != sh_drag_y || drag_cell != sh_drag_cell))){
        if(sh_drag >= 0){
            gui_damage(sh_drag_x, sh_drag_y, cell_w(), DK_CELL_H);
            damage_cell(sh_drag_cell);
            damage_cell(cell_of[sh_drag]);
        }
        if(drag >= 0){
            gui_damage(drag_x, drag_y, cell_w(), DK_CELL_H);
            damage_cell(drag_cell);
            damage_cell(cell_of[drag]);
        }
        sh_drag = drag; sh_drag_x = drag_x; sh_drag_y = drag_y; sh_drag_cell = drag_cell;
    }
}

void desk_draw_plain(void){
    pkg_sync();
    for(int i = 0; i < icon_count(); i++){
        int a = icon_id(i);
        rect_t r = app_rect(a);
        tile(a, r.x, r.y, 0, 0);
    }
}

u32 desk_signature(void){
    u32 h = (u32)grid_x0() * 31u + (u32)grid_rows() + (u32)grid_y0() * 977u + (u32)lay_t() * 7919u;
    for(int i = 0; i < icon_count(); i++) h = h * 33u + (u32)cell_of[icon_id(i)] + 1u;
    h += pkg_generation() * 131071u;
    return h;
}

void desk_draw(void){
    pkg_sync();
    for(int i = 0; i < icon_count(); i++){
        int a = icon_id(i);
        if(dragging && a == press_app) continue;
        rect_t r = app_rect(a);
        tile(a, r.x, r.y, a == sel, a == hov && !dragging);
    }
    if(dragging && press_app >= 0){
        /* where it will land, then the icon under the pointer */
        if(drag_cell >= 0){
            rect_t r = cell_rect(drag_cell);
            u32 ac = ui_accent();
            ui_fill((rect_t){ r.x + 8, r.y + 4, r.w - 16, 2 }, ac);
            ui_fill((rect_t){ r.x + 8, r.y + r.h - 10, r.w - 16, 2 }, ac);
            ui_fill((rect_t){ r.x + 8, r.y + 4, 2, r.h - 12 }, ac);
            ui_fill((rect_t){ r.x + r.w - 10, r.y + 4, 2, r.h - 12 }, ac);
        }
        tile(press_app, (u32)drag_x, (u32)drag_y, 1, 0);
    }
}
