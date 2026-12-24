/* Desktop preferences: the Dynamic Island, dock, widgets, sound and display settings.
 * They live in one struct; a change repaints the screen and is saved to AMDROID.CFG a
 * moment after the last change (so dragging a slider writes the disk once, not 60 times). */
#include "amdroid/serial.h"
#include "gui_internal.h"
#include "amdroid/fat32.h"
#include "amdroid/fb.h"
#include "amdroid/reel.h"
#include "amdroid/timer.h"

#define PREFS_MAGIC 0x4144500B          /* "ADP" + layout version 11 (adds the glass_* knobs) */
#define PREFS_MAGIC_V10 0x4144500A      /* version 10: without the glass_* knobs */
#define PREFS_MAGIC_V9 0x41445009       /* version 9: without isl_fs */
#define PREFS_MAGIC_V8 0x41445008       /* version 8: without the v9 fields */
#define PREFS_MAGIC_V7 0x41445007       /* version 7: without wall_* */
#define PREFS_MAGIC_V6 0x41445006       /* version 6: without ph_dock */
#define PREFS_MAGIC_V5 0x41445005       /* version 5: without the dev_* fields */
#define PREFS_MAGIC_V4 0x41445004       /* version 4: without kbd_theme and dev_* */
#define PREFS_MAGIC_V3 0x41445003       /* version 3: without tb_pins, kbd_theme and dev_* */
#define PREFS_FILE  "AMDROID.CFG"
#define SAVE_DELAY  150                 /* 1.5 s after the last change */

ui_prefs_t ui_prefs;
static int loaded = 0, dirty = 0;
static u64 changed_at = 0;

static void defaults(void){
    ui_prefs = (ui_prefs_t){
        .magic = PREFS_MAGIC,
        .isl_idle = ISL_IDLE_NAME, .isl_size = 1, .isl_style = ISL_STYLE_BLACK, .isl_secs = 4,
        .isl_dock = 0, .dnd = 0,
        .dock_on = 0, .dock_edge = DOCK_RIGHT, .dock_size = 1, .dock_zoom = 2,
        .wid_on = 0, .wid_mask = (1 << WID_CLOCK) | (1 << WID_SYSTEM) | (1 << WID_CALENDAR),
        .volume = 80, .brightness = 100,
        .glass = 0, .glass_blur = 1, .glass_tint = 1,
        .tb_pins = -1,                  /* set from the app names below, once the apps are known */
        .kbd_theme = 0,                 /* Night */
        .curve_rad = 28, .strip_h = 56, .strip_w = 60, .anim_on = 1, .arena_mb = 90,
        .glass_mode = 0, .glass_reduce = 0, .isl_fs = 1,
        /* the glass knobs at 100% (blur at the old Medium step): the look the
         * renderer had before they existed */
        .glass_blur_pct = 40, .glass_opacity = 100, .glass_sheen = 100, .glass_edge = 100,
        .glass_dim = 35, .glass_tintmix = 5, .glass_corner = 0, .glass_adapt = 1,
    };
    for(int i = 0; i < UI_NWIDGETS; i++) ui_prefs.wid_x[i] = ui_prefs.wid_y[i] = -1;
    for(int i = 0; i < UI_PH_DOCK; i++) ui_prefs.ph_dock[i] = -1;   /* filled in from the icons below */
}

static int clampv(int v, int lo, int hi){ return v < lo ? lo : v > hi ? hi : v; }

/* Keeps every value inside what the screen code can handle (a damaged or older file). */
static void sanitize(void){
    ui_prefs_t *p = &ui_prefs;
    p->isl_idle  = clampv(p->isl_idle, 0, ISL_IDLE_N - 1);
    p->isl_size  = clampv(p->isl_size, 0, 2);
    p->isl_style = clampv(p->isl_style, 0, ISL_STYLE_N - 1);
    if(p->isl_secs != 2 && p->isl_secs != 4 && p->isl_secs != 8 && p->isl_secs != 12) p->isl_secs = 4;
    if(p->isl_dock < 0 || p->isl_dock > 4) p->isl_dock = 0;   /* older files held a position here */
    if(p->isl_along < 0 || p->isl_along > 1000) p->isl_along = 0;
    p->dock_edge = clampv(p->dock_edge, 0, DOCK_EDGE_N - 1);
    p->dock_size = clampv(p->dock_size, 0, 2);
    p->dock_zoom = clampv(p->dock_zoom, 0, 2);
    p->volume = clampv(p->volume, 0, 100);
    p->brightness = clampv(p->brightness, 20, 100);
    p->glass = p->glass ? 1 : 0;
    p->glass_blur = clampv(p->glass_blur, 0, 2);
    p->glass_tint = clampv(p->glass_tint, 0, 2);
    if(p->curve_rad < 8 || p->curve_rad > 32) p->curve_rad = 28;
    if(p->strip_h < 40 || p->strip_h > 80) p->strip_h = 56;
    if(p->strip_w < 40 || p->strip_w > 80) p->strip_w = 60;
    p->anim_on = p->anim_on ? 1 : 0;
    if(p->arena_mb < 2 || p->arena_mb > 90) p->arena_mb = 90;
    p->glass_mode = clampv(p->glass_mode, 0, 3);
    p->glass_reduce = p->glass_reduce ? 1 : 0;
    p->glass_blur_pct = clampv(p->glass_blur_pct, 0, 100);
    p->glass_opacity = clampv(p->glass_opacity, 0, 100);
    p->glass_sheen = clampv(p->glass_sheen, 0, 100);
    p->glass_edge = clampv(p->glass_edge, 0, 100);
    p->glass_dim = clampv(p->glass_dim, 0, 100);
    p->glass_tintmix = clampv(p->glass_tintmix, 0, 100);
    p->glass_corner = clampv(p->glass_corner, 0, 24);
    p->glass_adapt = p->glass_adapt ? 1 : 0;
    p->isl_fs = clampv(p->isl_fs, 0, 2);
    p->glass = p->glass_mode != 0;      /* one switch: the mode decides, glass merely mirrors it */
    p->kbd_theme = clampv(p->kbd_theme, 0, UI_KBD_THEMES - 1);
    p->dev_mode = p->dev_mode ? 1 : 0;
    p->dev_root = p->dev_root ? 1 : 0;
    p->dev_unlock = p->dev_unlock ? 1 : 0;
    p->wid_mask &= (1 << UI_NWIDGETS) - 1;
    p->wall_id = clampv(p->wall_id, 0, 63);
    p->wall_fit = p->wall_fit ? 1 : 0;
    p->wall_file[sizeof p->wall_file - 1] = 0;
    for(int i = 0; i < UI_PH_DOCK; i++)
        if(p->ph_dock[i] < -3 || p->ph_dock[i] >= UI_FIRST_WIN) p->ph_dock[i] = -1;   /* -2 emptied, -3 a package */
}

extern int fz_task_arena_mb;                /* fuss/task.c: heap for the next windowed app */

static void apply(void){
    fb_set_brightness(ui_prefs.brightness);
    reel_set_volume(ui_prefs.volume);        /* 100 = as recorded; Reel scales by percent */
    ui_anim_on = ui_prefs.anim_on;           /* the persisted animations switch */
    fz_task_arena_mb = ui_prefs.arena_mb;    /* applies to Fuss apps opened from now on */
}

void prefs_load(void){
    if(loaded) return;
    loaded = 1;
    defaults();
    ui_prefs_t tmp;
    u32 size = 0;
    if(fat32_read_path(PREFS_FILE, &tmp, sizeof tmp, &size) == 0){
        u32 devsz = 3 * (u32)sizeof tmp.dev_mode, kbdsz = (u32)sizeof tmp.kbd_theme, pinsz = (u32)sizeof tmp.tb_pins;
        u32 docksz = (u32)sizeof tmp.ph_dock;
        u32 wallsz = (u32)(sizeof tmp.wall_id + sizeof tmp.wall_fit + sizeof tmp.wall_file);
        u32 newsz = (u32)(sizeof tmp.curve_rad + sizeof tmp.strip_h + sizeof tmp.strip_w +
                          sizeof tmp.anim_on + sizeof tmp.arena_mb + sizeof tmp.glass_mode + sizeof tmp.glass_reduce);
        u32 v11newsz = (u32)(sizeof tmp.glass_blur_pct + sizeof tmp.glass_opacity + sizeof tmp.glass_sheen +
                             sizeof tmp.glass_edge + sizeof tmp.glass_dim + sizeof tmp.glass_tintmix +
                             sizeof tmp.glass_corner + sizeof tmp.glass_adapt);
        u32 v10sz = (u32)sizeof tmp - v11newsz;            /* a v10 file ends at isl_fs */
        u32 v9sz = v10sz - (u32)sizeof tmp.isl_fs;         /* a v9 file ends at glass_reduce */
        u32 v8 = v9sz - newsz;                             /* a v8 file ends at the wallpaper */
        u32 v7 = v8 - wallsz;                              /* older files are shorter still */
        if(size < sizeof tmp){                             /* a file that does not hold the glass knobs: they get the defaults */
            tmp.glass_blur_pct = 40; tmp.glass_opacity = 100; tmp.glass_sheen = 100; tmp.glass_edge = 100;
            tmp.glass_dim = 35; tmp.glass_tintmix = 5; tmp.glass_corner = 0; tmp.glass_adapt = 1;
        }
        /* what an older file does not hold gets the default (Slate, no picture) */
        if(size <= v7){ tmp.wall_id = tmp.wall_fit = 0; tmp.wall_file[0] = 0; }
        /* a file from before v9: geometry/motion/liquid-glass get their defaults, and the
         * glass on/off it held becomes the Classic material */
        if(size < v9sz){
            tmp.curve_rad = 28; tmp.strip_h = 56; tmp.strip_w = 60;
            tmp.anim_on = 1; tmp.arena_mb = 90;
            tmp.glass_mode = tmp.glass ? 1 : 0; tmp.glass_reduce = 0; tmp.isl_fs = 1;
        }
        /* Anything written before version 7 was written when the apps had different
         * indices (the Phone app was added at the front), so the saved taskbar pins and
         * dock no longer mean what they meant: they are worked out again from the icons. */
        if(size == sizeof tmp && tmp.magic == PREFS_MAGIC){ ui_prefs = tmp; sanitize(); }
        else if(size == v10sz && tmp.magic == PREFS_MAGIC_V10){
            tmp.magic = PREFS_MAGIC;
            tmp.glass_blur_pct = tmp.glass_blur == 0 ? 20 : tmp.glass_blur == 2 ? 70 : 40;   /* the old steps, as percents */
            ui_prefs = tmp; sanitize();
        }
        else if(size == v9sz && tmp.magic == PREFS_MAGIC_V9){ tmp.magic = PREFS_MAGIC; tmp.isl_fs = 1; ui_prefs = tmp; sanitize(); }
        else if(size == v8 && tmp.magic == PREFS_MAGIC_V8){ tmp.magic = PREFS_MAGIC; tmp.isl_fs = 1; ui_prefs = tmp; sanitize(); }
        else if(size == v7 && tmp.magic == PREFS_MAGIC_V7){ tmp.magic = PREFS_MAGIC; ui_prefs = tmp; sanitize(); }
        else if(size == v7 - docksz && tmp.magic == PREFS_MAGIC_V6){
            tmp.magic = PREFS_MAGIC;
            tmp.tb_pins = -1;
            for(int i = 0; i < UI_PH_DOCK; i++) tmp.ph_dock[i] = -1;
            ui_prefs = tmp;
            sanitize();
        }
        else if(size == v7 - docksz - devsz && tmp.magic == PREFS_MAGIC_V5){
            tmp.magic = PREFS_MAGIC;      /* a v5 file: developer mode defaults to off */
            tmp.dev_mode = tmp.dev_root = tmp.dev_unlock = 0;
            tmp.tb_pins = -1;
            for(int i = 0; i < UI_PH_DOCK; i++) tmp.ph_dock[i] = -1;
            ui_prefs = tmp;
            sanitize();
        }
        else if(size == v7 - docksz - devsz - kbdsz && tmp.magic == PREFS_MAGIC_V4){
            tmp.magic = PREFS_MAGIC;      /* a v4 file: keyboard theme and dev mode default */
            tmp.kbd_theme = 0;
            tmp.dev_mode = tmp.dev_root = tmp.dev_unlock = 0;
            tmp.tb_pins = -1;
            for(int i = 0; i < UI_PH_DOCK; i++) tmp.ph_dock[i] = -1;
            ui_prefs = tmp;
            sanitize();
        }
        else if(size == v7 - docksz - devsz - kbdsz - pinsz && tmp.magic == PREFS_MAGIC_V3){
            tmp.magic = PREFS_MAGIC;      /* an older file: pins, theme and dev mode get the defaults */
            tmp.tb_pins = -1;
            tmp.kbd_theme = 0;
            tmp.dev_mode = tmp.dev_root = tmp.dev_unlock = 0;
            for(int i = 0; i < UI_PH_DOCK; i++) tmp.ph_dock[i] = -1;
            ui_prefs = tmp;
            sanitize();
        }
    }
    if(ui_prefs.tb_pins == -1){
        /* a short bar to start with: Files, App Store, Settings, Notes, Browser */
        static const int icons[] = { UI_ICO_FILES, UI_ICO_STORE, UI_ICO_SETTINGS, UI_ICO_NOTES, UI_ICO_BROWSER };
        int pins = 0;
        for(int a = 0; a < ui_app_count(); a++)
            for(u32 k = 0; k < sizeof icons / sizeof icons[0]; k++) if(ui_apps[a]->icon == icons[k]) pins |= 1 << a;
        ui_prefs.tb_pins = pins;
    }
    /* The dock: Phone, Browser, Files, Settings, found by their icons so the slot and the
     * app can never disagree (which is what the old hard-coded icon list got wrong). */
    if(ui_prefs.ph_dock[0] == -1){
        static const int want[UI_PH_DOCK] = { UI_ICO_PHONE, UI_ICO_BROWSER, UI_ICO_FILES, UI_ICO_SETTINGS };
        for(int k = 0; k < UI_PH_DOCK; k++){
            ui_prefs.ph_dock[k] = -1;
            for(int a = 0; a < ui_app_count(); a++)
                if(ui_apps[a] && ui_apps[a]->icon == want[k]){ ui_prefs.ph_dock[k] = a; break; }
        }
    }
    apply();
}

int ui_pinned(int a){ return a >= 0 && a < ui_app_count() && ((ui_prefs.tb_pins >> a) & 1); }
void ui_pin(int a, int on){
    if(a < 0 || a >= ui_app_count()) return;
    if(on) ui_prefs.tb_pins |= 1 << a; else ui_prefs.tb_pins &= ~(1 << a);
    ui_prefs_changed();
}

void ui_prefs_changed(void){
    sanitize();
    apply();
    dirty = 1;
    changed_at = timer_ticks();
    gui_damage_all();
}

/* Called every GUI loop: writes the file once things have been quiet for a moment. */
void prefs_tick(u64 now){
    if(dirty && now - changed_at >= SAVE_DELAY){
        dirty = 0;
        fat32_write_path(PREFS_FILE, &ui_prefs, sizeof ui_prefs);   /* no disk: the settings last until reboot */
    }
}

/* Before power off: whatever changed is written now. */
void prefs_flush(void){
    if(dirty){ dirty = 0; fat32_write_path(PREFS_FILE, &ui_prefs, sizeof ui_prefs); }
}

/* Changes that move something only a little (dragging the island, a widget) save too, but
 * do not need the whole screen repainted: the mover reports its own damage. */
void prefs_touch(void){
    dirty = 1;
    changed_at = timer_ticks();
}

/* A slider moved: apply and save, without repainting the desktop. Only brightness changes
 * what is on the screen, and that needs the picture shown again, not drawn again. */
void ui_prefs_live(void){
    static int last_bright = -1;
    sanitize();
    apply();
    prefs_touch();
    if(ui_prefs.brightness != last_bright){ last_bright = ui_prefs.brightness; gui_present_all(); }
}
