/* tel.c — the call engine.
 *
 * A call is real audio between two machines on the same network. Nothing here is
 * pretended: if there is no network the service says so and tel_dial() refuses, and if
 * there is no sound card a call still connects but the UI is told the audio path is
 * missing.
 *
 *   signalling  UDP 5060, one line of text per message:
 *                 AMTEL/1 INVITE  id=<n> from=<number> name=<caller name>
 *                 AMTEL/1 RINGING id=<n>
 *                 AMTEL/1 ACCEPT  id=<n>
 *                 AMTEL/1 REJECT  id=<n>
 *                 AMTEL/1 BUSY    id=<n>
 *                 AMTEL/1 BYE     id=<n>
 *                 AMTEL/1 HOLD    id=<n> on=<0|1>
 *                 AMTEL/1 DTMF    id=<n> d=<digit>
 *   audio       UDP 5004, "ATA1" + sequence + 160 samples of 8 kHz mono 16-bit PCM
 *               (20 ms per packet)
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
#include "amdroid/timer.h"
#include "amdroid/rtc.h"
#include "amdroid/ui.h"
#include "amdroid/gui.h"
#include "string.h"
#include "tel_internal.h"

#define SIG_PORT   5060
#define AUD_PORT   5004
#define SR         8000              /* the rate on the wire */
#define FRAME      160               /* samples per packet: 20 ms */
#define OUT_SR     48000             /* what the sound card runs at */
#define UP         (OUT_SR / SR)     /* 6 */
#define JIT        4096              /* the jitter buffer, in 8 kHz samples (half a second) */
#define TARGET_MS  60                /* how much audio we try to keep queued at the card */
#define TARGET_BY  (OUT_SR * 4 * TARGET_MS / 1000)

#define RING_TICKS   3000            /* 30 s of ringing, then nobody answered */
#define INVITE_RETRY 150             /* resend the invitation after 1.5 s */
#define DIAL_GIVEUP  600             /* 6 s with no answer at all: unreachable */
#define ENDED_TICKS  250             /* "Call ended" stays up for 2.5 s */

static tel_call_t call;
static int inited = 0, audio_on = 0, mic_on = 0, bound = 0;
static u32 call_id = 0;
static u64 last_invite = 0;
static u64 ended_at = 0;
static char my_num[TEL_NUM_MAX];
static char service[64];
static char dtmf_log[32];
static u32 tx_seq = 0;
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
static u32 jit_have(void){ return jit_w - jit_r; }
static void jit_reset(void){ jit_w = jit_r = 0; }

/* ---- what we send ---- */
static i16 tx_pend[FRAME * 4];
static u32 tx_n = 0;
static i32 dec_acc = 0;
static int dec_n = 0;
static i16 cap_scratch[1024 * 2];
static u64 wrote_bytes = 0;         /* bytes handed to the card since this call's stream started */
static i16 up_last = 0;             /* the last 8 kHz sample, to draw a line from */

/* ---- numbers ---- */
static void digits_of(const char *s, char *out, u32 cap){
    u32 n = 0;
    for(; s && *s && n + 1 < cap; s++) if(*s >= '0' && *s <= '9') out[n++] = *s;
    out[n] = 0;
}
static void num_of_ip(u32 ip, char *out){
    for(int i = 0; i < 4; i++){
        u32 o = (ip >> (24 - i * 8)) & 255;
        out[i * 3 + 0] = (char)('0' + o / 100);
        out[i * 3 + 1] = (char)('0' + (o / 10) % 10);
        out[i * 3 + 2] = (char)('0' + o % 10);
    }
    out[12] = 0;
}
/* 12 digits are an IPv4 address written three digits per octet. */
static u32 ip_of_num(const char *d){
    if(strlen(d) != 12) return 0;
    u32 ip = 0;
    for(int i = 0; i < 4; i++){
        u32 o = (u32)(d[i*3] - '0') * 100 + (u32)(d[i*3+1] - '0') * 10 + (u32)(d[i*3+2] - '0');
        if(o > 255) return 0;
        ip = (ip << 8) | o;
    }
    return ip;
}
/* Where a dialled number actually goes: a contact's address first, then the 12-digit form. */
static u32 route_for(const char *number, int *contact_out){
    char d[TEL_NUM_MAX];
    digits_of(number, d, sizeof d);
    int ci = tel_contact_by_number(number);
    if(contact_out) *contact_out = ci;
    if(ci >= 0){
        const tel_contact_t *c = tel_contact(ci);
        if(c && c->addr) return c->addr;
        char cd[TEL_NUM_MAX];
        digits_of(c ? c->number : "", cd, sizeof cd);
        u32 ip = ip_of_num(cd);
        if(ip) return ip;
    }
    return ip_of_num(d);
}

/* ---- capabilities and the service line ---- */
int tel_caps(void){
    int c = 0;
    if(net_up()) c |= TEL_CAP_NET;
    if(hda_present()) c |= TEL_CAP_SPK;
    if(hda_mic_present()) c |= TEL_CAP_MIC;
    return c;                       /* TEL_CAP_CELL is never set: there is no modem driver */
}
const char *tel_my_number(void){
    if(!net_up()) return "";
    u32 ip, gw; u8 mac[6];
    net_info(&ip, &gw, mac);
    num_of_ip(ip, my_num);
    return my_num;
}
const char *tel_service_text(void){
    int c = tel_caps();
    if(!(c & TEL_CAP_NET)) return "No service - no network";
    ui_copy(service, "LAN calling - ", sizeof service);
    ui_cat(service, tel_my_number());
    if(!(c & TEL_CAP_SPK)) ui_cat(service, " (no sound card)");
    else if(!(c & TEL_CAP_MIC)) ui_cat(service, " (no microphone)");
    return service;
}

/* ---- signalling ---- */
static void sig_send(u32 ip, const char *verb, const char *extra){
    char line[256];
    char idn[12];
    ui_copy(line, "AMTEL/1 ", sizeof line);
    ui_cat(line, verb);
    ui_cat(line, " id=");
    ui_num(call_id, idn);
    ui_cat(line, idn);
    if(extra && extra[0]){ ui_cat(line, " "); ui_cat(line, extra); }
    udp_send(ip, SIG_PORT, SIG_PORT, line, (u32)strlen(line));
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
            /* name= runs to the end of the line; everything else stops at a space */
            int to_end = !strcmp(key, "name");
            while(v[n] && (to_end || v[n] != ' ') && n + 1 < cap){ out[n] = v[n]; n++; }
            out[n] = 0;
            return 1;
        }
    }
    out[0] = 0;
    return 0;
}
static u32 sig_num(const char *msg, const char *key){
    char v[16];
    if(!sig_field(msg, key, v, sizeof v)) return 0;
    u32 n = 0;
    for(const char *p = v; *p >= '0' && *p <= '9'; p++) n = n * 10 + (u32)(*p - '0');
    return n;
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
    if(hda_capture_start() == 0) mic_on = 1;
}

/* the microphone -> 8 kHz mono -> 20 ms packets on the wire */
static void pump_mic(void){
    if(!mic_on) return;
    u32 got = hda_capture_read(cap_scratch, 1024);
    int peak = 0;
    for(u32 i = 0; i < got; i++){
        int l = cap_scratch[i * 2], r = cap_scratch[i * 2 + 1];
        int m = (l + r) / 2;
        if(m > peak) peak = m; else if(-m > peak) peak = -m;
        dec_acc += m;
        if(++dec_n == UP){
            if(tx_n < FRAME * 4) tx_pend[tx_n++] = (i16)(dec_acc / UP);
            dec_acc = 0; dec_n = 0;
        }
    }
    if(got) lvl_tx = call.mute ? 0 : peak / 128;
    if(call.state != TEL_ACTIVE || call.hold) { tx_n = 0; return; }
    while(tx_n >= FRAME){
        if(!call.mute){
            u8 pkt[12 + FRAME * 2];
            pkt[0] = 'A'; pkt[1] = 'T'; pkt[2] = 'A'; pkt[3] = '1';
            pkt[4] = (u8)(tx_seq >> 24); pkt[5] = (u8)(tx_seq >> 16);
            pkt[6] = (u8)(tx_seq >> 8);  pkt[7] = (u8)tx_seq;
            pkt[8] = (u8)(FRAME >> 8); pkt[9] = (u8)FRAME;
            pkt[10] = 0; pkt[11] = 0;
            for(int i = 0; i < FRAME; i++){
                pkt[12 + i * 2]     = (u8)(tx_pend[i] & 255);
                pkt[12 + i * 2 + 1] = (u8)((tx_pend[i] >> 8) & 255);
            }
            udp_send(call.peer_ip, AUD_PORT, AUD_PORT, pkt, sizeof pkt);
            tx_seq++;
            call.tx_packets++;
        }
        tx_n -= FRAME;
        for(u32 i = 0; i < tx_n; i++) tx_pend[i] = tx_pend[i + FRAME];
    }
}

/* one 20 ms frame of what the speaker should play, at 8 kHz mono */
static void build_frame(i16 *out){
    int voice_gain = call.speaker ? tel_prefs.speaker_gain : tel_prefs.earpiece_gain;
    int peak = 0;
    for(int i = 0; i < FRAME; i++){
        int v = 0;
        if(call.state == TEL_ACTIVE && !call.hold && jit_have()){
            v = jit[jit_r++ % JIT] * voice_gain / 100;
            if(v > peak) peak = v; else if(-v > peak) peak = -v;
        }
        if(tone_active()) v += tone_sample();
        if(v > 32767) v = 32767; else if(v < -32768) v = -32768;
        out[i] = (i16)v;
    }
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
    rtc_read(&t);
    e.year = t.year; e.month = t.month; e.day = t.day; e.hour = t.hour; e.min = t.min;
    tel_log_add(&e);
}

static void finish(int reason, int log_kind){
    if(call.state == TEL_IDLE || call.state == TEL_ENDED) return;
    if(log_kind >= 0) log_call(log_kind);
    call.state = TEL_ENDED;
    call.end_reason = reason;
    ended_at = timer_ticks();
    audio_stop();
    gui_damage_all();
}

/* ---- incoming signalling ---- */
static void sig_in(u32 src, u16 sport, const u8 *d, u32 n){
    (void)sport;
    char msg[256];
    u32 len = n < sizeof msg - 1 ? n : sizeof msg - 1;
    memcpy(msg, d, len);
    msg[len] = 0;
    if(strncmp(msg, "AMTEL/1 ", 8)) return;
    const char *verb = msg + 8;
    u32 id = sig_num(msg, "id");

    if(!strncmp(verb, "INVITE", 6)){
        /* The other side repeats its invitation until it hears something back, so an
         * invitation we are already ringing for gets another RINGING, not "busy". */
        if(call.state == TEL_INCOMING && id == call_id && src == call.peer_ip){
            sig_send(src, "RINGING", "");
            return;
        }
        if(call.state == TEL_ACTIVE && id == call_id && src == call.peer_ip){
            sig_send(src, "ACCEPT", "");        /* ...and one we have already answered */
            return;
        }
        if(call.state != TEL_IDLE && call.state != TEL_ENDED){
            u32 keep = call_id;
            call_id = id;
            sig_send(src, "BUSY", "");
            call_id = keep;
            return;
        }
        char from[TEL_NUM_MAX], nm[TEL_NAME_MAX];
        sig_field(msg, "from", from, sizeof from);
        sig_field(msg, "name", nm, sizeof nm);
        memset(&call, 0, sizeof call);
        call.state = TEL_INCOMING;
        call.outgoing = 0;
        call.peer_ip = src;
        call.began = timer_ticks();
        call.contact = -1;
        call_id = id;
        if(from[0]) ui_copy(call.number, from, sizeof call.number);
        else { num_of_ip(src, call.number); }
        int ci = tel_contact_by_number(call.number);
        call.contact = ci;
        const tel_contact_t *c = tel_contact(ci);
        if(c) ui_copy(call.name, c->name, sizeof call.name);
        else if(nm[0]) ui_copy(call.name, nm, sizeof call.name);
        dtmf_log[0] = 0;
        sig_send(src, "RINGING", "");
        audio_start();
        { int np; const step_t *p = ring_of(tel_prefs.ringtone, &np); tone_pattern(p, np, tel_prefs.ring_volume); }
        int phone = -1;
#ifndef PHONE                                   /* on the desktop, clicking the card opens Phone */
        for(int k = 0; k < ui_app_count(); k++) if(ui_apps[k]->icon == UI_ICO_PHONE) phone = k;
#endif
        ui_notify(phone, "Incoming call", call.name[0] ? call.name : call.number);
        gui_damage_all();
        return;
    }
    if(id != call_id) return;                       /* a message about some other call */
    if(!strncmp(verb, "RINGING", 7)){
        if(call.state == TEL_DIALING){
            call.state = TEL_RINGING;
            tone_pattern(ringback, (int)(sizeof ringback / sizeof(step_t)), tel_prefs.ring_volume);
            gui_damage_all();
        }
        return;
    }
    if(!strncmp(verb, "ACCEPT", 6)){
        if(call.state == TEL_DIALING || call.state == TEL_RINGING){
            call.state = TEL_ACTIVE;
            call.answered = timer_ticks();
            tone_stop();
            jit_reset();
            mic_start();
            gui_damage_all();
        }
        return;
    }
    if(!strncmp(verb, "REJECT", 6)){ finish(TEL_END_REJECTED, TEL_LOG_OUT); return; }
    if(!strncmp(verb, "BUSY", 4)){   finish(TEL_END_BUSY, TEL_LOG_OUT); return; }
    if(!strncmp(verb, "BYE", 3)){
        int kind = call.outgoing ? TEL_LOG_OUT : (call.answered ? TEL_LOG_IN : TEL_LOG_MISSED);
        finish(TEL_END_REMOTE, kind);
        return;
    }
    if(!strncmp(verb, "HOLD", 4)){
        /* the other side put us on hold: stop sending, and say so on the screen */
        call.hold = sig_num(msg, "on") ? 1 : 0;
        gui_damage_all();
        return;
    }
    if(!strncmp(verb, "DTMF", 4)){
        char dg[8];
        if(sig_field(msg, "d", dg, sizeof dg) && dg[0]) tel_dtmf(dg[0]);
        return;
    }
}

static void aud_in(u32 src, u16 sport, const u8 *d, u32 n){
    (void)sport;
    if(n < 12 || d[0] != 'A' || d[1] != 'T' || d[2] != 'A' || d[3] != '1') return;
    if(call.state != TEL_ACTIVE || src != call.peer_ip) return;
    u32 ns = ((u32)d[8] << 8) | d[9];
    if(ns * 2 + 12 > n) ns = (n - 12) / 2;
    if(jit_have() > JIT - FRAME * 2) jit_r = jit_w - FRAME;      /* too far behind: drop to the newest */
    for(u32 i = 0; i < ns; i++){
        i16 s = (i16)((u16)d[12 + i * 2] | ((u16)d[12 + i * 2 + 1] << 8));
        jit[jit_w++ % JIT] = s;
    }
    call.rx_packets++;
}

/* ---- the public call controls ---- */
const tel_call_t *tel_call(void){ return &call; }

int tel_dial(const char *number){
    if(!inited) tel_init();
    if(call.state != TEL_IDLE && call.state != TEL_ENDED) return TEL_EBUSY;
    if(!net_up()) return TEL_ENOSERVICE;
    char d[TEL_NUM_MAX];
    digits_of(number, d, sizeof d);
    if(!d[0]) return TEL_EBADNUM;
    int ci = -1;
    u32 ip = route_for(number, &ci);
    if(!ip) return TEL_ENOROUTE;
    memset(&call, 0, sizeof call);
    call.state = TEL_DIALING;
    call.outgoing = 1;
    call.peer_ip = ip;
    call.began = timer_ticks();
    call.speaker = 0;
    call.contact = ci;
    ui_copy(call.number, d, sizeof call.number);
    const tel_contact_t *c = tel_contact(ci);
    if(c) ui_copy(call.name, c->name, sizeof call.name);
    dtmf_log[0] = 0;
    call_id = (u32)timer_ticks() ^ (ip << 3) ^ 0x5A17;
    audio_start();
    {
        char extra[TEL_NAME_MAX + TEL_NUM_MAX + 24];
        ui_copy(extra, "from=", sizeof extra);
        ui_cat(extra, tel_my_number());
        ui_cat(extra, " name=");
        ui_cat(extra, "Am-Droid ");
        ui_cat(extra, tel_my_number());
        sig_send(ip, "INVITE", extra);
    }
    last_invite = timer_ticks();
    gui_damage_all();
    return TEL_OK;
}

int tel_answer(void){
    if(call.state != TEL_INCOMING) return TEL_EBUSY;
    sig_send(call.peer_ip, "ACCEPT", "");
    call.state = TEL_ACTIVE;
    call.answered = timer_ticks();
    tone_stop();
    jit_reset();
    audio_start();
    mic_start();
    gui_damage_all();
    return TEL_OK;
}

int tel_reject(void){
    if(call.state != TEL_INCOMING) return TEL_EBUSY;
    sig_send(call.peer_ip, "REJECT", "");
    finish(TEL_END_LOCAL, TEL_LOG_IN);        /* declined: it is in the log with no duration */
    return TEL_OK;
}

int tel_hangup(void){
    if(call.state == TEL_IDLE || call.state == TEL_ENDED) return TEL_EBUSY;
    if(call.state == TEL_INCOMING) return tel_reject();
    sig_send(call.peer_ip, "BYE", "");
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
    sig_send(call.peer_ip, "HOLD", call.hold ? "on=1" : "on=0");
    gui_damage_all();
}

/* the two tones a keypad key really makes */
int tel_dtmf(char digit){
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
    if(call.state == TEL_ACTIVE){
        char extra[8] = "d= ";
        extra[2] = digit; extra[3] = 0;
        sig_send(call.peer_ip, "DTMF", extra);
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
    if(!net_up()) return -1;
    udp_bind(SIG_PORT, sig_in);
    udp_bind(AUD_PORT, aud_in);
    bound = 1;
    return 0;
}

void tel_tick(void){
    if(!inited) tel_init();
    u64 now = timer_ticks();
    if(net_up()){
        /* the network may have come up after tel_init(): bind the ports the first time it has */
        if(!bound){ udp_bind(SIG_PORT, sig_in); udp_bind(AUD_PORT, aud_in); bound = 1; }
        net_poll();                         /* nothing else drains the card while the GUI runs */
    }
    switch(call.state){
        case TEL_DIALING:
            if(now - last_invite >= INVITE_RETRY && now - call.began < DIAL_GIVEUP){
                char extra[TEL_NAME_MAX + TEL_NUM_MAX + 24];
                ui_copy(extra, "from=", sizeof extra);
                ui_cat(extra, tel_my_number());
                sig_send(call.peer_ip, "INVITE", extra);
                last_invite = now;
            }
            if(now - call.began >= DIAL_GIVEUP) finish(TEL_END_UNREACHABLE, TEL_LOG_OUT);
            break;
        case TEL_RINGING:
            if(now - call.began >= RING_TICKS){
                sig_send(call.peer_ip, "BYE", "");
                finish(TEL_END_NOANSWER, TEL_LOG_OUT);
            }
            break;
        case TEL_INCOMING:
            if(now - call.began >= RING_TICKS) finish(TEL_END_NOANSWER, TEL_LOG_MISSED);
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

void tel_flush(void){ tel_store_flush(); }
