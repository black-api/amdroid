/* Colourful app icons. Each is a short list of shapes in a 1000 x 1000 square; a picture of
 * the size asked for is made once (every pixel sampled 4 x 4, so edges are smooth), kept,
 * and laid over the screen. */
#include "amdroid/appicon.h"
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"
#include "amdroid/logo.h"

enum { S_BOX, S_DISC, S_RING, S_OVAL, S_LINE, S_TRI };
/* BOX x0 y0 x1 y1 radius | DISC cx cy r | RING cx cy outer inner | OVAL cx cy rx ry thick |
 * LINE x0 y0 x1 y1 half-width | TRI x0 y0 x1 y1 x2 y2 */
typedef struct { u8 kind; short a, b, c, d, e, f; u32 color; } shape_t;

#define W 0xFFFFFF
#define BOX(x0,y0,x1,y1,r,col)    { S_BOX,  x0, y0, x1, y1, r, 0, col }
#define DISC(x,y,r,col)           { S_DISC, x, y, r, 0, 0, 0, col }
#define RING(x,y,o,i,col)         { S_RING, x, y, o, i, 0, 0, col }
#define OVAL(x,y,rx,ry,t,col)     { S_OVAL, x, y, rx, ry, t, 0, col }
#define LINE(x0,y0,x1,y1,h,col)   { S_LINE, x0, y0, x1, y1, h, 0, col }
#define TRI(x0,y0,x1,y1,x2,y2,col){ S_TRI,  x0, y0, x1, y1, x2, y2, col }

#include "appicon_art.inc"
static const shape_t sh_search[] = {
    RING(440,440, 270,190, W), LINE(630,630, 780,780, 55, W) };
/* the fallback for an icon with no drawing of its own: the Am-Droid swoosh bands,
 * not four generic squares */
static const shape_t sh_other[] = {
    TRI(140,660, 860,230, 860,380, W),
    TRI(140,790, 790,420, 790,540, 0x8FD8FF),
    TRI(190,910, 710,610, 710,710, 0x3E9BD8) };
/* Music: a beamed pair of eighth notes — its own icon, not the video cone.
 * Drawn like the others: a highlight disc, then dark passes, then the white note. */
static const shape_t sh_music[] = {
    DISC(500,-450,930, 0xFFB3E6),
    DISC(371,745,105, 0x7A1E75),  DISC(701,785,105, 0x7A1E75),
    LINE(461,330,461,745,34, 0x7A1E75), LINE(791,370,791,785,34, 0x7A1E75),
    LINE(461,330,791,370,58, 0x7A1E75),
    DISC(353,727,105, 0xC93BB0),  DISC(683,767,105, 0xC93BB0),
    LINE(443,312,443,727,34, 0xC93BB0), LINE(773,352,773,767,34, 0xC93BB0),
    LINE(443,312,773,352,58, 0xC93BB0),
    DISC(335,709,105, W),         DISC(665,749,105, W),
    LINE(425,294,425,709,34, W),  LINE(755,334,755,749,34, W),
    LINE(425,294,755,334,58, W) };

#define N(a) (a), (int)(sizeof(a) / sizeof((a)[0]))
static const struct { int icon; u32 top, bottom; const shape_t *s; int n; } design[] = {
    { UI_ICO_PHONE,    0x4BE06A, 0x16963A, N(sh_phone) },
    { UI_ICO_FILES,    0xFFC93C, 0xF08F00, N(sh_files) },
    { UI_ICO_STORE,    0x5FA0FF, 0x7A40F0, N(sh_store) },
    { UI_ICO_SETTINGS, 0x8E9AA6, 0x4B5662, N(sh_settings) },
    { UI_ICO_CALC,     0x2ED287, 0x0B7A58, N(sh_calc) },
    { UI_ICO_CLOCK,    0x5A62C8, 0x1B1E4B, N(sh_clock) },
    { UI_ICO_NOTES,    0xFFB347, 0xFF6D14, N(sh_notes) },
    { UI_ICO_BROWSER,  0x45A8FF, 0x1050D0, N(sh_browser) },
    { UI_ICO_VIDEO,    0x4A505C, 0x15171C, N(sh_video) },
    { UI_ICO_MUSIC,    0xFF8BD4, 0xA413B8, N(sh_music) },
    { UI_ICO_NET,      0x23D7C6, 0x087F86, N(sh_net) },
    { UI_ICO_TERM,     0x555D68, 0x14161A, N(sh_term) },
    { UI_ICO_TASKS,    0xA97CFF, 0x5A2FD0, N(sh_tasks) },
    { UI_ICO_SEARCH,   0x4C9DFF, 0x1257DC, N(sh_search) },
    { UI_ICO_ABOUT,    0x26343F, 0x0D1319, 0, 0 },          /* the Wings logo on top */
    { -1,              0x3D4A57, 0x161D24, N(sh_other) },
};

static int inside(const shape_t *s, int x, int y){
    long dx, dy;
    switch(s->kind){
    case S_BOX: {
        if(x < s->a || x > s->c || y < s->b || y > s->d) return 0;
        int r = s->e;
        dx = x < s->a + r ? s->a + r - x : x > s->c - r ? x - (s->c - r) : 0;
        dy = y < s->b + r ? s->b + r - y : y > s->d - r ? y - (s->d - r) : 0;
        return dx * dx + dy * dy <= (long)r * r;
    }
    case S_DISC: dx = x - s->a; dy = y - s->b; return dx * dx + dy * dy <= (long)s->c * s->c;
    case S_RING: {
        dx = x - s->a; dy = y - s->b;
        long d = dx * dx + dy * dy;
        return d <= (long)s->c * s->c && d >= (long)s->d * s->d;
    }
    case S_OVAL: {                                /* an oval line 'e' thick */
        long long ox = s->c + s->e / 2, oy = s->d + s->e / 2, ix = s->c - s->e / 2, iy = s->d - s->e / 2;
        long long X = x - s->a, Y = y - s->b;
        int out = X * X * oy * oy + Y * Y * ox * ox > ox * ox * oy * oy;
        int in = X * X * iy * iy + Y * Y * ix * ix < ix * ix * iy * iy;
        return !out && !in;
    }
    case S_LINE: {
        long long vx = s->c - s->a, vy = s->d - s->b, wx = x - s->a, wy = y - s->b;
        long long len = vx * vx + vy * vy, t = vx * wx + vy * wy;
        if(t < 0) t = 0;
        if(t > len) t = len;
        long long cx = wx * len - vx * t, cy = wy * len - vy * t;   /* (point - nearest) * len */
        if(!len) return wx * wx + wy * wy <= (long long)s->e * s->e;
        cx /= len; cy /= len;
        return cx * cx + cy * cy <= (long long)s->e * s->e;
    }
    default: {                                    /* a triangle */
        long a = (long)(s->c - s->a) * (y - s->b) - (long)(s->d - s->b) * (x - s->a);
        long b = (long)(s->e - s->c) * (y - s->d) - (long)(s->f - s->d) * (x - s->c);
        long c = (long)(s->a - s->e) * (y - s->f) - (long)(s->b - s->f) * (x - s->e);
        return (a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0);
    }
    }
}

#define KEEP 96
#define ART_SHAPES 192
typedef struct { int icon, size; u32 key; u32 *px; } pic_t;          /* key: a package's drawing */
static pic_t pics[KEEP];
static int npics = 0, next_out = 0;

static int design_of(int icon){
    int n = (int)(sizeof design / sizeof design[0]);
    for(int i = 0; i < n - 1; i++) if(design[i].icon == icon) return i;
    return n - 1;
}

/* premultiplied colour, with the share of the background that shows through in the top byte */
/* the box a shape fits in, so most shapes are skipped without testing every sample */
static void bounds(const shape_t *s, int *x0, int *y0, int *x1, int *y1){
    int a = s->a, b = s->b, c = s->c, d = s->d, e = s->e, f = s->f;
    switch(s->kind){
    case S_BOX:  *x0 = a; *y0 = b; *x1 = c; *y1 = d; break;
    case S_DISC: case S_RING: *x0 = a - c; *y0 = b - c; *x1 = a + c; *y1 = b + c; break;
    case S_OVAL: *x0 = a - c - e; *y0 = b - d - e; *x1 = a + c + e; *y1 = b + d + e; break;
    case S_LINE: *x0 = (a < c ? a : c) - e; *x1 = (a > c ? a : c) + e; *y0 = (b < d ? b : d) - e; *y1 = (b > d ? b : d) + e; break;
    default:
        *x0 = a < c ? (a < e ? a : e) : (c < e ? c : e); *x1 = a > c ? (a > e ? a : e) : (c > e ? c : e);
        *y0 = b < d ? (b < f ? b : f) : (d < f ? d : f); *y1 = b > d ? (b > f ? b : f) : (d > f ? d : f);
    }
}

static void make(u32 *px, const shape_t *shapes, int nshapes, u32 top, u32 bottom, int size){
    static const shape_t squircle = BOX(0, 0, 1000, 1000, 300, 0);
    static short bb[ART_SHAPES > 64 ? ART_SHAPES : 64][4];
    if(nshapes > (int)(sizeof bb / sizeof bb[0])) nshapes = (int)(sizeof bb / sizeof bb[0]);
    for(int s = 0; s < nshapes; s++){
        int x0, y0, x1, y1;
        bounds(&shapes[s], &x0, &y0, &x1, &y1);
        bb[s][0] = (short)x0; bb[s][1] = (short)y0; bb[s][2] = (short)x1; bb[s][3] = (short)y1;
    }
    for(int y = 0; y < size; y++) for(int x = 0; x < size; x++){
        u32 r = 0, g = 0, b = 0, hit = 0;
        for(int j = 0; j < 4; j++) for(int i = 0; i < 4; i++){
            int sx = (x * 8 + 2 * i + 1) * 1000 / (size * 8), sy = (y * 8 + 2 * j + 1) * 1000 / (size * 8);
            if(!inside(&squircle, sx, sy)) continue;
            u32 col = 0;
            int found = 0;
            for(int s = nshapes - 1; s >= 0 && !found; s--){
                if(sx < bb[s][0] || sx > bb[s][2] || sy < bb[s][1] || sy > bb[s][3]) continue;
                if(inside(&shapes[s], sx, sy)){ col = shapes[s].color; found = 1; }
            }
            if(!found){                           /* the background: top colour to bottom colour */
                u32 t = top, u = bottom;
                for(int sh = 0; sh <= 16; sh += 8){
                    int c0 = (int)((t >> sh) & 255), c1 = (int)((u >> sh) & 255);
                    col |= (u32)(c0 + (c1 - c0) * sy / 1000) << sh;
                }
            }
            r += (col >> 16) & 255; g += (col >> 8) & 255; b += col & 255; hit++;
        }
        u32 through = 255 - hit * 255 / 16;
        px[y * size + x] = (through << 24) | ((r / 16) << 16) | ((g / 16) << 8) | (b / 16);
    }
}

/* a free place in the cache for a size x size picture */
static pic_t *new_picture(int size){
    int save = heap_owner; heap_owner = 0;            /* the kernel's, not the app's that drew it first */
    u32 *px = kmalloc((u32)(size * size) * 4);
    heap_owner = save;
    if(!px) return 0;
    pic_t *p;
    if(npics < KEEP) p = &pics[npics++];
    else { p = &pics[next_out]; next_out = (next_out + 1) % KEEP; kfree(p->px); }
    p->size = size; p->px = px; p->key = 0;
    return p;
}

static const u32 *picture(int icon, int size){
    for(int i = 0; i < npics; i++) if(!pics[i].key && pics[i].icon == icon && pics[i].size == size) return pics[i].px;
    pic_t *p = new_picture(size);
    if(!p) return 0;
    p->icon = icon;
    int k = design_of(icon);
    make(p->px, design[k].s, design[k].n, design[k].top, design[k].bottom, size);
    return p->px;
}

/* ---- a package's own drawing ----
 * Its ICON file is a few shapes on the same 1000 x 1000 square, one to a line (or ';'):
 *   b x0 y0 x1 y1 radius      d cx cy r      r cx cy outer inner
 *   l x0 y0 x1 y1 half-width  t x0 y0 x1 y1 x2 y2
 * each followed by an optional rrggbb colour (white without one). */
static int art_parse(const char *s, shape_t *out){
    int n = 0;
    while(*s && n < ART_SHAPES){
        while(*s == ' ' || *s == ';' || *s == '\n' || *s == '\r') s++;
        char kind = *s;
        int want = kind == 'b' || kind == 'l' ? 5 : kind == 'd' ? 3 : kind == 'r' ? 4 : kind == 't' ? 6 : 0;
        if(*s) s++;
        int v[6] = { 0 }, got = 0;
        u32 color = W;
        while(*s && *s != ';' && *s != '\n' && *s != '\r'){
            if(*s == ' '){ s++; continue; }
            u32 dec = 0, hex = 0;
            int len = 0, bad = 0;
            for(; *s && *s != ' ' && *s != ';' && *s != '\n' && *s != '\r'; s++, len++){
                char c = *s;
                int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if(d < 0) bad = 1;
                else { hex = hex * 16 + (u32)d; if(d > 9) bad |= 2; else dec = dec * 10 + (u32)d; if(dec > 100000) dec = 100000; }
            }
            if(bad & 1) continue;
            if(got < want){ if(!(bad & 2)) v[got++] = dec > 1000 ? 1000 : (int)dec; }
            else if(len == 6) color = hex;
        }
        if(!want || got != want) continue;
        shape_t sh = { 0, (short)v[0], (short)v[1], (short)v[2], (short)v[3], (short)v[4], (short)v[5], color };
        sh.kind = kind == 'b' ? S_BOX : kind == 'd' ? S_DISC : kind == 'r' ? S_RING : kind == 'l' ? S_LINE : S_TRI;
        out[n++] = sh;
    }
    return n;
}

static u32 art_shade(u32 c, int towards, int share){          /* share/100 of the way to black or white */
    u32 out = 0;
    for(int sh = 0; sh <= 16; sh += 8){
        int v = (int)((c >> sh) & 255);
        out |= (u32)(v + (towards - v) * share / 100) << sh;
    }
    return out;
}

void ui_art_icon(const char *art, u32 color, int x, int y, int size){
    if(size < 4 || size > 160 || !fb_clip_hits(x, y, size, size)) return;
    u32 key = 2166136261u;
    for(const char *p = art; *p; p++) key = (key ^ (u8)*p) * 16777619u;
    key = (key ^ color) * 16777619u;
    if(!key) key = 1;
    const u32 *px = 0;
    for(int i = 0; i < npics && !px; i++) if(pics[i].key == key && pics[i].size == size) px = pics[i].px;
    if(!px){
        static shape_t shapes[ART_SHAPES];
        int n = art_parse(art, shapes);
        pic_t *p = new_picture(size);
        if(!p) return;
        p->icon = -1; p->key = key;
        make(p->px, shapes, n, art_shade(color, 255, 12), art_shade(color, 0, 30), size);
        px = p->px;
    }
    fb_blit_over(x, y, (u32)size, (u32)size, px);
}

void ui_app_icon(int icon, int x, int y, int size){
    if(size < 4 || size > 160 || !fb_clip_hits(x, y, size, size)) return;
    const u32 *px = picture(icon, size);
    if(!px) return;
    fb_blit_over(x, y, (u32)size, (u32)size, px);
    if(icon == UI_ICO_ABOUT && x >= 0 && y >= 0) ui_logo(x + size / 8, y + size / 8, size * 3 / 4);
}

void ui_app_icon_stretch(int icon, int x, int y, int size, int from){
    if(size < 4 || from < 4 || from > 160 || !fb_clip_hits(x, y, size, size)) return;
    const u32 *px = picture(icon, from);
    if(!px) return;
    fb_blit_over_scaled(x, y, (u32)size, (u32)size, (u32)from, (u32)from, px);
    if(icon == UI_ICO_ABOUT && x >= 0 && y >= 0) ui_logo(x + size / 8, y + size / 8, size * 3 / 4);
}

void ui_pkg_tile(const char *name, const char *art, u32 color, int x, int y, int size){
    if(art && art[0]){ ui_art_icon(art, color, x, y, size); return; }
    /* No drawing of its own? Draw the OG tile every built-in icon shares — the same
     * squircle and top-to-bottom gradient — with the Am-Droid swoosh low on it and
     * the app's initial large in the upper half. The colour is the package's and
     * the letter its name's, so no two icon-less apps look alike, and none of them
     * is a flat generic square. */
    ui_art_icon("t 520 900 900 640 900 760; t 520 800 830 600 830 690", color, x, y, size);
    char ch[2] = { name[0] ? name[0] : '?', 0 };
    if(ch[0] >= 'a' && ch[0] <= 'z') ch[0] -= 32;
    u32 sc = size >= 56 ? 3 : size >= 28 ? 2 : 1;
    u32 lx = (u32)x + ((u32)size - ui_text_w(ch, sc)) / 2;
    u32 ly = (u32)y + ((u32)size - 16 * sc) * 2 / 5;
    ui_text(lx + 2, ly + 2, ch, art_shade(color, 0, 45), sc);
    ui_text(lx, ly, ch, 0xFFFFFF, sc);
}
