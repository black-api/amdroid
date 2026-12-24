/* painter.c — draws the engine's command list into the viewport buffer that
 * the shared region exposes. The page is painted by Husser, not by the GUI:
 * the browser only blits the result. Same anti-aliased text as the desktop. */
#include "amdroid/husser_proto.h"
#include "amdroid/web.h"
#include "amdroid/font.h"
#include "string.h"

static u32 *vram;                 /* where the frame is painted (set by husser.c) */
static u32 vp_w, vp_h;
#define VP_PITCH (vp_w)

static void pxfill(u32 x, u32 y, u32 w, u32 h, u32 c){
    if(!vp_w) return;
    u32 x1 = x + w, y1 = y + h;
    if(x >= vp_w || y >= vp_h) return;
    if(x1 > vp_w) x1 = vp_w;
    if(y1 > vp_h) y1 = vp_h;
    for(u32 yy = y; yy < y1; yy++){
        u32 *row = (u32 *)((u8 *)vram + (u64)yy * VP_PITCH * 4) + x;
        for(u32 xx = x; xx < x1; xx++) *row++ = c;
    }
}
static void blendpx(u32 x, u32 y, u32 c, u32 a){
    if(x >= vp_w || y >= vp_h || !a) return;
    u32 *p = &vram[y * VP_PITCH + x];
    if(a >= 256){ *p = c; return; }
    u32 bg = *p, ia = 256 - a;
    u32 rb = ((((bg & 0x00FF00FF) * ia + (c & 0x00FF00FF) * a) >> 8) & 0x00FF00FF);
    u32 g  = ((((bg & 0x0000FF00) * ia + (c & 0x0000FF00) * a) >> 8) & 0x0000FF00);
    *p = rb | g;
}

/* Is (x, y) cut off by a rounded corner of the rect at (x0, y0, w, h) with radii (rx, ry)? */
static int corner_out(int x, int y, int x0, int y0, int w, int h, int rx, int ry){
    if(rx <= 0 || ry <= 0) return 0;
    int cx = -1, cy = -1;
    if(x < x0 + rx) cx = x0 + rx; else if(x >= x0 + w - rx) cx = x0 + w - rx;
    if(y < y0 + ry) cy = y0 + ry; else if(y >= y0 + h - ry) cy = y0 + h - ry;
    if(cx < 0 || cy < 0) return 0;
    long long dx = (long long)(x - cx) * (x - cx), dy = (long long)(y - cy) * (y - cy);
    long long rx2 = (long long)rx * rx, ry2 = (long long)ry * ry;
    return dx * ry2 + dy * rx2 > rx2 * ry2;
}
static void rr_put(int x, int y, u32 c, int alpha){
    if(x < 0 || y < 0) return;
    if(alpha >= 256) pxfill((u32)x, (u32)y, 1, 1, c);
    else blendpx((u32)x, (u32)y, c, (u32)alpha);
}
static void pxfill_clip(int x, int y, int w, int h, u32 c){
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w, y1 = y + h;
    if(x1 > (int)vp_w) x1 = (int)vp_w;
    if(y1 > (int)vp_h) y1 = (int)vp_h;
    if(x1 > x0 && y1 > y0) pxfill((u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0), c);
}
/* Filled rounded rect; alpha 256 = solid, less = blended (shadows). */
static void rr_fill(int x, int y, int w, int h, int rx, int ry, u32 c, int alpha){
    if(w <= 0 || h <= 0) return;
    if(rx <= 0 || ry <= 0){
        if(alpha >= 256) pxfill_clip(x, y, w, h, c);
        else for(int yy = y; yy < y + h; yy++) for(int xx = x; xx < x + w; xx++) rr_put(xx, yy, c, alpha);
        return;
    }
    if(rx > w / 2) rx = w / 2;
    if(ry > h / 2) ry = h / 2;
    /* middle band: full width, no corners involved */
    if(alpha >= 256) pxfill_clip(x, y + ry, w, h - 2 * ry, c);
    else for(int yy = y + ry; yy < y + h - ry; yy++) for(int xx = x; xx < x + w; xx++) rr_put(xx, yy, c, alpha);
    /* top and bottom corner bands, pixel by pixel */
    for(int yy = y; yy < y + ry; yy++)
        for(int xx = x; xx < x + w; xx++)
            if(!corner_out(xx, yy, x, y, w, h, rx, ry)) rr_put(xx, yy, c, alpha);
    int yb = y + h - ry;
    for(int yy = yb; yy < y + h; yy++)
        for(int xx = x; xx < x + w; xx++)
            if(!corner_out(xx, yy, x, y, w, h, rx, ry)) rr_put(xx, yy, c, alpha);
}
/* inset box-shadow: the shadow of the box shifted by (dx, dy), seen from inside:
   pixels inside the box but outside the shifted rect fade in over blur px
   (spread px at full strength first). Clipped to the rounded corners. */
static void paint_inset_shadow(int x, int y, int w, int h, int rx, int ry, const web_cmd_t *c){
    int blur = c->sh_blur > 40 ? 40 : c->sh_blur;
    int spread = c->sh_spread > 0 ? c->sh_spread : 0;
    int thick = blur + spread;
    if(thick <= 0) return;
    int sx = x + c->sh_dx, sy = y + c->sh_dy;
    int band = thick + (c->sh_dx < 0 ? -c->sh_dx : c->sh_dx) + (c->sh_dy < 0 ? -c->sh_dy : c->sh_dy) + 2;
    for(int yy = y; yy < y + h; yy++){
        /* spans: full width in the top/bottom bands, edge columns in the middle */
        for(int span = 0; span < 2; span++){
            int sp_lo, sp_hi;
            if(yy < y + band || yy >= y + h - band){ if(span) continue; sp_lo = x; sp_hi = x + w; }
            else if(span == 0){ sp_lo = x; sp_hi = x + band; }
            else { sp_lo = x + w - band; sp_hi = x + w; }
            for(int xx = sp_lo; xx < sp_hi; xx++){
                if(rx > 0 && ry > 0 && corner_out(xx, yy, x, y, w, h, rx, ry)) continue;
                /* signed distance to the shifted shadow rect (negative inside it):
                   full alpha outside/at its edge, fading to 0 blur px inside it */
                int ddx, ddy;
                if(xx < sx) ddx = sx - xx;
                else if(xx >= sx + w) ddx = xx - (sx + w - 1);
                else { int dl = xx - sx, dr = sx + w - 1 - xx; ddx = -(dl < dr ? dl : dr); }
                if(yy < sy) ddy = sy - yy;
                else if(yy >= sy + h) ddy = yy - (sy + h - 1);
                else { int dt = yy - sy, db = sy + h - 1 - yy; ddy = -(dt < db ? dt : db); }
                int sd = ddx > ddy ? ddx : ddy;
                int a;
                if(blur <= 0){
                    if(sd <= spread) continue;
                    a = c->sh_alpha;
                } else {
                    int eff = sd - spread;
                    if(eff <= -blur) continue;
                    a = eff >= 0 ? c->sh_alpha : c->sh_alpha * (eff + blur) / blur;
                }
                if(a < 1) a = 1;
                if(a > 255) a = 255;
                rr_put(xx, yy, c->sh_color, a);
            }
        }
    }
}
/* box-shadow: a few expanding, fading rounded rects under the box (offset dx/dy, blur, spread). */
static void paint_shadow(int x, int y, int w, int h, int rx, int ry, const web_cmd_t *c){
    if(!c->sh_alpha || (!c->sh_blur && !c->sh_spread && !c->sh_dx && !c->sh_dy)) return;
    if(c->sh_inset){ paint_inset_shadow(x, y, w, h, rx, ry, c); return; }
    int blur = c->sh_blur > 80 ? 80 : c->sh_blur;
    int steps = blur >= 8 ? 8 : (blur > 0 ? 4 : 1);
    for(int s = 0; s < steps; s++){
        int ex = c->sh_spread + (blur * (steps - s)) / steps;
        if(ex < 0 && blur == 0) ex = 0;
        /* outermost step faintest, converging to the full alpha under the box */
        int a = c->sh_alpha * (s + 1) / (steps * (steps + 1) / 2);
        if(a < 1) a = 1;
        rr_fill(x + c->sh_dx - ex, y + c->sh_dy - ex, w + 2 * ex, h + 2 * ex,
                rx + ex > 0 ? rx + ex : 0, ry + ex > 0 ? ry + ex : 0, c->sh_color, a);
    }
}

void painter_target(u32 *buf, u32 w, u32 h){ vram = buf; vp_w = w; vp_h = h; }

void painter_clear(u32 c){ pxfill(0, 0, vp_w, vp_h, c); }

/* ---- anti-aliased glyph coverage (same field resample as the desktop) ---- */
static int glyph_cov(const unsigned char *g, int fx, int fy){   /* fx,fy in 1/256 px; -> 0..256 */
    int x0 = fx >> 8, y0 = fy >> 8;
    int tx = fx & 255, ty = fy & 255;
    const unsigned char *r0 = (y0   >= 0 && y0   < FONT_H) ? &g[y0]   : 0;
    const unsigned char *r1 = (y0+1 >= 0 && y0+1 < FONT_H) ? &g[y0+1] : 0;
    int b00 = (r0 && x0  >= 0 && x0  < 8 && (*r0 & (0x80 >> x0)))     ? 256 : 0;
    int b10 = (r0 && x0+1 >= 0 && x0+1 < 8 && (*r0 & (0x80 >> (x0+1)))) ? 256 : 0;
    int b01 = (r1 && x0  >= 0 && x0  < 8 && (*r1 & (0x80 >> x0)))     ? 256 : 0;
    int b11 = (r1 && x0+1 >= 0 && x0+1 < 8 && (*r1 & (0x80 >> (x0+1)))) ? 256 : 0;
    int top = b00 + (b10 - b00) * tx / 256;
    int bot = b01 + (b11 - b01) * tx / 256;
    return top + (bot - top) * ty / 256;
}
/* Each glyph is resampled once per size into a coverage mask and kept: painting text is
 * then one blend a pixel, and whole runs of clear or solid pixels go eight at a time.
 * Sizes are quarter steps s4 of the 8 x 16 font: a glyph is 2*s4 x 4*s4 pixels. */
#include "amdroid/heap.h"
#define GC_MAX_S4 24
static unsigned char *gc_mask[128][GC_MAX_S4 + 1];

static void resample(unsigned char c, int s4, unsigned char *m){
    int W = 2 * s4, H = 4 * s4;
    const unsigned char *g = font8x16[c];
    for(int oy = 0; oy < H; oy++){
        int fy = ((oy * 2 + 1) << 9) / s4 - 128;
        for(int ox = 0; ox < W; ox++){
            int cov = glyph_cov(g, ((ox * 2 + 1) << 9) / s4 - 128, fy);
            m[oy * W + ox] = (unsigned char)(cov < 0 ? 0 : cov > 255 ? 255 : cov);
        }
    }
}
static const unsigned char *glyph_mask(unsigned char c, int s4){
    if(s4 > GC_MAX_S4) return NULL;
    unsigned char *m = gc_mask[c][s4];
    if(m) return m;
    m = kmalloc((u64)8 * s4 * s4);
    if(!m) return NULL;
    resample(c, s4, m);
    gc_mask[c][s4] = m;
    return m;
}

static void draw_glyph(int x, int y, const unsigned char *m, int W, int H, u32 color){
    int x0 = x < 0 ? 0 : x, x1 = x + W > (int)vp_w ? (int)vp_w : x + W;
    int y0 = y < 0 ? 0 : y, y1 = y + H > (int)vp_h ? (int)vp_h : y + H;
    if(x1 <= x0) return;
    for(int yy = y0; yy < y1; yy++){
        const unsigned char *s = m + (yy - y) * W + (x0 - x);
        int xx = x0;
        for(; xx + 8 <= x1; xx += 8, s += 8){
            u64 v = *(const u64 *)s;
            if(v == 0) continue;
            if(v == ~0ULL){ pxfill((u32)xx, (u32)yy, 8, 1, color); continue; }
            for(int k = 0; k < 8; k++) blendpx((u32)(xx + k), (u32)yy, color, s[k] == 255 ? 256 : s[k]);
        }
        for(; xx < x1; xx++, s++) blendpx((u32)xx, (u32)yy, color, *s == 255 ? 256 : *s);
    }
}

/* A glyph sheared to the right by (H-1-row)/4 px, for italics. */
static void draw_glyph_italic(int x, int y, const unsigned char *m, int W, int H, u32 color){
    for(int ry = 0; ry < H; ry++){
        int sh = (H - 1 - ry) >> 2;
        const unsigned char *s = m + ry * W;
        for(int cx = 0; cx < W; cx++){
            unsigned char cov = s[cx];
            if(cov) blendpx((u32)(x + cx + sh), (u32)(y + ry), color, cov == 255 ? 256 : cov);
        }
    }
}

static void draw_text(int x, int y, const char *s, u32 color, u32 s4, int italic){
    if(s4 < 2) s4 = 4;
    int W = 2 * (int)s4, H = 4 * (int)s4;
    if(y + H <= 0 || y >= (int)vp_h) return;
    for(; *s; s++, x += W){
        unsigned char c = (unsigned char)*s;
        if(c > 127) c = '?';
        if(c == ' ' || x + W <= 0) continue;
        if(x >= (int)vp_w) break;
        const unsigned char *m = glyph_mask(c, (int)s4);
        if(m){
            if(italic) draw_glyph_italic(x, y, m, W, H, color);
            else       draw_glyph(x, y, m, W, H, color);
            continue;
        }
        const unsigned char *g = font8x16[c];              /* too big to keep: resample as it is drawn */
        for(int oy = 0; oy < H; oy++){
            int fy = ((oy * 2 + 1) << 9) / (int)s4 - 128;
            int sh = italic ? ((H - 1 - oy) >> 2) : 0;
            for(int ox = 0; ox < W; ox++){
                int cov = glyph_cov(g, ((ox * 2 + 1) << 9) / (int)s4 - 128, fy);
                if(cov > 0 && x + ox >= 0 && y + oy >= 0) blendpx((u32)(x + ox + sh), (u32)(y + oy), color, (u32)cov);
            }
        }
    }
}

/* The picture over the source box [sx0, sx1) x [sy0, sy1) (pixels), averaged when it covers more
 * than one: up to 4 x 4 samples, weighted by how opaque they are. Result: top byte = transparency. */
static u32 sample_box(const u32 *px, u32 iw, u32 ih, u32 sx0, u32 sx1, u32 sy0, u32 sy1){
    if(sx1 <= sx0) sx1 = sx0 + 1;
    if(sy1 <= sy0) sy1 = sy0 + 1;
    u32 nx = sx1 - sx0 > 4 ? 4 : sx1 - sx0, ny = sy1 - sy0 > 4 ? 4 : sy1 - sy0;
    u32 sa = 0, sr = 0, sg = 0, sb = 0;
    for(u32 j = 0; j < ny; j++){
        u32 y = sy0 + (sy1 - sy0) * (2 * j + 1) / (2 * ny);
        if(y >= ih) y = ih - 1;
        for(u32 i = 0; i < nx; i++){
            u32 x = sx0 + (sx1 - sx0) * (2 * i + 1) / (2 * nx);
            if(x >= iw) x = iw - 1;
            u32 p = px[(u64)y * iw + x];
            u32 a = 255 - (p >> 24);
            sa += a; sr += (p >> 16 & 255) * a; sg += (p >> 8 & 255) * a; sb += (p & 255) * a;
        }
    }
    u32 n = nx * ny;
    if(sa == 0) return 0xFF000000u;
    u32 r = sr / sa, g = sg / sa, b = sb / sa, a = sa / n;
    return ((255 - a) << 24) | (r << 16) | (g << 8) | b;
}

static void put_px(int dx, int dy, u32 p){
    u32 t = p >> 24;
    u32 *dst = (u32 *)((u8 *)vram + (u64)dy * VP_PITCH * 4);
    if(t == 0) dst[dx] = p;
    else if(t < 255) blendpx((u32)dx, (u32)dy, p & 0xFFFFFF, 256 - t);
}

/* A CSS background picture: clipped to (x, y, w, h), drawn dw x dh big with its corner at
 * (x + ox, y + oy), repeated across and/or down. */
static void blit_bgimg(const web_cmd_t *c, int y, const u32 *px, u32 iw, u32 ih){
    int dw = c->scale, dh = c->bold;
    if(dw <= 0 || dh <= 0 || c->w <= 0 || c->h <= 0 || !px) return;
    int x0 = c->x < 0 ? 0 : c->x, y0 = y < 0 ? 0 : y;
    int x1 = c->x + c->w, y1 = y + c->h;
    if(x1 > (int)vp_w) x1 = (int)vp_w;
    if(y1 > (int)vp_h) y1 = (int)vp_h;
    if(x1 <= x0 || y1 <= y0) return;
    int rep_x = c->italic & 1, rep_y = c->italic & 2;
    int small = (u32)dw >= iw && (u32)dh >= ih;                    /* not shrunk: one sample a pixel */
    for(int dy = y0; dy < y1; dy++){
        int v = dy - (y + c->oy);
        if(rep_y){ v %= dh; if(v < 0) v += dh; } else if(v < 0 || v >= dh) continue;
        u32 sy0 = (u32)((i64)v * ih / dh), sy1 = (u32)((i64)(v + 1) * ih / dh);
        for(int dx = x0; dx < x1; dx++){
            int u = dx - (c->x + c->ox);
            if(rep_x){ u %= dw; if(u < 0) u += dw; } else if(u < 0 || u >= dw) continue;
            if((c->rad || c->rady) && corner_out(dx, dy, c->x, y, c->w, c->h, c->rad, c->rady)) continue;
            u32 sx0 = (u32)((i64)u * iw / dw), sx1 = (u32)((i64)(u + 1) * iw / dw);
            u32 p = small ? px[(u64)(sy0 >= ih ? ih - 1 : sy0) * iw + (sx0 >= iw ? iw - 1 : sx0)] : sample_box(px, iw, ih, sx0, sx1, sy0, sy1);
            put_px(dx, dy, p);
        }
    }
}

static void blit_image(const web_cmd_t *c, const u32 *px, u32 iw, u32 ih){
    /* nearest neighbour, scaled to c->w x c->h (or the object-fit sub-rect inside it),
       clipped to the viewport. The top byte of a pixel is its transparency:
       0 opaque, 255 clear, in between blended over the page. */
    int dw = c->w, dh = c->h;
    if(dw <= 0 || dh <= 0 || !px) return;
    /* object-fit: the destination sub-rect (dx0, dy0, dw2, dh2) and the source rect it maps from */
    int dx0 = c->x, dy0 = c->y, dw2 = dw, dh2 = dh;
    i64 sx0 = 0, sy0 = 0, sw = iw, sh = ih;
    if(c->fit == 1){                     /* cover: crop the source to the box aspect, centred */
        if((i64)iw * dh > (i64)dw * ih){ sw = (i64)ih * dw / dh; if(sw < 1) sw = 1; sx0 = ((i64)iw - sw) / 2; }
        else { sh = (i64)iw * dh / dw; if(sh < 1) sh = 1; sy0 = ((i64)ih - sh) / 2; }
    } else if(c->fit == 2){              /* contain: fit inside, centred (the rest is left alone) */
        dw2 = dw; dh2 = (int)((i64)dw * ih / iw);
        if(dh2 > dh){ dh2 = dh; dw2 = (int)((i64)dh * iw / ih); }
        if(dw2 < 1) dw2 = 1;
        if(dh2 < 1) dh2 = 1;
        dx0 = c->x + (dw - dw2) / 2; dy0 = c->y + (dh - dh2) / 2;
    } else if(c->fit == 3){              /* none: natural size (3/2 device px per CSS px), centred, cropped */
        i64 nw = (i64)iw * 3 / 2, nh = (i64)ih * 3 / 2;
        dw2 = nw > dw ? dw : (int)nw; dh2 = nh > dh ? dh : (int)nh;
        if(dw2 < 1) dw2 = 1;
        if(dh2 < 1) dh2 = 1;
        dx0 = c->x + (dw - dw2) / 2; dy0 = c->y + (dh - dh2) / 2;
        sw = (i64)dw2 * 2 / 3; sh = (i64)dh2 * 2 / 3;
        if(sw > (i64)iw) sw = iw;
        if(sh > (i64)ih) sh = ih;
        if(sw < 1) sw = 1;
        if(sh < 1) sh = 1;
        sx0 = ((i64)iw - sw) / 2; sy0 = ((i64)ih - sh) / 2;
    }
    int x0 = dx0 < 0 ? 0 : dx0, y0 = dy0 < 0 ? 0 : dy0;
    int x1 = dx0 + dw2, y1 = dy0 + dh2;
    if(x1 > (int)vp_w) x1 = (int)vp_w;
    if(y1 > (int)vp_h) y1 = (int)vp_h;
    if(x1 <= x0 || y1 <= y0) return;
    int rad = c->rad, rady = c->rady;
    if(sw * 2 > (i64)dw2 * 3 || sh * 2 > (i64)dh2 * 3){          /* shrunk a lot: average, do not skip pixels */
        for(int dy = y0; dy < y1; dy++){
            u32 sy0p = (u32)(sy0 + (i64)(dy - dy0) * sh / dh2), sy1p = (u32)(sy0 + (i64)(dy - dy0 + 1) * sh / dh2);
            for(int dx = x0; dx < x1; dx++){
                if(rad && corner_out(dx, dy, c->x, c->y, dw, dh, rad, rady)) continue;
                u32 sx0p = (u32)(sx0 + (i64)(dx - dx0) * sw / dw2), sx1p = (u32)(sx0 + (i64)(dx - dx0 + 1) * sw / dw2);
                put_px(dx, dy, sample_box(px, iw, ih, sx0p, sx1p, sy0p, sy1p));
            }
        }
        return;
    }
    static u32 sxs[HUSSER_MAX_W];            /* the source column of each target column */
    for(int dx = x0; dx < x1; dx++){
        i64 sx = sx0 + (i64)(dx - dx0) * sw / dw2;
        sxs[dx - x0] = sx >= (i64)iw ? iw - 1 : (u32)sx;
    }
    for(int dy = y0; dy < y1; dy++){
        i64 sy = sy0 + (i64)(dy - dy0) * sh / dh2;
        if(sy >= (i64)ih) sy = ih - 1;
        if(sy < 0) sy = 0;
        const u32 *row = px + (u64)sy * iw;
        u32 *dst = (u32 *)((u8 *)vram + (u64)dy * VP_PITCH * 4);
        for(int dx = x0; dx < x1; dx++){
            if(rad && corner_out(dx, dy, c->x, c->y, dw, dh, rad, rady)) continue;
            u32 p = row[sxs[dx - x0]];
            u32 t = p >> 24;
            if(t == 0) dst[dx] = p;
            else if(t < 255) blendpx((u32)dx, (u32)dy, p & 0xFFFFFF, 256 - t);
        }
    }
}

/* Paints the engine's drawing commands, scrolled by `scroll` pixels.
 * hover_node, when non-NULL, is underlined if it is a link. */
void painter_cmds(const web_cmd_t *cmds, int n, int scroll, const void *hover_node){
    for(int i = 0; i < n; i++){
        const web_cmd_t *c = &cmds[i];
        int y = c->y - scroll;
        if(c->kind == WEB_CMD_RECT || c->kind == WEB_CMD_VIDEO){     /* a video box is black until the browser draws in it */
            int inset = c->kind == WEB_CMD_RECT && c->sh_inset;
            if(c->kind == WEB_CMD_RECT && !inset) paint_shadow(c->x, y, c->w, c->h, c->rad, c->rady, c);
            int alpha = c->alpha ? c->alpha : 255;
            if(c->kind == WEB_CMD_RECT && (c->rad || c->rady || alpha < 255)) rr_fill(c->x, y, c->w, c->h, c->rad, c->rady, c->color, alpha);
            else {
                int x0 = c->x < 0 ? 0 : c->x, y0 = y < 0 ? 0 : y;
                int x1 = c->x + c->w, y1 = y + c->h;
                if(x1 > (int)vp_w) x1 = (int)vp_w;
                if(y1 > (int)vp_h) y1 = (int)vp_h;
                if(x1 > x0 && y1 > y0) pxfill((u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0), c->color);
            }
            if(inset) paint_shadow(c->x, y, c->w, c->h, c->rad, c->rady, c);   /* over the fill, under the content */
            continue;
        }
        if(c->kind == WEB_CMD_BGIMG){
            u32 iw = 0, ih = 0;
            const u32 *px = web_image_pixels(c->img, &iw, &ih);
            if(px && y + c->h > 0 && y < (int)vp_h) blit_bgimg(c, y, px, iw, ih);
            continue;
        }
        if(c->kind == WEB_CMD_CANVAS){
            u32 iw = 0, ih = 0;
            const u32 *px = web_canvas_pixels(c->dom, &iw, &ih);
            if(px){
                web_cmd_t sc = *c;
                sc.x = c->x; sc.y = y;                       /* already scrolled */
                blit_image(&sc, px, (int)iw, (int)ih);
            }
            continue;
        }
        if(c->kind == WEB_CMD_IMAGE){
            u32 iw = 0, ih = 0;
            const u32 *px = web_image_pixels(c->img, &iw, &ih);
            if(px){
                web_cmd_t sc = *c;
                sc.x = c->x; sc.y = y;                       /* already scrolled */
                blit_image(&sc, px, iw, ih);
            }
            continue;
        }
        /* text: skip lines fully outside the viewport */
        if(y < -c->h || y > (int)vp_h) continue;
        int x = c->x < 0 ? 0 : c->x;
        draw_text(x, y, c->text, c->color, (u32)c->scale, c->italic);
        if(c->bold) draw_text(x + 1, y, c->text, c->color, (u32)c->scale, c->italic);
        if(c->link >= 0 && c->dom == hover_node && y + c->h >= 2) pxfill((u32)x, (u32)(y + c->h - 2), (u32)c->w, 2, c->color);
    }
}
