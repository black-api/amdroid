/* Taskbar (Start, Search, pinned and open apps, Terminal, clock) and the Start menu. */
#include "gui_internal.h"
#include "amdroid/sched.h"
#include "amdroid/pmm.h"
#include "amdroid/timer.h"
#include "amdroid/keyboard.h"
#include "amdroid/fb.h"
#include "amdroid/pkg.h"
#include "amdroid/appicon.h"

#define BAR_H       48
#define BAR_MARGIN  12                 /* gap between the taskbar and the screen bottom */
#define BAR_ITEM    52                 /* width of one taskbar slot */
#define BAR_PAD     14
#define BAR_STATS_W 118                /* live CPU / RAM block inside the pill */
#define BAR_CLOCK_W 108                /* the clock lives inside the pill too */
#define BAR_AWAY    80                 /* far enough to be off the screen */

/* Docked to an edge, the island is the taskbar: one black shape growing out of that edge. */
#define NB_H        lay_strip_h()      /* lying along the top or bottom: fills the whole island strip (Settings), so the pill's edge is flush with a maximized window's */
#define NB_W        52                 /* standing on a side */
#define NB_PITCH    42
#define NB_VPITCH   40
#define NB_ICON     30
#define NB_PAD      14
#define NB_SEP      14                 /* the line before Control Center */
#define NB_CLOCK    96
#define NB_LENS     46                 /* the live ball, at the top of a standing bar */
#define NB_R        16                 /* the curved shoulders where it meets the edge */
#define NB_ROUND    lay_curve_radius() /* fully rounded pill ends: the same curve a maximized window takes on the island side, so pill + window read as one shape */
#define NB_BLACK    0x06070A
#define NB_HOVER    0x20262E
#define NB_CLOSE    40                 /* ticks a side bar stays open after the pointer leaves */
#define NB_DWELL    40                 /* ...and the pointer rests this long to open it: before
                                          that, a click is the live ball's */

/* Pinned apps keep their place on the taskbar; any other app (and an installed app's window)
 * gets a slot after them only while it is open. Right-click an icon to pin or unpin it. */

int tb_items(item_t *it){
    int n = 0;
    it[n++] = (item_t){ IT_START, 0 };
    it[n++] = (item_t){ IT_SEARCH, 0 };
    for(int a = 0; a < ui_app_count(); a++) if(ui_pinned(a) && app_dev_visible(a)) it[n++] = (item_t){ IT_APP, a };
    for(int a = 0; a < ui_app_count(); a++) if(!ui_pinned(a) && win_is_open(a)) it[n++] = (item_t){ IT_APP, a };
    for(int a = UI_FIRST_WIN; a < UI_FIRST_WIN + UI_NWIN; a++)    /* installed apps, while open */
        if(win_is_open(a)) it[n++] = (item_t){ IT_APP, a };
    it[n++] = (item_t){ IT_TERM, 0 };
    it[n++] = (item_t){ IT_CC, 0 };
    return n;
}

/* Where everything is. */
typedef struct { rect_t bar, item[TB_MAX_ITEMS], stats, clock; } geo_t;
static geo_t geo;
static int geo_n = 0;

/* The ordinary bar, floating along the bottom. */
static void geo_for(geo_t *g, int n, int sw, int sh){
    int pitch = (sw - 16 - 2 * BAR_PAD - BAR_STATS_W - BAR_CLOCK_W) / (n ? n : 1);
    if(pitch > BAR_ITEM) pitch = BAR_ITEM;
    int w = n * pitch + 2 * BAR_PAD + BAR_STATS_W + BAR_CLOCK_W;
    int x = (sw - w) / 2, y = sh - BAR_MARGIN - BAR_H;
    g->bar = (rect_t){ (u32)x, (u32)y, (u32)w, BAR_H };
    for(int i = 0; i < TB_MAX_ITEMS; i++)
        g->item[i] = (rect_t){ (u32)(x + BAR_PAD + i * pitch), (u32)(y + 6), (u32)(pitch - 8), BAR_H - 12 };
    int sx = x + BAR_PAD + n * pitch;
    g->stats = (rect_t){ (u32)sx, (u32)y, BAR_STATS_W, BAR_H };
    g->clock = (rect_t){ (u32)(x + w - BAR_CLOCK_W), (u32)(y + 4), BAR_CLOCK_W - 10, BAR_H - 8 };
}

/* ---- the one-piece bar ---- */
static rect_t nb;                      /* its shape now: it eases towards what it should be */
static int nb_open = 1;                /* a side bar rests as a ball */
static int nb_hold = 0;
static u64 nb_seen = 0, nb_last = 0, over_since = 0;
static int side_out = 0;

static int docked(void){ return lay_edge() != EDGE_NONE; }
static int standing(void){ return lay_edge() == EDGE_LEFT || lay_edge() == EDGE_RIGHT; }
/* Dragged away, or just let go on another edge that has not been taken up yet. */
static int away(void){ return isl_dragging() || ui_prefs.isl_dock != lay_edge(); }

/* The Start menu, a panel or a menu is open: a side bar stays out. */
void tb_hold(int on){ nb_hold = on; }

/* How far down a side it sits (the pointer's height while it is being slid there). */
static int along(int sh){
    if(isl_sliding()) return ui_mouse_y();
    return ui_prefs.isl_along ? ui_prefs.isl_along * sh / 1000 : sh / 2;
}

/* The shape when it is out, and where everything in it goes. */
static rect_t notch_geo(geo_t *g, int n, int sw, int sh){
    int e = lay_edge();
    if(!n) n = 1;
    if(!standing()){
        int pitch = (sw - 2 * NB_R - 2 * NB_PAD - NB_SEP - NB_CLOCK) / n;
        if(pitch > NB_PITCH) pitch = NB_PITCH;
        int w = 2 * NB_PAD + n * pitch + NB_SEP + NB_CLOCK;
        int x = (sw - w) / 2, y = e == EDGE_TOP ? 0 : sh - NB_H;
        for(int i = 0; i < TB_MAX_ITEMS; i++){
            int ix = x + NB_PAD + i * pitch + (i >= n - 1 ? NB_SEP : 0);      /* the last: Control Center */
            g->item[i] = (rect_t){ (u32)ix, (u32)(y + 5), (u32)pitch, NB_H - 10 };        /* no gaps to miss into */
        }
        g->clock = (rect_t){ (u32)(x + w - NB_PAD - NB_CLOCK + 8), (u32)(y + 5), NB_CLOCK - 8, NB_H - 10 };
        g->bar = (rect_t){ (u32)x, (u32)y, (u32)w, NB_H };
    } else {
        int pitch = (sh - 2 * NB_R - NB_LENS - 44) / n;
        if(pitch > NB_VPITCH) pitch = NB_VPITCH;
        int h = NB_LENS + n * pitch + 44;
        int x = e == EDGE_LEFT ? 0 : sw - NB_W, y = along(sh) - h / 2;     /* around the ball's place */
        if(y > sh - h - NB_R) y = sh - h - NB_R;
        if(y < NB_R) y = NB_R;
        for(int i = 0; i < TB_MAX_ITEMS; i++)
            g->item[i] = (rect_t){ (u32)(x + 6), (u32)(y + NB_LENS + i * pitch), NB_W - 12, (u32)pitch };
        g->clock = (rect_t){ (u32)(x + 4), (u32)(y + h - 38), NB_W - 8, 28 };
        g->bar = (rect_t){ (u32)x, (u32)y, NB_W, (u32)h };
    }
    g->stats = g->clock;
    return g->bar;
}

static void notch_update(int n, int sw, int sh){
    u64 now = timer_ticks();
    u64 steps = now - nb_last > 8 ? 8 : now - nb_last;
    nb_last = now;
    rect_t to = notch_geo(&geo, n, sw, sh), dropped;
    nb_open = 1;
    if(standing()){
        int by = along(sh) - NB_W / 2;
        if(by > sh - NB_W - NB_R) by = sh - NB_W - NB_R;
        if(by < NB_R) by = NB_R;
        rect_t ball = { lay_edge() == EDGE_LEFT ? 4u : (u32)(sw - 4 - NB_W), (u32)by, NB_W, NB_W };
        if(isl_sliding()){                             /* the ball, right under the pointer */
            nb = ball;
            nb_open = 0;
            nb_seen = now;
            return;
        }
        int over = nb.w && (ui_contains(nb, ui_mouse_x(), ui_mouse_y()) || ui_contains(ball, ui_mouse_x(), ui_mouse_y()));
        if(!over) over_since = 0;
        else if(!over_since) over_since = now;
        if(over && (side_out || (!isl_pressing() && now - over_since >= NB_DWELL))) nb_seen = now;
        nb_open = nb_hold || (nb_seen && now - nb_seen < NB_CLOSE);
        if(ui_prefs.isl_fs == 2 && isl_fs_suppressed()) nb_open = 0;   /* hidden fully: hover does not reveal */
        side_out = nb_open;
        if(!nb_open) to = ball;
    }
    if(isl_drop_take(&dropped)) nb = dropped;           /* it grows from where it was let go */
    if(!nb.w || !ui_anim_on){ nb = to; return; }
    for(u64 k = 0; k < steps; k++){
        nb.x = (u32)isl_step((int)nb.x, (int)to.x);
        nb.y = (u32)isl_step((int)nb.y, (int)to.y);
        nb.w = (u32)isl_step((int)nb.w, (int)to.w);
        nb.h = (u32)isl_step((int)nb.h, (int)to.h);
    }
}

/* Whether something lies inside the shape as it is now: it is drawn (also while the bar is
 * folding away, so that it is never an empty black slab). */
static int inside(rect_t r){
    return r.x >= nb.x && r.y >= nb.y && r.x + r.w <= nb.x + nb.w && r.y + r.h <= nb.y + nb.h;
}
/* ...and whether it can be clicked. */
static int shown(rect_t r){
    if(!docked()) return 1;
    return !away() && nb_open && inside(r);
}

int tb_face_hit(int x, int y){
    /* hidden ball (fullscreen app, isl_fs 1/2): taps pass to the app */
    if(isl_fs_suppressed() && !nb_open && !isl_card_showing()) return 0;
    if(!docked() || !standing() || away() || !ui_contains(nb, x, y)) return 0;
    return !nb_open || y < (int)geo.bar.y + NB_LENS;
}

int tb_notch_hit(int x, int y){
    if(isl_fs_suppressed() && !nb_open && !isl_card_showing()) return 0;
    return docked() && !away() && ui_contains(nb, x, y);
}
rect_t tb_notch_rect(void){ return nb; }

/* The edge is about to change. */
void tb_relayout_begin(void){ nb_seen = 0; }

void tb_update(int n, u32 sw, u32 sh){
    geo_n = n;
    if(docked()){ notch_update(n, (int)sw, (int)sh); return; }
    nb = (rect_t){ 0, 0, 0, 0 };
    geo_for(&geo, n, (int)sw, (int)sh);
    if(lay_moving()){                                  /* back to normal: it slides in from below */
        u32 by = (u32)((255 - lay_t()) * BAR_AWAY / 255);
        geo.bar.y += by; geo.stats.y += by; geo.clock.y += by;
        for(int i = 0; i < TB_MAX_ITEMS; i++) geo.item[i].y += by;
    }
}

rect_t tb_bar(int n, u32 sw, u32 sh){
    if(n != geo_n || !geo.bar.w) tb_update(n, sw, sh);
    return geo.bar;
}
static rect_t tb_item(int i){ return geo.item[i]; }
int tb_hit(rect_t bar, int n, int x, int y){
    (void)bar;
    for(int i = 0; i < n; i++)
        if(ui_contains(tb_item(i), x, y) && shown(tb_item(i))) return i;
    return -1;
}

int tb_clock_hit(rect_t bar, int x, int y){
    (void)bar;
    return ui_contains(geo.clock, x, y) && shown(geo.clock);
}

/* ---- live system stats (real measurements, sampled twice a second) ----
 * CPU comes from the scheduler's TSC accounting (busy = not halted-idle),
 * RAM from the physical page allocator. */
#define STATS_TICKS 50               /* 0.5 s at 100 Hz */
static u64 st_last_tsc = 0, st_last_idle = 0, st_last_at = 0;
static int st_sampled = 0;
static u32 st_cpu = 0;               /* tenths of a percent */
static u32 st_ram_pct = 0;           /* whole percent */
static char st_clock[8] = "";       /* hh:mm, read from the RTC with the rest */
static void tb_stats(u64 now){
    if(st_sampled && now - st_last_at < STATS_TICKS) return;
    ui_clock(st_clock);
    proc_info_t pi[4];
    u64 idle = 0;
    proc_info(pi, 4, &idle);
    u64 tsc = sched_tsc();
    if(st_sampled && tsc > st_last_tsc){
        u64 dt = tsc - st_last_tsc;
        u64 di = idle >= st_last_idle ? idle - st_last_idle : 0;
        st_cpu = di >= dt ? 0 : (u32)((dt - di) * 1000 / dt);
        if(st_cpu > 1000) st_cpu = 1000;
    }
    u64 tot = pmm_total_pages(), free = pmm_free_pages();
    st_ram_pct = tot ? (u32)((tot > free ? tot - free : 0) * 100 / tot) : 0;
    st_last_tsc = tsc;
    st_last_idle = idle;
    st_last_at = now;
    st_sampled = 1;
}

u32 tb_cpu_tenths(void){ return st_cpu; }
u32 tb_ram_pct(void){ return st_ram_pct; }

/* The bar is redrawn when anything it shows changes: the numbers, the clock, the icon under
 * the pointer, which apps are open and which one has the focus. The label over an icon is
 * part of it. */
#define TIP_H 44
#define TIP_W 180                      /* a label beside a standing bar */
void tb_damage(int n, rect_t bar, int hover, int hover_amt, int top, int start_open, u64 now){
    static int sh_hover = -1, sh_amt, sh_top = -1, sh_start, sh_open, sh_pn, sh_n;
    static rect_t sh_bar;
    static u32 sh_cpu, sh_ram;
    static char sh_clock[8];
    tb_stats(now);
    int open = 0;
    for(int a = 0; a < UI_MAX_APPS; a++) if(ui_apps[a] && win_is_open(a)) open |= 1 << a;
    int pn = pn_which();
    int icons = hover == sh_hover && hover_amt == sh_amt && top == sh_top && start_open == sh_start && open == sh_open && pn == sh_pn
                && n == sh_n;                     /* an app window came or went: the bar changed size */
    int numbers = st_cpu == sh_cpu && st_ram_pct == sh_ram && ui_streq(st_clock, sh_clock);
    {   /* the one-piece bar: redrawn whole, where it was and where it is */
        static rect_t sh_nb;
        static int sh_drag, sh_dnd;
        int drag = away(), dnd = ui_prefs.dnd;
        int same = nb.x == sh_nb.x && nb.y == sh_nb.y && nb.w == sh_nb.w && nb.h == sh_nb.h && drag == sh_drag && dnd == sh_dnd;
        static u32 sh_face;
        u32 fs = nb.w && standing() ? face_sig() : 0;
        if(nb.w || sh_nb.w){
            if(fs != sh_face){                       /* only the live ball moved */
                if(nb_open) gui_damage((int)nb.x, (int)geo.bar.y, (int)nb.w, NB_LENS);
                else gui_damage((int)nb.x, (int)nb.y, (int)nb.w, (int)nb.h);
                sh_face = fs;
            }
            if(!(same && icons && ui_streq(st_clock, sh_clock))){
                int mx = TIP_W, my = TIP_H > NB_R ? TIP_H : NB_R;
                if(sh_nb.w) gui_damage((int)sh_nb.x - mx, (int)sh_nb.y - my, (int)sh_nb.w + 2 * mx, (int)sh_nb.h + 2 * my);
                if(nb.w) gui_damage((int)nb.x - mx, (int)nb.y - my, (int)nb.w + 2 * mx, (int)nb.h + 2 * my);
                if(!nb.w) gui_damage((int)bar.x - mx, (int)bar.y - my, (int)bar.w + 2 * mx, (int)bar.h + 2 * my);
                sh_nb = nb; sh_drag = drag; sh_dnd = dnd;
                sh_n = n; sh_bar = bar;
                sh_hover = hover; sh_amt = hover_amt; sh_top = top; sh_start = start_open; sh_open = open; sh_pn = pn;
                sh_cpu = st_cpu; sh_ram = st_ram_pct;
                ui_copy(sh_clock, st_clock, sizeof sh_clock);
            }
            if(nb.w) return;
        }
    }
    if(icons && numbers) return;
    if(icons){
        /* only the numbers moved: they sit at the far end, after the icons */
        gui_damage((int)geo.stats.x, (int)bar.y + 2, (int)(bar.x + bar.w - geo.stats.x) - 16, (int)bar.h - 4);
    } else {
        gui_damage((int)bar.x - TIP_W, (int)bar.y - TIP_H, (int)bar.w + 2 * TIP_W, (int)bar.h + 2 * TIP_H);
        if(sh_bar.w && n != sh_n)                 /* and where the old, wider or narrower, bar was */
            gui_damage((int)sh_bar.x - TIP_W, (int)sh_bar.y - TIP_H, (int)sh_bar.w + 2 * TIP_W, (int)sh_bar.h + 2 * TIP_H);
    }
    sh_n = n; sh_bar = bar;
    sh_hover = hover; sh_amt = hover_amt; sh_top = top; sh_start = start_open; sh_open = open; sh_pn = pn;
    sh_cpu = st_cpu; sh_ram = st_ram_pct;
    ui_copy(sh_clock, st_clock, sizeof sh_clock);
}

/* One item's picture, in the middle of r. */
static void draw_item(const item_t *it, rect_t r, int sz, int start_open){
    int ix = (int)r.x + ((int)r.w - sz) / 2, iy = (int)r.y + ((int)r.h - sz) / 2 - 1;
    if(it->kind == IT_START || it->kind == IT_CC){            /* the bar's own buttons stay flat */
        int lit = it->kind == IT_START ? start_open : pn_which() == PN_CC;
        ui_icon_scaled(it->kind == IT_START ? UI_ICO_START : UI_ICO_CC, (u32)ix, (u32)iy, (u32)sz,
                       lit ? ui_accent() : C_TEXT);
    } else {
        int ico = it->kind == IT_SEARCH ? UI_ICO_SEARCH : it->kind == IT_TERM ? UI_ICO_TERM : ui_apps[it->app]->icon;
        ui_app_icon(ico, ix, iy, sz);
    }
}

static const char *item_name(const item_t *it){
    return it->kind == IT_START ? "Start" : it->kind == IT_SEARCH ? "Search" :
           it->kind == IT_TERM ? "Terminal" : it->kind == IT_CC ? "Control Center" : ui_apps[it->app]->name;
}

/* A label by the item under the pointer: on the side of the bar away from its edge. */
static void draw_tip(const item_t *it, rect_t r, rect_t bar){
    const char *label = item_name(it);
    u32 lw = ui_text_w(label, 1) + 24;
    u32 lx = r.x + r.w / 2 - lw / 2, ly = bar.y - 40;
    if(lay_edge() == EDGE_TOP) ly = bar.y + bar.h + 6;
    if(standing()){
        ly = r.y + r.h / 2 - 15;
        lx = lay_edge() == EDGE_LEFT ? bar.x + bar.w + 10 : bar.x - 10 - lw;
    }
    ui_rrect(lx, ly, lw, 30, 8, C_MENU);
    ui_text(lx + 12, ly + 7, label, C_TEXT, 1);
}

/* One curved shoulder: black everywhere outside a quarter circle. a counts from the end
 * away from the bar, b from the screen edge; where says which way round that is. */
static void shoulder(int x, int y, int where){
    static u8 mask[8][NB_R * NB_R];
    static int made = 0;
    if(!made){
        for(int w = 0; w < 8; w++)
            for(int py = 0; py < NB_R; py++)
                for(int px = 0; px < NB_R; px++){
                    int fx = NB_R - 1 - px, fy = NB_R - 1 - py;
                    int a = w == 0 || w == 2 ? px : w == 1 || w == 3 ? fx : w == 4 || w == 6 ? py : fy;
                    int b = w < 2 ? py : w < 4 ? fy : w < 6 ? px : fx;
                    int in = 0;
                    for(int sy = 0; sy < 4; sy++)
                        for(int sx = 0; sx < 4; sx++){
                            int u = a * 8 + 2 * sx + 1, v = NB_R * 8 - (b * 8 + 2 * sy + 1);
                            if(u * u + v * v > NB_R * NB_R * 64) in++;
                        }
                    mask[w][py * NB_R + px] = (u8)(in * 255 / 16);
                }
        made = 1;
    }
    fb_blend_mask(x, y, NB_R, NB_R, mask[where], NB_BLACK);
}

static void notch_draw(const item_t *it, int n, int hover, int hover_amt, int top, int start_open){
    if(away()) return;                                /* it is the pill under the pointer */
    /* Screen-filling app up and the island hides there (isl_fs 1/2): the
     * closed ball is not drawn. Hovering its place still opens the bar in
     * front (notch_update reads the mouse itself); cards show regardless. */
    if(isl_fs_suppressed() && !nb_open && !isl_card_showing()) return;
    int e = lay_edge(), sw = (int)fb_width(), sh = (int)fb_height();
    int x = (int)nb.x, y = (int)nb.y, w = (int)nb.w, h = (int)nb.h;
    if(!fb_clip_hits(x - TIP_W, y - TIP_H, w + 2 * TIP_W, h + 2 * TIP_H)) return;
    int flush = (e == EDGE_TOP && y == 0) || (e == EDGE_BOTTOM && y + h == sh) ||
                (e == EDGE_LEFT && x == 0) || (e == EDGE_RIGHT && x + w == sw);
    if(standing() && !nb_open && w <= NB_W + 2 && h <= NB_W + 2){        /* resting: the ball */
        ui_disc(x + w / 2, y + h / 2, w / 2, NB_BLACK);
        face_draw(x + w / 2, y + h / 2, w / 2);
        return;
    }
    int rad = NB_ROUND;
    if(rad > h / 2) rad = h / 2;
    if(rad > w / 2) rad = w / 2;
    ui_rrect(nb.x, nb.y, nb.w, nb.h, (u32)rad, NB_BLACK);
    if(flush){                                        /* square against the edge, curving into it */
        if(e == EDGE_TOP){
            ui_fill((rect_t){ nb.x, nb.y, nb.w, (u32)rad }, NB_BLACK);
            if(x >= NB_R){ shoulder(x - NB_R, 0, 0); shoulder(x + w, 0, 1); }
        } else if(e == EDGE_BOTTOM){
            ui_fill((rect_t){ nb.x, nb.y + nb.h - (u32)rad, nb.w, (u32)rad }, NB_BLACK);
            if(x >= NB_R){ shoulder(x - NB_R, sh - NB_R, 2); shoulder(x + w, sh - NB_R, 3); }
        } else if(e == EDGE_LEFT){
            ui_fill((rect_t){ nb.x, nb.y, (u32)rad, nb.h }, NB_BLACK);
            if(y >= NB_R){ shoulder(0, y - NB_R, 4); shoulder(0, y + h, 5); }
        } else {
            ui_fill((rect_t){ nb.x + nb.w - (u32)rad, nb.y, (u32)rad, nb.h }, NB_BLACK);
            if(y >= NB_R){ shoulder(sw - NB_R, y - NB_R, 6); shoulder(sw - NB_R, y + h, 7); }
        }
    }
    if(standing() && (int)geo.bar.y >= y && (int)geo.bar.y + NB_LENS <= y + h) face_draw(x + w / 2, (int)geo.bar.y + NB_LENS / 2, 21);
    for(int i = 0; i < n; i++){
        rect_t r = tb_item(i);
        if(!inside(r)) continue;
        if(i == hover) ui_rrect(r.x, r.y, r.w, r.h, 12, ui_lerp(NB_BLACK, NB_HOVER, hover_amt));
        int sz = (int)(r.w < r.h ? r.w : r.h) - 4;
        if(sz > NB_ICON) sz = NB_ICON;
        draw_item(&it[i], r, sz, start_open);
        if(it[i].kind == IT_APP && win_is_open(it[i].app)){          /* a dot: open; wider: in front */
            u32 len = it[i].app == top ? 16 : 5;
            u32 c = it[i].app == top ? ui_accent() : C_MUTED;
            if(!standing()) ui_rrect(r.x + (r.w - len) / 2, r.y + r.h - 1, len, 3, 1, c);
            else ui_rrect(e == EDGE_LEFT ? nb.x + 2 : nb.x + nb.w - 5, r.y + (r.h - len) / 2, 3, len, 1, c);
        }
    }
    if(!standing() && n){                             /* the line before Control Center */
        rect_t last = tb_item(n - 1);
        if(inside(last)) ui_fill((rect_t){ last.x - NB_SEP / 2 - 1, nb.y + 13, 1, nb.h - 26 }, C_SEP);
    }
    if(inside(geo.clock)){                            /* the one clock */
        u32 col = pn_which() == PN_NC ? ui_accent() : C_TEXT;
        u32 scale = standing() ? 1 : UI_SCALE;
        u32 tw = ui_text_w(st_clock, scale);
        ui_text(geo.clock.x + (geo.clock.w - tw) / 2, geo.clock.y + (geo.clock.h - (scale == 1 ? UI_CH / 2 : UI_CH)) / 2,
                st_clock, col, scale);
    }
    if(hover >= 0 && hover < n && hover_amt > 160 && !start_open && !pn_which()) draw_tip(&it[hover], tb_item(hover), nb);
}

void tb_draw(const item_t *it, int n, rect_t bar, int hover, int hover_amt, int top, int start_open){
    if(docked()){ notch_draw(it, n, hover, hover_amt, top, start_open); return; }
    if(!fb_clip_hits((i32)bar.x - TIP_W, (i32)bar.y - TIP_H, (i32)bar.w + 2 * TIP_W, (i32)bar.h + 2 * TIP_H)) return;
    u32 rad = (u32)lay_curve_radius();   /* floating pill: same curve as the island/window, capped by its own height */
    if(rad > bar.h / 2) rad = bar.h / 2;
    /* Merged into a maximized window there is no boundary at all: the pill's
     * drop shadow would draw a separation line on the window surface. */
    if(!(top >= 0 && win_is_max(top))) ui_rrect(bar.x + 2, bar.y + 5, bar.w, bar.h, rad, C_SHADOW);
    if(!ui_glass_panel_flat(bar.x, bar.y, bar.w, bar.h, rad))        /* no outline */
        ui_rrect(bar.x, bar.y, bar.w, bar.h, rad, C_BAR);
    for(int i = 0; i < n; i++){
        rect_t r = tb_item(i);
        if(i == hover) ui_rrect(r.x, r.y, r.w, r.h, 10, ui_lerp(C_BAR, C_HOVER, hover_amt));
        int sz = (int)(r.w < r.h ? r.w : r.h) - 4;
        if(sz > 32) sz = 32;
        draw_item(&it[i], r, sz, start_open);
        if(it[i].kind == IT_APP && win_is_open(it[i].app)){          /* a dot: open; wider: in front */
            u32 len = it[i].app == top ? 18 : 6;
            u32 c = it[i].app == top ? ui_accent() : C_MUTED;
            ui_rrect(r.x + (r.w - len) / 2, r.y + r.h - 3, len, 3, 1, c);
        }
    }
    /* live CPU / RAM, then the clock, both inside the pill so they never
     * float over a window */
    {
        char cpu[16] = "CPU ", pct[12], num[12];
        ui_num(st_cpu / 10, num); ui_cat(cpu, num); ui_cat(cpu, ".");
        ui_num(st_cpu % 10, pct); ui_cat(cpu, pct); ui_cat(cpu, "%");
        char ram[16] = "RAM ", rp[12];
        ui_num(st_ram_pct, rp); ui_cat(ram, rp); ui_cat(ram, "%");
        u32 clock_col = pn_which() == PN_NC ? ui_accent() : C_MUTED;
        u32 sx = geo.stats.x;
        ui_fill((rect_t){ sx, bar.y + 10, 1, bar.h - 20 }, C_SEP);
        u32 fill = (u32)(((u64)bar.h * st_cpu) / 1000);
        if(fill > bar.h - 6) fill = bar.h - 6;
        ui_fill((rect_t){ sx + 7, bar.y + 3 + (bar.h - 6) - fill, 3, fill }, ui_accent());
        ui_text(sx + 16, bar.y + 7, cpu, C_TEXT, 1);
        ui_text(sx + 16, bar.y + 25, ram, C_MUTED, 1);
        u32 cw = ui_text_w(st_clock, UI_SCALE);
        int ty = (int)bar.y + ((int)bar.h - (int)UI_CH) / 2;
        ui_text(bar.x + bar.w - cw - 20, (u32)ty, st_clock, clock_col, UI_SCALE);
    }
    if(hover >= 0 && hover < n && hover_amt > 160 && !start_open && !pn_which()) draw_tip(&it[hover], tb_item(hover), bar);
}

/* ---- Start menu: a search box, then the apps, Terminal and Sign out that match it ---- */
#define MENU_W    380
#define MENU_ROW  44
#define MENU_ROW_SHORT 40     /* row height once the list needs columns */
#define MENU_TOP  68                   /* the search box */
#define MENU_SEP  16                   /* the gap (with a line) before Terminal and Sign out */
#define MENU_PKG_MAX 16
/* ids: the apps, then UI_MAX_APPS Terminal, +1 Sign out, +2 Restart, +3 Shut down */
#define MENU_LAST_FIXED (UI_MAX_APPS + 3)
#define MENU_FIRST_PKG (UI_MAX_APPS + 4)          /* ids at or above this are installed apps */
#define MENU_ENTRIES (UI_MAX_APPS + 4 + MENU_PKG_MAX)
#define QUERY_MAX 20

static char query[QUERY_MAX + 1];
static int qlen = 0;
static int msel = 0;                   /* the entry Enter opens: an index into the matches */

/* installed .adp apps, refreshed when the menu opens, so they are searchable too */
static pkg_meta_t g_pkgs[MENU_PKG_MAX];
static int g_npkg = 0;

/* The installed-app id for a menu id, or NULL if it is a built-in/Terminal/Sign out. */
const char *tb_menu_pkg(int id){
    if(id >= MENU_FIRST_PKG && id - MENU_FIRST_PKG < g_npkg) return g_pkgs[id - MENU_FIRST_PKG].id;
    return 0;
}

static const char *entry_name(int id){
    if(id == UI_MAX_APPS + 1) return "Sign out";
    if(id == UI_MAX_APPS + 2) return "Restart";
    if(id == UI_MAX_APPS + 3) return "Shut down";
    if(id >= MENU_FIRST_PKG) return g_pkgs[id - MENU_FIRST_PKG].name;
    return ui_apps[id]->name;
}
static int menu_icon(int id){
    if(id >= MENU_FIRST_PKG) return g_pkgs[id - MENU_FIRST_PKG].icon;
    return ui_apps[id]->icon;
}

/* 1 when the search text appears in name, ignoring case. */
static int matches(const char *name){
    if(!qlen) return 1;
    for(const char *s = name; *s; s++){
        int k = 0;
        while(k < qlen && s[k] && (s[k] | 32) == (query[k] | 32)) k++;
        if(k == qlen) return 1;
    }
    return 0;
}

/* The entries that match the search, in menu order. */
static int found(int *ids){
    int n = 0, apps = ui_app_count();
    for(int a = 0; a < apps; a++) if(app_dev_visible(a) && matches(entry_name(a))) ids[n++] = a;
    for(int k = 0; k < g_npkg; k++)
        if(matches(g_pkgs[k].name) || matches(g_pkgs[k].id)) ids[n++] = MENU_FIRST_PKG + k;
    for(int id = UI_MAX_APPS + 1; id <= MENU_LAST_FIXED; id++) if(matches(entry_name(id))) ids[n++] = id;
    return n;
}

void tb_menu_reset(void){
    qlen = 0; query[0] = 0; msel = 0;
    g_npkg = pkg_list(g_pkgs, MENU_PKG_MAX);       /* so installed apps are searchable */
}

/* One column when the whole list fits above the taskbar. On a short screen (800x600) it
 * flows into as many shorter-rowed columns as it needs, so no entry is off the top. */
static int menu_cols = 1, menu_per = 0;
rect_t tb_menu(rect_t bar, u32 sw){
    (void)bar;
    rect_t wa = lay_work();
    int e = lay_edge();
    u32 h = MENU_TOP + (u32)(ui_app_count() + g_npkg + 4) * MENU_ROW + MENU_SEP + 12;
    u32 mw = ui_portrait() ? sw : MENU_W;           /* on a phone the Start menu spans the screen */
    int room = (int)wa.h - 16;
    menu_cols = 1;
    if((int)h > room){
        int total = ui_app_count() + g_npkg + 3;    /* apps, packages, Sign out, Restart, Shut down */
        int fit = (room - MENU_TOP - 12) / MENU_ROW_SHORT;
        if(fit < 1) fit = 1;
        menu_cols = (total + fit - 1) / fit;
        menu_per = (total + menu_cols - 1) / menu_cols;
        h = MENU_TOP + (u32)(menu_per * MENU_ROW_SHORT) + 12;
        mw = (u32)menu_cols * MENU_W;
        if(mw > wa.w - 16 || ui_portrait()) mw = ui_portrait() ? sw : wa.w - 16;
    }
    u32 x = wa.x + (wa.w - mw) / 2;
    u32 y = wa.y + wa.h - 8 - h;                                  /* above a bar at the bottom */
    if(e == EDGE_TOP) y = wa.y + 8;
    if(e == EDGE_LEFT) x = wa.x + 8;
    if(e == EDGE_RIGHT) x = wa.x + wa.w - 8 - mw;
    if(e == EDGE_LEFT || e == EDGE_RIGHT) y = wa.y + (wa.h - h) / 2;
    return (rect_t){ x, y, mw, h };
}
/* Row i of the matches. With no search the list is whole, and a gap sets Terminal and
 * Sign out apart. */
static rect_t menu_row(rect_t m, int i){
    if(menu_cols > 1){
        u32 cw = (m.w - 20) / (u32)menu_cols;
        return (rect_t){ m.x + 10 + (u32)(i / menu_per) * cw,
                         m.y + MENU_TOP + (u32)(i % menu_per) * MENU_ROW_SHORT, cw - 4, MENU_ROW_SHORT - 4 };
    }
    u32 extra = !qlen && i >= ui_app_count() + g_npkg ? MENU_SEP : 0;
    return (rect_t){ m.x + 10, m.y + MENU_TOP + (u32)i * MENU_ROW + extra, m.w - 20, MENU_ROW - 4 };
}
static int row_at(rect_t m, int x, int y){
    int ids[MENU_ENTRIES], n = found(ids);
    for(int i = 0; i < n; i++) if(ui_contains(menu_row(m, i), x, y)) return i;
    return -1;
}
int tb_menu_hit(rect_t m, int x, int y){
    int ids[MENU_ENTRIES];
    found(ids);
    int i = row_at(m, x, y);
    return i < 0 ? -1 : ids[i];
}

int tb_menu_key(int c){
    int ids[MENU_ENTRIES], n = found(ids);
    if(c == 27) return TB_KEY_CLOSE;
    if(c == '\n') return n ? ids[msel < n ? msel : 0] : TB_KEY_USED;
    if(c == KEY_UP){ if(msel > 0) msel--; return TB_KEY_USED; }
    if(c == KEY_DOWN){ if(msel < n - 1) msel++; return TB_KEY_USED; }
    if(c == '\b'){ if(qlen) query[--qlen] = 0; msel = 0; return TB_KEY_USED; }
    if(c >= 32 && c <= 126){
        if(qlen < QUERY_MAX){ query[qlen++] = (char)c; query[qlen] = 0; }
        msel = 0;
        return TB_KEY_USED;
    }
    return TB_KEY_UNUSED;
}

int tb_menu_slide(u64 now, u64 opened_at){
    if(!ui_anim_on || now - opened_at >= 12) return 0;
    return (255 - ui_ease((int)((now - opened_at) * 255 / 12))) * 24 / 255;
}

void tb_menu_damage(rect_t bar, u32 sw, int open, int dy, int mx, int my){
    static int sh_open, sh_dy, sh_hot = -1, sh_sel, sh_qlen;
    rect_t m = tb_menu(bar, sw);
    int hot = open ? row_at(m, mx, my) : -1;
    if(open == sh_open && dy == sh_dy && hot == sh_hot && msel == sh_sel && qlen == sh_qlen) return;
    gui_damage((int)m.x - 24, (int)m.y - 24, (int)m.w + 6 + 48, (int)m.h + 10 + 48);   /* shadow and slide */
    sh_open = open; sh_dy = dy; sh_hot = hot; sh_sel = msel; sh_qlen = qlen;
}

void tb_menu_draw(rect_t bar, u32 sw, int dy, int mx, int my){
    rect_t m = tb_menu(bar, sw);
    int hot = row_at(m, mx, my);              /* (before the slide offset: the row under the pointer) */
    /* it slides out from the bar's edge */
    if(lay_edge() == EDGE_TOP) m.y -= (u32)dy;
    else if(lay_edge() == EDGE_LEFT) m.x -= (u32)dy;
    else if(lay_edge() == EDGE_RIGHT) m.x += (u32)dy;
    else m.y += (u32)dy;
    if(!fb_clip_hits((i32)m.x, (i32)m.y, (i32)m.w + 6, (i32)m.h + 10)) return;
    ui_rrect(m.x + 6, m.y + 10, m.w, m.h, 16, C_SHADOW);
    if(!ui_glass_panel(m.x, m.y, m.w, m.h, 16)) ui_rrect(m.x, m.y, m.w, m.h, 16, C_MENU);

    /* the search box: what was typed, with a caret */
    rect_t sb = { m.x + 14, m.y + 14, m.w - 28, 44 };
    ui_rrect(sb.x, sb.y, sb.w, sb.h, 10, qlen ? ui_accent() : C_BAR_EDGE);
    ui_rrect(sb.x + 2, sb.y + 2, sb.w - 4, sb.h - 4, 9, C_CARD);
    ui_icon(UI_ICO_SEARCH, sb.x + 8, sb.y + 6, C_MUTED);
    ui_text(sb.x + 50, sb.y + 6, qlen ? query : "Type to search", qlen ? C_TEXT : C_DIM, UI_SCALE);
    if(qlen) ui_fill((rect_t){ sb.x + 52 + (u32)qlen * UI_CW, sb.y + 10, 2, sb.h - 20 }, ui_accent());

    int ids[MENU_ENTRIES], n = found(ids);
    if(!n) ui_text(m.x + 24, m.y + MENU_TOP + 8, "Nothing matches", C_DIM, UI_SCALE);
    if(!qlen && menu_cols == 1){
        /* the line between the apps and Terminal / Sign out */
        u32 sep_y = m.y + MENU_TOP + (u32)(ui_app_count() + g_npkg) * MENU_ROW + MENU_SEP / 2 - 2;
        ui_fill((rect_t){ m.x + 20, sep_y, m.w - 40, 1 }, C_SEP);
    }
    for(int i = 0; i < n; i++){
        rect_t r = menu_row(m, i);
        int id = ids[i];
        /* the pointer's row, and with a search the one Enter opens */
        if(i == hot || (qlen && i == msel)){
            ui_rrect(r.x, r.y, r.w, r.h, 10, i == hot ? C_HOVER : C_CARD);
            ui_rrect(r.x, r.y + 8, 3, r.h - 16, 1, ui_accent());
        }
        u32 ty = r.y + (r.h - UI_CH) / 2;
        char name[32];                            /* cut to the row: columns can be narrow */
        u32 room = r.w > 60 ? (r.w - 60) / UI_CW : 1;
        ui_copy(name, entry_name(id), room + 1 < sizeof name ? room + 1 : sizeof name);
        if(id >= UI_MAX_APPS + 1 && id <= MENU_LAST_FIXED){
            ui_text(r.x + 56, ty, name, id == UI_MAX_APPS + 3 ? 0xFF8A8A : C_WARN, UI_SCALE);
        } else {
            int iy = (int)(r.y + (r.h - 32) / 2);
            if(id >= MENU_FIRST_PKG && id - MENU_FIRST_PKG < g_npkg){
                /* an installed app wears its own tile (its ICON drawing, or the OG
                 * gradient + initial + swoosh), not a manifest-number glyph */
                pkg_meta_t *p = &g_pkgs[id - MENU_FIRST_PKG];
                ui_pkg_tile(entry_name(id), p->art, pkg_color(p), (int)r.x + 12, iy, 32);
            } else ui_app_icon(menu_icon(id), (int)r.x + 12, iy, 32);
            ui_text(r.x + 56, ty, name, C_TEXT, UI_SCALE);
        }
    }
}
