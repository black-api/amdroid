/* Glass: windows, the taskbar, menus and panels can be frosted, see-through glass. What shows
 * through is one picture - the wallpaper with the desktop icons on it, blurred - built once and
 * kept. A glass panel is that picture under it, tinted; because it never depends on what was
 * drawn there a moment ago, repainting only part of a window gives exactly the same pixels. */
#include "gui_internal.h"
#include "amdroid/smp.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"

#define DS 4                                     /* the blur works on a picture this much smaller */

static u32 *layer = NULL;                        /* screen-sized: first the desktop, then its blur */
static u32 *small_a = NULL, *small_b = NULL;
static u32 lw = 0, lh = 0, sw = 0, sh = 0;
static int failed = 0;
static u32 built_sig = 0;
static int have = 0;

static int clampi(int v, int lo, int hi){ return v < lo ? lo : v > hi ? hi : v; }

/* One box blur pass over 'count' lines of 'len' pixels; 'el' steps along a line, 'ln' to the next. */
static void box(const u32 *src, u32 *dst, int len, int count, int el, int ln, int r){
    int n = 2 * r + 1;
    for(int l = 0; l < count; l++){
        const u32 *s = src + (long)l * ln;
        u32 *d = dst + (long)l * ln;
        int sr = 0, sg = 0, sb = 0;
        for(int k = -r; k <= r; k++){
            u32 c = s[(long)clampi(k, 0, len - 1) * el];
            sr += (int)((c >> 16) & 255); sg += (int)((c >> 8) & 255); sb += (int)(c & 255);
        }
        for(int i = 0; i < len; i++){
            d[(long)i * el] = ((u32)(sr / n) << 16) | ((u32)(sg / n) << 8) | (u32)(sb / n);
            u32 a = s[(long)clampi(i + r + 1, 0, len - 1) * el], o = s[(long)clampi(i - r, 0, len - 1) * el];
            sr += (int)((a >> 16) & 255) - (int)((o >> 16) & 255);
            sg += (int)((a >> 8) & 255) - (int)((o >> 8) & 255);
            sb += (int)(a & 255) - (int)(o & 255);
        }
    }
}

/* The backdrop blur radius at 1/DS size, from the Blur knob (Settings: Appearance):
 * 0..100% -> 0..10. The old Soft/Medium/Strong steps were 2/4/7, i.e. 20/40/70%. */
static const u32 TINT_A[3] = { 96, 140, 196 };                  /* 0..256: how much tint over the blur */
static const u32 TINT_C[3] = { 0x22303C, 0x1A242D, 0x0D1217 };  /* clear glass is bluish, dark glass nearly black */


/* One core's share of a stage of build(): rows [lo, hi) of the small picture (shrink,
 * horizontal blur), columns [lo, hi) (vertical blur), or rows of the full picture (grow). */
typedef struct { int stage, rad; } gjob_t;
static void gpart(void *arg, int p, int np){
    gjob_t *j = arg;
    u32 n = j->stage == 2 ? sw : j->stage == 3 ? lh : sh;
    u32 lo = (u32)((u64)n * (u32)p / (u32)np), hi = (u32)((u64)n * (u32)(p + 1) / (u32)np);
    if(j->stage == 0){                                   /* shrink: average DS x DS blocks */
        for(u32 y = lo; y < hi; y++)
            for(u32 x = 0; x < sw; x++){
                u32 r = 0, g = 0, b = 0, c2 = 0;
                for(u32 yy = y * DS; yy < y * DS + DS && yy < lh; yy++)
                    for(u32 xx = x * DS; xx < x * DS + DS && xx < lw; xx++){
                        u32 c = layer[yy * lw + xx];
                        r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; c2++;
                    }
                small_a[y * sw + x] = ((r / c2) << 16) | ((g / c2) << 8) | (b / c2);
            }
    } else if(j->stage == 1){                            /* blur along rows */
        box(small_a + (long)lo * sw, small_b + (long)lo * sw, (int)sw, (int)(hi - lo), 1, (int)sw, j->rad);
    } else if(j->stage == 2){                            /* blur along columns */
        box(small_b + lo, small_a + lo, (int)sh, (int)(hi - lo), (int)sw, 1, j->rad);
    } else {                                             /* grow back (bilinear) */
        for(u32 y = lo; y < hi; y++){
            int fy = clampi((int)(y * 256 / DS) - 128, 0, (int)(sh - 1) * 256);
            int y0 = fy >> 8, ty = fy & 255, y1 = y0 + 1 < (int)sh ? y0 + 1 : y0;
            for(u32 x = 0; x < lw; x++){
                int fx = clampi((int)(x * 256 / DS) - 128, 0, (int)(sw - 1) * 256);
                int x0 = fx >> 8, tx = fx & 255, x1 = x0 + 1 < (int)sw ? x0 + 1 : x0;
                u32 c00 = small_a[y0 * sw + x0], c10 = small_a[y0 * sw + x1];
                u32 c01 = small_a[y1 * sw + x0], c11 = small_a[y1 * sw + x1];
                u32 out = 0;
                for(int sft = 0; sft <= 16; sft += 8){
                    int a = (int)((c00 >> sft) & 255), b = (int)((c10 >> sft) & 255);
                    int c = (int)((c01 >> sft) & 255), d = (int)((c11 >> sft) & 255);
                    int top = a * (256 - tx) + b * tx, bot = c * (256 - tx) + d * tx;
                    out |= (u32)((top * (256 - ty) + bot * ty) >> 16) << sft;
                }
                layer[y * lw + x] = out;
            }
        }
    }
}

static u32 glass_sig(void){
    u32 h = ui_wall_gen() * 131u + (u32)ui_accent_index() * 17u + (u32)ui_prefs.glass_blur_pct * 3u;
#ifdef PHONE
    return h * 1000003u + ph_home_sig();
#else
    return h * 1000003u + desk_signature();
#endif
}

/* The quarter-size pictures the blur works in. */
static int smalls(void){
    u32 w = fb_width(), h = fb_height();
    if(small_a && small_b && lw == w && lh == h) return 1;
    int save = heap_owner; heap_owner = 0;
    sw = (w + DS - 1) / DS; sh = (h + DS - 1) / DS;
    small_a = kmalloc(sw * sh * 4);
    small_b = kmalloc(sw * sh * 4);
    heap_owner = save;
    lw = w; lh = h;
    return small_a && small_b;
}

/* Blurs 'layer' in place: shrink, blur and grow back. Every stage is split by rows (or columns)
 * across the CPU cores, each stage finishing before the next starts. */
static void blur_layer(int rad){
    gjob_t j = { 0, rad };
    j.stage = 0; smp_parallel(gpart, &j);
    for(int pass = 0; pass < 3; pass++){                 /* three passes each way: close to a gaussian */
        j.stage = 1; smp_parallel(gpart, &j);
        j.stage = 2; smp_parallel(gpart, &j);
    }
    j.stage = 3; smp_parallel(gpart, &j);
}

/* The same blur for somebody else's screen-sized picture. */
int glass_blur_picture(u32 *pic, int rad){
    if(!smalls()) return 0;
    u32 *keep = layer;
    layer = pic;
    blur_layer(rad);
    layer = keep;
    return 1;
}

static int build(void){
    u32 w = fb_width(), h = fb_height();
    if(!smalls()){ failed = 1; return 0; }
    if(!layer){
        int save = heap_owner; heap_owner = 0;          /* not charged to whichever app is drawing */
        layer = kmalloc(w * h * 4);
        heap_owner = save;
        if(!layer){ failed = 1; return 0; }
    }
    /* what is really behind the glass, with no windows on it */
    fb_target(layer, lw, lh);
    wall_draw();
#ifdef PHONE
    ph_draw_home(-1);               /* on a phone that is the home screen, not desktop icons */
#else
    desk_draw_plain();
#endif
    fb_target_screen();
    blur_layer(clampi(ui_prefs.glass_blur_pct, 0, 100) / 10);
    built_sig = glass_sig();
    have = 1;
    return 1;
}

const u32 *glass_backdrop(void){
    static int building = 0;
    /* What goes into the picture has glass panels of its own (the phone's widgets): while it is
     * being made they are told there is no glass, or it would start making itself again. */
    if(!ui_prefs.glass || failed || building) return NULL;
    if(!have || built_sig != glass_sig()){
        building = 1;
        int ok = build();
        building = 0;
        if(!ok) return NULL;
    }
    return layer;
}

/* The tint over the blur: a dark glass with a breath of the accent colour. Liquid
 * Clear is far more transparent (its legibility comes from the dimming layer);
 * Reduce Transparency makes any glass near-opaque. */
void glass_params(u32 *tint, u32 *ta){
    /* the tint colour: the Tint step's colour with the accent mixed in by the
     * Tint colour knob (0..256 of the way; it used to be a fixed 14) */
    *tint = ui_lerp(TINT_C[clampi(ui_prefs.glass_tint, 0, 2)], ui_accent(),
                    clampi(ui_prefs.glass_tintmix, 0, 100) * 256 / 100);
    *ta = TINT_A[clampi(ui_prefs.glass_tint, 0, 2)];
    if(ui_prefs.glass_reduce){ *ta = 238; return; }   /* accessibility overrides the Opacity knob */
    if(ui_prefs.glass_mode == 3) *ta = *ta * 2 / 5;
    *ta = *ta * (u32)clampi(ui_prefs.glass_opacity, 0, 100) / 100;
}

/* What is behind the glass changed (the wallpaper, an icon moved): everything drawn with it
 * is drawn again. */
void glass_tick(void){
    static u32 seen_sig = 0;
    static int seen_on = 0;
    if(!ui_prefs.glass){ seen_on = 0; return; }
    u32 s = glass_sig();
    if(seen_on && s != seen_sig) gui_damage_all();
    seen_sig = s; seen_on = 1;
    /* Build it here, between repaints, rather than letting the first glass panel of a
     * repaint build it halfway through one: building draws a whole screen of its own. */
    glass_backdrop();
}
