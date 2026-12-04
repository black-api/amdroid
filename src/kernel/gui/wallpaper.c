/* Wallpapers: built once into a buffer, copied to the screen each frame. */
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include "amdroid/fat32.h"
#include "amdroid/img.h"
#include "amdroid/logo.h"
#include "string.h"
#include "gui_internal.h"

#define NBUILT 9
#define W_CUSTOM NBUILT                     /* "My picture": the user's own, when there is one */
#define PIC_MAX (8u * 1024 * 1024)          /* a picture file, at most */
#define BACK    0x0E1215                    /* behind a picture that does not cover the screen */

static const char *wall_names[NBUILT + 1] = {
    "Slate", "Night", "Ocean", "Wings", "Aurora", "Sunset", "Forest", "Graphite", "Black", "My picture"
};
static u32 wall_swatch[NBUILT + 1] = {
    0x3E4A54, 0x1A2034, 0x1F4A63, 0x16313F, 0x17564F, 0x8A3F4B, 0x244A32, 0x2A2F34, 0x050607, 0x666666
};
static int wall_idx = 0;
static u32 gen = 1;                         /* counts changes, for caches made from the picture */

static u32 *wall = NULL;        /* the built picture, screen-sized */
static u32 wall_w = 0, wall_h = 0;
static int built = -1;         /* which wallpaper is in the buffer */

/* the user's picture: the file itself is kept, so it can be fitted again at any time */
static u8 *pic = NULL;
static u32 pic_len = 0, pic_w = 0, pic_h = 0;
static int fit = 0;                         /* 0 fill the screen, 1 show the whole picture */
static int restored = 0;

static void build(int style);

int         ui_wall_count(void){ return pic ? NBUILT + 1 : NBUILT; }
int         ui_wall_index(void){ return wall_idx; }
const char *ui_wall_name(int i){ return wall_names[i]; }
u32         ui_wall_swatch(int i){ return wall_swatch[i]; }
u32         ui_wall_gen(void){ return gen; }
int         ui_wall_fit(void){ return fit; }
int         ui_wall_custom(u32 *w, u32 *h){
    if(w) *w = pic_w;
    if(h) *h = pic_h;
    return pic != NULL;
}

static u32 clamp255(int v){ return v < 0 ? 0 : (v > 255 ? 255 : (u32)v); }

/* Adds a soft light stroke along a quadratic curve (integer maths). */
static void stroke(int x0, int y0, int x1, int y1, int x2, int y2,
                   u32 radius, u32 power, u32 tint){
    u32 sw = wall_w, sh = wall_h;
    for(int i = 0; i <= 400; i++){
        long long t = i * 1000 / 400;                      /* 0..1000 */
        long long u = 1000 - t;
        long long px = (u * u * x0 + 2 * u * t * x1 + t * t * x2) / 1000000;
        long long py = (u * u * y0 + 2 * u * t * y1 + t * t * y2) / 1000000;
        long long taper = (t < 500 ? t : 1000 - t);        /* fade both ends */
        long long R = (long long)radius * taper / 500;
        if(R < 2) continue;
        for(long long dy = -R; dy <= R; dy++){
            long long yy = py + dy;
            if(yy < 0 || yy >= (long long)sh) continue;
            for(long long dx = -R; dx <= R; dx++){
                long long xx = px + dx;
                if(xx < 0 || xx >= (long long)sw) continue;
                long long d2 = dx * dx + dy * dy;
                if(d2 >= R * R) continue;
                u32 f = (u32)((R * R - d2) * 255 / (R * R));
                u32 add = power * f * f / (255 * 255);
                u32 *p = &wall[yy * sw + xx];
                u32 pr = (*p >> 16) & 255, pg = (*p >> 8) & 255, pb = *p & 255;
                u32 tr = (tint >> 16) & 255, tg = (tint >> 8) & 255, tb = tint & 255;
                pr = clamp255((int)(pr + tr * add / 255));
                pg = clamp255((int)(pg + tg * add / 255));
                pb = clamp255((int)(pb + tb * add / 255));
                *p = (pr << 16) | (pg << 8) | pb;
            }
        }
    }
}

/* decodes the kept file into the wallpaper buffer; NULL on success */
static const char *build_picture(void){
    u32 *px = 0, w = 0, h = 0, fw = 0, fh = 0;
    const char *why = img_decode(pic, pic_len, wall_w, wall_h, &px, &w, &h, &fw, &fh);
    if(why) return why;
    img_scale(px, w, h, wall, wall_w, wall_h, fit, BACK);
    kfree(px);
    pic_w = fw; pic_h = fh;
    /* its colour, for the little preview */
    u32 r = 0, g = 0, b = 0, n = 0;
    for(u32 i = 0; i < wall_w * wall_h; i += 997){ r += (wall[i] >> 16) & 255; g += (wall[i] >> 8) & 255; b += wall[i] & 255; n++; }
    if(n) wall_swatch[W_CUSTOM] = (r / n) << 16 | (g / n) << 8 | (b / n);
    return 0;
}

static void gradient(u32 c0, u32 c1){
    for(u32 y = 0; y < wall_h; y++)
        for(u32 x = 0; x < wall_w; x++){
            int t = (int)((x * 255 / wall_w + y * 255 / wall_h) / 2);
            wall[y * wall_w + x] = ui_lerp(c0, c1, t);
        }
}

/* soft light swooshes in the lower right */
static void swooshes(u32 tint){
    for(int k = 0; k < 3; k++){
        int x0 = (int)(wall_w * 54 / 100), y0 = (int)(wall_h * (84 + k * 2) / 100);
        int x1 = (int)(wall_w * (80 + k * 2) / 100), y1 = (int)(wall_h * (56 + k * 8) / 100);
        int x2 = (int)(wall_w * 101 / 100), y2 = (int)(wall_h * (70 + k * 5) / 100);
        u32 radius = wall_h * (34 - 8 * k) / 1000 + 6;
        stroke(x0, y0, x1, y1, x2, y2, radius, 34 - 8 * k, tint);
    }
}

/* two or three broad bands of light across the screen */
static void ribbons(u32 a, u32 b){
    int w = (int)wall_w, h = (int)wall_h, r = (w < h ? w : h) / 7;
    stroke(-w / 10, h * 62 / 100, w * 35 / 100, h * 10 / 100, w * 110 / 100, h * 38 / 100, (u32)r, 90, a);
    stroke(-w / 10, h * 85 / 100, w * 55 / 100, h * 40 / 100, w * 110 / 100, h * 66 / 100, (u32)(r * 3 / 4), 70, b);
}

static void build(int style){
    if(!wall) return;
    if(style == W_CUSTOM){
        if(pic && !build_picture()){ built = style; return; }
        style = 0;
        wall_idx = 0;
    }
    switch(style){
        case 1: gradient(0x1A2034, 0x05060B); swooshes(0x8C86FF); break;           /* Night */
        case 2: gradient(0x1F4A63, 0x06121E); swooshes(0x8FC6FF); break;           /* Ocean */
        case 3: {                                                                  /* Wings */
            gradient(0x17262F, 0x070B0E);
            int s = (int)(wall_w < wall_h ? wall_w : wall_h) * 62 / 100;
            logo_paint(wall, (int)wall_w, (int)wall_h, ((int)wall_w - s) / 2, ((int)wall_h - s) / 2, s > 512 ? 512 : s, 200);
            break;
        }
        case 4: gradient(0x0B2230, 0x070A12); ribbons(0x2CE8A8, 0x7A5CFF); break;  /* Aurora */
        case 5: gradient(0x3A1F4E, 0x7A2B20); ribbons(0xFF9A4A, 0xFF4F7B); break;  /* Sunset */
        case 6: gradient(0x1F3F2C, 0x050D09); swooshes(0xA8F0C0); break;           /* Forest */
        case 7: gradient(0x2A2F34, 0x23272C); break;                               /* Graphite */
        case 8: gradient(0x000000, 0x000000); break;                               /* Black */
        default: gradient(0x3E4A54, 0x0E1215); swooshes(0xC8D2DA); break;          /* Slate */
    }
    built = style;
}

static void changed(void){
    gen++;
    gui_damage_all();
}

static void remember(void){
    ui_prefs.wall_id = wall_idx;
    ui_prefs.wall_fit = fit;
    ui_prefs_changed();
}

void ui_wall_set(int i){
    if(i < 0 || i >= ui_wall_count() || i == wall_idx) return;
    wall_idx = i;
    build(i);
    changed();
    remember();
}

void ui_wall_set_fit(int f){
    f = f ? 1 : 0;
    if(f == fit) return;
    fit = f;
    if(wall_idx == W_CUSTOM){ build(W_CUSTOM); changed(); }
    remember();
}

/* Takes a kernel-owned copy of a picture file as the user's picture, if it can be read. */
static const char *take_picture(const u8 *data, u32 len){
    if(!wall) return "the screen is not ready";
    if(!len) return "the file is empty";
    if(len > PIC_MAX) return "the file is too large (8 MB at most)";
    int save = heap_owner; heap_owner = 0;
    u8 *copy = kmalloc(len);
    heap_owner = save;
    if(!copy) return "not enough memory";
    memcpy(copy, data, len);
    u8 *old = pic; u32 old_len = pic_len, old_w = pic_w, old_h = pic_h;
    pic = copy; pic_len = len;
    const char *why = build_picture();
    if(why){
        pic = old; pic_len = old_len; pic_w = old_w; pic_h = old_h;
        kfree(copy);
        built = -1;
        build(wall_idx);                    /* the buffer may be half drawn: put it back */
        return why;
    }
    if(old) kfree(old);
    return 0;
}

const char *ui_wall_use(const u8 *data, u32 len, const char *path){
    const char *why = take_picture(data, len);
    if(why) return why;
    wall_idx = W_CUSTOM;
    built = W_CUSTOM;
    ui_copy(ui_prefs.wall_file, path ? path : "", sizeof ui_prefs.wall_file);
    changed();
    remember();
    return 0;
}

static u8 *read_file(const char *path, u32 *len, const char **why){
    fat32_file_t f;
    *why = "the file could not be opened";
    if(fat32_open(path, &f) != 0) return 0;
    u8 *data = 0;
    if(f.size > PIC_MAX) *why = "the file is too large (8 MB at most)";
    else if(!f.size) *why = "the file is empty";
    else if(!(data = kmalloc(f.size))) *why = "not enough memory";
    else if(fat32_read_at(&f, 0, data, f.size) != (int)f.size){ kfree(data); data = 0; *why = "the file could not be read"; }
    *len = f.size;
    fat32_close(&f);
    return data;
}

const char *ui_wall_use_file(const char *path){
    u32 len = 0;
    const char *why = 0;
    u8 *data = read_file(path, &len, &why);
    if(!data) return why;
    why = ui_wall_use(data, len, path);
    kfree(data);
    return why;
}

/* the wallpaper chosen before the machine was last switched off */
static void restore(void){
    restored = 1;
    prefs_load();
    fit = ui_prefs.wall_fit ? 1 : 0;
    if(ui_prefs.wall_file[0]){
        u32 len = 0;
        const char *why = 0;
        u8 *data = read_file(ui_prefs.wall_file, &len, &why);
        if(data){ take_picture(data, len); kfree(data); }
    }
    int i = ui_prefs.wall_id;
    wall_idx = (i >= 0 && i < ui_wall_count()) ? i : 0;
    built = -1;
}

void wall_init(u32 w, u32 h){
    wall_w = w; wall_h = h;
    if(!wall) wall = kmalloc(w * h * 4);
    if(!restored && wall) restore();
    if(built != wall_idx) build(wall_idx);     /* kept from the login screen to the desktop */
}

void wall_draw(void){
    if(wall && built == wall_idx) fb_blit(wall);
    else fb_clear(0x000000);
}
