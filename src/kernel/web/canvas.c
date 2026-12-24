/* canvas.c — <canvas> backing stores and the 2d context (phase 5).
 *
 * A canvas element owns a plain pixel buffer (0xTTRRGGBB: top byte is
 * transparency, 0 = opaque — the same format the image decoders emit).
 * Layout sizes it like an <img> (attributes/CSS over the intrinsic size)
 * and emits WEB_CMD_CANVAS; the painter blits the buffer. The JS binding
 * (jsdom_qjs.c) drives the ops here.
 *
 * Subset: fill/stroke rects, paths (move/line/rect/arc/ellipse/close),
 * fill/stroke, linear gradients (evaluated in bitmap space), globalAlpha,
 * translate/scale/rotate transforms, save/restore, text with the 8x16
 * font, drawImage from another canvas. No shadows, compositing modes,
 * patterns, or rotated text. */
#include "amdroid/web.h"
#include "amdroid/heap.h"
#include "amdroid/kmath.h"
#include "amdroid/font.h"
#include "web_internal.h"
#include "string.h"

#define CV_MAX_PIXELS (16u * 1024u * 1024u)
#define CV_REG_MAX 256

struct cvgrad {
    double x0, y0, x1, y1;
    int n;
    float pos[8];
    u32 col[8];
    int radial;                 /* 0 linear (x0,y0)->(x1,y1); 1 radial centre (x0,y0) r0..r1 */
    double rad0, rad1;
};

typedef struct cvpat {
    int w, h;
    int rep_x, rep_y;
    u32 *px;                    /* owned copy, 0xTTRRGGBB */
} cvpat_t;

typedef struct {
    u32 fill, stroke;
    cvgrad_t *grad;             /* owned copy list member, or NULL */
    cvpat_t *pat;               /* owned copy list member, or NULL */
    float line_w, alpha;
    double m[6];                /* a b c d e f */
    float dash[16];
    int ndash;
    float dash_off;
    u32 shadow_rgb;
    int shadow_a;               /* 0 = no shadow */
    float sh_dx, sh_dy, sh_blur;
    int sh_pass;                /* drawing the shadow pass right now */
} cvstate_t;

typedef struct cvctx {
    wnode_t *node;
    cvstate_t st;
    cvstate_t stack[16];
    int sp;
    cvgrad_t *grads;            /* gradient copies: head word chained before each */
    void *pats;                 /* pattern copies: same head-word chain */
    double curx, cury, subx, suby;  /* current + subpath-start points (user space) */
    int has_cur;
    double *pts;                /* path points, transformed at construction */
    int npts, cappts;
    u8 *brk;                    /* per-point: 1 = subpath start, 2 = close after */
} cvctx_t;

/* registry of live canvases (bitmap + ctx pairs) for page-unload cleanup */
static struct { wnode_t *n; } cv_reg[CV_REG_MAX];
static int cv_nreg = 0;

static void cv_track(wnode_t *n){
    for(int i = 0; i < cv_nreg; i++) if(cv_reg[i].n == n) return;
    if(cv_nreg < CV_REG_MAX) cv_reg[cv_nreg++].n = n;
}

static int clampi(int v, int lo, int hi){ return v < lo ? lo : v > hi ? hi : v; }

static int cv_atoi(const char *s){
    int neg = 0, v = 0;
    while(*s == ' ' || *s == '\t') s++;
    if(*s == '-'){ neg = 1; s++; }
    while(*s >= '0' && *s <= '9'){ v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

void cv_dims(wnode_t *n, int *w, int *h){
    if(n->canvas_px && n->canvas_w > 0){ *w = n->canvas_w; *h = n->canvas_h; return; }
    const char *a = wnode_attr_get(n, "width");
    const char *b = wnode_attr_get(n, "height");
    *w = a ? cv_atoi(a) : 0;
    *h = b ? cv_atoi(b) : 0;
    if(*w <= 0) *w = 300;
    if(*h <= 0) *h = 150;
}

int cv_resize(wnode_t *n, int w, int h){
    if(w < 1) w = 1;
    if(h < 1) h = 1;
    if(w > 8192) w = 8192;
    if(h > 8192) h = 8192;
    if((u32)w * (u32)h > CV_MAX_PIXELS){ return -1; }
    u32 *px = kmalloc((size_t)w * (size_t)h * 4);
    if(!px) return -1;
    for(u32 i = 0, tot = (u32)w * (u32)h; i < tot; i++) px[i] = 0xFF000000u;
    if(n->canvas_px) kfree(n->canvas_px);
    n->canvas_px = px;
    n->canvas_w = w;
    n->canvas_h = h;
    cv_track(n);
    dom_mark_dirty();
    return 0;
}

const u32 *web_canvas_pixels(const void *node, u32 *w, u32 *h){
    const wnode_t *n = (const wnode_t *)node;
    if(!n || !n->canvas_px){ if(w) *w = 0; if(h) *h = 0; return NULL; }
    if(w) *w = (u32)n->canvas_w;
    if(h) *h = (u32)n->canvas_h;
    return n->canvas_px;
}

static void cv_ctx_reset(cvctx_t *c){
    c->st.fill = 0x000000;
    c->st.stroke = 0x000000;
    c->st.grad = NULL;
    c->st.pat = NULL;
    c->st.line_w = 1.0f;
    c->st.alpha = 1.0f;
    c->st.ndash = 0;
    c->st.dash_off = 0;
    c->st.shadow_rgb = 0;
    c->st.shadow_a = 0;
    c->st.sh_dx = c->st.sh_dy = c->st.sh_blur = 0;
    c->st.sh_pass = 0;
    c->has_cur = 0;
    c->st.m[0] = 1; c->st.m[1] = 0; c->st.m[2] = 0;
    c->st.m[3] = 1; c->st.m[4] = 0; c->st.m[5] = 0;
    c->sp = 0;
}

void *cv_ctx(wnode_t *n){
    if(n->canvas_ctx) return n->canvas_ctx;
    int w, h;
    cv_dims(n, &w, &h);
    if(!n->canvas_px && cv_resize(n, w, h) != 0) return NULL;
    cvctx_t *c = kcalloc(1, sizeof *c);
    if(!c) return NULL;
    c->node = n;
    cv_ctx_reset(c);
    n->canvas_ctx = c;
    cv_track(n);
    return c;
}

static void cv_ctx_free(cvctx_t *c){
    if(!c) return;
    if(c->pts) kfree(c->pts);
    if(c->brk) kfree(c->brk);
    for(cvgrad_t *g = c->grads; g;){
        /* copies are chained through a header word we store before each */
        cvgrad_t *next = *(cvgrad_t **)((u8 *)g - sizeof(cvgrad_t *));
        kfree((u8 *)g - sizeof(cvgrad_t *));
        g = next;
    }
    for(cvpat_t *p = (cvpat_t *)c->pats; p;){
        cvpat_t *next = *(cvpat_t **)((u8 *)p - sizeof(cvpat_t *));
        if(p->px) kfree(p->px);
        kfree((u8 *)p - sizeof(cvpat_t *));
        p = next;
    }
    kfree(c);
}

void cv_release_all(void){
    for(int i = 0; i < cv_nreg; i++){
        wnode_t *n = cv_reg[i].n;
        if(n->canvas_px){ kfree(n->canvas_px); n->canvas_px = NULL; }
        n->canvas_w = n->canvas_h = 0;
        if(n->canvas_ctx){ cv_ctx_free((cvctx_t *)n->canvas_ctx); n->canvas_ctx = NULL; }
    }
    cv_nreg = 0;
}

/* ---- pixel plumbing (stored: 0xTTRRGGBB, T=255 clear) ---- */
static u32 px_blend(u32 dst, u32 src_rgb, int sa){
    if(sa <= 0) return dst;
    if(sa >= 255) return src_rgb & 0xFFFFFFu;
    int da = 255 - (int)(dst >> 24);
    int ra = sa + da * (255 - sa) / 255;
    if(ra <= 0) return 0xFF000000u;
    int dr = (dst >> 16) & 255, dg = (dst >> 8) & 255, db = dst & 255;
    int sr = (src_rgb >> 16) & 255, sg = (src_rgb >> 8) & 255, sb = src_rgb & 255;
    int keep = da * (255 - sa) / 255;
    int r = (sr * sa + dr * keep) / ra;
    int g = (sg * sa + dg * keep) / ra;
    int b = (sb * sa + db * keep) / ra;
    return (u32)((255 - ra) << 24) | (u32)(r << 16) | (u32)(g << 8) | (u32)b;
}

void cv_put_pixel_raw(wnode_t *n, int x, int y, u32 px){
    if(!n->canvas_px || x < 0 || y < 0 || x >= n->canvas_w || y >= n->canvas_h) return;
    n->canvas_px[(u32)y * (u32)n->canvas_w + (u32)x] = px;
}

int cv_get_pixel_raw(wnode_t *n, int x, int y, u32 *px){
    if(!n->canvas_px || x < 0 || y < 0 || x >= n->canvas_w || y >= n->canvas_h) return 0;
    *px = n->canvas_px[(u32)y * (u32)n->canvas_w + (u32)x];
    return 1;
}

/* colour (with alpha) a bitmap-space point would be painted in */
static void color_at(cvctx_t *c, double x, double y, u32 rgb_src, int *sa, u32 *rgb){
    int a = (int)(c->st.alpha * 255.0f + 0.5f);
    if(a < 0) a = 0;
    if(a > 255) a = 255;
    *sa = a;
    *rgb = rgb_src;
    if(c->st.sh_pass){
        *rgb = c->st.shadow_rgb;
        *sa = a * c->st.shadow_a / 255;
        return;
    }
    if(c->st.pat && !c->st.grad){
        cvpat_t *p = c->st.pat;
        int ix = (int)kfloor(x), iy = (int)kfloor(y);
        if(p->rep_x){ ix %= p->w; if(ix < 0) ix += p->w; }
        if(p->rep_y){ iy %= p->h; if(iy < 0) iy += p->h; }
        if(ix < 0 || iy < 0 || ix >= p->w || iy >= p->h){ *sa = 0; return; }
        u32 tp = p->px[(u32)iy * (u32)p->w + (u32)ix];
        *rgb = tp & 0xFFFFFFu;
        *sa = (255 - (int)(tp >> 24)) * a / 255;
        return;
    }
    cvgrad_t *g = c->st.grad;
    if(g && g->n > 0){
        double dx = g->x1 - g->x0, dy = g->y1 - g->y0;
        double len2 = dx * dx + dy * dy;
        double t;
        if(g->radial){
            double ddx = x - g->x0, ddy = y - g->y0;
            double dist = ksqrt(ddx * ddx + ddy * ddy);
            double span = g->rad1 - g->rad0;
            t = span > 0 ? (dist - g->rad0) / span : (dist >= g->rad1 ? 1 : 0);
        } else {
            t = len2 > 0 ? ((x - g->x0) * dx + (y - g->y0) * dy) / len2 : 0;
        }
        if(t <= g->pos[0]) t = g->pos[0];
        if(t >= g->pos[g->n - 1]) t = g->pos[g->n - 1];
        int i = 0;
        while(i + 1 < g->n && t > g->pos[i + 1]) i++;
        if(i + 1 >= g->n){ *rgb = g->col[g->n - 1]; return; }
        double span = g->pos[i + 1] - g->pos[i];
        double f = span > 0 ? (t - g->pos[i]) / span : 0;
        u32 c0 = g->col[i], c1 = g->col[i + 1];
        int r = (int)(((c0 >> 16) & 255) + ((int)((c1 >> 16) & 255) - (int)((c0 >> 16) & 255)) * f + 0.5);
        int gg = (int)(((c0 >> 8) & 255) + ((int)((c1 >> 8) & 255) - (int)((c0 >> 8) & 255)) * f + 0.5);
        int b = (int)((c0 & 255) + ((int)(c1 & 255) - (int)(c0 & 255)) * f + 0.5);
        *rgb = (u32)(clampi(r, 0, 255) << 16 | clampi(gg, 0, 255) << 8 | clampi(b, 0, 255));
    }
}

/* gradients (owned copies chained in front of each allocation) */
cvgrad_t *cv_grad_new(float x0, float y0, float x1, float y1){
    cvgrad_t *g = kcalloc(1, sizeof *g);
    if(!g) return NULL;
    g->x0 = x0; g->y0 = y0; g->x1 = x1; g->y1 = y1;
    return g;
}

void cv_grad_stop(cvgrad_t *g, float pos, u32 rgb){
    if(!g || g->n >= 8) return;
    if(pos < 0) pos = 0;
    if(pos > 1) pos = 1;
    int i = g->n;
    while(i > 0 && g->pos[i - 1] > pos){
        g->pos[i] = g->pos[i - 1];
        g->col[i] = g->col[i - 1];
        i--;
    }
    g->pos[i] = pos;
    g->col[i] = rgb & 0xFFFFFFu;
    g->n++;
}

void cv_grad_free(cvgrad_t *g){
    if(g) kfree(g);
}

cvgrad_t *cv_grad_radial(float x, float y, float r0, float r1){
    cvgrad_t *g = cv_grad_new(x, y, x, y);
    if(g){ g->radial = 1; g->rad0 = r0; g->rad1 = r1; }
    return g;
}

cvpat_t *cv_pattern_new(const u32 *px, int w, int h, int rep_x, int rep_y){
    if(!px || w <= 0 || h <= 0) return NULL;
    cvpat_t *p = kcalloc(1, sizeof *p);
    if(!p) return NULL;
    p->px = kmalloc((size_t)w * (size_t)h * 4);
    if(!p->px){ kfree(p); return NULL; }
    memcpy(p->px, px, (size_t)w * (size_t)h * 4);
    p->w = w; p->h = h;
    p->rep_x = rep_x; p->rep_y = rep_y;
    return p;
}

void cv_pattern_free(cvpat_t *p){
    if(!p) return;
    if(p->px) kfree(p->px);
    kfree(p);
}

static cvpat_t *pat_copy(cvctx_t *c, cvpat_t *p){
    cvpat_t **head = kmalloc(sizeof *head + sizeof *p);
    if(!head) return NULL;
    cvpat_t *cp = (cvpat_t *)((u8 *)head + sizeof *head);
    *cp = *p;
    cp->px = NULL;
    if(p->px){
        cp->px = kmalloc((size_t)p->w * (size_t)p->h * 4);
        if(cp->px) memcpy(cp->px, p->px, (size_t)p->w * (size_t)p->h * 4);
    }
    *head = (cvpat_t *)c->pats;
    c->pats = cp;
    return cp;
}

static cvgrad_t *grad_copy(cvctx_t *c, cvgrad_t *g){
    cvgrad_t **head = kmalloc(sizeof *head + sizeof *g);
    if(!head) return NULL;
    cvgrad_t *cp = (cvgrad_t *)((u8 *)head + sizeof *head);
    *cp = *g;
    *head = c->grads;
    c->grads = cp;
    return cp;
}

/* ---- state ---- */
#define CTX(c) ((cvctx_t *)(c))

void cv_set_fill(void *ctx, u32 rgb){
    CTX(ctx)->st.fill = rgb & 0xFFFFFFu;
    CTX(ctx)->st.grad = NULL;
    CTX(ctx)->st.pat = NULL;
}
void cv_set_fill_grad(void *ctx, cvgrad_t *g){
    cvctx_t *c = CTX(ctx);
    c->st.pat = NULL;
    c->st.grad = g ? grad_copy(c, g) : NULL;
}
void cv_set_fill_pattern(void *ctx, cvpat_t *p){
    cvctx_t *c = CTX(ctx);
    c->st.grad = NULL;
    c->st.pat = p ? pat_copy(c, p) : NULL;
}
void cv_set_dash(void *ctx, const float *dash, int n, float offset){
    cvctx_t *c = CTX(ctx);
    if(n < 0) n = 0;
    if(n > 16) n = 16;
    c->st.ndash = n;
    for(int i = 0; i < n; i++) c->st.dash[i] = dash[i] < 0 ? 0 : dash[i];
    c->st.dash_off = offset < 0 ? 0 : offset;
}
float cv_dash_offset(void *ctx){ return CTX(ctx)->st.dash_off; }
void cv_set_dash_offset(void *ctx, float offset){ CTX(ctx)->st.dash_off = offset < 0 ? 0 : offset; }
int cv_dash_count(void *ctx){ return CTX(ctx)->st.ndash; }
float cv_dash_at(void *ctx, int i){
    cvctx_t *c = CTX(ctx);
    return i >= 0 && i < c->st.ndash ? c->st.dash[i] : 0;
}

/* "rgb(r,g,b)" / "rgba(r,g,b,a)" / "hsl(...)": rgb out, alpha 0..255 (1 if none).
 * Returns 1 when the string was a functional colour, else 0. */
int cv_parse_rgba(const char *s, u32 *rgb, int *alpha){
    *alpha = 255;
    if(!s) return 0;
    int is_rgb = 0, is_hsl = 0;
    for(const char *q = s; *q; q++){
        if((q[0] == 'r' || q[0] == 'R') && (q[1] == 'g') && (q[2] == 'b')) is_rgb = 1;
        if((q[0] == 'h' || q[0] == 'H') && (q[1] == 's') && (q[2] == 'l')) is_hsl = 1;
    }
    if(!is_rgb && !is_hsl) return 0;
    const char *p = s;
    while(*p && *p != '(') p++;
    if(!*p) return 0;
    p++;
    double comp[4] = { 0, 0, 0, 1 };
    int pct[4] = { 0, 0, 0, 0 };
    int nc = 0;
    while(nc < 4 && *p){
        while(*p == ' ' || *p == ',') p++;
        if(*p == ')' || !*p) break;
        double v = 0;
        int seen = 0, neg = 0;
        if(*p == '-'){ neg = 1; p++; }
        while(*p >= '0' && *p <= '9'){ v = v * 10 + (*p - '0'); seen = 1; p++; }
        if(*p == '.'){
            double div = 10;
            p++;
            while(*p >= '0' && *p <= '9'){ v += (*p - '0') / div; div *= 10; seen = 1; p++; }
        }
        if(!seen) break;
        comp[nc] = neg ? -v : v;
        if(*p == '%'){ pct[nc] = 1; p++; }
        nc++;
    }
    if(nc < 3) return 0;
    if(nc == 4){
        double a = pct[3] ? comp[3] / 100.0 : comp[3];
        *alpha = (int)(a * 255 + 0.5);
        if(*alpha < 0) *alpha = 0;
        if(*alpha > 255) *alpha = 255;
    }
    if(is_rgb){
        int ch[3];
        for(int i = 0; i < 3; i++){
            double v = pct[i] ? comp[i] * 255.0 / 100.0 : comp[i];
            ch[i] = (int)(v + 0.5);
            if(ch[i] < 0) ch[i] = 0;
            if(ch[i] > 255) ch[i] = 255;
        }
        *rgb = ((u32)ch[0] << 16) | ((u32)ch[1] << 8) | (u32)ch[2];
    } else {
        char low[64]; int i = 0;
        for(const char *q = s; *q && i < 63; q++) low[i++] = (char)(*q >= 'A' && *q <= 'Z' ? *q + 32 : *q);
        low[i] = 0;
        if(css_parse_color(low, (u32)strlen(low), rgb) != 1) return 0;
    }
    return 1;
}
void cv_set_shadow(void *ctx, u32 rgb, int alpha255, float dx, float dy, float blur){
    cvctx_t *c = CTX(ctx);
    c->st.shadow_rgb = rgb & 0xFFFFFFu;
    c->st.shadow_a = alpha255 < 0 ? 0 : alpha255 > 255 ? 255 : alpha255;
    c->st.sh_dx = dx;
    c->st.sh_dy = dy;
    c->st.sh_blur = blur < 0 ? 0 : blur;
}
u32 cv_shadow_color(void *ctx){ return CTX(ctx)->st.shadow_rgb; }
int cv_shadow_alpha(void *ctx){ return CTX(ctx)->st.shadow_a; }
float cv_shadow_dx(void *ctx){ return CTX(ctx)->st.sh_dx; }
float cv_shadow_dy(void *ctx){ return CTX(ctx)->st.sh_dy; }
float cv_shadow_blur(void *ctx){ return CTX(ctx)->st.sh_blur; }
void cv_set_stroke(void *ctx, u32 rgb){ CTX(ctx)->st.stroke = rgb & 0xFFFFFFu; }
void cv_set_line_width(void *ctx, float w){ CTX(ctx)->st.line_w = w < 0 ? 0 : w; }
void cv_set_alpha(void *ctx, float a){ CTX(ctx)->st.alpha = a < 0 ? 0 : a > 1 ? 1 : a; }
u32 cv_fill_color(void *ctx){ return CTX(ctx)->st.fill; }
u32 cv_stroke_color(void *ctx){ return CTX(ctx)->st.stroke; }
float cv_line_width(void *ctx){ return CTX(ctx)->st.line_w; }
float cv_alpha(void *ctx){ return CTX(ctx)->st.alpha; }

void cv_save(void *ctx){
    cvctx_t *c = CTX(ctx);
    if(c->sp < 16) c->stack[c->sp++] = c->st;
}
void cv_restore(void *ctx){
    cvctx_t *c = CTX(ctx);
    if(c->sp > 0) c->st = c->stack[--c->sp];
}

static void xform(const cvctx_t *c, double x, double y, double *ox, double *oy){
    *ox = c->st.m[0] * x + c->st.m[2] * y + c->st.m[4];
    *oy = c->st.m[1] * x + c->st.m[3] * y + c->st.m[5];
}

static void mult(cvctx_t *c, double a, double b, double cc, double d, double e, double f){
    double *m = c->st.m;
    double na = m[0] * a + m[2] * b;
    double nb = m[1] * a + m[3] * b;
    double nc = m[0] * cc + m[2] * d;
    double nd = m[1] * cc + m[3] * d;
    double ne = m[0] * e + m[2] * f + m[4];
    double nf = m[1] * e + m[3] * f + m[5];
    m[0] = na; m[1] = nb; m[2] = nc; m[3] = nd; m[4] = ne; m[5] = nf;
}

void cv_transform(void *ctx, float a, float b, float c_, float d, float e, float f){
    mult(CTX(ctx), a, b, c_, d, e, f);
}
void cv_translate(void *ctx, float x, float y){ mult(CTX(ctx), 1, 0, 0, 1, x, y); }
void cv_scale_op(void *ctx, float x, float y){ mult(CTX(ctx), x, 0, 0, y, 0, 0); }
void cv_rotate(void *ctx, float rad){
    double s = ksin(rad), co = kcos(rad);
    mult(CTX(ctx), co, s, -s, co, 0, 0);
}
void cv_reset_transform(void *ctx){
    cvctx_t *c = CTX(ctx);
    c->st.m[0] = 1; c->st.m[1] = 0; c->st.m[2] = 0;
    c->st.m[3] = 1; c->st.m[4] = 0; c->st.m[5] = 0;
}

/* ---- polygon fill / stroke ---- */
static int poly_contains(const double *xs, const double *ys, int n, double px, double py){
    int inside = 0;
    for(int i = 0, j = n - 1; i < n; j = i++){
        double xi = xs[i], yi = ys[i], xj = xs[j], yj = ys[j];
        if(((yi > py) != (yj > py)) &&
           (px < (xj - xi) * (py - yi) / (yj - yi) + xi))
            inside = !inside;
    }
    return inside;
}

/* Shadow pass bookkeeping: an op that draws a shadow first runs itself again
 * with sh_pass set (shadow colour, offset transform, blur spread over a ring
 * of alpha-reduced copies). Shared state is saved and restored around it. */
typedef struct { cvstate_t st; int has_cur; double curx, cury, subx, suby; } shsave_t;

static int shadow_begin(cvctx_t *c, shsave_t *sv, int pass, int passes){
    if(c->st.shadow_a <= 0 || c->st.sh_pass) return 0;
    sv->st = c->st;
    sv->has_cur = c->has_cur; sv->curx = c->curx; sv->cury = c->cury;
    sv->subx = c->subx; sv->suby = c->suby;
    c->st.sh_pass = 1;
    c->st.shadow_a = c->st.shadow_a * 2 / passes;   /* spread the alpha over the copies */
    /* offsets: the centre, then a ring of radius blur */
    static const int ox[9] = { 0, 1, -1, 0, 0, 1, 1, -1, -1 };
    static const int oy[9] = { 0, 0, 0, 1, -1, 1, -1, 1, -1 };
    double r = c->st.sh_blur;
    mult(c, 1, 0, 0, 1,
         c->st.sh_dx + ox[pass] * r, c->st.sh_dy + oy[pass] * r);
    return 1;
}
static void shadow_end(cvctx_t *c, shsave_t *sv){
    c->st = sv->st;
    c->has_cur = sv->has_cur; c->curx = sv->curx; c->cury = sv->cury;
    c->subx = sv->subx; c->suby = sv->suby;
}

static void fill_poly(cvctx_t *c, const double *xs, const double *ys, int n, int use_stroke_rgb){
    wnode_t *nd = c->node;
    if(!nd->canvas_px || n < 3) return;
    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for(int i = 1; i < n; i++){
        if(xs[i] < minx) minx = xs[i];
        if(xs[i] > maxx) maxx = xs[i];
        if(ys[i] < miny) miny = ys[i];
        if(ys[i] > maxy) maxy = ys[i];
    }
    int x0 = clampi((int)kfloor(minx), 0, nd->canvas_w - 1);
    int x1 = clampi((int)kfloor(maxx), 0, nd->canvas_w - 1);
    int y0 = clampi((int)kfloor(miny), 0, nd->canvas_h - 1);
    int y1 = clampi((int)kfloor(maxy), 0, nd->canvas_h - 1);
    for(int y = y0; y <= y1; y++)
        for(int x = x0; x <= x1; x++){
            if(!poly_contains(xs, ys, n, x + 0.5, y + 0.5)) continue;
            int sa; u32 rgb;
            color_at(c, x + 0.5, y + 0.5, use_stroke_rgb ? c->st.stroke : c->st.fill, &sa, &rgb);
            u32 *dst = &nd->canvas_px[(u32)y * (u32)nd->canvas_w + (u32)x];
            *dst = px_blend(*dst, rgb, sa);
        }
    dom_mark_dirty();
}

static void stamp(cvctx_t *c, double x, double y, double r, u32 rgb_src){
    wnode_t *nd = c->node;
    if(r < 0.5) r = 0.5;
    int x0 = (int)kfloor(x - r), x1 = (int)kfloor(x + r);
    int y0 = (int)kfloor(y - r), y1 = (int)kfloor(y + r);
    for(int j = y0; j <= y1; j++)
        for(int i = x0; i <= x1; i++){
            if(i < 0 || j < 0 || i >= nd->canvas_w || j >= nd->canvas_h) continue;
            double dx = (i + 0.5) - x, dy = (j + 0.5) - y;
            if(dx * dx + dy * dy > r * r) continue;
            int sa; u32 rgb;
            color_at(c, i + 0.5, j + 0.5, rgb_src, &sa, &rgb);
            u32 *dst = &nd->canvas_px[(u32)j * (u32)nd->canvas_w + (u32)i];
            *dst = px_blend(*dst, rgb, sa);
        }
}

typedef struct { int idx; double rem; } dashst_t;

static void dash_init(cvctx_t *c, dashst_t *ds){
    ds->idx = 0;
    ds->rem = c->st.ndash > 0 ? c->st.dash[0] : 0;
    double off = c->st.dash_off;
    int guard = 0;
    while(off > 0 && c->st.ndash > 0 && guard++ < 10000){
        if(off < ds->rem){ ds->rem -= off; off = 0; }
        else {
            off -= ds->rem;
            ds->idx = (ds->idx + 1) % c->st.ndash;
            ds->rem = c->st.dash[ds->idx];
        }
    }
}

static void stroke_run(cvctx_t *c, double x0, double y0, double x1, double y1, double from, double to){
    double dx = x1 - x0, dy = y1 - y0;
    double len = ksqrt(dx * dx + dy * dy);
    if(len <= 0) return;
    double r = (c->st.line_w > 0 ? c->st.line_w : 1) / 2.0;
    int steps = (int)((to - from) / 0.5) + 1;
    if(steps > 200000) steps = 200000;
    for(int i = 0; i <= steps; i++){
        double d = from + (to - from) * (steps ? (double)i / steps : 0);
        double x = x0 + dx * d / len, y = y0 + dy * d / len;
        int ix = (int)kfloor(x), iy = (int)kfloor(y);
        if(ix < -64 || iy < -64 || ix > c->node->canvas_w + 64 || iy > c->node->canvas_h + 64) continue;
        stamp(c, ix, iy, r, c->st.stroke);
    }
}

static void stroke_segment(cvctx_t *c, double x0, double y0, double x1, double y1, dashst_t *ds){
    if(!ds || c->st.ndash == 0){
        double len = ksqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
        stroke_run(c, x0, y0, x1, y1, 0, len);
        dom_mark_dirty();
        return;
    }
    double len = ksqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0));
    double done = 0;
    int guard = 0;
    while(done < len && guard++ < 100000){
        if(ds->rem <= 0){
            ds->idx = (ds->idx + 1) % c->st.ndash;
            ds->rem = c->st.dash[ds->idx];
            continue;
        }
        double seg_end = done + ds->rem;
        if(seg_end > len) seg_end = len;
        if((ds->idx & 1) == 0) stroke_run(c, x0, y0, x1, y1, done, seg_end);
        ds->rem -= seg_end - done;
        done = seg_end;
        if(ds->rem <= 0){
            ds->idx = (ds->idx + 1) % c->st.ndash;
            ds->rem = c->st.dash[ds->idx];
        }
    }
    dom_mark_dirty();
}

/* ---- rects ---- */
static void corners(cvctx_t *c, float x, float y, float w, float h, double *xs, double *ys){
    xform(c, x, y, &xs[0], &ys[0]);
    xform(c, x + w, y, &xs[1], &ys[1]);
    xform(c, x + w, y + h, &xs[2], &ys[2]);
    xform(c, x, y + h, &xs[3], &ys[3]);
}

void cv_fill_rect(void *ctx, float x, float y, float w, float h){
    cvctx_t *c = CTX(ctx);
    if(!c->st.sh_pass){
        int npass = c->st.sh_blur > 0 ? 5 : 1;
        for(int pass = 0; pass < npass; pass++){
            shsave_t sv;
            if(!shadow_begin(c, &sv, pass, npass)) break;
            cv_fill_rect(ctx, x, y, w, h);          /* redraw as the shadow copy */
            shadow_end(c, &sv);
        }
    }
    double xs[4], ys[4];
    corners(c, x, y, w, h, xs, ys);
    fill_poly(c, xs, ys, 4, 0);
}

void cv_clear_rect(void *ctx, float x, float y, float w, float h){
    cvctx_t *c = CTX(ctx);
    wnode_t *nd = c->node;
    if(!nd->canvas_px) return;
    double *m = c->st.m;
    double det = m[0] * m[3] - m[1] * m[2];
    if(det == 0) return;
    double xs[4], ys[4];
    corners(c, x, y, w, h, xs, ys);
    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for(int i = 1; i < 4; i++){
        if(xs[i] < minx) minx = xs[i];
        if(xs[i] > maxx) maxx = xs[i];
        if(ys[i] < miny) miny = ys[i];
        if(ys[i] > maxy) maxy = ys[i];
    }
    int x0 = clampi((int)kfloor(minx), 0, nd->canvas_w - 1);
    int x1 = clampi((int)kfloor(maxx), 0, nd->canvas_w - 1);
    int y0 = clampi((int)kfloor(miny), 0, nd->canvas_h - 1);
    int y1 = clampi((int)kfloor(maxy), 0, nd->canvas_h - 1);
    for(int j = y0; j <= y1; j++)
        for(int i = x0; i <= x1; i++){
            double px = i + 0.5 - m[4], py = j + 0.5 - m[5];
            double ux = (m[3] * px - m[2] * py) / det;
            double uy = (-m[1] * px + m[0] * py) / det;
            if(ux >= x && ux < x + w && uy >= y && uy < y + h)
                nd->canvas_px[(u32)j * (u32)nd->canvas_w + (u32)i] = 0xFF000000u;
        }
    dom_mark_dirty();
}

void cv_stroke_rect(void *ctx, float x, float y, float w, float h){
    cvctx_t *c = CTX(ctx);
    double xs[4], ys[4];
    corners(c, x, y, w, h, xs, ys);
    dashst_t ds;
    dash_init(c, &ds);
    for(int i = 0; i < 4; i++){
        int j = (i + 1) & 3;
        stroke_segment(c, xs[i], ys[i], xs[j], ys[j], &ds);
    }
}

/* ---- paths ---- */
static int path_reserve(cvctx_t *c, int extra){
    if(c->npts + extra <= c->cappts) return 1;
    int nc = c->cappts ? c->cappts * 2 : 64;
    while(nc < c->npts + extra) nc *= 2;
    double *np = kmalloc((size_t)nc * 2 * sizeof(double));
    u8 *nb = kmalloc((size_t)nc);
    if(!np || !nb){ if(np) kfree(np); if(nb) kfree(nb); return 0; }
    if(c->pts){
        memcpy(np, c->pts, (size_t)c->npts * 2 * sizeof(double));
        memcpy(nb, c->brk, (size_t)c->npts);
        kfree(c->pts);
        kfree(c->brk);
    }
    c->pts = np;
    c->brk = nb;
    c->cappts = nc;
    return 1;
}

static void path_pt(cvctx_t *c, float x, float y, int flags){
    if(!path_reserve(c, 1)) return;
    double tx, ty;
    xform(c, x, y, &tx, &ty);
    c->pts[c->npts * 2] = tx;
    c->pts[c->npts * 2 + 1] = ty;
    c->brk[c->npts] = (u8)flags;
    c->npts++;
    c->curx = x; c->cury = y; c->has_cur = 1;
    if(flags & 1){ c->subx = x; c->suby = y; }
}

void cv_begin_path(void *ctx){ CTX(ctx)->npts = 0; CTX(ctx)->has_cur = 0; }
void cv_move_to(void *ctx, float x, float y){ path_pt(CTX(ctx), x, y, 1); }
void cv_line_to(void *ctx, float x, float y){ path_pt(CTX(ctx), x, y, 0); }
void cv_close_path(void *ctx){
    cvctx_t *c = CTX(ctx);
    if(c->npts > 0){
        c->brk[c->npts - 1] |= 2;
        c->curx = c->subx; c->cury = c->suby;
    }
}

void cv_quad_to(void *ctx, float cx_, float cy_, float x, float y){
    cvctx_t *c = CTX(ctx);
    if(!c->has_cur){ path_pt(c, cx_, cy_, 1); return; }
    double x0 = c->curx, y0 = c->cury;
    double dx = x - x0, dy = y - y0;
    double dcx = cx_ - x0, dcy = cy_ - y0;
    double est = ksqrt(dx * dx + dy * dy) + ksqrt(dcx * dcx + dcy * dcy);
    int seg = (int)(est / 3) + 4;
    if(seg > 64) seg = 64;
    for(int i = 1; i <= seg; i++){
        double t = (double)i / seg, u = 1 - t;
        double px = u * u * x0 + 2 * u * t * cx_ + t * t * x;
        double py = u * u * y0 + 2 * u * t * cy_ + t * t * y;
        path_pt(c, (float)px, (float)py, 0);
    }
}

void cv_bezier_to(void *ctx, float c1x, float c1y, float c2x, float c2y, float x, float y){
    cvctx_t *c = CTX(ctx);
    if(!c->has_cur){ path_pt(c, c1x, c1y, 1); }
    double x0 = c->curx, y0 = c->cury;
    double est = ksqrt((x - x0) * (x - x0) + (y - y0) * (y - y0)) +
                 ksqrt((c1x - x0) * (c1x - x0) + (c1y - y0) * (c1y - y0));
    int seg = (int)(est / 3) + 4;
    if(seg > 96) seg = 96;
    for(int i = 1; i <= seg; i++){
        double t = (double)i / seg, u = 1 - t;
        double px = u*u*u*x0 + 3*u*u*t*c1x + 3*u*t*t*c2x + t*t*t*x;
        double py = u*u*u*y0 + 3*u*u*t*c1y + 3*u*t*t*c2y + t*t*t*y;
        path_pt(c, (float)px, (float)py, 0);
    }
}

void cv_rect_path(void *ctx, float x, float y, float w, float h){
    cvctx_t *c = CTX(ctx);
    path_pt(c, x, y, 1);
    path_pt(c, x + w, y, 0);
    path_pt(c, x + w, y + h, 0);
    path_pt(c, x, y + h, 2);
}

static void arc_append(cvctx_t *c, double x, double y, double rx, double ry, double rot,
                       double a0, double a1, int ccw){
    double sweep = a1 - a0;
    const double PI = 3.141592653589793;
    const double TAU = 2 * PI;
    if(!ccw){
        while(sweep < 0) sweep += TAU;
        if(sweep == 0 && a1 != a0) sweep = TAU;
        if(sweep > TAU) sweep = TAU;
    } else {
        while(sweep > 0) sweep -= TAU;
        if(sweep == 0 && a1 != a0) sweep = -TAU;
        if(sweep < -TAU) sweep = -TAU;
    }
    int seg = (int)(ksqrt((double)((rx > ry ? rx : ry) * (rx > ry ? rx : ry)) *
                          (sweep > 0 ? sweep : -sweep)) * 2) + 4;
    if(seg < 8) seg = 8;
    if(seg > 720) seg = 720;
    double cr = kcos(rot), sr = ksin(rot);
    for(int i = 0; i <= seg; i++){
        double t = a0 + sweep * i / seg;
        double ex = rx * kcos(t), ey = ry * ksin(t);
        double px = x + ex * cr - ey * sr;
        double py = y + ex * sr + ey * cr;
        double tx, ty;
        xform(c, (float)px, (float)py, &tx, &ty);
        if(!path_reserve(c, 1)) return;
        c->pts[c->npts * 2] = tx;
        c->pts[c->npts * 2 + 1] = ty;
        /* arc() lines to the arc start within the current subpath (spec):
           only a fresh subpath when there is no current point */
        c->brk[c->npts] = (i == 0 && !c->has_cur) ? 1 : 0;
        c->npts++;
        if(i == 0 && !c->has_cur){ c->subx = px; c->suby = py; }
    }
    {
        double te = a0 + sweep;
        double ex = rx * kcos(te), ey = ry * ksin(te);
        c->curx = x + ex * cr - ey * sr;
        c->cury = y + ex * sr + ey * cr;
        c->has_cur = 1;
    }
}

void cv_round_rect(void *ctx, float x, float y, float w, float h, float r){
    cvctx_t *c = CTX(ctx);
    const double HPI = 1.5707963267948966;
    float maxr = (w < h ? w : h) / 2;
    if(r < 0) r = 0;
    if(r > maxr) r = maxr;
    path_pt(c, x + r, y, 1);
    path_pt(c, x + w - r, y, 0);
    arc_append(c, x + w - r, y + r, r, r, 0, -HPI, 0, 0);
    path_pt(c, x + w, y + h - r, 0);
    arc_append(c, x + w - r, y + h - r, r, r, 0, 0, HPI, 0);
    path_pt(c, x + r, y + h, 0);
    arc_append(c, x + r, y + h - r, r, r, 0, HPI, 2 * HPI, 0);
    path_pt(c, x, y + r, 0);
    arc_append(c, x + r, y + r, r, r, 0, 2 * HPI, 3 * HPI, 0);
    cv_close_path(ctx);
}

void cv_arc(void *ctx, double x, double y, double r, double a0, double a1, int ccw){
    if(r < 0) return;
    arc_append(CTX(ctx), x, y, r, r, 0, a0, a1, ccw);
}
void cv_ellipse(void *ctx, double x, double y, double rx, double ry, double rot,
                double a0, double a1, int ccw){
    arc_append(CTX(ctx), x, y, rx, ry, rot, a0, a1, ccw);
}

/* fills the subpaths of the path (ranges between break-flagged points) */
static void fill_path(cvctx_t *c){
    int s = 0;
    for(int i = 1; i <= c->npts; i++){
        if(i == c->npts || (c->brk[i] & 1)){
            if(i - s >= 3){
                double *xs = kmalloc((size_t)(i - s) * sizeof(double));
                double *ys = kmalloc((size_t)(i - s) * sizeof(double));
                if(xs && ys){
                    for(int k = s; k < i; k++){
                        xs[k - s] = c->pts[k * 2];
                        ys[k - s] = c->pts[k * 2 + 1];
                    }
                    fill_poly(c, xs, ys, i - s, 0);
                }
                if(xs) kfree(xs);
                if(ys) kfree(ys);
            }
            s = i;
        }
    }
}

void cv_fill(void *ctx){
    cvctx_t *c = CTX(ctx);
    if(!c->st.sh_pass){
        int npass = c->st.sh_blur > 0 ? 5 : 1;
        for(int pass = 0; pass < npass; pass++){
            shsave_t sv;
            if(!shadow_begin(c, &sv, pass, npass)) break;
            fill_path(c);                  /* the shadow copy */
            shadow_end(c, &sv);
        }
    }
    fill_path(c);                          /* the real fill (also when no shadow) */
}

void cv_stroke(void *ctx){
    cvctx_t *c = CTX(ctx);
    if(!c->st.sh_pass){
        int npass = c->st.sh_blur > 0 ? 5 : 1;
        for(int pass = 0; pass < npass; pass++){
            shsave_t sv;
            if(!shadow_begin(c, &sv, pass, npass)) break;
            cv_stroke(ctx);
            shadow_end(c, &sv);
        }
    }
    dashst_t ds;
    dash_init(c, &ds);
    int s = 0;
    for(int i = 1; i <= c->npts; i++){
        int last = i == c->npts || (c->brk[i] & 1);
        if(i > s && (i < c->npts)){
            stroke_segment(c, c->pts[(i - 1) * 2], c->pts[(i - 1) * 2 + 1],
                           c->pts[i * 2], c->pts[i * 2 + 1], &ds);
        }
        if(last){
            if((c->brk[i - 1] & 2) && i - s >= 2){
                stroke_segment(c, c->pts[(i - 1) * 2], c->pts[(i - 1) * 2 + 1],
                               c->pts[s * 2], c->pts[s * 2 + 1], &ds);
            }
            s = i;
            dash_init(c, &ds);          /* each subpath restarts the pattern */
        }
    }
}

/* ---- text (8x16 font, nearest-scale) ---- */
int cv_text_width(const char *text, float px_size){
    double scale = px_size > 0 ? px_size / 16.0 : 1.0;
    int n = 0;
    for(const char *p = text; *p; p++) n++;
    return (int)(n * 8 * scale + 0.5);
}

void cv_fill_text(void *ctx, const char *text, float x, float y, float px_size, int align){
    cvctx_t *c = CTX(ctx);
    if(!c->st.sh_pass){
        int npass = c->st.sh_blur > 0 ? 5 : 1;
        for(int pass = 0; pass < npass; pass++){
            shsave_t sv;
            if(!shadow_begin(c, &sv, pass, npass)) break;
            cv_fill_text(ctx, text, x, y, px_size, align);
            shadow_end(c, &sv);
        }
    }
    wnode_t *nd = c->node;
    if(!nd->canvas_px) return;
    double scale = px_size > 0 ? px_size / 16.0 : 1.0;
    if(scale < 0.25) scale = 0.25;
    double tw = cv_text_width(text, px_size);
    double ox;
    double bx, by;
    xform(c, x, y, &bx, &by);
    if(align == 1) ox = bx - tw / 2;
    else if(align == 2 || align == 3) ox = bx - tw;
    else ox = bx;
    double top = by - 12 * scale;    /* baseline -> ascent-ish */
    int sa;
    u32 rgb0;
    color_at(c, bx, by, c->st.fill, &sa, &rgb0);
    if(sa <= 0) return;
    for(const char *p = text; *p; p++){
        unsigned char ch = (unsigned char)*p;
        const unsigned char *g = font8x16[ch];
        for(int gy = 0; gy < 16; gy++){
            unsigned char row = g[gy];
            if(!row) continue;
            for(int gx = 0; gx < 8; gx++){
                if(!(row & (0x80u >> gx))) continue;
                int dw = (int)(scale + 0.5);
                if(dw < 1) dw = 1;
                int dx0 = (int)(ox + gx * scale + 0.5);
                int dy0 = (int)(top + gy * scale + 0.5);
                for(int j = 0; j < dw; j++)
                    for(int i = 0; i < dw; i++){
                        int X = dx0 + i, Y = dy0 + j;
                        if(X < 0 || Y < 0 || X >= nd->canvas_w || Y >= nd->canvas_h) continue;
                        u32 *dst = &nd->canvas_px[(u32)Y * (u32)nd->canvas_w + (u32)X];
                        *dst = px_blend(*dst, rgb0, sa);
                    }
            }
        }
        ox += 8 * scale;
    }
    dom_mark_dirty();
}

wnode_t *cv_ctx_node(void *ctx){ return CTX(ctx)->node; }

/* ---- drawImage (any pixel source -> canvas) ---- */
static void draw_pixels(cvctx_t *c, const u32 *spx, int swid, int shgt,
                        float sx, float sy, float sw, float sh,
                        float dx, float dy, float dw, float dh){
    wnode_t *nd = c->node;
    if(!nd->canvas_px || !spx || dw == 0 || dh == 0) return;
    double *m = c->st.m;
    double det = m[0] * m[3] - m[1] * m[2];
    if(det == 0) return;
    double xs[4], ys[4];
    corners(c, dx, dy, dw, dh, xs, ys);
    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for(int i = 1; i < 4; i++){
        if(xs[i] < minx) minx = xs[i];
        if(xs[i] > maxx) maxx = xs[i];
        if(ys[i] < miny) miny = ys[i];
        if(ys[i] > maxy) maxy = ys[i];
    }
    int x0 = clampi((int)kfloor(minx), 0, nd->canvas_w - 1);
    int x1 = clampi((int)kfloor(maxx), 0, nd->canvas_w - 1);
    int y0 = clampi((int)kfloor(miny), 0, nd->canvas_h - 1);
    int y1 = clampi((int)kfloor(maxy), 0, nd->canvas_h - 1);
    int alpha = (int)(c->st.alpha * 255.0f + 0.5f);
    if(alpha < 0) alpha = 0;
    if(alpha > 255) alpha = 255;
    for(int j = y0; j <= y1; j++)
        for(int i = x0; i <= x1; i++){
            double px = i + 0.5 - m[4], py = j + 0.5 - m[5];
            double ux = (m[3] * px - m[2] * py) / det;
            double uy = (-m[1] * px + m[0] * py) / det;
            if(ux < dx || ux >= dx + dw || uy < dy || uy >= dy + dh) continue;
            int sxi = (int)(sx + (ux - dx) / dw * sw);
            int syi = (int)(sy + (uy - dy) / dh * sh);
            if(sxi < 0 || syi < 0 || sxi >= swid || syi >= shgt) continue;
            u32 sp = spx[(u32)syi * (u32)swid + (u32)sxi];
            int sa = (255 - (int)(sp >> 24)) * alpha / 255;
            u32 *dst = &nd->canvas_px[(u32)j * (u32)nd->canvas_w + (u32)i];
            *dst = px_blend(*dst, sp & 0xFFFFFFu, sa);
        }
    dom_mark_dirty();
}

void cv_draw_canvas(void *ctx, wnode_t *src, float sx, float sy, float sw, float sh,
                    float dx, float dy, float dw, float dh){
    if(!src->canvas_px) return;
    draw_pixels(CTX(ctx), src->canvas_px, src->canvas_w, src->canvas_h,
                sx, sy, sw, sh, dx, dy, dw, dh);
}

void cv_draw_pixels(void *ctx, const u32 *px, int pw, int ph,
                    float sx, float sy, float sw, float sh,
                    float dx, float dy, float dw, float dh){
    draw_pixels(CTX(ctx), px, pw, ph, sx, sy, sw, sh, dx, dy, dw, dh);
}

/* ---- toDataURL: 32-bit BMP, base64 ---- */
static const char b64tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *cv_to_bmp_data_url(wnode_t *n, u32 *out_len){
    if(!n->canvas_px) return NULL;
    int w = n->canvas_w, h = n->canvas_h;
    u32 rowbytes = (u32)w * 4;
    u32 imgbytes = rowbytes * (u32)h;
    u32 filesize = 54 + imgbytes;
    u8 *bmp = kmalloc(filesize);
    if(!bmp) return NULL;
    memset(bmp, 0, 54);
    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = (u8)filesize; bmp[3] = (u8)(filesize >> 8);
    bmp[4] = (u8)(filesize >> 16); bmp[5] = (u8)(filesize >> 24);
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = (u8)w; bmp[19] = (u8)(w >> 8); bmp[20] = (u8)(w >> 16); bmp[21] = (u8)(w >> 24);
    bmp[22] = (u8)h; bmp[23] = (u8)(h >> 8); bmp[24] = (u8)(h >> 16); bmp[25] = (u8)(h >> 24);
    bmp[26] = 1;
    bmp[28] = 32;
    bmp[34] = (u8)imgbytes; bmp[35] = (u8)(imgbytes >> 8);
    bmp[36] = (u8)(imgbytes >> 16); bmp[37] = (u8)(imgbytes >> 24);
    for(int y = 0; y < h; y++){           /* BMP is bottom-up */
        const u32 *srow = n->canvas_px + (size_t)(h - 1 - y) * (size_t)w;
        u8 *drow = bmp + 54 + (size_t)y * rowbytes;
        for(int x = 0; x < w; x++){
            u32 p = srow[x];
            int a = 255 - (int)(p >> 24);
            drow[x * 4 + 0] = (u8)(p & 255);
            drow[x * 4 + 1] = (u8)((p >> 8) & 255);
            drow[x * 4 + 2] = (u8)((p >> 16) & 255);
            drow[x * 4 + 3] = (u8)a;
        }
    }
    const char *pre = "data:image/bmp;base64,";
    u32 prelen = (u32)strlen(pre);
    u32 b64len = ((filesize + 2) / 3) * 4;
    char *out = kmalloc((size_t)prelen + b64len + 1);
    if(!out){ kfree(bmp); return NULL; }
    memcpy(out, pre, prelen);
    char *o = out + prelen;
    for(u32 i = 0; i < filesize; i += 3){
        u32 v = bmp[i] << 16;
        int rem = (int)(filesize - i);
        if(rem > 1) v |= bmp[i + 1] << 8;
        if(rem > 2) v |= bmp[i + 2];
        *o++ = b64tab[(v >> 18) & 63];
        *o++ = b64tab[(v >> 12) & 63];
        *o++ = rem > 1 ? b64tab[(v >> 6) & 63] : '=';
        *o++ = rem > 2 ? b64tab[v & 63] : '=';
    }
    *o = 0;
    kfree(bmp);
    if(out_len) *out_len = prelen + b64len;
    return out;
}
