/* The Wings logo. The shapes are the same curves as the website's mark.svg (a 96x96 drawing,
 * of which the square 17,17 - 81,81 is used); they are flattened and filled here with
 * anti-aliasing, in integers, so the logo is sharp at any size. */
#include "amdroid/logo.h"
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/font.h"
#include "amdroid/heap.h"
#include "amdroid/version.h"
#include "amdroid/keyboard.h"
#include "amdroid/timer.h"
#include "string.h"

#define SEG   32                 /* straight pieces per curve */
#define NPT   (2 * SEG + 1)
#define SUB   4                  /* scan lines per pixel row */
#define MAXS  512

/* each sweep: M, then two cubic curves (control, control, end) */
static const u8 wing[3][14] = {
    { 18,62,  34,36, 54,24, 80,22,   60,32, 44,44, 18,62 },
    { 24,71,  40,52, 58,43, 80,42,   62,50, 46,60, 24,71 },
    { 34,78,  48,66, 62,61, 78,61,   66,67, 52,73, 34,78 },
};
static const u32 wing_col[3] = { 0xEEF2F5, 0x4CC2FF, 0x4CC2FF };
static const int wing_op[3]  = { 256, 256, 141 };      /* the third is 55% */

static int lift[3];                          /* logo_wings moves the sweeps */

/* the outline of sweep k in 1/256 pixels */
static void outline(int k, int size, int *px, int *py){
    const u8 *p = wing[k];
    int n = 0, sx = p[0], sy = p[1];
    for(int c = 0; c < 2; c++){
        const u8 *q = p + 2 + c * 6;
        for(int i = (c ? 1 : 0); i <= SEG; i++){
            long long t = i, u = SEG - i, d = (long long)SEG * SEG * SEG;
            long long a = u*u*u, b = 3*u*u*t, e = 3*u*t*t, f = t*t*t;
            long long x = a*sx + b*q[0] + e*q[2] + f*q[4];
            long long y = a*sy + b*q[1] + e*q[3] + f*q[5];
            px[n] = (int)((x - 17 * d) * 256 * size / (64 * d));
            py[n] = (int)((y - 17 * d) * 256 * size / (64 * d)) + lift[k];
            n++;
        }
        sx = q[4]; sy = q[5];
    }
}

/* how much of each pixel of row y sweep k covers: cov[x] in 0..256*SUB */
static void row_cover(const int *px, const int *py, int y, int size, u16 *cov){
    memset(cov, 0, (size_t)size * sizeof cov[0]);
    for(int s = 0; s < SUB; s++){
        int yy = y * 256 + (s * 256 + 128) / SUB;
        int xs[8], n = 0;
        for(int i = 0; i < NPT; i++){
            int j = (i + 1) % NPT;
            int y0 = py[i], y1 = py[j];
            if((y0 <= yy) == (y1 <= yy) || n >= 8) continue;
            xs[n++] = px[i] + (int)((long long)(px[j] - px[i]) * (yy - y0) / (y1 - y0));
        }
        for(int i = 1; i < n; i++)
            for(int j = i; j > 0 && xs[j] < xs[j - 1]; j--){ int t = xs[j]; xs[j] = xs[j - 1]; xs[j - 1] = t; }
        for(int i = 0; i + 1 < n; i += 2){
            int a = xs[i], b = xs[i + 1];
            if(a < 0) a = 0;
            if(b > size * 256) b = size * 256;
            for(int x = a >> 8; x < size && x * 256 < b; x++){
                int l = x * 256 > a ? x * 256 : a, r = (x + 1) * 256 < b ? (x + 1) * 256 : b;
                if(r > l) cov[x] = (u16)(cov[x] + r - l);
            }
        }
    }
}

static u32 scale_rgb(u32 c, int a){          /* a 0..256 */
    return ((((c >> 16) & 255) * (u32)a >> 8) << 16) | ((((c >> 8) & 255) * (u32)a >> 8) << 8) | (((c & 255) * (u32)a) >> 8);
}

/* Draws the logo row by row. Each row is built as colour weighted by coverage plus how much of
 * what lies under it still shows (0..256), then handed to emit. mono < 0 keeps the colours. */
typedef void (*emit_t)(void *ctx, int y, const u32 *col, const u16 *through, int size);
static void render(int size, long mono, emit_t emit, void *ctx){
    static int px[3][NPT], py[3][NPT];
    static u16 cov[MAXS], through[MAXS];
    static u32 col[MAXS];
    if(size < 4 || size > MAXS) return;
    for(int k = 0; k < 3; k++) outline(k, size, px[k], py[k]);
    for(int y = 0; y < size; y++){
        for(int x = 0; x < size; x++){ col[x] = 0; through[x] = 256; }
        for(int k = 0; k < 3; k++){
            row_cover(px[k], py[k], y, size, cov);
            u32 c = mono < 0 ? wing_col[k] : (u32)mono;
            for(int x = 0; x < size; x++){
                int a = cov[x] / SUB;
                if(!a) continue;
                a = a * wing_op[k] >> 8;
                col[x] = scale_rgb(col[x], 256 - a) + scale_rgb(c, a);
                through[x] = (u16)(through[x] * (256 - a) >> 8);
            }
        }
        emit(ctx, y, col, through, size);
    }
}

/* into a picture for fb_blit_over: colour, with the top byte saying how much shows through */
static void to_pic(void *ctx, int y, const u32 *col, const u16 *through, int size){
    u32 *d = (u32 *)ctx + y * size;
    for(int x = 0; x < size; x++){
        u32 t = through[x] >= 256 ? 255 : through[x];
        d[x] = col[x] | (t << 24);
    }
}

/* the last few sizes drawn are kept: a logo on a screen that repaints costs one blit */
#define KEEP 6
static struct { int size; long mono; u32 *px; } kept[KEEP];
static int next_kept;

static void draw(int x, int y, int size, long mono){
    if(size < 4 || size > MAXS) return;
    u32 *px = 0;
    for(int i = 0; i < KEEP && !px; i++) if(kept[i].px && kept[i].size == size && kept[i].mono == mono) px = kept[i].px;
    if(!px){
        int save = heap_owner; heap_owner = 0;          /* the kernel's, not the app's on screen */
        px = kmalloc((size_t)size * size * 4);
        heap_owner = save;
        if(!px) return;
        render(size, mono, to_pic, px);
        if(kept[next_kept].px) kfree(kept[next_kept].px);
        kept[next_kept].px = px; kept[next_kept].size = size; kept[next_kept].mono = mono;
        next_kept = (next_kept + 1) % KEEP;
    }
    fb_blit_over(x, y, (u32)size, (u32)size, px);
}

void ui_logo(int x, int y, int size){ draw(x, y, size, -1); }
void logo_wings(int x, int y, int size, const int dy[3]){
    static u32 pic[48 * 48];
    if(size < 4 || size > 48) return;
    for(int k = 0; k < 3; k++) lift[k] = dy[k];
    render(size, -1, to_pic, pic);               /* not kept: it differs from frame to frame */
    for(int k = 0; k < 3; k++) lift[k] = 0;
    fb_blit_over(x, y, (u32)size, (u32)size, pic);
}
void logo_mono(int x, int y, int size, u32 color){ draw(x, y, size, (long)(color & 0xFFFFFF)); }

typedef struct { u32 *dst; int dw, dh, x, y, strength; } paint_t;
static void to_buffer(void *ctx, int row, const u32 *col, const u16 *through, int size){
    paint_t *p = ctx;
    int yy = p->y + row;
    if(yy < 0 || yy >= p->dh) return;
    for(int i = 0; i < size; i++){
        int xx = p->x + i;
        if(xx < 0 || xx >= p->dw || through[i] >= 256) continue;
        int a = (256 - through[i]) * p->strength >> 8;
        u32 *d = &p->dst[yy * p->dw + xx];
        *d = scale_rgb(*d, 256 - a) + scale_rgb(col[i], p->strength);
    }
}
void logo_paint(u32 *dst, int dw, int dh, int x, int y, int size, int strength){
    paint_t p = { dst, dw, dh, x, y, strength };
    if(dst) render(size, -1, to_buffer, &p);
}

static int splash_up;

void boot_splash(void){
    if(!fb_ready()) return;
    splash_up = 1;
    int w = (int)fb_width(), h = (int)fb_height();
    int s = (w < h ? w : h) / 4;
    if(s > 256) s = 256;
    fb_clear(0x0E1215);
    ui_logo((w - s) / 2, h / 2 - s, s);
    const char *name = "Am-Droid", *ver = "version " AMDROID_VERSION;
    ui_text((u32)(w - (int)ui_text_w(name, 3)) / 2, (u32)(h / 2 + 24), name, C_TEXT, 3);
    ui_text((u32)(w - (int)ui_text_w(ver, 1)) / 2, (u32)(h / 2 + 84), ver, C_DIM, 1);
    fb_swap();
}

void boot_splash_end(void){ splash_up = 0; }

static void splash_lines(const char *a, const char *b, const char *c, int pct, u32 col){
    int w = (int)fb_width(), h = (int)fb_height();
    int y = h / 2 + 118;
    fb_fill_rect(0, (u32)y, (u32)w, 110, 0x0E1215);
    const char *l[3] = { a, b, c };
    int yy = y;
    for(int i = 0; i < 3; i++){
        if(!l[i] || !l[i][0]) continue;
        ui_text((u32)(w - (int)ui_text_w(l[i], 1)) / 2, (u32)yy, l[i], i == 0 ? col : C_DIM, 1);
        yy += 20;
    }
    if(pct >= 0){
        int bw = 260, bx = (w - bw) / 2, by = yy + 6;
        fb_fill_rect((u32)bx, (u32)by, (u32)bw, 6, 0x232C32);
        fb_fill_rect((u32)bx, (u32)by, (u32)(bw * (pct > 100 ? 100 : pct) / 100), 6, C_GOOD);
    }
    fb_swap();
}

void boot_status(const char *msg, int pct){
    if(!splash_up || !fb_ready()) return;
    splash_lines(msg, 0, 0, pct, C_MUTED);
}

int boot_ask(const char *l1, const char *l2, const char *l3, int secs, int def){
    if(!fb_ready()) return def;
    u64 t0 = timer_ticks();
    int last = -1;
    while(keyboard_getchar() >= 0) {}                       /* drop what was typed before the question */
    for(;;){
        int left = secs - (int)((timer_ticks() - t0) / 100);
        if(left <= 0) return def;
        if(left != last){
            last = left;
            char t[64], d = def ? 'Y' : 'N';
            int n = 0;
            const char *p = "Enter or Y = yes, Esc or N = no. Nothing in ";
            while(*p) t[n++] = *p++;
            if(left >= 10) t[n++] = (char)('0' + left / 10);
            t[n++] = (char)('0' + left % 10);
            p = " s = ";
            while(*p) t[n++] = *p++;
            t[n++] = d; t[n] = 0;
            const char *lines[3] = { l1, l2, l3 };
            int w = (int)fb_width(), h = (int)fb_height();
            int y = h / 2 + 118;
            fb_fill_rect(0, (u32)y, (u32)w, 130, 0x0E1215);
            int yy = y;
            for(int i = 0; i < 3; i++){
                if(!lines[i]) continue;
                ui_text((u32)(w - (int)ui_text_w(lines[i], 1)) / 2, (u32)yy, lines[i], i == 0 ? C_WARN : C_MUTED, 1);
                yy += 20;
            }
            ui_text((u32)(w - (int)ui_text_w(t, 1)) / 2, (u32)(yy + 8), t, C_TEXT, 1);
            fb_swap();
        }
        int c = keyboard_getchar();
        if(c == '\n' || c == '\r' || c == 'y' || c == 'Y') return 1;
        if(c == 27 || c == 'n' || c == 'N') return 0;
        __asm__ volatile("hlt");
    }
}
