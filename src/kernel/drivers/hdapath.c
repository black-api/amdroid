/* hdapath.c — the microphone's way through an HD Audio codec (see hdapath.h).
 *
 * A codec is a graph of widgets. An input converter (the "ADC") lists the widgets it can listen to; on a
 * real laptop that is almost never the microphone pin itself but a mixer or a selector, which lists the
 * pins. So this walks from every converter down through mixers and selectors, and scores each microphone
 * or line-in pin it reaches. Nothing here touches hardware. */
#include "amdroid/hdapath.h"
#include <string.h>

#define NOANS HDA_NO_ANSWER

static u32 param(hda_verb_fn v, void *c, int nid, u32 p){ return v(c, nid, 0xF00, p); }

int hda_wtype(hda_verb_fn v, void *c, int nid){
    u32 w = param(v, c, nid, 0x09);
    return w == NOANS ? -1 : (int)((w >> 20) & 0xF);
}

int hda_conn_list(hda_verb_fn v, void *c, int nid, int *out, int max){
    u32 cl = param(v, c, nid, 0x0E);
    if(cl == NOANS) return 0;
    int len = (int)(cl & 0x7F), lng = (int)((cl >> 7) & 1);
    int per = lng ? 2 : 4, bits = lng ? 16 : 8;
    u32 mask = (1u << bits) - 1, top = 1u << (bits - 1);
    int n = 0, prev = -1;
    for(int i = 0; i < len; i += per){
        u32 r = v(c, nid, 0xF02, (u32)i);
        if(r == NOANS) break;
        for(int k = 0; k < per && i + k < len; k++){
            u32 e = (r >> (k * bits)) & mask;
            int id = (int)(e & (top - 1));
            if((e & top) && prev >= 0){                         /* a range: every widget from the previous one to this */
                for(int x = prev + 1; x <= id && n < max; x++) out[n++] = x;
            } else if(n < max) out[n++] = id;
            prev = id;
        }
    }
    return n;
}

int hda_amp_gain_for_db(u32 caps, int db){
    int offset = (int)(caps & 0x7F), steps = (int)((caps >> 8) & 0x7F), size = (int)((caps >> 16) & 0x7F) + 1;
    int q = db * 4;                                             /* a step is size quarter-decibels; round to the nearest */
    int g = offset + (q >= 0 ? (q + size / 2) / size : -((-q + size / 2) / size));
    if(g > steps) g = steps;
    if(g < 0) g = 0;
    return g;
}

void hda_mono_to_stereo(const int16_t *in, int16_t *out, u32 frames){
    for(u32 i = 0; i < frames; i++){ out[i * 2] = in[i]; out[i * 2 + 1] = in[i]; }
}

/* ---- scoring an output pin ---- */
/* The output converter this pin lists (0 output converters are DACs). -1: none. */
static int pin_dac(hda_verb_fn v, void *c, int pin){
    int conn[HDA_MAXCONN];
    int n = hda_conn_list(v, c, pin, conn, HDA_MAXCONN);
    for(int i = 0; i < n; i++) if(hda_wtype(v, c, conn[i]) == 0) return conn[i];
    return -1;
}

int hda_find_output(hda_verb_fn v, void *ctx, int first, int count, hda_out_pin_t *best, hda_out_pin_t *all, int max_all){
    if(best){ memset(best, 0, sizeof *best); best->nid = -1; best->dac = -1; }
    int found = 0;
    for(int nid = first; nid < first + count; nid++){
        if(hda_wtype(v, ctx, nid) != 4) continue;                       /* pin complex */
        u32 cfg = v(ctx, nid, 0xF1C, 0);
        if(cfg == NOANS) continue;
        int conn = (int)((cfg >> 30) & 3), dev = (int)((cfg >> 20) & 0xF);
        if(conn == 1) continue;                                        /* nothing is wired to it */
        if(dev != 0 && dev != 1 && dev != 2) continue;                 /* line out, speaker, headphones */
        u32 pc = param(v, ctx, nid, 0x0C);
        if(pc == NOANS || !((pc >> 4) & 1)) continue;                  /* cannot be an output */
        int dac = pin_dac(v, ctx, nid);
        if(dac < 0) continue;                                          /* no converter behind it */
        hda_out_pin_t p;
        memset(&p, 0, sizeof p);
        p.nid = nid; p.defcfg = cfg; p.dev = dev; p.dac = dac;
        p.fixed = conn == 2 || conn == 3;
        p.plugged = -1;
        int s = dev == 1 ? 100 : dev == 2 ? 60 : 20;
        if(p.fixed) s += 50;
        else if((pc >> 2) & 1){                                        /* a jack that can say whether something is in it */
            if((pc >> 1) & 1) v(ctx, nid, 0x709, 0);                   /* some pins must be asked to look first */
            u32 sense = v(ctx, nid, 0xF09, 0);
            p.plugged = sense != NOANS && (sense >> 31) ? 1 : 0;
            s += p.plugged ? 100 : -60;                                /* plugged headphones beat the speaker */
        }
        p.score = s;
        if(all && found < max_all) all[found] = p;
        if(best && (best->nid < 0 || s > best->score)) *best = p;
        found++;
    }
    return found;
}

/* ---- scoring a pin ---- */
typedef struct {
    hda_verb_fn v; void *c;
    hda_in_path_t *best, *all; int max_all, found;
    hda_hop_t hop[HDA_MAXHOP];
} walk_t;

/* 0: this pin cannot carry a microphone. 1: it can; p gets the facts and its score (which may be negative: an empty jack is a last resort). */
static int pin_score(walk_t *w, int nid, hda_in_path_t *p){
    u32 cfg = w->v(w->c, nid, 0xF1C, 0);
    if(cfg == NOANS) return 0;
    int conn = (int)((cfg >> 30) & 3), dev = (int)((cfg >> 20) & 0xF);
    if(conn == 1) return 0;                                     /* nothing is wired to it */
    if(dev != 0xA && dev != 0x8) return 0;                      /* not a microphone or a line input */
    u32 pc = param(w->v, w->c, nid, 0x0C);
    if(pc == NOANS || !((pc >> 5) & 1)) return 0;               /* cannot be an input */
    u32 wc = param(w->v, w->c, nid, 0x09);
    p->defcfg = cfg; p->dev = dev; p->pin = nid;
    p->fixed = conn == 2 || conn == 3;
    p->digital = wc != NOANS && ((wc >> 9) & 1);
    p->plugged = -1;
    int s = dev == 0xA ? 100 : 40;
    if(p->fixed) s += 50;
    else if((pc >> 2) & 1){                                     /* a jack that can say whether something is in it */
        if((pc >> 1) & 1) w->v(w->c, nid, 0x709, 0);            /* some pins must be asked to look first */
        u32 sense = w->v(w->c, nid, 0xF09, 0);
        p->plugged = sense != NOANS && (sense >> 31) ? 1 : 0;
        s += p->plugged ? 60 : -60;
    }
    if(p->digital) s -= 5;
    p->score = s;
    return 1;
}

static void consider(walk_t *w, int nhops){
    hda_in_path_t p;
    int i;
    for(i = 0; i < (int)sizeof p; i++) ((char *)&p)[i] = 0;
    if(!pin_score(w, w->hop[nhops - 1].nid, &p)) return;
    p.hops = nhops;
    for(i = 0; i < nhops; i++) p.hop[i] = w->hop[i];
    p.score -= 2 * nhops;                                       /* the shorter way wins a tie */
    if(w->found == 0 || p.score > w->best->score) *w->best = p;
    if(w->found < w->max_all) w->all[w->found] = p;
    w->found++;
}

static void walk(walk_t *w, int nid, int depth){
    int conn[HDA_MAXCONN];
    int n = hda_conn_list(w->v, w->c, nid, conn, HDA_MAXCONN);
    for(int i = 0; i < n; i++){
        int child = conn[i], seen = 0;
        if(depth + 1 >= HDA_MAXHOP) return;
        for(int k = 0; k <= depth; k++) if(w->hop[k].nid == child) seen = 1;
        if(seen) continue;                                      /* a loop in the graph */
        int t = hda_wtype(w->v, w->c, child);
        if(t != 4 && t != 2 && t != 3) continue;
        w->hop[depth].sel = i;
        w->hop[depth + 1].nid = child; w->hop[depth + 1].type = t; w->hop[depth + 1].sel = -1;
        if(t == 4) consider(w, depth + 2);
        else walk(w, child, depth + 1);
    }
}

/* can this converter record 48 kHz, 16 bit? Converters that do not say are taken to follow the function group. */
static int adc_ok(walk_t *w, int nid){
    u32 wc = param(w->v, w->c, nid, 0x09);
    if(wc == NOANS) return 0;
    if(!((wc >> 4) & 1)) return 1;
    u32 pcm = param(w->v, w->c, nid, 0x0A);
    if(pcm == NOANS || pcm == 0) return 1;
    return ((pcm >> 6) & 1) && ((pcm >> 17) & 1);
}

int hda_find_input(hda_verb_fn v, void *c, int first, int count, hda_in_path_t *best, hda_in_path_t *all, int max_all){
    walk_t w;
    w.v = v; w.c = c; w.best = best; w.all = all; w.max_all = max_all; w.found = 0;
    for(int n = first; n < first + count; n++){
        if(hda_wtype(v, c, n) != 1) continue;
        if(!adc_ok(&w, n)) continue;
        w.hop[0].nid = n; w.hop[0].type = 1; w.hop[0].sel = -1;
        walk(&w, n, 0);
    }
    return w.found;
}
