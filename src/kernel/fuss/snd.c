/* snd.c - sound for Fuss programs: a few synthesised effects and a small mixer.
 *
 *   snd_init()                    1 when there is a sound card and the speaker is ours, else 0
 *   snd_make(kind)                make an effect (0 gunshot, 1 far gunshot, 2 footstep, 3 magazine out, 4 magazine in,
 *                                 5 bolt, 6 hurt, 7 pickup, 8 hit tick, 9 body falls, 10 empty click, 11 beep) -> id
 *   snd_play(id, volume, pan, rate)   volume 0..1, pan -1 (left) .. 1 (right), rate 1 = as made (0.5..2)
 *   snd_pump()                    (automatic) keep the speaker fed; called from fb_present, sleep_ms and the scheduler
 *
 * The sound card plays a ring in a loop, so the ring must never run dry: the mixer always keeps about
 * 80 ms written ahead (silence when nothing plays). Sounds are made when asked for (no files), 48 kHz.
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/hda.h"
#include "amdroid/mp3.h"
#include "amdroid/fat32.h"
#include "amdroid/kmath.h"
#include "amdroid/ui.h"      /* ui_prefs + ui_prefs_live for mp3_volume */
#include <string.h>

#define RATE 48000
#define MAXSND 24
#define MAXVOICE 14
#define AHEAD_FRAMES 9600            /* 200 ms written ahead, so a busy GUI frame cannot starve the ring (an underrun replays stale samples: the flutter) */
#define PI 3.14159265358979

typedef struct { int n; short *s; } Snd;
static Snd S[MAXSND];
static int nsnd;
typedef struct { int snd; double pos, rate; int vl, vr; } Voice;
static Voice V[MAXVOICE];
static int active;
static void *owner;
static int owned;
static u32 rng = 777;

static double nz(void){ rng = rng * 1664525u + 1013904223u; return (double)(int)(rng >> 8 & 0xFFFF) / 32768.0 - 1.0; }
static double sgn_sin(double ph){ return ksin(ph * 2.0 * PI); }
/* a soft knee, not a hard clip (the old one multiplied by 0.0 and slammed flat at +-1: harsh buzz on every loud effect) */
static double clip(double x){
    double a = x < 0 ? -x : x;
    if(a <= 0.7) return x;
    double y = 0.7 + 0.3 * (1.0 - 1.0 / (1.0 + (a - 0.7)));
    return x < 0 ? -y : y;
}

/* ---------- the effects ---------- */
static int synth(int kind){
    double ms[12] = { 330, 420, 130, 110, 90, 150, 240, 300, 70, 360, 60, 330 };
    int n = (int)(ms[kind] * RATE / 1000.0);
    short *buf = kcalloc((size_t)n, sizeof(short));
    if(!buf) return -1;
    double lp1 = 0, lp2 = 0, lp3 = 0, ph = 0;
    for(int i = 0; i < n; i++){
        double t = (double)i / RATE, v = 0, w = nz();
        lp1 += 0.45 * (w - lp1);                    /* bright noise */
        lp2 += 0.08 * (w - lp2);                    /* body */
        lp3 += 0.015 * (w - lp3);                   /* rumble */
        switch(kind){
        case 0: case 1: {                           /* a shot: crack, body, thump, a tail */
            double far = kind == 1 ? 1.0 : 0.0;
            double crack = far ? 0.2 : 1.0;
            v = w * kexp(-t / 0.006) * 0.9 * crack + lp1 * kexp(-t / 0.02) * 0.7 * crack
              + lp2 * kexp(-t / 0.07) * (far ? 1.6 : 1.2)
              + sgn_sin(ph) * kexp(-t / 0.09) * 0.9
              + lp3 * kexp(-t / (far ? 0.25 : 0.17)) * (far ? 3.2 : 2.4);
            ph += (50.0 + 110.0 * kexp(-t / 0.025)) / RATE;
            break; }
        case 2:                                     /* a footstep on dirt: a thud and some crunch */
            v = sgn_sin(ph) * kexp(-t / 0.022) * 0.9 + lp2 * kexp(-t / 0.03) * 1.1 + lp1 * kexp(-t / 0.012) * 0.25 * ((i / 60) % 3 == 0 ? 1.0 : 0.4);
            ph += (95.0 - 40.0 * t * 8) / RATE;
            break;
        case 3:                                     /* magazine out: a click and a slide */
            v = sgn_sin(ph) * kexp(-t / 0.012) * 0.6 + w * kexp(-t / 0.004) * 0.7 + lp2 * kexp(-t / 0.03) * 0.4;
            ph += 1500.0 / RATE;
            break;
        case 4:                                     /* magazine in: a lower clack */
            v = sgn_sin(ph) * kexp(-t / 0.015) * 0.7 + w * kexp(-t / 0.005) * 0.8 + lp2 * kexp(-t / 0.04) * 0.7;
            ph += 420.0 / RATE;
            break;
        case 5: {                                   /* bolt: two metal clicks */
            double t2 = t - 0.075;
            v = sgn_sin(ph) * kexp(-t / 0.01) * 0.5 + w * kexp(-t / 0.003) * 0.7;
            if(t2 > 0) v += w * kexp(-t2 / 0.004) * 0.8 + sgn_sin(ph * 0.6) * kexp(-t2 / 0.02) * 0.6;
            ph += 2100.0 / RATE;
            break; }
        case 6:                                     /* hurt: a dull hit and a grunt */
            v = lp2 * kexp(-t / 0.06) * 1.6 + sgn_sin(ph) * kexp(-t / 0.11) * 0.9;
            ph += (190.0 - 120.0 * t / 0.24) / RATE;
            break;
        case 7: {                                   /* pickup: two rising pings */
            double t2 = t - 0.09;
            v = sgn_sin(ph) * kexp(-t / 0.07) * 0.6;
            if(t2 > 0) v += sgn_sin(ph * 1.5) * kexp(-t2 / 0.09) * 0.6;
            ph += 880.0 / RATE;
            break; }
        case 8:                                     /* hit tick */
            v = sgn_sin(ph) * kexp(-t / 0.012) * 0.8 + w * kexp(-t / 0.003) * 0.3;
            ph += 2300.0 / RATE;
            break;
        case 9:                                     /* a body falls */
            v = sgn_sin(ph) * kexp(-t / 0.08) * 1.0 + lp2 * kexp(-t / 0.1) * 1.5 + lp3 * kexp(-t / 0.15) * 2.0;
            ph += (75.0 - 30.0 * t / 0.36) / RATE;
            break;
        case 10:                                    /* an empty click */
            v = w * kexp(-t / 0.002) * 0.9 + sgn_sin(ph) * kexp(-t / 0.008) * 0.4;
            ph += 1300.0 / RATE;
            break;
        default: {                                  /* a beep: two tones */
            double f = t < 0.15 ? 700.0 : 1050.0;
            double tt = t < 0.15 ? t : t - 0.15;
            v = (sgn_sin(ph) > 0 ? 0.35 : -0.35) * (tt < 0.14 ? 1.0 : 0.0) * kexp(-tt / 0.09);
            ph += f / RATE;
            break; }
        }
        if(i < 24) v *= (double)i / 24.0;           /* no click at the start */
        if(i > n - 200) v *= (double)(n - i) / 200.0;
        buf[i] = (short)(clip(v * 0.8) * 30000.0);
    }
    S[nsnd].n = n; S[nsnd].s = buf;
    return nsnd++;
}

static u8 *mp3data; static u32 mp3len;      /* a Fuss program's MP3, owned by the task that played it */
static void release_all(void){
    if(mp3data){ mp3_stop(); kfree(mp3data); mp3data = NULL; mp3len = 0; }
    if(active){ hda_stream_stop(); active = 0; }
    for(int i = 0; i < nsnd; i++) if(S[i].s) kfree(S[i].s);
    nsnd = 0;
    memset(V, 0, sizeof V);
}
void snd_release(void *o){
    if(owned && owner == o){ release_all(); owned = 0; }
}

/* ---------- the mixer ---------- */
void snd_pump(void){
    if(!active) return;
    u32 pending = hda_stream_pending();            /* frames (hda_stream_pending divides by 4) */
    if(pending >= AHEAD_FRAMES) return;
    u32 frames = AHEAD_FRAMES - pending;
    if(frames > 8192) frames = 8192;
    static short out[8192 * 2];
    for(u32 f = 0; f < frames; f++){
        int l = 0, r = 0;
        for(int k = 0; k < MAXVOICE; k++){
            Voice *v = &V[k];
            if(!v->rate) continue;
            Snd *s = &S[v->snd];
            int ip = (int)v->pos;
            if(ip + 1 >= s->n){ v->rate = 0; continue; }
            double fr = v->pos - (double)ip;
            int sm = (int)((double)s->s[ip] * (1.0 - fr) + (double)s->s[ip + 1] * fr);
            /* 5 ms fade in/out on every voice: a voice starting or stopping mid-waveform clicks */
            double env = 1.0, remain = (double)(s->n - ip);
            if(v->pos < 240) env = v->pos / 240.0;
            else if(remain < 240) env = remain / 240.0;
            sm = (int)(sm * env);
            l += sm * v->vl >> 8;
            r += sm * v->vr >> 8;
            v->pos += v->rate;
        }
        out[f * 2] = (short)(clip(l / 30000.0) * 30000.0);   /* soft-limit the mix, like the test tone path */
        out[f * 2 + 1] = (short)(clip(r / 30000.0) * 30000.0);
    }
    hda_stream_write(out, frames * 4);
}

#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n

static void claim(void){
    void *cur = (void *)fz_task_cur;
    if(owned && owner != cur) release_all();
    owner = cur; owned = 1;
}
BI(snd_init){
    UNUSED_ARGS;
    claim();
    if(active) return fz_num(1);
    if(hda_stream_active()) return fz_num(0);          /* a call or a video has the speaker */
    if(!hda_present() || hda_stream_start() != 0) return fz_num(0);
    active = 1;
    snd_pump();
    return fz_num(1);
}
BI(snd_make){
    UNUSED_ARGS;
    claim();
    int kind = (int)fz_numof(a[0]);
    if(kind < 0 || kind > 11) fz_die("snd_make: kind must be 0..11");
    if(nsnd >= MAXSND) fz_die("snd_make: too many sounds");
    int id = synth(kind);
    if(id < 0) fz_die("snd_make: out of memory");
    return fz_num(id);
}
BI(snd_play){
    UNUSED_ARGS;
    if(!active) return fz_num(0);
    int id = (int)fz_numof(a[0]);
    if(id < 0 || id >= nsnd) return fz_num(0);
    double vol = fz_numof(a[1]), pan = fz_numof(a[2]), rate = fz_numof(a[3]);
    if(vol <= 0.01) return fz_num(0);
    if(vol > 1.5) vol = 1.5;
    if(pan < -1) pan = -1;
    if(pan > 1) pan = 1;
    if(rate < 0.4) rate = 0.4;
    if(rate > 2.5) rate = 2.5;
    int slot = -1;
    double most = -1;
    for(int k = 0; k < MAXVOICE; k++){
        if(!V[k].rate){ slot = k; break; }
        double done = V[k].pos / (double)S[V[k].snd].n;
        if(done > most){ most = done; slot = k; }          /* steal the one nearly finished */
    }
    Voice *v = &V[slot];
    v->snd = id; v->pos = 0; v->rate = rate;
    v->vl = (int)(vol * 256.0 * (1.0 - (pan > 0 ? pan * 0.7 : 0)));
    v->vr = (int)(vol * 256.0 * (1.0 + (pan < 0 ? pan * 0.7 : 0)));
    snd_pump();
    return fz_num(1);
}
BI(snd_pump){ UNUSED_ARGS; snd_pump(); return fz_num(0); }

/* MP3 through the one shared player (the Music app and the Store trailers use it too) */
BI(mp3_play){
    UNUSED_ARGS;
    if(a[0].t != V_STR) fz_die("mp3_play() wants a file name");
    claim();
    mp3_stop();
    if(mp3data){ kfree(mp3data); mp3data = NULL; }
    char canon[80];
    if(!fz_canon_path(a[0].s, canon, sizeof canon)) return fz_num(0);
    u32 size = 0;
    if(fat32_read_path(canon, NULL, 0, &size) != 0 || !size || size > 32u * 1024 * 1024) return fz_num(0);
    mp3data = kmalloc(size);
    if(!mp3data) return fz_num(0);
    u32 got = 0;
    if(fat32_read_path(canon, mp3data, size, &got) != 0 || !got){ kfree(mp3data); mp3data = NULL; return fz_num(0); }
    mp3len = got;
    return fz_num(mp3_play(mp3data, mp3len) == 0 ? 1 : 0);
}
BI(mp3_stop){ UNUSED_ARGS; mp3_stop(); if(mp3data){ kfree(mp3data); mp3data = NULL; mp3len = 0; } return fz_num(0); }
BI(mp3_playing){ UNUSED_ARGS; return fz_num(mp3_playing() ? 1 : 0); }
BI(mp3_progress){ UNUSED_ARGS; return fz_num((double)mp3_progress() / 1000.0); }
/* mp3_volume([v]): the player volume 0..1 (the same system volume slider as Settings);
 * with an argument it sets it, without it just reads it */
BI(mp3_volume){
    double v = ui_prefs.volume / 100.0;
    if(n > 0){ v = fz_numof(a[0]); if(v < 0) v = 0; if(v > 1) v = 1; ui_prefs.volume = (int)(v * 100.0 + 0.5); ui_prefs_live(); v = ui_prefs.volume / 100.0; }
    return fz_num(v);
}

const BDef snd_defs[] = {
    { "snd_init", 0, bi_snd_init }, { "snd_make", 1, bi_snd_make }, { "snd_play", 4, bi_snd_play }, { "snd_pump", 0, bi_snd_pump },
    { "mp3_play", 1, bi_mp3_play }, { "mp3_stop", 0, bi_mp3_stop }, { "mp3_playing", 0, bi_mp3_playing }, { "mp3_progress", 0, bi_mp3_progress }, { "mp3_volume", -1, bi_mp3_volume },
};
const int snd_ndefs = (int)(sizeof snd_defs / sizeof snd_defs[0]);
