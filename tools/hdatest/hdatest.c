/* PC test of src/kernel/drivers/hdapath.c: finding the microphone inside made-up HD Audio codecs, the
 * kind a real laptop has (a selector or a mixer between the converter and the pins). tools/hdatest/run.sh */
#include <stdio.h>
#include <string.h>
#include "amdroid/hdapath.h"

static int checks, failed;
#define CHECK(c, ...) do { checks++; if(!(c)){ failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

/* ---- a made-up codec ---- */
#define RANGE 0x4000                     /* in a connection list entry: "every widget from the previous one up to this" */
typedef struct {
    int present, type;
    u32 wflags;                          /* the widget capabilities below the type */
    u32 pcm;                             /* supported rates and sizes (parameter 0x0A) */
    int nraw, raw[16], lng;              /* the connection list as stored: entries (with RANGE), short or long form */
    u32 defcfg, pincaps;
    int plugged, triggered;
} fw_t;
#define NW 128
static fw_t W[NW];
static int dead, verbs;

static void reset(void){ memset(W, 0, sizeof W); dead = 0; verbs = 0; }
static void widget(int nid, int type, u32 flags){ W[nid].present = 1; W[nid].type = type; W[nid].wflags = flags; }
static void conns(int nid, int lng, int n, const int *raw){ W[nid].lng = lng; W[nid].nraw = n; for(int i = 0; i < n; i++) W[nid].raw[i] = raw[i]; }
#define CONNS(nid, lng, ...) do { int r_[] = { __VA_ARGS__ }; conns(nid, lng, (int)(sizeof r_ / sizeof r_[0]), r_); } while(0)
#define CFG(conn, loc, dev) (((u32)(conn) << 30) | ((u32)(loc) << 24) | ((u32)(dev) << 20))
enum { PC_TRIG = 2, PC_DETECT = 4, PC_OUT = 0x10, PC_IN = 0x20 };
static void pin(int nid, u32 defcfg, u32 pincaps, int plugged, u32 flags){
    widget(nid, 4, flags); W[nid].defcfg = defcfg; W[nid].pincaps = pincaps; W[nid].plugged = plugged;
}

static u32 verb(void *ctx, int nid, u32 v, u32 payload){
    (void)ctx; verbs++;
    if(dead || nid < 0 || nid >= NW || !W[nid].present) return HDA_NO_ANSWER;
    fw_t *w = &W[nid];
    switch(v){
    case 0xF00:
        if(payload == 0x09) return ((u32)w->type << 20) | w->wflags;
        if(payload == 0x0A) return w->pcm;
        if(payload == 0x0C) return w->pincaps;
        if(payload == 0x0E) return (u32)w->nraw | (w->lng ? 0x80u : 0);
        return 0;
    case 0xF02: {
        int per = w->lng ? 2 : 4, bits = w->lng ? 16 : 8;
        u32 r = 0;
        for(int k = 0; k < per && (int)payload + k < w->nraw; k++){
            int e = w->raw[payload + k];
            u32 field = (u32)(e & 0x3FFF) | ((e & RANGE) ? (1u << (bits - 1)) : 0);
            r |= field << (k * bits);
        }
        return r;
    }
    case 0xF1C: return w->defcfg;
    case 0x709: w->triggered = 1; return 0;
    case 0xF09:
        if((w->pincaps & PC_TRIG) && !w->triggered) return 0;
        return w->plugged ? 0x80000000u : 0;
    }
    return 0;
}

static hda_in_path_t best, all[8];
static int find(int first, int count){ memset(&best, 0, sizeof best); memset(all, 0, sizeof all); return hda_find_input(verb, 0, first, count, &best, all, 8); }

/* ---- scenarios ---- */
static void t_direct(void){            /* the simple codec of an emulator: the converter lists the pin itself */
    reset();
    widget(1, 1, 0);                   /* 1: audio function group stand-in (type does not matter) */
    widget(2, 0, 0); widget(3, 1, 1);
    pin(4, CFG(0, 0, 2), PC_OUT, 0, 0);
    pin(5, CFG(0, 0, 0xA), PC_IN, 0, 0);
    CONNS(3, 0, 5);
    int n = find(2, 4);
    CHECK(n == 1, "one way, got %d", n);
    CHECK(best.pin == 5 && best.hops == 2 && best.hop[0].nid == 3 && best.hop[0].sel == 0 && best.hop[1].nid == 5, "direct path: pin %d hops %d", best.pin, best.hops);
    CHECK(best.plugged == -1 && !best.fixed && best.dev == 0xA, "a jack that cannot tell");
}

static void laptop(int jack_plugged, int trig){      /* converter -> selector -> {external mic jack, line in jack, built-in mic} */
    reset();
    widget(0x12, 1, 1);                              /* converter, stereo */
    widget(0x1c, 3, 0);                              /* selector */
    pin(0x0e, CFG(0, 0, 0xA), PC_IN | PC_DETECT | (trig ? PC_TRIG : 0), jack_plugged, 0);
    pin(0x0f, CFG(0, 0, 0x8), PC_IN | PC_DETECT, 0, 0);
    pin(0x13, CFG(2, 0x2, 0xA), PC_IN, 0, 0);       /* fixed function, internal */
    pin(0x0a, CFG(0, 0, 2), PC_OUT | PC_DETECT, 1, 0);
    CONNS(0x12, 0, 0x1c);
    CONNS(0x1c, 0, 0x0e, 0x0f, 0x13);
}
static void t_laptop(void){
    laptop(0, 0);
    int n = find(0x0a, 0x10);
    CHECK(n == 3, "three ways, got %d", n);
    CHECK(best.pin == 0x13 && best.fixed && best.hops == 3, "the built-in microphone wins: pin %x", best.pin);
    CHECK(best.hop[0].nid == 0x12 && best.hop[0].sel == 0 && best.hop[1].nid == 0x1c && best.hop[1].sel == 2, "converter picks the selector, selector picks entry 2");
    CHECK(all[0].pin == 0x0e && all[0].plugged == 0 && all[2].pin == 0x13, "all[] in the order found, jack empty");
    CHECK(all[0].score < best.score && all[1].score < all[0].score, "empty jacks score low, the line in lowest");
}
static void t_headset(void){
    laptop(1, 0);
    CHECK(find(0x0a, 0x10) == 3, "three ways");
    CHECK(best.pin == 0x0e && best.plugged == 1, "a plugged-in microphone beats the built-in one: pin %x", best.pin);
    laptop(1, 1);                                    /* this pin only reports after being asked to look */
    find(0x0a, 0x10);
    CHECK(best.pin == 0x0e && best.plugged == 1, "trigger-required pin is asked first: pin %x", best.pin);
}
static void t_ranges(void){
    reset();
    widget(0x10, 1, 1);
    widget(0x20, 2, 0); widget(0x21, 2, 0); widget(0x22, 2, 0); widget(0x30, 3, 0);
    pin(0x40, CFG(2, 2, 0xA), PC_IN, 0, 0);
    CONNS(0x10, 1, 0x20, 0x22 | RANGE, 0x30);                  /* long form: 20, 21, 22, 30 */
    int c[HDA_MAXCONN];
    int n = hda_conn_list(verb, 0, 0x10, c, HDA_MAXCONN);
    CHECK(n == 4 && c[0] == 0x20 && c[1] == 0x21 && c[2] == 0x22 && c[3] == 0x30, "long form with a range: %d entries, %x %x %x %x", n, c[0], c[1], c[2], c[3]);
    CONNS(0x10, 0, 0x20, 0x22 | RANGE, 0x30, 0x31, 0x32);        /* short form over two reads */
    n = hda_conn_list(verb, 0, 0x10, c, HDA_MAXCONN);
    CHECK(n == 6 && c[3] == 0x30 && c[5] == 0x32, "short form, five entries expanding to six: %d", n);
    CONNS(0x10, 0, 0x20, 0x22 | RANGE, 0x30);
    n = hda_conn_list(verb, 0, 0x10, c, 2);
    CHECK(n == 2, "capped at max");
    CONNS(0x22, 0, 0x40);
    CHECK(find(0x10, 0x31) == 1 && best.pin == 0x40 && best.hop[1].nid == 0x22 && best.hop[0].sel == 2, "a mixer reached through a range: sel %d", best.hop[0].sel);
}
static void t_loops_and_depth(void){
    reset();
    widget(0x10, 1, 1);
    widget(0x20, 2, 0); widget(0x21, 2, 0);
    pin(0x30, CFG(2, 2, 0xA), PC_IN, 0, 0);
    pin(0x31, CFG(2, 2, 0xA), PC_IN, 0, 0);
    CONNS(0x10, 0, 0x20);
    CONNS(0x20, 0, 0x21, 0x30);
    CONNS(0x21, 0, 0x20, 0x31);                       /* a loop between the mixers */
    int n = find(0x10, 0x30);
    CHECK(n == 2, "both pins found and no endless loop: %d", n);
    CHECK(best.pin == 0x30 && best.hops == 3, "the shorter way wins: pin %x hops %d", best.pin, best.hops);
    /* a chain of mixers: converter + 4 mixers + pin is the longest we follow */
    reset();
    widget(0x10, 1, 1);
    for(int i = 0; i < 5; i++) widget(0x20 + i, 2, 0);
    pin(0x30, CFG(2, 2, 0xA), PC_IN, 0, 0);
    CONNS(0x10, 0, 0x20); CONNS(0x20, 0, 0x21); CONNS(0x21, 0, 0x22); CONNS(0x22, 0, 0x23);
    CONNS(0x23, 0, 0x30);
    CHECK(find(0x10, 0x30) == 1 && best.hops == 6, "four mixers deep is followed: hops %d", best.hops);
    CONNS(0x23, 0, 0x24); CONNS(0x24, 0, 0x30);
    CHECK(find(0x10, 0x30) == 0, "five mixers deep is not");
}
static void t_not_a_mic(void){
    reset();
    widget(0x10, 1, 1); widget(0x20, 3, 0);
    pin(0x30, CFG(1, 0, 0xA), PC_IN, 0, 0);          /* no connection */
    pin(0x31, CFG(0, 0, 2), PC_OUT, 0, 0);           /* headphones, output only */
    pin(0x32, CFG(0, 0, 0xA), PC_OUT, 0, 0);         /* a "microphone" that cannot be an input */
    pin(0x33, CFG(0, 0, 1), PC_IN, 0, 0);            /* a speaker pin wired as input? no */
    widget(0x34, 0, 0);                              /* an output converter in the list */
    CONNS(0x10, 0, 0x20);
    CONNS(0x20, 0, 0x30, 0x31, 0x32, 0x33, 0x34);
    CHECK(find(0x10, 0x30) == 0, "nothing usable: %d", find(0x10, 0x30));
    pin(0x35, CFG(0, 0, 0xC), PC_IN, 0, 0);          /* S/PDIF in is not a microphone */
    CONNS(0x20, 0, 0x30, 0x35);
    CHECK(find(0x10, 0x30) == 0, "a digital-audio input is not a microphone");
}
static void t_dead(void){
    laptop(0, 0);
    dead = 1;
    CHECK(find(0x0a, 0x10) == 0, "a codec that does not answer: no microphone, no crash");
    dead = 0;
    CHECK(find(0, 0) == 0, "no widgets");
}
static void t_formats(void){
    laptop(0, 0);
    widget(0x12, 1, 1 | 0x10);                       /* the converter states its own formats */
    W[0x12].pcm = 0x3F | (1u << 17);                 /* 8..44.1 kHz only */
    CHECK(find(0x0a, 0x10) == 0, "a converter that cannot do 48 kHz is skipped");
    W[0x12].pcm = (1u << 6) | (1u << 17);
    CHECK(find(0x0a, 0x10) == 3, "48 kHz, 16 bit is fine");
    W[0x12].pcm = (1u << 6) | (1u << 16);
    CHECK(find(0x0a, 0x10) == 0, "8 bit only is not");
    W[0x12].pcm = 0;
    CHECK(find(0x0a, 0x10) == 3, "a converter that says nothing follows the function group");
}
static void t_digital(void){
    reset();
    widget(0x10, 1, 1); widget(0x20, 3, 0);
    pin(0x30, CFG(2, 2, 0xA), PC_IN, 0, 0x200);      /* digital mic */
    pin(0x31, CFG(2, 2, 0xA), PC_IN, 0, 0);          /* analog built-in mic */
    CONNS(0x10, 0, 0x20); CONNS(0x20, 0, 0x30, 0x31);
    CHECK(find(0x10, 0x30) == 2 && best.pin == 0x31 && !best.digital, "analog preferred: pin %x", best.pin);
    CONNS(0x20, 0, 0x30);
    CHECK(find(0x10, 0x30) == 1 && best.pin == 0x30 && best.digital, "a digital mic alone is used");
}
static void t_two_converters(void){
    reset();
    widget(0x10, 1, 1); widget(0x11, 1, 1); widget(0x20, 3, 0);
    pin(0x30, CFG(2, 2, 0xA), PC_IN, 0, 0);
    CONNS(0x10, 0, 0x20); CONNS(0x11, 0, 0x20); CONNS(0x20, 0, 0x30);
    int n = find(0x10, 0x20);
    CHECK(n == 2 && best.hop[0].nid == 0x10, "first converter wins a tie: %d ways, converter %x", n, best.hop[0].nid);
    hda_in_path_t small[1];
    n = hda_find_input(verb, 0, 0x10, 0x20, &best, small, 1);
    CHECK(n == 2 && small[0].hop[0].nid == 0x10, "all[] is capped but the count is not");
}
static hda_out_pin_t obest, oall[8];
static int ofind(int first, int count){ memset(&obest, 0, sizeof obest); memset(oall, 0, sizeof oall); return hda_find_output(verb, 0, first, count, &obest, oall, 8); }

static void t_output(void){              /* the speaker, a headphone jack and line out on one codec */
    reset();
    widget(0x10, 0, 0); widget(0x11, 0, 0);
    pin(0x0a, CFG(0, 0, 2), PC_OUT | PC_DETECT, 0, 0);      /* headphones, empty */
    pin(0x0b, CFG(2, 0x2, 1), PC_OUT, 0, 0);                /* built-in speaker */
    pin(0x0c, CFG(0, 0, 0), PC_OUT, 0, 0);                  /* line out, empty */
    CONNS(0x0a, 0, 0x10); CONNS(0x0b, 0, 0x11); CONNS(0x0c, 0, 0x10);
    int n = ofind(0x0a, 0x10);
    CHECK(n == 3, "three outputs, got %d", n);
    CHECK(obest.nid == 0x0b && obest.dac == 0x11 && obest.fixed, "the built-in speaker wins: pin %x dac %x", obest.nid, obest.dac);
    CHECK(oall[0].nid == 0x0a && oall[0].plugged == 0 && oall[0].score < obest.score, "an empty jack scores low");

    pin(0x0a, CFG(0, 0, 2), PC_OUT | PC_DETECT, 1, 0);      /* headphones plugged in */
    ofind(0x0a, 0x10);
    CHECK(obest.nid == 0x0a && obest.plugged == 1, "plugged headphones beat the speaker: pin %x", obest.nid);

    reset();
    widget(0x10, 0, 0);
    pin(0x0b, CFG(1, 0, 1), PC_OUT, 0, 0);                  /* nothing wired to it */
    pin(0x0c, CFG(2, 0, 1), PC_IN, 0, 0);                   /* a speaker pin that cannot output */
    pin(0x0d, CFG(2, 0, 0xC), PC_OUT, 0, 0);                /* S/PDIF */
    pin(0x0e, CFG(2, 0, 1), PC_OUT, 0, 0);                  /* a speaker with no converter behind it */
    CHECK(ofind(0x0b, 0x10) == 0, "no usable output: %d", ofind(0x0b, 0x10));
    dead = 1;
    CHECK(ofind(0x0a, 0x10) == 0, "a codec that does not answer: no output, no crash");
    dead = 0;
}

static void t_gain(void){
    CHECK(hda_amp_gain_for_db(0, 6) == 0, "no amplifier steps: 0");
    u32 adc = 0x17 | (0x1F << 8) | (3 << 16);         /* offset 0x17, 31 steps, 1 dB a step */
    CHECK(hda_amp_gain_for_db(adc, 0) == 0x17, "0 dB is the offset");
    CHECK(hda_amp_gain_for_db(adc, 6) == 0x17 + 6, "6 dB is six steps up: %d", hda_amp_gain_for_db(adc, 6));
    CHECK(hda_amp_gain_for_db(adc, 60) == 0x1F, "never past the last step");
    u32 boost = 0 | (3 << 8) | (39 << 16);            /* 0, 10, 20, 30 dB */
    CHECK(hda_amp_gain_for_db(boost, 10) == 1 && hda_amp_gain_for_db(boost, 0) == 0, "a boost in 10 dB steps");
    u32 fine = 0x05 | (0x40 << 8) | (5 << 16);        /* 1.5 dB steps */
    CHECK(hda_amp_gain_for_db(fine, 6) == 0x05 + 4, "1.5 dB steps: 6 dB is 4 steps (%d)", hda_amp_gain_for_db(fine, 6));
    CHECK(hda_amp_gain_for_db(adc, -3) == 0x14 && hda_amp_gain_for_db(0x02 | (4 << 8), -40) == 0, "below zero stays at zero");
}
static void t_mono(void){
    int16_t in[3] = { 5, -7, 32767 }, out[6];
    hda_mono_to_stereo(in, out, 3);
    CHECK(out[0] == 5 && out[1] == 5 && out[2] == -7 && out[3] == -7 && out[4] == 32767 && out[5] == 32767, "each sample on both sides");
}

int main(void){
    t_direct(); t_laptop(); t_headset(); t_ranges(); t_loops_and_depth(); t_not_a_mic();
    t_dead(); t_formats(); t_digital(); t_two_converters(); t_output(); t_gain(); t_mono();
    printf("hdatest: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
