/* r3d.c - a small textured 3D engine for Fuss programs (a raycaster).
 *
 * A game builds textures (tex_*), tells the engine about the map (r3d_map, r3d_wall, r3d_flat,
 * r3d_light), then every frame calls r3d_scene() for the floor, ceiling and walls, r3d_sprite()
 * for people and things (far to near), r3d_draw() for the weapon in front of the camera, and
 * r3d_present() to put the picture on screen. All of it is drawn into a private picture that
 * is usually smaller than the window (r3d_init), then stretched with filtering: that is what makes
 * a textured, lit 3D view fast enough for an interpreted language.
 *
 * Textures are 0x00RRGGBB; 0xFF000000 is "see through". The world is a grid; a wall is 1 unit
 * high, the eye is 0.5 up. The ceiling carries a lamp over the middle of every 2 x 2 squares, and the
 * light in the world follows that (r3d_light).
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/fb.h"
#include "amdroid/kmath.h"
#include "amdroid/font.h"
#include <string.h>

#define MAXTEX 48
#define MAXMAP 64
#define CLEAR 0xFF000000u

typedef struct { int w, h; u32 *px; } Tex;
static Tex T[MAXTEX];
static int ntex;
static void *owner;
static int owned;

static u32 *buf;
static float *zb;
static int bw, bh;

static u8 gmap[MAXMAP * MAXMAP];
static int map_w, map_h;
static int walltex[16];
static int floortex = -1, ceiltex = -1;
static double L_amb = 0.35, L_lamp = 1.3, L_fog = 0.04;
static double L_tint[3] = { 1.0, 1.0, 1.0 };

static double cam_x, cam_y, cam_dx, cam_dy, cam_plx, cam_ply, cam_focal;
static int cam_hz;

static int hit_side, hit_type;
static double hit_wx;

/* ---------- housekeeping ---------- */
static void release_all(void){
    for(int i = 0; i < ntex; i++) if(T[i].px) kfree(T[i].px);
    ntex = 0;
    if(buf) kfree(buf);
    if(zb) kfree(zb);
    buf = 0; zb = 0; bw = bh = 0;
    map_w = map_h = 0;
    floortex = ceiltex = -1;
    for(int i = 0; i < 16; i++) walltex[i] = -1;
}
/* called when a program ends (o = its window task, or NULL for a console run) */
void r3d_release(void *o){
    if(owned && owner == o){ release_all(); owned = 0; }
}
static void claim(void){
    void *cur = (void *)fz_task_cur;
    if(owned && owner != cur) release_all();
    if(!owned){ for(int i = 0; i < 16; i++) walltex[i] = -1; }
    owner = cur; owned = 1;
}

/* ---------- small helpers ---------- */
static inline int ifloor(double v){ int i = (int)v; return (double)i > v ? i - 1 : i; }
static inline double dabs(double v){ return v < 0 ? -v : v; }
static inline u32 clamp255(int v){ return v < 0 ? 0u : v > 255 ? 255u : (u32)v; }
static inline u32 shade_px(u32 c, int sr, int sg, int sb){
    u32 r = (((c >> 16) & 255) * (u32)sr) >> 8, g = (((c >> 8) & 255) * (u32)sg) >> 8, b = ((c & 255) * (u32)sb) >> 8;
    if(r > 255) r = 255;
    if(g > 255) g = 255;
    if(b > 255) b = 255;
    return (r << 16) | (g << 8) | b;
}
static u32 rng = 12345;
static inline u32 rnd(void){ rng = rng * 1664525u + 1013904223u; return rng >> 8; }

static Tex *tex_of(Val v, const char *who){
    int id = (int)fz_numof(v);
    if(id < 0 || id >= ntex || !T[id].px) fz_die("%s: no such texture (%d)", who, id);
    return &T[id];
}
static void need_buf(const char *who){ if(!buf) fz_die("%s: call r3d_init() first", who); }

/* the light on a spot of the world, before distance: ambient plus the lamp over its 2 x 2 square */
static inline double light_at(double x, double y){
    double fx = x - 2.0 * (double)ifloor(x * 0.5) - 1.0;
    double fy = y - 2.0 * (double)ifloor(y * 0.5) - 1.0;
    double d2 = fx * fx + fy * fy;
    return L_amb + L_lamp / (1.0 + 2.4 * d2);
}

/* ---------- textures ---------- */
#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n

BI(tex_new){
    UNUSED_ARGS;
    claim();
    int w = (int)fz_numof(a[0]), h = (int)fz_numof(a[1]);
    if(w < 1 || h < 1 || w > 512 || h > 512) fz_die("tex_new: size must be 1..512");
    if(ntex >= MAXTEX) fz_die("tex_new: too many textures (%d)", MAXTEX);
    u32 *p = kcalloc((size_t)w * (size_t)h, 4);
    if(!p) fz_die("tex_new: out of memory");
    T[ntex].w = w; T[ntex].h = h; T[ntex].px = p;
    return fz_num(ntex++);
}
BI(tex_rect){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_rect");
    int x0 = (int)fz_numof(a[1]), y0 = (int)fz_numof(a[2]), w = (int)fz_numof(a[3]), h = (int)fz_numof(a[4]);
    double cv = fz_numof(a[5]);
    u32 c = cv < 0 ? CLEAR : (u32)(long long)cv & 0xFFFFFF;
    for(int y = y0; y < y0 + h; y++){
        if(y < 0 || y >= t->h) continue;
        for(int x = x0; x < x0 + w; x++) if(x >= 0 && x < t->w) t->px[y * t->w + x] = c;
    }
    return fz_num(0);
}
BI(tex_set){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_set");
    int x = (int)fz_numof(a[1]), y = (int)fz_numof(a[2]);
    double cv = fz_numof(a[3]);
    if(x >= 0 && y >= 0 && x < t->w && y < t->h) t->px[y * t->w + x] = cv < 0 ? CLEAR : (u32)(long long)cv & 0xFFFFFF;
    return fz_num(0);
}
/* tex_noise(id, amount, seed, mode): jitter the brightness of the solid pixels by +-amount.
 * mode 0 each pixel, 1 each column as a whole (grain running down), 2 each row, 3 both mixed */
BI(tex_noise){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_noise");
    int amt = (int)fz_numof(a[1]);
    rng = (u32)fz_numof(a[2]) * 2654435761u + 7;
    int mode = (int)fz_numof(a[3]);
    int span = amt * 2 + 1;
    int *line = kmalloc(sizeof(int) * (size_t)(t->w > t->h ? t->w : t->h));
    if(!line) fz_die("tex_noise: out of memory");
    for(int i = 0; i < (t->w > t->h ? t->w : t->h); i++) line[i] = (int)(rnd() % (u32)span) - amt;
    for(int y = 0; y < t->h; y++)
        for(int x = 0; x < t->w; x++){
            u32 c = t->px[y * t->w + x];
            if(c & 0xFF000000u) continue;
            int d;
            if(mode == 0) d = (int)(rnd() % (u32)span) - amt;
            else if(mode == 1) d = line[x];
            else if(mode == 2) d = line[y];
            else d = (line[x] * 2 + ((int)(rnd() % (u32)span) - amt)) / 2;
            t->px[y * t->w + x] = (clamp255((int)((c >> 16) & 255) + d) << 16) | (clamp255((int)((c >> 8) & 255) + d) << 8) | clamp255((int)(c & 255) + d);
        }
    kfree(line);
    return fz_num(0);
}
/* tex_flakes(id, count, length, amount, seed): wood strands: short light and dark dashes */
BI(tex_flakes){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_flakes");
    int count = (int)fz_numof(a[1]), len = (int)fz_numof(a[2]), amt = (int)fz_numof(a[3]);
    rng = (u32)fz_numof(a[4]) * 2654435761u + 99;
    if(len < 1) len = 1;
    for(int i = 0; i < count; i++){
        int x = (int)(rnd() % (u32)t->w), y = (int)(rnd() % (u32)t->h);
        int l = 2 + (int)(rnd() % (u32)len);
        int d = (int)(rnd() % (u32)(amt * 2 + 1)) - amt;
        int vert = (rnd() & 7) == 0;
        for(int k = 0; k < l; k++){
            int xx = vert ? x : x + k, yy = vert ? y + k : y;
            if(xx >= t->w || yy >= t->h) break;
            u32 c = t->px[yy * t->w + xx];
            if(c & 0xFF000000u) continue;
            t->px[yy * t->w + xx] = (clamp255((int)((c >> 16) & 255) + d) << 16) | (clamp255((int)((c >> 8) & 255) + d) << 8) | clamp255((int)(c & 255) + d);
        }
    }
    return fz_num(0);
}
/* tex_shade(id, x, y, w, h, factor): multiply the brightness of a rectangle */
BI(tex_shade){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_shade");
    int x0 = (int)fz_numof(a[1]), y0 = (int)fz_numof(a[2]), w = (int)fz_numof(a[3]), h = (int)fz_numof(a[4]);
    int f = (int)(fz_numof(a[5]) * 256.0);
    for(int y = y0; y < y0 + h; y++){
        if(y < 0 || y >= t->h) continue;
        for(int x = x0; x < x0 + w; x++){
            if(x < 0 || x >= t->w) continue;
            u32 c = t->px[y * t->w + x];
            if(c & 0xFF000000u) continue;
            t->px[y * t->w + x] = shade_px(c, f, f, f);
        }
    }
    return fz_num(0);
}
/* tex_rle(id, palette, data): a picture packed as colour runs.
 * palette: 6 hex digits per colour, colour 1 first (colour 0 is see through).
 * data: pairs of characters: colour = first - '0', run length = second - '0' + 1; left to right, top to bottom. */
static int hexv(char c){ return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0; }
BI(tex_rle){
    UNUSED_ARGS;
    Tex *t = tex_of(a[0], "tex_rle");
    if(a[1].t != V_STR || a[2].t != V_STR) fz_die("tex_rle expects two strings");
    const char *pal = a[1].s, *d = a[2].s;
    int np = (int)strlen(pal) / 6;
    int pos = 0, total = t->w * t->h;
    for(int i = 0; d[i] && d[i + 1] && pos < total; i += 2){
        int ci = d[i] - '0', run = d[i + 1] - '0' + 1;
        u32 c = CLEAR;
        if(ci >= 1 && ci <= np){
            const char *p = pal + (ci - 1) * 6;
            c = (u32)((hexv(p[0]) << 20) | (hexv(p[1]) << 16) | (hexv(p[2]) << 12) | (hexv(p[3]) << 8) | (hexv(p[4]) << 4) | hexv(p[5]));
        }
        for(int k = 0; k < run && pos < total; k++) t->px[pos++] = c;
    }
    return fz_num(pos);
}
BI(tex_w){ UNUSED_ARGS; return fz_num(tex_of(a[0], "tex_w")->w); }
BI(tex_h){ UNUSED_ARGS; return fz_num(tex_of(a[0], "tex_h")->h); }

/* ---------- the picture and the map ---------- */
BI(r3d_init){
    UNUSED_ARGS;
    claim();
    int w = (int)fz_numof(a[0]), h = (int)fz_numof(a[1]);
    if(w < 16 || h < 16 || w > 1024 || h > 768) fz_die("r3d_init: size must be 16..1024 by 16..768");
    if(buf && w == bw && h == bh) return fz_num(0);
    if(buf) kfree(buf);
    if(zb) kfree(zb);
    buf = kcalloc((size_t)w * (size_t)h, 4);
    zb = kcalloc((size_t)w, sizeof(float));
    if(!buf || !zb) fz_die("r3d_init: out of memory");
    bw = w; bh = h;
    return fz_num(0);
}
/* r3d_map(cells, w, h): cells is an array of numbers, 0 = empty, 1..15 = a wall of that kind */
BI(r3d_map){
    UNUSED_ARGS;
    claim();
    if(a[0].t != V_ARR) fz_die("r3d_map expects an array");
    int w = (int)fz_numof(a[1]), h = (int)fz_numof(a[2]);
    if(w < 1 || h < 1 || w > MAXMAP || h > MAXMAP) fz_die("r3d_map: size must be 1..%d", MAXMAP);
    Arr *arr = a[0].a;
    if(arr->len < w * h) fz_die("r3d_map: needs %d cells, got %d", w * h, arr->len);
    map_w = w; map_h = h;
    for(int i = 0; i < w * h; i++){
        int v = (int)fz_numof(arr->items[i]);
        gmap[i] = (u8)(v < 0 ? 0 : v > 15 ? 15 : v);
    }
    return fz_num(0);
}
BI(r3d_wall){
    UNUSED_ARGS;
    claim();
    int k = (int)fz_numof(a[0]);
    if(k < 1 || k > 15) fz_die("r3d_wall: kind must be 1..15");
    (void)tex_of(a[1], "r3d_wall");
    walltex[k] = (int)fz_numof(a[1]);
    return fz_num(0);
}
BI(r3d_flat){
    UNUSED_ARGS;
    claim();
    floortex = (int)fz_numof(a[0]); ceiltex = (int)fz_numof(a[1]);
    (void)tex_of(a[0], "r3d_flat"); (void)tex_of(a[1], "r3d_flat");
    return fz_num(0);
}
/* r3d_light(ambient, lamp, fog, red, green, blue): ambient 0..1 light everywhere, lamp how bright it is under
 * each ceiling lamp, fog how fast things go dark with distance, and the colour of the light 0..1 */
BI(r3d_light){
    UNUSED_ARGS;
    L_amb = fz_numof(a[0]); L_lamp = fz_numof(a[1]); L_fog = fz_numof(a[2]);
    L_tint[0] = fz_numof(a[3]); L_tint[1] = fz_numof(a[4]); L_tint[2] = fz_numof(a[5]);
    return fz_num(0);
}
/* the light level (0..2) a thing at x, y gets: used to shade the weapon and guards */
BI(r3d_lightat){ UNUSED_ARGS; return fz_num(light_at(fz_numof(a[0]), fz_numof(a[1]))); }

/* ---------- casting rays ---------- */
static double dda(double ox, double oy, double dx, double dy){
    int mx = ifloor(ox), my = ifloor(oy);
    double ddx = dx != 0 ? dabs(1.0 / dx) : 1e30, ddy = dy != 0 ? dabs(1.0 / dy) : 1e30;
    int sx = 1, sy = 1;
    double sdx = ((double)mx + 1.0 - ox) * ddx, sdy = ((double)my + 1.0 - oy) * ddy;
    if(dx < 0){ sx = -1; sdx = (ox - (double)mx) * ddx; }
    if(dy < 0){ sy = -1; sdy = (oy - (double)my) * ddy; }
    int side = 0;
    for(int n = 0; n < 80; n++){
        if(sdx < sdy){ sdx += ddx; mx += sx; side = 0; }
        else { sdy += ddy; my += sy; side = 1; }
        int c = 1;
        if(mx >= 0 && my >= 0 && mx < map_w && my < map_h) c = gmap[my * map_w + mx];
        if(c > 0){
            double d = side ? sdy - ddy : sdx - ddx;
            double wx = side ? ox + d * dx : oy + d * dy;
            hit_side = side; hit_type = c;
            hit_wx = wx - (double)ifloor(wx);
            return d;
        }
    }
    hit_side = 0; hit_type = 1; hit_wx = 0;
    return 80;
}
BI(r3d_cast){
    UNUSED_ARGS;
    if(!map_w) fz_die("r3d_cast: call r3d_map() first");
    return fz_num(dda(fz_numof(a[0]), fz_numof(a[1]), fz_numof(a[2]), fz_numof(a[3])));
}
/* r3d_hit(i): about the wall the last cast hit: 0 side, 1 kind, 2 where along it (0..1) */
BI(r3d_hit){
    UNUSED_ARGS;
    int i = (int)fz_numof(a[0]);
    return fz_num(i == 0 ? hit_side : i == 1 ? hit_type : hit_wx);
}

/* ---------- drawing the world ---------- */
BI(r3d_scene){
    UNUSED_ARGS;
    need_buf("r3d_scene");
    if(!map_w) fz_die("r3d_scene: call r3d_map() first");
    if(floortex < 0 || ceiltex < 0) fz_die("r3d_scene: call r3d_flat() first");
    double pa = fz_numof(a[2]);
    cam_x = fz_numof(a[0]); cam_y = fz_numof(a[1]);
    cam_dx = kcos(pa); cam_dy = ksin(pa);
    cam_plx = -cam_dy * 0.66; cam_ply = cam_dx * 0.66;
    cam_focal = (double)bw / (2.0 * 0.66);
    cam_hz = (int)fz_numof(a[3]);
    int horizon = bh / 2 + cam_hz;
    Tex *ft = &T[floortex], *ct = &T[ceiltex];
    int tr = (int)(L_tint[0] * 256), tg = (int)(L_tint[1] * 256), tb = (int)(L_tint[2] * 256);

    /* floor and ceiling, a row at a time */
    for(int y = 0; y < bh; y++){
        int p = y - horizon;
        u32 *row = buf + (size_t)y * (size_t)bw;
        if(p == 0){ for(int x = 0; x < bw; x++) row[x] = 0; continue; }
        int up = p < 0;
        double dist = 0.5 * cam_focal / (double)(up ? -p : p);
        double att = 1.0 / (1.0 + dist * dist * L_fog);
        double fx = cam_x + dist * (cam_dx - cam_plx), fy = cam_y + dist * (cam_dy - cam_ply);
        double sx = dist * 2.0 * cam_plx / (double)bw, sy = dist * 2.0 * cam_ply / (double)bw;
        Tex *t = up ? ct : ft;
        double tscale = up ? 0.5 : 1.0;
        for(int x = 0; x < bw; x++, fx += sx, fy += sy){
            double u = fx * tscale, v = fy * tscale;
            int iu = (int)((u - (double)ifloor(u)) * t->w), iv = (int)((v - (double)ifloor(v)) * t->h);
            u32 c = t->px[iv * t->w + iu];
            if(up && (((c >> 16) & 255) * 3 + ((c >> 8) & 255) * 6 + (c & 255)) >= 2250){ row[x] = c; continue; }   /* a lamp shines by itself */
            double l = light_at(fx, fy) * att;
            if(l > 2.0) l = 2.0;
            int s = (int)(l * 256.0);
            row[x] = shade_px(c, s * tr >> 8, s * tg >> 8, s * tb >> 8);
        }
    }

    /* walls, a column at a time */
    for(int x = 0; x < bw; x++){
        double camx = 2.0 * ((double)x + 0.5) / (double)bw - 1.0;
        double rdx = cam_dx + cam_plx * camx, rdy = cam_dy + cam_ply * camx;
        double d = dda(cam_x, cam_y, rdx, rdy);
        if(d < 0.05) d = 0.05;
        zb[x] = (float)d;
        int kind = hit_type;
        Tex *t = &T[walltex[kind] >= 0 ? walltex[kind] : 0];
        if(ntex == 0) continue;
        int lh = (int)(cam_focal / d);
        if(lh < 1) lh = 1;
        int top = horizon - lh / 2;
        int y0 = top < 0 ? 0 : top, y1 = top + lh > bh ? bh : top + lh;
        double u = hit_wx;
        if((hit_side == 0 && rdx > 0) || (hit_side == 1 && rdy < 0)) u = 1.0 - u;
        int tu = (int)(u * t->w);
        if(tu >= t->w) tu = t->w - 1;
        double hx = cam_x + rdx * d, hy = cam_y + rdy * d;
        double l = light_at(hx, hy) / (1.0 + d * d * L_fog);
        if(hit_side) l *= 0.8;
        if(l > 2.0) l = 2.0;
        int s = (int)(l * 256.0);
        int sr = s * tr >> 8, sg = s * tg >> 8, sb = s * tb >> 8;
        long long step = ((long long)t->h << 16) / lh;
        long long pos = (long long)(y0 - top) * step;
        for(int y = y0; y < y1; y++, pos += step){
            u32 c = t->px[(int)(pos >> 16) * t->w + tu];
            /* a little darker where the wall meets the floor and the ceiling */
            int vy = (y - top) * 16 / lh;
            int ao = 256;
            if(vy <= 0) ao = 190; else if(vy == 1) ao = 226; else if(vy >= 15) ao = 176; else if(vy == 14) ao = 220;
            buf[(size_t)y * (size_t)bw + x] = shade_px(c, sr * ao >> 8, sg * ao >> 8, sb * ao >> 8);
        }
    }
    return fz_num(0);
}

/* r3d_sprite(tex, x, y, height, lift, tint, flash, mirror): stand a picture in the world.
 * height is in wall heights (1 = as tall as a wall); lift is how far its feet are off the floor.
 * tint multiplies its colours (0xFFFFFF = as is); flash 0..255 washes it with red-white (a hit).
 * Draw far things first. Returns 1 when any of it is in view. */
BI(r3d_sprite){
    UNUSED_ARGS;
    need_buf("r3d_sprite");
    Tex *t = tex_of(a[0], "r3d_sprite");
    double wx = fz_numof(a[1]), wy = fz_numof(a[2]), hs = fz_numof(a[3]), lift = fz_numof(a[4]);
    u32 tint = (u32)(long long)fz_numof(a[5]) & 0xFFFFFF;
    int flash = (int)fz_numof(a[6]), mirror = (int)fz_numof(a[7]);
    double rx = wx - cam_x, ry = wy - cam_y;
    double inv = 1.0 / (cam_plx * cam_dy - cam_dx * cam_ply);
    double depth = inv * (-cam_ply * rx + cam_plx * ry);
    if(depth < 0.12) return fz_num(0);
    double cx = ((double)bw * 0.5) * (1.0 + inv * (cam_dy * rx - cam_dx * ry) / depth);
    double hpx = cam_focal * hs / depth;
    double wpx = hpx * (double)t->w / (double)t->h;
    int horizon = bh / 2 + cam_hz;
    double bottom = (double)horizon + cam_focal * (0.5 - lift) / depth;
    double top = bottom - hpx;
    int xl = (int)(cx - wpx * 0.5), xr = (int)(cx + wpx * 0.5);
    int x0 = xl < 0 ? 0 : xl, x1 = xr > bw ? bw : xr;
    int y0 = top < 0 ? 0 : (int)top, y1 = bottom > bh ? bh : (int)bottom;
    if(x1 <= x0 || y1 <= y0) return fz_num(0);
    double l = light_at(wx, wy) / (1.0 + depth * depth * L_fog);
    if(l < 0.62) l = 0.62;                      /* people stay readable in the dark */
    if(l > 1.6) l = 1.6;
    int s = (int)(l * 256.0);
    int sr = s * (int)(L_tint[0] * 256) >> 8, sg = s * (int)(L_tint[1] * 256) >> 8, sb = s * (int)(L_tint[2] * 256) >> 8;
    sr = sr * (int)((tint >> 16) & 255) / 255; sg = sg * (int)((tint >> 8) & 255) / 255; sb = sb * (int)(tint & 255) / 255;
    long long vstep = ((long long)t->h << 16) / (long long)(hpx < 1 ? 1 : hpx);
    long long vpos0 = (long long)((double)y0 - top) * vstep;
    int seen = 0;
    for(int x = x0; x < x1; x++){
        if(depth >= (double)zb[x]) continue;
        int tx = (int)(((double)x - (double)xl) * (double)t->w / wpx);
        if(tx < 0) tx = 0;
        if(tx >= t->w) tx = t->w - 1;
        if(mirror) tx = t->w - 1 - tx;
        long long vpos = vpos0;
        for(int y = y0; y < y1; y++, vpos += vstep){
            int ty = (int)(vpos >> 16);
            if(ty >= t->h) ty = t->h - 1;
            u32 c = t->px[ty * t->w + tx];
            if(c & 0xFF000000u) continue;
            c = shade_px(c, sr, sg, sb);
            if(flash){
                int r = (int)((c >> 16) & 255), g = (int)((c >> 8) & 255), b = (int)(c & 255);
                r += (255 - r) * flash >> 8;
                if(g < 150) g += (150 - g) * flash >> 8;
                if(b < 120) b += (120 - b) * flash >> 8;
                c = ((u32)r << 16) | ((u32)g << 8) | (u32)b;
            }
            buf[(size_t)y * (size_t)bw + x] = c;
            seen = 1;
        }
    }
    return fz_num(seen);
}

/* r3d_draw(tex, x, y, w, h, tint, bright): a picture stretched into the view (the weapon, flashes).
 * tint like r3d_sprite; bright 1 = as is, more = lit up. x, y in the view's own pixels. */
BI(r3d_draw){
    UNUSED_ARGS;
    need_buf("r3d_draw");
    Tex *t = tex_of(a[0], "r3d_draw");
    int x = (int)fz_numof(a[1]), y = (int)fz_numof(a[2]), w = (int)fz_numof(a[3]), h = (int)fz_numof(a[4]);
    u32 tint = (u32)(long long)fz_numof(a[5]) & 0xFFFFFF;
    double bright = fz_numof(a[6]);
    if(w < 1 || h < 1) return fz_num(0);
    int sr = (int)(bright * 256.0 * (double)((tint >> 16) & 255) / 255.0), sg = (int)(bright * 256.0 * (double)((tint >> 8) & 255) / 255.0), sb = (int)(bright * 256.0 * (double)(tint & 255) / 255.0);
    long long sx = ((long long)t->w << 16) / w, sy = ((long long)t->h << 16) / h;
    for(int j = 0; j < h; j++){
        int yy = y + j;
        if(yy < 0 || yy >= bh) continue;
        const u32 *src = t->px + (size_t)(int)(((long long)j * sy) >> 16) * (size_t)t->w;
        u32 *dst = buf + (size_t)yy * (size_t)bw;
        for(int i = 0; i < w; i++){
            int xx = x + i;
            if(xx < 0 || xx >= bw) continue;
            u32 c = src[(int)(((long long)i * sx) >> 16)];
            if(c & 0xFF000000u) continue;
            dst[xx] = shade_px(c, sr, sg, sb);
        }
    }
    return fz_num(0);
}

/* r3d_rect(x, y, w, h, colour, alpha): a see-through rectangle on the view (alpha 0..255) */
BI(r3d_rect){
    UNUSED_ARGS;
    need_buf("r3d_rect");
    int x0 = (int)fz_numof(a[0]), y0 = (int)fz_numof(a[1]), w = (int)fz_numof(a[2]), h = (int)fz_numof(a[3]);
    u32 c = (u32)(long long)fz_numof(a[4]) & 0xFFFFFF;
    int al = (int)fz_numof(a[5]);
    if(al < 0) al = 0;
    if(al > 255) al = 255;
    int cr = (int)((c >> 16) & 255), cg = (int)((c >> 8) & 255), cb = (int)(c & 255);
    for(int y = y0; y < y0 + h; y++){
        if(y < 0 || y >= bh) continue;
        for(int x = x0; x < x0 + w; x++){
            if(x < 0 || x >= bw) continue;
            u32 p = buf[(size_t)y * (size_t)bw + (size_t)x];
            int r = (int)((p >> 16) & 255), g = (int)((p >> 8) & 255), b = (int)(p & 255);
            r += (cr - r) * al / 255; g += (cg - g) * al / 255; b += (cb - b) * al / 255;
            buf[(size_t)y * (size_t)bw + (size_t)x] = ((u32)r << 16) | ((u32)g << 8) | (u32)b;
        }
    }
    return fz_num(0);
}

/* r3d_present(x, y, w, h): show the picture on the screen (or in the window), stretched to w x h */
BI(r3d_present){
    UNUSED_ARGS;
    need_buf("r3d_present");
    fb_blit_over_scaled((i32)fz_numof(a[0]), (i32)fz_numof(a[1]), (u32)fz_numof(a[2]), (u32)fz_numof(a[3]), (u32)bw, (u32)bh, buf);
    return fz_num(0);
}

/* fb_text2(x, y, text, colour, scale): text in the 8 x 16 font made bigger, no background */
BI(fb_text2){
    UNUSED_ARGS;
    if(a[2].t != V_STR) fz_die("fb_text2 expects a string");
    int x = (int)fz_numof(a[0]), y = (int)fz_numof(a[1]), sc = (int)fz_numof(a[4]);
    u32 c = (u32)(long long)fz_numof(a[3]) & 0xFFFFFF;
    if(sc < 1) sc = 1;
    if(sc > 16) sc = 16;
    for(const char *s = a[2].s; *s; s++, x += 8 * sc){
        unsigned char ch = (unsigned char)*s;
        if(ch > 127) ch = '?';
        for(int row = 0; row < 16; row++){
            unsigned char bits = font8x16[ch][row];
            int col = 0;
            while(col < 8){
                if(bits & (0x80 >> col)){
                    int start = col;
                    while(col < 8 && (bits & (0x80 >> col))) col++;
                    fb_fill_rect((u32)(x + start * sc), (u32)(y + row * sc), (u32)((col - start) * sc), (u32)sc, c);
                } else col++;
            }
        }
    }
    return fz_num(0);
}

const BDef r3d_defs[] = {
    { "tex_new", 2, bi_tex_new }, { "tex_rect", 6, bi_tex_rect }, { "tex_set", 4, bi_tex_set },
    { "tex_noise", 4, bi_tex_noise }, { "tex_flakes", 5, bi_tex_flakes }, { "tex_shade", 6, bi_tex_shade },
    { "tex_rle", 3, bi_tex_rle }, { "tex_w", 1, bi_tex_w }, { "tex_h", 1, bi_tex_h },
    { "r3d_init", 2, bi_r3d_init }, { "r3d_map", 3, bi_r3d_map }, { "r3d_wall", 2, bi_r3d_wall },
    { "r3d_flat", 2, bi_r3d_flat }, { "r3d_light", 6, bi_r3d_light }, { "r3d_lightat", 2, bi_r3d_lightat },
    { "r3d_cast", 4, bi_r3d_cast }, { "r3d_hit", 1, bi_r3d_hit }, { "r3d_scene", 4, bi_r3d_scene },
    { "r3d_sprite", 8, bi_r3d_sprite }, { "r3d_draw", 7, bi_r3d_draw }, { "r3d_rect", 6, bi_r3d_rect },
    { "r3d_present", 4, bi_r3d_present }, { "fb_text2", 5, bi_fb_text2 },
};
const int r3d_ndefs = (int)(sizeof r3d_defs / sizeof r3d_defs[0]);
