/* tel.c — the call engine, AMTEL/2.
 *
 * A call is real audio between two machines, and nothing here is pretended: without the
 * calling service tel_dial() refuses, and without a sound card a call still connects but the
 * UI is told the audio path is missing.
 *
 *   signalling  text messages passed through the service (amlink.c), each one SIGNED by the
 *               sender's identity key (ident.h), so the service can neither forge nor read
 *               them undetected:
 *                 A2 INVITE  cid to from ts eph cand        the caller's ephemeral X25519 key
 *                 A2 RINGING cid to from ts
 *                 A2 ACCEPT  cid to from ts eph cand ih     ih = hash of the invite it answers
 *                 A2 REJECT / BUSY / BYE  cid to from ts
 *   session     X25519 between the two ephemeral keys, HKDF over the hash of both signed texts
 *               -> a key per direction + the safety code both people read out (amcrypto.c)
 *   media       UDP 5004 straight between the devices: every packet ChaCha20-Poly1305 sealed,
 *               160 bytes of G.711 mu-law (20 ms) per audio packet. HOLD and the keypad digits
 *               travel in the same sealed stream, so the service never sees them.
 *   path        each side lists its addresses (own LAN one + a STUN one) and both send sealed
 *               "punch" packets to all of the other's until one gets through.
 *
 * The microphone arrives as 48 kHz stereo and is averaged down to 8 kHz mono in groups
 * of six frames; the other side's audio goes back up to 48 kHz stereo with a straight
 * line drawn between samples. Ring tones, ringback and the keypad tones are generated
 * here from a sine table and played through the same stream, so what the speaker does
 * matches what the screen says.
 */
#include "amdroid/tel.h"
#include "amdroid/net.h"
#include "amdroid/hda.h"
#include "amdroid/micagc.h"
#include "amdroid/timer.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/ui.h"
#include "amdroid/gui.h"
#include "string.h"
#include "amdroid/services.h"
#include "tel_internal.h"
#include "amlink.h"
#include "amcrypto.h"
#include "amdroid/ident.h"
#include "amdroid/fat32.h"
#include "amdroid/sha256.h"
#include "amdroid/rand.h"
#include "amdroid/serial.h"

#define AUD_PORT   5004
#define STUN_PORT  3478
#define SR         8000              /* the rate on the wire */
#define FRAME      160               /* samples per packet: 20 ms */
#define OUT_SR     48000             /* what the sound card runs at */
#define UP         (OUT_SR / SR)     /* 6 */
#define JIT        4096              /* the jitter buffer, in 8 kHz samples (half a second) */
#define TARGET_MS  60                /* how much audio we try to keep queued at the card */
#define TARGET_BY  (OUT_SR * 4 * TARGET_MS / 1000)

#define RING_TICKS   3000            /* 30 s of ringing, then nobody answered */
#define DIAL_GIVEUP  1500            /* 15 s with no sign of the other side at all: unreachable */
#define PUNCH_GIVEUP 2000            /* 20 s of punching with no answer: there is no direct path */
#define STUN_WAIT    50              /* wait at most 0.5 s for the STUN answer before inviting */
#define TS_WINDOW    120             /* seconds an invitation may be old or from the future */
#define ENDED_TICKS  250             /* "Call ended" stays up for 2.5 s */

static tel_call_t call;
static int inited = 0, audio_on = 0, mic_on = 0, bound = 0;
static u32 call_id = 0;
static u64 ended_at = 0;
static char my_num[TEL_NUM_MAX];
static char service[64];
static char dtmf_log[32];
static int lvl_tx = 0, lvl_rx = 0;

/* ---- the sine table: one period of a sine, read with an 8-bit phase ---- */
/* A quarter period, 32767 * sin(i * pi/128), worked out once and written down here: the
 * kernel has no libm and a call needs this at 48 000 samples a second. */
static const i16 quarter[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,  6393,  7179,
     7962,  8739,  9512, 10278, 11039, 11793, 12539, 13279, 14010, 14732,
    15446, 16151, 16846, 17530, 18204, 18868, 19519, 20159, 20787, 21403,
    22005, 22594, 23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956, 30273, 30571,
    30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521,
    32609, 32678, 32728, 32757, 32767 };
static i16 sine[256];
static void sine_init(void){
    for(int i = 0; i < 256; i++){
        int q = i & 63;
        if(i < 64)       sine[i] =  quarter[q];
        else if(i < 128) sine[i] =  quarter[64 - q];
        else if(i < 192) sine[i] = -quarter[q];
        else             sine[i] = -quarter[64 - q];
    }
}

/* ---- the tone generator: ring, ringback and keypad tones ---- */
typedef struct { u16 hz1, hz2, ms; } step_t;
static const step_t ring_classic[] = { { 440, 480, 1200 }, { 0, 0, 900 } };
static const step_t ring_chirp[]   = { { 660, 0, 220 }, { 0, 0, 140 }, { 660, 0, 220 }, { 0, 0, 1000 } };
static const step_t ring_rise[]    = { { 880, 0, 130 }, { 988, 0, 130 }, { 1175, 0, 240 }, { 0, 0, 1000 } };
static const step_t ring_silent[]  = { { 0, 0, 1000 } };
static const step_t ringback[]     = { { 440, 480, 2000 }, { 0, 0, 3000 } };
static const step_t *ring_of(int which, int *n){
    switch(which){
        case 1:  *n = (int)(sizeof ring_chirp  / sizeof(step_t)); return ring_chirp;
        case 2:  *n = (int)(sizeof ring_rise   / sizeof(step_t)); return ring_rise;
        case 3:  *n = (int)(sizeof ring_silent / sizeof(step_t)); return ring_silent;
        default: *n = (int)(sizeof ring_classic/ sizeof(step_t)); return ring_classic;
    }
}

static struct {
    u32 ph1, ph2, inc1, inc2;      /* phase and increment, 16.16 */
    u32 left;                      /* samples still to make */
    int amp;                       /* 0..100 */
    const step_t *pat; int npat, step;   /* a repeating pattern, or pat = 0 for one shot */
} tone;

static void tone_set(int hz1, int hz2, u32 samples, int amp){
    tone.inc1 = (u32)hz1 * 65536u / SR;
    tone.inc2 = (u32)hz2 * 65536u / SR;
    tone.left = samples;
    tone.amp  = amp;
}
/* A ring is a pattern of steps played round and round until the call is answered. */
static void tone_pattern(const step_t *pat, int n, int amp){
    tone.ph1 = tone.ph2 = 0;
    tone.step = 0;
    tone_set(pat[0].hz1, pat[0].hz2, (u32)pat[0].ms * SR / 1000, amp);
    tone.pat = pat; tone.npat = n;
}
static void tone_stop(void){ tone.left = 0; tone.pat = 0; }
static int tone_sample(void){
    if(!tone.left){
        if(!tone.pat) return 0;
        tone.step = (tone.step + 1) % tone.npat;
        const step_t *s = &tone.pat[tone.step];
        tone_set(s->hz1, s->hz2, (u32)s->ms * SR / 1000, tone.amp);
    }
    if(!tone.left) return 0;
    tone.left--;
    int v = 0;
    if(tone.inc1){ v += sine[(tone.ph1 >> 16) & 255]; tone.ph1 += tone.inc1; }
    if(tone.inc2){ v += sine[(tone.ph2 >> 16) & 255]; tone.ph2 += tone.inc2; }
    if(tone.inc1 && tone.inc2) v /= 2;
    return v * tone.amp / 100 / 3;            /* a tone at full scale is painful */
}
static int tone_active(void){ return tone.left || tone.pat; }

/* ---- the jitter buffer: 8 kHz mono samples from the other side ---- */
static i16 jit[JIT];
static u32 jit_w = 0, jit_r = 0;
static int jit_primed;             /* playout has started (eight packets were buffered first) */
static int jit_hold;               /* the last real sample, held while concealing a gap */
static int jit_conc;               /* concealed samples since the last real one */
static u32 jit_have(void){ return jit_w - jit_r; }
static void jit_reset(void){ jit_w = jit_r = 0; jit_primed = 0; jit_hold = 0; jit_conc = 0; }

/* ---- what we send ---- */
static i16 tx_pend[FRAME * 4];
static u32 tx_n = 0;
static i32 dec_acc = 0;
static int dec_n = 0;
static i16 cap_scratch[1024 * 2];
static mic_agc_t agc;                  /* automatic volume for what the microphone picks up */
static u64 wrote_bytes = 0;         /* bytes handed to the card since this call's stream started */
static i16 up_last = 0;             /* the last 8 kHz sample, to draw a line from */

static void dbg(const char *a, const char *b){ for(const char *p = "[amtel] "; *p; p++) serial_putc(*p); for(; *a; a++) serial_putc(*a); if(b){ serial_putc(' '); for(; *b; b++) serial_putc(*b); } serial_putc('\n'); }


/* ---- time ----
 * The real time, from a time server (netclock.c), not the BIOS clock: a BIOS clock that is a time zone
 * or a wrong date off made every invite look like a replay, and signed our own messages with the wrong time. */
static u32 unix_now(void){
    i64 t = clock_real_unix();
    return t < 0 ? 0 : (u32)t;
}

/* ---- numbers: 9 digits, given out by the service ---- */
static void digits_of(const char *s, char *out, u32 cap){
    u32 n = 0;
    for(; s && *s && n + 1 < cap; s++) if(*s >= '0' && *s <= '9') out[n++] = *s;
    out[n] = 0;
}
static int valid_num(const char *d){ return strlen(d) == 9 && d[0] >= '1' && d[0] <= '9'; }
static void ip_text(u32 ip, u16 port, char *out){
    char n[12];
    out[0] = 0;
    for(int i = 0; i < 4; i++){ ui_num((ip >> (24 - i * 8)) & 255, n); ui_cat(out, n); ui_cat(out, i < 3 ? "." : ":"); }
    ui_num(port, n); ui_cat(out, n);
}

/* ---- capabilities and the service line ---- */
int tel_caps(void){
    int c = 0;
    if(net_up()) c |= TEL_CAP_NET;
    if(hda_present()) c |= TEL_CAP_SPK;
    if(hda_mic_present()) c |= TEL_CAP_MIC;
    if(amlink_state() == AML_ONLINE) c |= TEL_CAP_ONLINE;
    return c;                       /* TEL_CAP_CELL is never set: there is no modem driver */
}
const char *tel_my_number(void){
    u32 n = ident_number();
    if(!n) return "";
    for(int i = 8; i >= 0; i--){ my_num[i] = (char)('0' + n % 10); n /= 10; }
    my_num[9] = 0;
    return my_num;
}
const char *tel_service_text(void){
    int c = tel_caps();
    if(!(c & TEL_CAP_NET)) return "No service - no network (use the cable)";
    ui_copy(service, "AMTEL - ", sizeof service);
    if(!(c & TEL_CAP_ONLINE)){ ui_cat(service, amlink_text()); return service; }
    const char *m = tel_my_number();
    char f[16];
    ident_number_text(f);
    ui_cat(service, m[0] ? f : "online");
    if(!ident_persistent()) ui_cat(service, " (guest)");
    if(!(c & TEL_CAP_SPK)) ui_cat(service, " - no sound card");
    else if(!(c & TEL_CAP_MIC)) ui_cat(service, " - no microphone");
    return service;
}

/* ---- keys we have seen: the first key a number shows is remembered, a different one later is a warning ---- */
#define PIN_MAX 64
static struct { char num[10]; u8 fp[8]; } pins[PIN_MAX];
static int npin, pins_dirty;
static void pins_load(void){
    u32 n = 0;
    static u8 buf[PIN_MAX * 18];
    if(!fat32_ready() || fat32_read_path("AMPINS.DB", buf, sizeof buf, &n) != 0) return;
    for(u32 i = 0; i + 18 <= n && npin < PIN_MAX; i += 18){ memcpy(pins[npin].num, buf + i, 10); memcpy(pins[npin].fp, buf + i + 10, 8); npin++; }
}
static void pins_save(void){
    static u8 buf[PIN_MAX * 18];
    for(int i = 0; i < npin; i++){ memcpy(buf + i * 18, pins[i].num, 10); memcpy(buf + i * 18 + 10, pins[i].fp, 8); }
    if(fat32_ready()) fat32_write_path("AMPINS.DB", buf, (u32)npin * 18);
    pins_dirty = 0;
}
/* 0: first time (remembered now), 1: the same key as before, 2: a different key */
static int pin_check(const char *num, const u8 pub[65]){
    u8 fp[32];
    sha256(pub, 65, fp);
    for(int i = 0; i < npin; i++)
        if(!strcmp(pins[i].num, num)) return memcmp(pins[i].fp, fp, 8) ? 2 : 1;
    int at = npin < PIN_MAX ? npin++ : 0;
    memcpy(pins[at].num, num, 10);
    memcpy(pins[at].fp, fp, 8);
    pins_dirty = 1;
    return 0;
}

/* ---- the call's secrets and the way to the other side ---- */
static amsess_t sess;
static int sess_on;
static u8 eph_priv[32], eph_pub[32], peer_eph[32];
static char cid_hex[10];
static char inv_text[560];                    /* the signed text of the invitation, both sides keep it */
static char peer_cand_txt[100];
static struct { u32 ip; u16 port; } cands[3];
static int ncand, media_ok, inv_pending;
static u64 inv_due, last_punch, last_tx;
static u32 seen_cid[16];
static int seen_n;

static u32 be32(const u8 *p){ return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

/* ---- STUN: what address does the outside world see for UDP 5004? ---- */
static u32 stun_ip;
static u64 stun_retry, stun_tx;
static int stun_wait;
static u8 stun_txid[12];
static char srflx[24];
static void stun_prepare(void){
    if(stun_ip || timer_ticks() < stun_retry || amlink_state() != AML_ONLINE) return;
    stun_retry = timer_ticks() + 30000;
    if(!SVC_STUN_SERVER[0] || net_resolve(SVC_STUN_SERVER, &stun_ip, 0, 0) != 0) stun_ip = 0;
}
static void stun_send(void){
    if(!stun_ip || amlink_cfg()->cand[0]) return;
    u8 q[20] = { 0x00, 0x01, 0, 0, 0x21, 0x12, 0xA4, 0x42 };
    rand_fill(q + 8, 12);
    memcpy(stun_txid, q + 8, 12);
    udp_send(stun_ip, STUN_PORT, AUD_PORT, q, 20);
    stun_tx = timer_ticks();
    stun_wait = 1;
}
static void stun_in(const u8 *d, u32 n){
    if(n < 20 || d[0] != 0x01 || d[1] != 0x01 || be32(d + 4) != 0x2112A442u || memcmp(d + 8, stun_txid, 12)) return;
    u32 len = ((u32)d[2] << 8) | d[3];
    if(len + 20 > n) return;
    for(u32 o = 20; o + 4 <= 20 + len; ){
        u32 t = ((u32)d[o] << 8) | d[o + 1], l = ((u32)d[o + 2] << 8) | d[o + 3];
        if(o + 4 + l > 20 + len) break;
        if(t == 0x0020 && l >= 8 && d[o + 5] == 1){        /* XOR-MAPPED-ADDRESS, IPv4 */
            u16 port = (u16)((((u32)d[o + 6] << 8) | d[o + 7]) ^ 0x2112);
            u32 ip = be32(d + o + 8) ^ 0x2112A442u;
            ip_text(ip, port, srflx);
            stun_wait = 0;
            return;
        }
        o += 4 + ((l + 3) & ~3u);
    }
}

/* the addresses we offer: the test override, or our LAN address and the STUN one */
static void my_cands(char *out){
    const am_cfg_t *cf = amlink_cfg();
    if(cf->cand[0]){ ui_copy(out, cf->cand, 100); return; }
    u32 ip, gw; u8 mac[6];
    net_info(&ip, &gw, mac);
    ip_text(ip, AUD_PORT, out);
    if(srflx[0] && !ui_streq(srflx, out)){ ui_cat(out, ","); ui_cat(out, srflx); }
}
static void parse_cands(const char *s){
    ncand = 0;
    while(*s && ncand < 3){
        char one[24]; u32 n = 0;
        while(*s && *s != ',' && n + 1 < sizeof one) one[n++] = *s++;
        one[n] = 0;
        if(*s == ',') s++;
        char *colon = 0;
        for(char *p = one; *p; p++) if(*p == ':') colon = p;
        if(!colon) continue;
        *colon = 0;
        u32 ip, port = 0;
        for(char *p = colon + 1; *p >= '0' && *p <= '9'; p++) port = port * 10 + (u32)(*p - '0');
        /* the other side chooses these, so refuse anything that could not be a device (and with it a way
         * to aim our packets at a stranger's loopback or at a broadcast address) */
        if(net_parse_ip(one, &ip) == 0 && port >= 1024 && port < 65536 && (ip >> 24) != 0 && (ip >> 24) != 127 && (ip >> 24) < 224){ cands[ncand].ip = ip; cands[ncand].port = (u16)port; ncand++; }
    }
}

/* ---- signed messages ---- */
static int send_signed(const char *to, const char *cid, const char *verb, const char *extra, char *text_out, u32 text_cap){
    char text[560], hexsig[130], body[720], ts[12];
    u8 sig[64];
    ui_num(unix_now(), ts);
    ui_copy(text, "A2 ", sizeof text); ui_cat(text, verb);
    ui_cat(text, " cid="); ui_cat(text, cid);
    ui_cat(text, " to="); ui_cat(text, to);
    ui_cat(text, " from="); ui_cat(text, tel_my_number());
    ui_cat(text, " ts="); ui_cat(text, ts);
    if(extra && extra[0]){ ui_cat(text, " "); ui_cat(text, extra); }
    if(ident_sign("amtel2-msg", text, (u32)strlen(text), sig) != 0) return -1;
    am_hex(sig, 64, hexsig);
    ui_copy(body, text, sizeof body); ui_cat(body, " sig="); ui_cat(body, hexsig);
    if(text_out) ui_copy(text_out, text, text_cap);
    return amlink_send(to, body, cid);
}

/* the value of key= in a message, copied into out */
static int sig_field(const char *msg, const char *key, char *out, u32 cap){
    u32 kl = (u32)strlen(key);
    for(const char *p = msg; *p; p++){
        if(p[0] != ' ' && p != msg) continue;
        const char *q = (p == msg) ? p : p + 1;
        if(!strncmp(q, key, kl) && q[kl] == '='){
            const char *v = q + kl + 1;
            u32 n = 0;
            while(v[n] && v[n] != ' ' && n + 1 < cap){ out[n] = v[n]; n++; }
            out[n] = 0;
            return 1;
        }
    }
    out[0] = 0;
    return 0;
}

/* ---- audio plumbing ---- */
static void audio_start(void){
    if(audio_on || !hda_present()) return;
    if(hda_stream_start() != 0) return;
    audio_on = 1;
    wrote_bytes = 0;
    up_last = 0;
    jit_reset();
}
static void audio_stop(void){
    if(mic_on){ hda_capture_stop(); mic_on = 0; }
    if(audio_on){ hda_stream_stop(); audio_on = 0; }
    tone_stop();
    tx_n = 0; dec_acc = 0; dec_n = 0;
    lvl_tx = lvl_rx = 0;
}
static void mic_start(void){
    if(mic_on || !hda_mic_present()) return;
    if(hda_capture_start() == 0){ mic_on = 1; micagc_reset(&agc); }
}

/* sealed packets to wherever the other side has been heard from, or to every address it offered */
static void media_send(u8 type, const void *pt, u32 n){
    if(!sess_on) return;
    u8 pkt[AM_HDR + 200 + AM_TAG];
    if(n > 200) return;
    int len = am_seal(&sess, type, pt, n, pkt);
    if(media_ok) udp_send(call.peer_ip, call.peer_port, AUD_PORT, pkt, (u32)len);
    else for(int i = 0; i < ncand; i++) udp_send(cands[i].ip, cands[i].port, AUD_PORT, pkt, (u32)len);
    last_tx = timer_ticks();
}

/* the microphone -> 8 kHz mono -> mu-law -> sealed 20 ms packets */
static void pump_mic(void){
    if(!mic_on) return;
    u32 got = hda_capture_read(cap_scratch, 1024);
    int peak = 0;
    for(u32 i = 0; i < got; i++){
        int l = cap_scratch[i * 2], r = cap_scratch[i * 2 + 1];
        int m = (l + r) / 2;                           /* for the level meter */
        if(m > peak) peak = m; else if(-m > peak) peak = -m;
        dec_acc += l + r;                              /* the sum, not the average: a microphone on one side only would lose half its volume */
        if(++dec_n == UP){
            int v = dec_acc / UP;
            if(tx_n < FRAME * 4) tx_pend[tx_n++] = (i16)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
            dec_acc = 0; dec_n = 0;
        }
    }
    if(got) lvl_tx = call.mute ? 0 : peak / 128;
    if(call.state != TEL_ACTIVE || call.hold) { tx_n = 0; return; }
    while(tx_n >= FRAME){
        if(!call.mute && media_ok){
            u8 ul[FRAME];
            i16 fr[FRAME];
            for(int i = 0; i < FRAME; i++) fr[i] = tx_pend[i];
            micagc_apply(&agc, fr, FRAME);             /* lift a quiet microphone, never clip a loud one */
            for(int i = 0; i < FRAME; i++) ul[i] = am_ulaw_enc(fr[i]);
            media_send(AM_T_AUDIO, ul, FRAME);
            call.tx_packets++;
        }
        tx_n -= FRAME;
        for(u32 i = 0; i < tx_n; i++) tx_pend[i] = tx_pend[i + FRAME];
    }
}

/* one 20 ms frame of what the speaker should play, at 8 kHz mono.
 * Playout waits for eight packets (160 ms) before it starts, so network jitter and
 * bursts of GUI work do not underrun it. When the buffer does run dry, the last sample
 * is held and faded to silence over 20 ms: repeating the last frame instead was tried
 * and splices tone fragments into a tearing buzz. */
static void build_frame(i16 *out){
    int voice_gain = call.speaker ? tel_prefs.speaker_gain : tel_prefs.earpiece_gain;
    int peak = 0;
    if(!jit_primed && jit_have() >= 8 * FRAME) jit_primed = 1;
    if(jit_primed && call.state == TEL_ACTIVE && !call.hold){
        u32 lvl = jit_have();
        if(!call.jit_min || lvl < call.jit_min) call.jit_min = lvl;
        if(lvl > call.jit_max) call.jit_max = lvl;
    }
    int concealed = 0;
    for(int i = 0; i < FRAME; i++){
        int v = 0;
        if(call.state == TEL_ACTIVE && !call.hold && jit_primed){
            if(jit_have()){
                int s = jit[jit_r++ % JIT];
                jit_hold = s;
                jit_conc = 0;
                v = s * voice_gain / 100;
            } else if(jit_conc < FRAME){            /* hold the last sample, fading out */
                v = jit_hold * voice_gain / 100 * (FRAME - jit_conc) / FRAME;
                jit_conc++;
                concealed = 1;
            }
            if(v > peak) peak = v; else if(-v > peak) peak = -v;
        }
        if(tone_active()) v += tone_sample();
        if(v > 30000) v = 30000 + (v - 30000) / 4;          /* soft knee, then the hard clamp */
        else if(v < -30000) v = -30000 + (v + 30000) / 4;
        if(v > 32767) v = 32767; else if(v < -32768) v = -32768;
        out[i] = (i16)v;
    }
    if(concealed) call.jit_plc_frames++;
    if(call.state == TEL_ACTIVE) lvl_rx = peak / 128;
}

/* 8 kHz mono -> 48 kHz stereo, straight lines between samples, into the card */
static void pump_speaker(void){
    if(!audio_on) return;
    for(int guard = 0; guard < 8; guard++){
        u64 played = hda_stream_played();
        u64 pending = wrote_bytes > played ? wrote_bytes - played : 0;
        if(pending >= TARGET_BY) break;
        i16 mono[FRAME];
        build_frame(mono);
        static i16 stereo[FRAME * UP * 2];
        for(int i = 0; i < FRAME; i++){
            int a = up_last, b = mono[i];
            for(int k = 0; k < UP; k++){
                int v = a + (b - a) * k / UP;
                stereo[(i * UP + k) * 2]     = (i16)v;
                stereo[(i * UP + k) * 2 + 1] = (i16)v;
            }
            up_last = mono[i];
        }
        u32 n = hda_stream_write(stereo, sizeof stereo);
        wrote_bytes += n;
        if(n < sizeof stereo) break;              /* the card is full: try again next turn */
    }
}

/* ---- the log ---- */
static void log_call(int kind){
    tel_log_t e;
    memset(&e, 0, sizeof e);
    ui_copy(e.name, call.name, sizeof e.name);
    ui_copy(e.number, call.number, sizeof e.number);
    e.dur_s = call.answered ? tel_duration_s() : 0;
    e.kind = (u8)kind;
    rtc_time_t t;
    clock_display_time(&t);
    e.year = t.year; e.month = t.month; e.day = t.day; e.hour = t.hour; e.min = t.min;
    tel_log_add(&e);
}

static void wipe_secrets(void){
    memset(&sess, 0, sizeof sess); sess_on = 0;
    memset(eph_priv, 0, sizeof eph_priv);
    media_ok = 0; inv_pending = 0; ncand = 0;
}

static void finish(int reason, int log_kind){
    if(call.state == TEL_IDLE || call.state == TEL_ENDED) return;
    if(log_kind >= 0) log_call(log_kind);
    call.state = TEL_ENDED;
    call.end_reason = reason;
    ended_at = timer_ticks();
    audio_stop();
    wipe_secrets();
    if(pins_dirty) pins_save();
    gui_damage_all();
}

/* the call is answered: both sides have both ephemeral keys and both signed texts */
static int start_session(int initiator, const char *acc){
    u8 th[32], cid[4];
    char t[1200];
    ui_copy(t, "amtel2 transcript\n", sizeof t);
    ui_cat(t, inv_text); ui_cat(t, "\n"); ui_cat(t, acc);
    sha256(t, (u32)strlen(t), th);
    am_unhex(cid_hex, cid, 4);
    if(am_session(&sess, initiator, eph_priv, peer_eph, th, cid) != 0) return -1;
    sess_on = 1;
    memset(eph_priv, 0, sizeof eph_priv);
    ui_copy(call.safety, sess.safety, sizeof call.safety);
    call.state = TEL_ACTIVE;
    call.answered = timer_ticks();
    media_ok = 0; last_punch = 0;
    tone_stop();
    jit_reset();
    audio_start();
    mic_start();
    gui_damage_all();
    return 0;
}

/* ---- incoming messages from the service ---- */
typedef struct { char from[12]; char body[720]; u64 at; int used; } pend_t;
static pend_t pend[4];

static int cid_seen(u32 c){
    for(int i = 0; i < 16; i++) if(seen_cid[i] == c) return 1;
    seen_cid[seen_n++ & 15] = c;
    return 0;
}

static void handle(const char *from, char *body, const u8 pub[65]){
    char *sp = strstr(body, " sig=");
    if(!sp) return;
    u8 sig[64];
    if(am_unhex(sp + 5, sig, 64) != 0) return;
    u32 tl = (u32)(sp - body);
    if(ident_verify(pub, "amtel2-msg", body, tl, sig) != 0){ dbg("bad signature from", from); return; }       /* not from that key */
    *sp = 0;                                                               /* body is now the signed text */
    if(strncmp(body, "A2 ", 3)) return;
    const char *verb = body + 3;
    char cid[12], to[12], fr[12], tss[16];
    sig_field(body, "cid", cid, sizeof cid); sig_field(body, "to", to, sizeof to);
    sig_field(body, "from", fr, sizeof fr); sig_field(body, "ts", tss, sizeof tss);
    if(strlen(cid) != 8 || strcmp(fr, from) || strcmp(to, tel_my_number())) return;
    u32 ts = 0; for(const char *q = tss; *q >= '0' && *q <= '9'; q++) ts = ts * 10 + (u32)(*q - '0');
    u32 now = unix_now();
    if((ts > now ? ts - now : now - ts) > TS_WINDOW) return;               /* too old to be live: a replay */
    u8 cb[4];
    if(am_unhex(cid, cb, 4) != 0) return;
    u32 cn = be32(cb);

    if(!strncmp(verb, "INVITE", 6)){
        if(cid_seen(cn)) return;
        if(call.state != TEL_IDLE && call.state != TEL_ENDED){
            send_signed(from, cid, "BUSY", 0, 0, 0);
            return;
        }
        char eph[80], cand[100];
        sig_field(body, "eph", eph, sizeof eph); sig_field(body, "cand", cand, sizeof cand);
        if(am_unhex(eph, peer_eph, 32) != 0) return;
        memset(&call, 0, sizeof call);
        call.state = TEL_INCOMING;
        call.outgoing = 0;
        call.began = timer_ticks();
        ui_copy(call.number, from, sizeof call.number);
        call.contact = tel_contact_by_number(from);
        const tel_contact_t *c = tel_contact(call.contact);
        if(c) ui_copy(call.name, c->name, sizeof call.name);
        call.unknown = call.contact < 0;
        call.key_changed = pin_check(from, pub) == 2;
        ui_copy(cid_hex, cid, sizeof cid_hex);
        call_id = cn;
        ui_copy(inv_text, body, sizeof inv_text);
        ui_copy(peer_cand_txt, cand, sizeof peer_cand_txt);
        parse_cands(peer_cand_txt);
        dtmf_log[0] = 0;
        dbg(call.unknown ? "incoming call request from" : "incoming call from", from);
        stun_send();
        send_signed(from, cid, "RINGING", 0, 0, 0);
        audio_start();
        if(!call.unknown){                          /* a stranger only gets a request: nothing rings */
            int np; const step_t *p = ring_of(tel_prefs.ringtone, &np); tone_pattern(p, np, tel_prefs.ring_volume);
        }
        int phone = -1;
#ifndef PHONE                                       /* on the desktop, clicking the card opens Phone */
        for(int k = 0; k < ui_app_count(); k++) if(ui_apps[k]->icon == UI_ICO_PHONE) phone = k;
#endif
        ui_notify(phone, call.unknown ? "Call request" : "Incoming call", call.name[0] ? call.name : call.number);
        gui_damage_all();
        return;
    }
    /* everything else belongs to the call in progress, from the number we are talking to */
    if(call.state == TEL_IDLE || call.state == TEL_ENDED) return;
    if(strcmp(cid, cid_hex) || strcmp(from, call.number)) return;
    if(!strncmp(verb, "RINGING", 7)){
        if(call.state == TEL_DIALING){
            call.state = TEL_RINGING;
            tone_pattern(ringback, (int)(sizeof ringback / sizeof(step_t)), tel_prefs.ring_volume);
            gui_damage_all();
        }
    } else if(!strncmp(verb, "ACCEPT", 6)){
        if(call.state != TEL_DIALING && call.state != TEL_RINGING) return;
        char eph[80], cand[100], ih[24], want[24];
        u8 h[32];
        sig_field(body, "eph", eph, sizeof eph); sig_field(body, "cand", cand, sizeof cand); sig_field(body, "ih", ih, sizeof ih);
        sha256(inv_text, (u32)strlen(inv_text), h);
        am_hex(h, 8, want);
        if(strcmp(ih, want) || am_unhex(eph, peer_eph, 32) != 0) return;   /* it must answer exactly what we sent */
        ui_copy(peer_cand_txt, cand, sizeof peer_cand_txt);
        parse_cands(peer_cand_txt);
        call.key_changed = pin_check(from, pub) == 2;
        if(start_session(1, body) != 0) finish(TEL_END_UNREACHABLE, TEL_LOG_OUT);
    } else if(!strncmp(verb, "REJECT", 6)){ finish(TEL_END_REJECTED, TEL_LOG_OUT);
    } else if(!strncmp(verb, "BUSY", 4)){   finish(TEL_END_BUSY, TEL_LOG_OUT);
    } else if(!strncmp(verb, "BYE", 3)){
        int kind = call.outgoing ? TEL_LOG_OUT : (call.answered ? TEL_LOG_IN : TEL_LOG_MISSED);
        finish(TEL_END_REMOTE, kind);
    }
}

static void on_msg(const char *from, const char *body){
    dbg("message from", from);
    if(strlen(body) >= sizeof pend[0].body || strlen(from) >= sizeof pend[0].from) return;
    for(int i = 0; i < 4; i++) if(!pend[i].used){
        ui_copy(pend[i].from, from, sizeof pend[i].from);
        ui_copy(pend[i].body, body, sizeof pend[i].body);
        pend[i].at = timer_ticks(); pend[i].used = 1;
        return;
    }
}
static void pend_tick(void){
    for(int i = 0; i < 4; i++){
        if(!pend[i].used) continue;
        u8 pub[65];
        if(amlink_key(pend[i].from, pub)){
            pend[i].used = 0;                      /* freed first: handle() may take a while and nest */
            static char b[720];
            ui_copy(b, pend[i].body, sizeof b);
            handle(pend[i].from, b, pub);
        } else if(timer_ticks() - pend[i].at > 500) pend[i].used = 0;     /* no key in 5 s: drop it */
    }
}
static void on_ack(const char *id, int ok, const char *why){
    dbg(ok ? "ack ok" : "ack FAILED", why);
    if(ok) return;
    if((call.state == TEL_DIALING || call.state == TEL_RINGING) && !strcmp(id, cid_hex))
        finish(TEL_END_UNREACHABLE, TEL_LOG_OUT);                     /* offline, blocked, or no such number */
}

/* ---- sealed media in ---- */
static void dtmf_play(char digit);
static void aud_in(u32 src, u16 sport, u16 dport, const u8 *d, u32 n){ (void)dport;
    if(n >= 20 && d[0] == 0x01 && d[1] == 0x01){ stun_in(d, n); return; }
    if(call.state != TEL_ACTIVE || !sess_on) return;
    u8 pt[300], type;
    if(n > sizeof pt + AM_HDR + AM_TAG) return;
    int len = am_open(&sess, d, n, pt, &type);
    if(len < 0) return;                                   /* not from our peer: nothing is believed */
    int first = !media_ok || call.peer_ip != src || call.peer_port != sport;
    call.peer_ip = src; call.peer_port = sport;           /* it may roam: wherever authentic packets come from */
    if(!media_ok){ media_ok = 1; call.media = 1; gui_damage_all(); }
    (void)first;
    if(type == AM_T_AUDIO && len == FRAME && !call.hold){
        while(jit_have() > JIT - FRAME * 2){ jit_r += FRAME; call.jit_drops++; }   /* drop oldest packet(s), keep the rest in order */
        for(int i = 0; i < FRAME; i++) jit[jit_w++ % JIT] = am_ulaw_dec(pt[i]);
        call.rx_packets++;
    } else if(type == AM_T_PUNCH){
        if(timer_ticks() - last_punch >= 10){ last_punch = timer_ticks(); media_send(AM_T_PUNCH, "P", 1); }
    } else if(type == AM_T_CTRL && len >= 1){
        if(pt[0] == 'H' && len >= 2){ call.hold = pt[1] == '1'; gui_damage_all(); }
        else if(pt[0] == 'D' && len >= 2){ char dg[2] = { (char)pt[1], 0 }; dbg("keypad tone from the other side:", dg); dtmf_play((char)pt[1]); }
        else if(pt[0] == 'B'){
            int kind = call.outgoing ? TEL_LOG_OUT : TEL_LOG_IN;
            finish(TEL_END_REMOTE, kind);
        }
    }
}

/* ---- the public call controls ---- */
const tel_call_t *tel_call(void){ return &call; }

static void send_invite(void){
    char extra[240], cands_txt[100], eh[72];
    my_cands(cands_txt);
    am_hex(eph_pub, 32, eh);
    ui_copy(extra, "eph=", sizeof extra); ui_cat(extra, eh);
    ui_cat(extra, " cand="); ui_cat(extra, cands_txt);
    send_signed(call.number, cid_hex, "INVITE", extra, inv_text, sizeof inv_text);
    inv_pending = 0;
    dbg("invite sent", call.number);
}

int tel_dial(const char *number){
    if(!inited) tel_init();
    if(call.state != TEL_IDLE && call.state != TEL_ENDED) return TEL_EBUSY;
    if(!net_up()) return TEL_ENOSERVICE;
    char d[TEL_NUM_MAX];
    digits_of(number, d, sizeof d);
    if(!d[0]) return TEL_EBADNUM;
    if(!valid_num(d) || !strcmp(d, tel_my_number())) return TEL_EBADNUM;
    if(amlink_state() != AML_ONLINE || !tel_my_number()[0]) return TEL_ENOSERVICE;
    int ci = tel_contact_by_number(d);
    memset(&call, 0, sizeof call);
    call.state = TEL_DIALING;
    call.outgoing = 1;
    call.began = timer_ticks();
    call.contact = ci;
    ui_copy(call.number, d, sizeof call.number);
    const tel_contact_t *c = tel_contact(ci);
    if(c) ui_copy(call.name, c->name, sizeof call.name);
    dtmf_log[0] = 0;
    u8 cb[4]; rand_fill(cb, 4);
    am_hex(cb, 4, cid_hex);
    call_id = be32(cb);
    cid_seen(call_id);
    am_x25519_keygen(eph_priv, eph_pub);
    stun_send();                                      /* fresh address first, but never wait long for it */
    inv_pending = 1;
    inv_due = timer_ticks() + STUN_WAIT;
    audio_start();
    gui_damage_all();
    return TEL_OK;
}

int tel_answer(void){
    if(call.state != TEL_INCOMING) return TEL_EBUSY;
    char extra[260], cands_txt[100], eh[72], ih[24], acc[560];
    u8 h[32];
    am_x25519_keygen(eph_priv, eph_pub);
    my_cands(cands_txt);
    am_hex(eph_pub, 32, eh);
    sha256(inv_text, (u32)strlen(inv_text), h);
    am_hex(h, 8, ih);
    ui_copy(extra, "eph=", sizeof extra); ui_cat(extra, eh);
    ui_cat(extra, " cand="); ui_cat(extra, cands_txt);
    ui_cat(extra, " ih="); ui_cat(extra, ih);
    if(send_signed(call.number, cid_hex, "ACCEPT", extra, acc, sizeof acc) != 0){ finish(TEL_END_UNREACHABLE, TEL_LOG_IN); return TEL_ENOSERVICE; }
    if(start_session(0, acc) != 0){ finish(TEL_END_UNREACHABLE, TEL_LOG_IN); return TEL_ENOSERVICE; }
    return TEL_OK;
}

int tel_reject(void){
    if(call.state != TEL_INCOMING) return TEL_EBUSY;
    send_signed(call.number, cid_hex, "REJECT", 0, 0, 0);
    finish(TEL_END_LOCAL, TEL_LOG_IN);        /* declined: it is in the log with no duration */
    return TEL_OK;
}

/* ---- the numbers this device has blocked (the service does the blocking; this list is so they can be seen and undone) ---- */
#define BLK_MAX 32
static char blocked[BLK_MAX][10];
static int nblocked, blk_loaded;
static void blk_save(void){
    static char buf[BLK_MAX * 10 + 1];
    u32 n = 0;
    for(int i = 0; i < nblocked; i++){ memcpy(buf + n, blocked[i], 9); n += 9; buf[n++] = '\n'; }
    if(!fat32_ready()) return;
    if(n) fat32_write_path("AMBLK.DB", buf, n); else fat32_delete_path("AMBLK.DB");
}
static void blk_load(void){
    if(blk_loaded) return;
    blk_loaded = 1;
    static char buf[BLK_MAX * 10 + 1];
    u32 got = 0;
    if(!fat32_ready() || fat32_read_path("AMBLK.DB", buf, sizeof buf - 1, &got) != 0) return;
    for(u32 i = 0; i + 9 <= got && nblocked < BLK_MAX; i += 10){
        int ok = 1;
        for(int k = 0; k < 9; k++) if(buf[i + k] < '0' || buf[i + k] > '9') ok = 0;
        if(ok){ memcpy(blocked[nblocked], buf + i, 9); blocked[nblocked][9] = 0; nblocked++; }
    }
}
int tel_service_configured(void){ return amlink_cfg()->host[0] != 0; }
int tel_blocked_count(void){ blk_load(); return nblocked; }
const char *tel_blocked(int i){ blk_load(); return i >= 0 && i < nblocked ? blocked[i] : ""; }
int tel_unblock(const char *number){
    blk_load();
    char d[TEL_NUM_MAX];
    digits_of(number, d, sizeof d);
    if(!valid_num(d)) return TEL_EBADNUM;
    amlink_block(d, 0);
    for(int i = 0; i < nblocked; i++) if(!strcmp(blocked[i], d)){
        for(int k = i; k + 1 < nblocked; k++) memcpy(blocked[k], blocked[k + 1], 10);
        nblocked--;
        blk_save();
        break;
    }
    return TEL_OK;
}
void tel_identity_changed(void){ amlink_reconnect(); }

int tel_block(const char *number){
    char d[TEL_NUM_MAX];
    digits_of(number, d, sizeof d);
    if(!valid_num(d)) return TEL_EBADNUM;
    blk_load();
    amlink_block(d, 1);
    {
        int have = 0;
        for(int i = 0; i < nblocked; i++) if(!strcmp(blocked[i], d)) have = 1;
        if(!have && nblocked < BLK_MAX && strlen(d) == 9){ memcpy(blocked[nblocked], d, 10); nblocked++; blk_save(); }
    }
    if(call.state == TEL_INCOMING && !strcmp(call.number, d)) tel_reject();
    return TEL_OK;
}

int tel_hangup(void){
    if(call.state == TEL_IDLE || call.state == TEL_ENDED) return TEL_EBUSY;
    if(call.state == TEL_INCOMING) return tel_reject();
    if(sess_on) media_send(AM_T_CTRL, "B", 1);              /* the quick way, straight to the other side */
    send_signed(call.number, cid_hex, "BYE", 0, 0, 0);       /* and the sure way, through the service */
    finish(TEL_END_LOCAL, call.outgoing ? TEL_LOG_OUT : TEL_LOG_IN);
    return TEL_OK;
}

void tel_set_mute(int on){
    if(call.state != TEL_ACTIVE) return;
    call.mute = on ? 1 : 0;
    if(call.mute) lvl_tx = 0;
    gui_damage_all();
}
void tel_set_speaker(int on){
    if(call.state != TEL_ACTIVE) return;
    call.speaker = on ? 1 : 0;
    gui_damage_all();
}
void tel_set_hold(int on){
    if(call.state != TEL_ACTIVE) return;
    call.hold = on ? 1 : 0;
    media_send(AM_T_CTRL, call.hold ? "H1" : "H0", 2);
    gui_damage_all();
}

/* the two tones a keypad key really makes */
static int dtmf_tone(char digit){
    static const char keys[] = "123456789*0#";
    static const u16 row[] = { 697, 770, 852, 941 };
    static const u16 col[] = { 1209, 1336, 1477 };
    int at = -1;
    for(int i = 0; keys[i]; i++) if(keys[i] == digit) at = i;
    if(at < 0) return -1;
    if(tel_prefs.dtmf_tones){
        audio_start();
        tone_stop();
        tone_set(row[at / 3], col[at % 3], SR * 90 / 1000, 60);
    }
    return 0;
}
static void dtmf_play(char digit){ dtmf_tone(digit); }       /* a digit from the other side: tone only */
int tel_dtmf(char digit){
    if(dtmf_tone(digit) != 0) return -1;
    if(call.state == TEL_ACTIVE){
        u8 m[2] = { 'D', (u8)digit };
        media_send(AM_T_CTRL, m, 2);                           /* sealed: the service never sees a PIN */
        u32 n = (u32)strlen(dtmf_log);
        if(n + 1 < sizeof dtmf_log){ dtmf_log[n] = digit; dtmf_log[n + 1] = 0; }
    }
    return 0;
}
const char *tel_dtmf_sent(void){ return dtmf_log; }

u32 tel_duration_s(void){
    if(!call.answered) return 0;
    u64 end = (call.state == TEL_ACTIVE) ? timer_ticks() : ended_at;
    if(end < call.answered) return 0;
    return (u32)((end - call.answered) / 100);
}
int tel_level_tx(void){ return lvl_tx > 255 ? 255 : lvl_tx; }
int tel_level_rx(void){ return lvl_rx > 255 ? 255 : lvl_rx; }

const char *tel_end_text(int reason){
    switch(reason){
        case TEL_END_LOCAL:       return "Call ended";
        case TEL_END_REMOTE:      return "Call ended";
        case TEL_END_REJECTED:    return "Call declined";
        case TEL_END_UNREACHABLE: return "Could not reach that number";
        case TEL_END_NOANSWER:    return "No answer";
        case TEL_END_BUSY:        return "Busy";
        default:                  return "";
    }
}

int tel_call_ui_wanted(void){
    return call.state == TEL_INCOMING || call.state == TEL_DIALING ||
           call.state == TEL_RINGING  || call.state == TEL_ACTIVE  || call.state == TEL_ENDED;
}

/* ---- the service ---- */
int tel_init(void){
    if(inited) return 0;
    inited = 1;
    sine_init();
    memset(&call, 0, sizeof call);
    call.contact = -1;
    tel_store_load();
    pins_load();
    amlink_on_msg(on_msg);
    amlink_on_ack(on_ack);
    if(!net_up()) return -1;
    udp_bind(AUD_PORT, aud_in);
    bound = 1;
    return 0;
}

void tel_tick(void){
    if(!inited) tel_init();
    u64 now = timer_ticks();
    amlink_tick();
    if(net_up()){
        /* the network may have come up after tel_init(): bind the port the first time it has */
        if(!bound){ udp_bind(AUD_PORT, aud_in); bound = 1; }
        net_poll();                         /* nothing else drains the card while the GUI runs */
    }
    stun_prepare();
    pend_tick();
    switch(call.state){
        case TEL_DIALING: case TEL_RINGING:
            if(inv_pending && (!stun_wait || now >= inv_due)) send_invite();
            if(call.state == TEL_DIALING && now - call.began >= DIAL_GIVEUP) finish(TEL_END_UNREACHABLE, TEL_LOG_OUT);
            if(call.state == TEL_RINGING && now - call.began >= RING_TICKS){
                send_signed(call.number, cid_hex, "BYE", 0, 0, 0);
                finish(TEL_END_NOANSWER, TEL_LOG_OUT);
            }
            break;
        case TEL_INCOMING:
            if(now - call.began >= RING_TICKS) finish(TEL_END_NOANSWER, TEL_LOG_MISSED);
            break;
        case TEL_ACTIVE:
            /* find a way through: sealed punches to every address offered, until one is answered;
             * afterwards one every 10 s, so the router keeps the path open while nobody speaks */
            if(!media_ok && now - call.answered >= PUNCH_GIVEUP){          /* never found a way through */
                send_signed(call.number, cid_hex, "BYE", 0, 0, 0);
                finish(TEL_END_UNREACHABLE, call.outgoing ? TEL_LOG_OUT : TEL_LOG_IN);
            }
            else if(!media_ok && now - last_punch >= 10){ last_punch = now; media_send(AM_T_PUNCH, "P", 1); }
            else if(media_ok && now - last_tx >= 1000) media_send(AM_T_PUNCH, "P", 1);
            break;
        case TEL_ENDED:
            if(now - ended_at >= ENDED_TICKS){
                memset(&call, 0, sizeof call);
                call.contact = -1;
                gui_damage_all();
            }
            break;
        default: break;
    }
    if(call.state != TEL_IDLE){
        pump_mic();
        pump_speaker();
    }
    tel_store_tick(now);
}

void tel_flush(void){ tel_store_flush(); if(pins_dirty) pins_save(); }
