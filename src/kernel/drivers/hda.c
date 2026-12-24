/* hda.c — Intel High Definition Audio driver (output only).
 *
 * Steps: reset the controller, discover the codec's widgets with the
 * immediate command interface, find a DAC wired to a line/speaker/headphone
 * pin, set up one output stream with a buffer descriptor list, and play PCM. */
#include "amdroid/hda.h"
#include "amdroid/hdapath.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/pmm.h"
#include "amdroid/kmath.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include "amdroid/types.h"
#include <string.h>
#include <stdint.h>

/* controller registers (offsets from BAR0) */
#define GCAP     0x00
#define GCTL     0x08
#define STATESTS 0x0E
#define ICOI     0x60
#define ICII     0x64
#define ICS      0x68
#define SD_BASE  0x80
#define SD_SIZE  0x20
/* stream descriptor fields */
#define SDCTL 0x00
#define SDSTS 0x03
#define SDCBL 0x08
#define SDLVI 0x0C
#define SDFMT 0x12
/* stream format values: bit14=0 is the 48 kHz family, bits[13:11]/[10:8] are the rate multiplier/divisor
 * (0/0 = x1), bits[6:4] is bits-per-sample (001 = 16-bit, 100 = 32-bit), bits[3:0] is channels-1.
 * 48 kHz/16-bit/stereo is therefore 0x0011 and mono 0x0010. */
#define SDBDPL 0x18
#define SDBDPU 0x1C

#define BUF_BYTES 4096           /* one page per buffer */
#define RATE 48000
#define CHANNELS 2

static volatile u8 *mmio;
static int ready;
static int codec_cad;           /* codec address on the link (usually 0) */
void hda_capture_stop(void);
static int dac_nid, pin_nid;
static int adc_nid, mic_nid;     /* capture: an input converter and an input pin */
static int first_w, count_w;         /* the widgets of the audio function group */
static int afg_nid;              /* the audio function group (its amplifier capabilities are the defaults) */
static hda_in_path_t in_best;    /* the way the microphone is wired: converter, mixers/selectors, pin */
static hda_in_path_t in_all[8];  /* every way found (for the "hda" command) */
static int in_found;             /* how many ways were found */
static hda_out_pin_t out_best;   /* the output pin the speaker plays through */
static hda_out_pin_t out_all[8]; /* every output found (for the "hda" command) */
static int out_found;
static int cap_mono;             /* the input converter is mono: it records 16-bit mono, which we make stereo */
static u32 *cbdl;
static u8 *cbuf[200];

static int stream_index;        /* first output stream descriptor */
static u32 *bdl;                /* buffer descriptor list (physical == virtual) */
static u32 *bufs[64];
static int nbufs;
static int streaming;           /* defined with the ring further down */

static inline u32 rd32(u32 off){ return *(volatile u32*)(mmio + off); }
static inline u16 rd16(u32 off){ return *(volatile u16*)(mmio + off); }
static inline u8  rd8(u32 off){ return *(volatile u8*)(mmio + off); }
static inline void wr32(u32 off, u32 v){ *(volatile u32*)(mmio + off) = v; }
static inline void wr16(u32 off, u16 v){ *(volatile u16*)(mmio + off) = v; }
static inline void wr8(u32 off, u8 v){ *(volatile u8*)(mmio + off) = v; }

/* immediate command interface: send one verb, read back the response */
static int send(u32 cmd){
    int t;
    for(t = 0; t < 100000 && (rd16(ICS) & 1); t++) ;
    if(t == 100000) return -1;
    wr16(ICS, 0x2);                 /* clear IRV */
    wr32(ICOI, cmd);
    wr16(ICS, 0x1);                 /* ICB: start */
    for(t = 0; t < 100000; t++){
        u16 s = rd16(ICS);
        if((s & 0x2) && !(s & 0x1)) return (int)rd32(ICII);
    }
    return -1;
}

/* 12-bit verb with an 8-bit payload */
static u32 cmd12(int nid, u32 verb12, u32 payload){
    return ((u32)codec_cad << 28) | ((u32)nid << 20) | (verb12 << 8) | (payload & 0xFF);
}
/* 4-bit verb with a 16-bit payload (set format and amplifier gain) */
static u32 cmd4(int nid, u32 verb4, u32 payload){
    return ((u32)codec_cad << 28) | ((u32)nid << 20) | (verb4 << 16) | (payload & 0xFFFF);
}
static u32 get_param(int nid, u32 param){
    return (u32)send(cmd12(nid, 0xF00, param));
}

static int widget_type(int nid){ return (int)((get_param(nid, 0x09) >> 20) & 0xF); }

/* the codec as hdapath.c sees it */
static u32 codec_verb(void *ctx, int nid, u32 verb, u32 payload){
    (void)ctx;
    return (u32)send(cmd12(nid, verb, payload));
}
static u32 amp_caps(int nid, u32 wcaps, int out){
    if(wcaps & 8){                                                /* the widget has its own amplifier capabilities */
        u32 c = get_param(nid, out ? 0x12 : 0x0D);
        if(c != HDA_NO_ANSWER && c) return c;
    }
    u32 c = get_param(afg_nid, out ? 0x12 : 0x0D);                /* otherwise the function group's */
    return c == HDA_NO_ANSWER ? 0 : c;
}

/* Programs the way found to the microphone: power, which input each converter/selector listens to, every
 * amplifier on the way unmuted (at 0 dB, with a little gain on the converter and the pin's boost), and the pin
 * turned into an input with a bias voltage for an electret microphone. */
static void program_input(const hda_in_path_t *p){
    for(int i = 0; i < p->hops; i++){
        int nid = p->hop[i].nid, t = p->hop[i].type;
        u32 wc = get_param(nid, 0x09);
        if(wc == HDA_NO_ANSWER) wc = 0;
        send(cmd12(nid, 0x705, 0));                               /* powered up */
        if(i < p->hops - 1){
            if(t == 1 || t == 3) send(cmd12(nid, 0x701, (u32)p->hop[i].sel));       /* listen to the next widget on the way */
            if(wc & 2){                                           /* the input amplifier for that connection */
                int g = hda_amp_gain_for_db(amp_caps(nid, wc, 0), t == 1 ? 6 : 0);
                send(cmd4(nid, 0x3, 0x7000u | ((u32)(p->hop[i].sel & 0xF) << 8) | (u32)g));
            }
            if(wc & 4){                                           /* and the output amplifier */
                int g = hda_amp_gain_for_db(amp_caps(nid, wc, 1), 0);
                send(cmd4(nid, 0x3, 0xB000u | (u32)g));
            }
        }
    }
    int pin = p->pin;
    u32 pwc = get_param(pin, 0x09), pc = get_param(pin, 0x0C);
    if(pwc == HDA_NO_ANSWER) pwc = 0;
    if(pc == HDA_NO_ANSWER) pc = 0;
    u32 ctl = 0x20;                                               /* input enable */
    if(p->dev == 0xA && !p->digital){                             /* bias for an electret microphone: 80%, else 50%, else 100% */
        if((pc >> 10) & 1) ctl |= 2; else if((pc >> 9) & 1) ctl |= 1; else if((pc >> 11) & 1) ctl |= 3;
    }
    send(cmd12(pin, 0x707, ctl));
    if(pwc & 4){                                                  /* the pin's own amplifier is the microphone boost */
        int g = hda_amp_gain_for_db(amp_caps(pin, pwc, 1), p->dev == 0xA ? 10 : 0);
        send(cmd4(pin, 0x3, 0xB000u | (u32)g));
    }
    adc_nid = p->hop[0].nid; mic_nid = pin;
    u32 awc = get_param(adc_nid, 0x09);
    cap_mono = awc != HDA_NO_ANSWER && !(awc & 1);
}

/* Default DAC attenuation in dB. Dell's 92HD93 integrates the Class-D speaker amp (BTL, up to +16.5 dB
 * of internal gain) and Linux leaves the DAC amp at -20..-33 dB in working sessions; the old driver put
 * both DAC and pin at 0 dB, overdriving the stage into a steady flutter. Keep the pin amp at 0 dB and
 * put all the headroom in the DAC, as a working setup does. */
static int dac_gain_db = -24;

/* Opens the way to an output pin: power, 48 kHz 16-bit stereo on the converter, DAC amp at the safe
 * default, the pin amp at 0 dB, and the pin as an output with EAPD on. */
static void program_output(int dac, int pin){
    if(afg_nid >= 0) send(cmd12(afg_nid, 0x705, 0));              /* function group powered up (it may have slept since init) */
    send(cmd12(dac, 0x705, 0));                                   /* powered up */
    send(cmd12(pin, 0x705, 0));
    send(cmd4(dac, 0x2, 0x0011));                                 /* 48 kHz, 16-bit, 2 channels */
    u32 dwc = get_param(dac, 0x09), pwc = get_param(pin, 0x09);
    if(dwc == HDA_NO_ANSWER) dwc = 0;
    if(pwc == HDA_NO_ANSWER) pwc = 0;
    int dg = hda_amp_gain_for_db(amp_caps(dac, dwc, 1), dac_gain_db);
    int pg = hda_amp_gain_for_db(amp_caps(pin, pwc, 1), 0);
    /* the payload has an index for codecs with several outputs and left/right bits for stereo ones: write
     * every form, so whichever way this codec is built the amplifier ends up unmuted at 0 dB */
    for(int idx = 0; idx < 2; idx++){
        send(cmd4(dac, 0x3, 0x8000u | ((u32)idx << 8) | (u32)dg));
        send(cmd4(pin, 0x3, 0x8000u | ((u32)idx << 8) | (u32)pg));
    }
    send(cmd4(dac, 0x3, 0x8000u | 0x2000u | (u32)dg));            /* left */
    send(cmd4(pin, 0x3, 0x8000u | 0x2000u | (u32)pg));
    send(cmd4(dac, 0x3, 0x8000u | 0x1000u | (u32)dg));            /* right */
    send(cmd4(pin, 0x3, 0x8000u | 0x1000u | (u32)pg));  /* right (0x1000=RIGHT, 0x2000=LEFT, 0x4000=INPUT) */
    /* Pin control: bit6 = OUT enable (0x40), bit7 = headphone amplifier (0x80).
     * Only the jack headphones get the HP bit; the internal BTL speaker must be OUT only (0x40),
     * else it is driven as a headphone output, which produces a thin squeaky/futtering tone.
     * EAPD is a different verb (0x70c), not a pin-control bit. */
    send(cmd12(pin, 0x707, out_best.dev == 2 ? 0xC0 : 0x40));
    /* IDT 92HD93 (the E6430's codec): the verbs Linux's sigmatel driver sends for this family,
     * none of which we sent -- the AFG EAPD bit2 puts the integrated BTL amp under power-state
     * control ("power state controls amps"), the per-pin EAPD verb enables this output's EAPD,
     * and the AnaPort power-map (bit set = port powered down) explicitly powers every port.
     * Without them the speaker stage can stay asleep after the codec idles: the first tone
     * after boot came out silent, the next ones audible. Gated on the codec vendor so other
     * codecs (and QEMU's) are untouched. */
    if(afg_nid >= 0 && (get_param(0, 0x00) >> 16) == 0x111d){
        send(cmd12(afg_nid, 0x70c, 1 << 2));                      /* SET_EAPD: power state controls amps */
        send(cmd12(pin, 0x70c, 0x02));                            /* this pin's EAPD on */
        send(cmd12(afg_nid, 0x7ec, 0));                           /* power-map: every port powered */
    }
}

/* Sets the DAC amplifier gain in dB (pin amp stays at 0 dB), for the shell's `hda gain` sweep. */
int hda_out_gain_db(int db){
    if(!ready && hda_init() != 0) return -1;
    if(db < -48) db = -48;
    if(db > 0) db = 0;
    dac_gain_db = db;
    u32 dwc = get_param(dac_nid, 0x09), pwc = get_param(pin_nid, 0x09);
    if(dwc == HDA_NO_ANSWER) dwc = 0;
    if(pwc == HDA_NO_ANSWER) pwc = 0;
    int dg = hda_amp_gain_for_db(amp_caps(dac_nid, dwc, 1), db);
    int pg = hda_amp_gain_for_db(amp_caps(pin_nid, pwc, 1), 0);
    for(int idx = 0; idx < 2; idx++){
        send(cmd4(dac_nid, 0x3, 0x8000u | ((u32)idx << 8) | (u32)dg));
        send(cmd4(pin_nid, 0x3, 0x8000u | ((u32)idx << 8) | (u32)pg));
    }
    send(cmd4(dac_nid, 0x3, 0x8000u | 0x2000u | (u32)dg));            /* left */
    send(cmd4(pin_nid, 0x3, 0x8000u | 0x2000u | (u32)pg));
    send(cmd4(dac_nid, 0x3, 0x8000u | 0x1000u | (u32)dg));            /* right */
    send(cmd4(pin_nid, 0x3, 0x8000u | 0x1000u | (u32)pg));
    return 0;
}

int hda_init(void){
    if(ready) return 0;
    pci_dev_t *d = pci_find_class(0x04, 0x03);       /* multimedia / audio */
    if(!d){ console_puts("[hda] no audio controller\n"); return -1; }
    pci_enable(d);
    u64 base = pci_bar_base(d, 0);
    if(!base){ console_puts("[hda] no memory BAR\n"); return -1; }
    vmm_map_region(base, base, 0x4000);
    mmio = (volatile u8*)(unsigned long)base;

    /* reset the controller, then wait for it to come out of reset */
    wr32(GCTL, 0);
    for(int t = 0; t < 1000000 && (rd32(GCTL) & 1); t++) ;
    wr32(GCTL, 1);
    for(int t = 0; t < 1000000 && !(rd32(GCTL) & 1); t++) ;
    timer_sleep(5);
    if(!(rd32(GCTL) & 1)){ console_puts("[hda] controller did not start\n"); return -1; }

    /* wait for a codec to announce itself */
    u16 st = 0;
    for(int t = 0; t < 1000000 && !st; t++) st = rd16(STATESTS);
    if(!st){ console_puts("[hda] no codec\n"); return -1; }
    codec_cad = 0;
    while(!((st >> codec_cad) & 1) && codec_cad < 15) codec_cad++;
    wr16(STATESTS, st);

    /* the audio function group is the root's sub-node; its widgets follow it */
    u32 root = get_param(0, 0x04);
    int fg_start = (int)((root >> 16) & 0xFF), fg_count = (int)(root & 0xFF);
    int afg = -1;
    for(int n = fg_start; n < fg_start + fg_count; n++)
        if((get_param(n, 0x05) & 0xFF) == 0x01){ afg = n; break; }
    if(afg < 0){ console_puts("[hda] no audio function group\n"); return -1; }
    afg_nid = afg;
    send(cmd12(afg, 0x705, 0));       /* power up */
    u32 wn = get_param(afg, 0x04);
    int w_start = (int)((wn >> 16) & 0xFF), w_count = (int)(wn & 0xFF);
    first_w = w_start; count_w = w_count;

    /* an output converter behind a pin: the built-in speaker, a jack with something in it, or line out */
    dac_nid = -1; pin_nid = -1;
    out_found = hda_find_output(codec_verb, 0, w_start, w_count, &out_best, out_all, 8);
    if(out_found <= 0 || out_best.nid < 0){ console_puts("[hda] no output path\n"); return -1; }
    dac_nid = out_best.dac; pin_nid = out_best.nid;

    /* the first output stream descriptor comes after the input streams */
    u16 gcap = rd16(GCAP);
    int iss = (gcap >> 8) & 0xF;
    stream_index = iss;

    /* power, format, amplifiers, EAPD */
    program_output(dac_nid, pin_nid);

    /* capture path: walk from every input converter, through mixers and selectors, to a microphone pin */
    adc_nid = -1; mic_nid = -1; in_found = 0; cap_mono = 0;
    if(((rd16(GCAP) >> 8) & 0xF) > 0){
        in_found = hda_find_input(codec_verb, 0, w_start, w_count, &in_best, in_all, 8);
        if(in_found > 0){
            program_input(&in_best);
            cbdl = pmm_alloc_page();
            if(cbdl) memset(cbdl, 0, 4096);
            console_printf("[hda] microphone: converter %d, pin %d (%s%s), %d way%s found\n", adc_nid, mic_nid,
                           in_best.fixed ? "built in" : in_best.plugged == 1 ? "plugged in" : "jack",
                           in_best.digital ? ", digital" : "", in_found, in_found == 1 ? "" : "s");
        } else console_puts("[hda] no microphone found (try the hda command)\n");
    }

    /* buffers and the buffer descriptor list (one page-sized buffer each) */
    bdl = pmm_alloc_page();
    if(!bdl){ console_puts("[hda] out of memory\n"); return -1; }
    memset(bdl, 0, 4096);
    console_printf("[hda] codec %d, DAC %d, pin %d, stream %d\n", codec_cad, dac_nid, pin_nid, stream_index);
    ready = 1;
    return 0;
}

/* ---- capture: input stream 0 runs over a ring of CRING one-page buffers; the caller
 * drains it with hda_capture_read faster than the ring fills (CRING pages = 1.36 s). ---- */
#define CRING 64
static u32 cap_pos;          /* bytes of the ring already handed out */
static int capturing;

int hda_mic_present(void){ return (ready || hda_init() == 0) && adc_nid >= 0 && cbdl; }

int hda_capture_start(void){
    if(!ready && hda_init() != 0) return -1;
    if(adc_nid < 0 || !cbdl) return -1;
    if(capturing) hda_capture_stop();
    for(u32 i = 0; i < CRING; i++){
        if(!cbuf[i]) cbuf[i] = pmm_alloc_page();
        if(!cbuf[i]) return -1;
        memset(cbuf[i], 0, BUF_BYTES);
        cbdl[i*4+0] = (u32)(unsigned long)cbuf[i];
        cbdl[i*4+1] = 0;
        cbdl[i*4+2] = BUF_BYTES;
        cbdl[i*4+3] = 0;
    }
    u32 sd = SD_BASE;                             /* input stream 0 */
    wr8(sd + SDCTL, 0);
    for(int t = 0; t < 100000 && (rd8(sd + SDCTL) & 2); t++) ;
    wr8(sd + SDCTL, 1);                           /* stream reset */
    for(int t = 0; t < 100000 && !(rd8(sd + SDCTL) & 1); t++) ;
    wr8(sd + SDCTL, 0);
    for(int t = 0; t < 100000 && (rd8(sd + SDCTL) & 1); t++) ;
    wr8(sd + SDSTS, 0x1C);                        /* clear status bits */
    wr32(sd + SDBDPL, (u32)(unsigned long)cbdl);
    wr32(sd + SDBDPU, 0);
    wr32(sd + SDCBL, CRING * BUF_BYTES);
    wr16(sd + SDLVI, (u16)(CRING - 1));
    wr16(sd + SDFMT, cap_mono ? 0x0010 : 0x0011);                       /* 48 kHz, 16-bit, 2 channels (1 for a mono converter) */
    send(cmd4(adc_nid, 0x2, cap_mono ? 0x0010 : 0x0011));               /* the converter must use the same format */
    send(cmd12(adc_nid, 0x706, (2 << 4) | 0));    /* stream tag 2, channel 0 */
    wr8(sd + SDCTL + 2, (u8)(2 << 4));
    cap_pos = 0;
    capturing = 1;
    wr8(sd + SDCTL, 0x2);                         /* run */
    return 0;
}

/* Copies the stereo frames captured since the last call (at most max) into out; returns the count. */
u32 hda_capture_read(int16_t *out, u32 max_frames){
    if(!capturing) return 0;
    u32 bpf = cap_mono ? 2 : 4;                   /* bytes per frame as the converter writes them */
    u32 ring = CRING * BUF_BYTES;
    u32 lpib = *(volatile u32 *)(mmio + SD_BASE + 0x04) % ring;
    u32 have = (lpib + ring - cap_pos) % ring;    /* bytes ready */
    u32 bytes = have & ~(bpf - 1);
    if(bytes > max_frames * bpf) bytes = max_frames * bpf;
    u8 *d = (u8 *)out;
    for(u32 done = 0; done < bytes; ){
        u32 page = cap_pos / BUF_BYTES, in = cap_pos % BUF_BYTES, take = BUF_BYTES - in;
        if(take > bytes - done) take = bytes - done;
        if(cap_mono) hda_mono_to_stereo((const int16_t *)(cbuf[page] + in), (int16_t *)(d + done * 2), take / 2);   /* each 2-byte frame becomes 4 bytes */
        else memcpy(d + done, cbuf[page] + in, take);
        done += take; cap_pos = (cap_pos + take) % ring;
    }
    return bytes / bpf;
}

void hda_capture_stop(void){
    if(!capturing) return;
    wr8(SD_BASE + SDCTL, 0);
    capturing = 0;
}

/* Records ms milliseconds of 16-bit stereo 48 kHz audio into out (ms*192 bytes).
 * Returns 0 on success; *frames gets the number of stereo frames. */
int hda_record(int ms, int16_t *out, u32 *frames){
    if(hda_capture_start() != 0) return -1;
    u32 want = (u32)((u64)RATE * (u32)ms / 1000), n = 0;
    u64 until = timer_ticks() + (u32)ms / 10 + 100;
    while(n < want && timer_ticks() < until){
        n += hda_capture_read(out + n * 2, want - n);
        timer_sleep(10);
    }
    hda_capture_stop();
    *frames = n;
    return 0;
}

/* fills the buffers with a sine tone, with a short fade in/out and two pages of trailing silence,
 * then starts the stream. The fade and the silence keep the start/stop from making a click or pop. */
int hda_play_tone(int hz, int ms){
    if(!ready && hda_init() != 0) return -1;
    if(streaming) return -1;                      /* a call owns the output stream; do not cut it off */
    int frames = RATE * ms / 1000;
    int total_bytes = frames * CHANNELS * 2;
    int nb = (total_bytes + BUF_BYTES - 1) / BUF_BYTES;
    if(nb > 62) nb = 62;
    if(nb <= 0) return -1;
    int total = nb + 2;                            /* two silent pages after the tone */
    for(int i = nbufs; i < total; i++){
        bufs[i] = pmm_alloc_page();
        if(!bufs[i]) return -1;
    }
    if(total > nbufs) nbufs = total;
    /* sine samples: 18000 of 32767 (-5 dB), with a 10 ms fade at each end. */
    int fade = RATE * 10 / 1000;
    int sample = 0;
    for(int b = 0; b < total; b++){
        int16_t *p = (int16_t*)bufs[b];
        for(int i = 0; i < BUF_BYTES / 2; i += 2){
            double v = 0.0;
            if(sample < frames && b < nb){
                double env = 1.0;
                if(sample < fade) env = (double)sample / fade;
                else if(sample >= frames - fade) env = (double)(frames - sample) / fade;
                v = 18000.0 * env * ksin(2.0 * 3.14159265358979 * hz * (double)sample / RATE);
            }
            p[i] = (int16_t)v; p[i+1] = (int16_t)v;
            sample++;
        }
        bdl[b*4 + 0] = (u32)(unsigned long)bufs[b];
        bdl[b*4 + 1] = 0;
        bdl[b*4 + 2] = BUF_BYTES;
        bdl[b*4 + 3] = 0;
    }
    /* fresh power/amps/EAPD for every tone, exactly like a stream start: the codec may have
     * slept since init, and a tone that finds it asleep is silent (the first `hda out`) */
    if(dac_nid >= 0 && pin_nid >= 0) program_output(dac_nid, pin_nid);
    u32 sd = SD_BASE + (u32)stream_index * SD_SIZE;
    /* stop, reset the stream */
    wr8(sd + SDCTL, 0);
    wr8(sd + SDCTL, 1);
    for(int t = 0; t < 100000 && !(rd8(sd + SDCTL) & 1); t++) ;
    wr8(sd + SDCTL, 0);
    for(int t = 0; t < 100000 && (rd8(sd + SDCTL) & 1); t++) ;
    wr32(sd + SDBDPL, (u32)(unsigned long)bdl);
    wr32(sd + SDBDPU, 0);
    wr32(sd + SDCBL, (u32)(total * BUF_BYTES));
    wr16(sd + SDLVI, (u16)(total - 1));
    wr16(sd + SDFMT, 0x0011);
    /* stream 1 on channel 0 for the DAC; the stream number sits in SDCTL bits 20-23 */
    send(cmd12(dac_nid, 0x706, (1 << 4) | 0));
    wr8(sd + SDCTL + 2, (u8)(1 << 4));          /* stream tag 1 (bits 20-23) */
    wr8(sd + SDCTL, 0x2);                       /* run */
    /* The controller loops the descriptor list while RUN stays set. Stop shortly after the tone so
     * the DMA is already in the trailing silence: cutting RUN mid-waveform is what makes the "spike". */
    if(ms > 0) timer_sleep((u32)ms + 40);
    hda_stop_output();
    return 0;
}

/* Silences the output stream. A tone is not a "stream" to tel, so this must not clear that flag. */
void hda_stop_output(void){
    if(!ready) return;
    wr8(SD_BASE + (u32)stream_index * SD_SIZE + SDCTL, 0);   /* clear RUN (and RESET) */
}

int hda_output_count(void){ return out_found > 8 ? 8 : out_found; }
int hda_output_pin(int i){ return i >= 0 && i < 8 ? out_all[i].nid : -1; }

/* Plays a tone through one output pin, re-programming that way first, so a pin the driver did not choose can
 * be tried without a reboot. pin 0 means the one in use. Returns 0 on success. */
int hda_out_test(int pin, int hz, int ms){
    if(!ready && hda_init() != 0) return -1;
    if(!pin) pin = pin_nid;
    int dac = -1;
    for(int i = 0; i < out_found && i < 8; i++) if(out_all[i].nid == pin) dac = out_all[i].dac;
    if(dac < 0) return -1;
    if(dac != dac_nid || pin != pin_nid){          /* switching path re-programs it (at the DAC default) */
        dac_nid = dac; pin_nid = pin;
        program_output(dac, pin);
    }                                              /* the same path keeps a gain set by hda gain */
    return hda_play_tone(hz, ms);
}

/* ---- streaming: a ring the controller plays in a loop; the caller keeps it filled ----
 * 64 pages = 256 KB, about 1.4 s of 48 kHz 16-bit stereo. The hardware's position in
 * the ring (LPIB) says how far it has played, which also serves as the audio clock. */
#define SDLPIB 0x04
#define RING_PAGES 64
#define RING_BYTES (RING_PAGES * BUF_BYTES)
static u8 *ring[RING_PAGES];
static u32 ring_w = 0;            /* where the next byte goes */
static u64 ring_written = 0;      /* bytes written since start */
static int streaming = 0;

static u32 stream_sd(void){ return SD_BASE + (u32)stream_index * SD_SIZE; }

int hda_stream_start(void){
    if(!ready && hda_init() != 0) return -1;
    /* the same output programming the Settings test tone uses (DAC at the stored gain, pin at
     * 0 dB, right EAPD forms): a stream must never play through whatever gains an earlier test
     * left behind, which is exactly how the tone stayed clean while streams glitched */
    if(dac_nid >= 0 && pin_nid >= 0) program_output(dac_nid, pin_nid);
    for(int i = 0; i < RING_PAGES; i++){
        if(!ring[i]){ ring[i] = pmm_alloc_page(); if(!ring[i]) return -1; }
        memset(ring[i], 0, BUF_BYTES);
        bdl[i*4 + 0] = (u32)(unsigned long)ring[i];
        bdl[i*4 + 1] = 0;
        bdl[i*4 + 2] = BUF_BYTES;
        bdl[i*4 + 3] = 0;
    }
    u32 sd = stream_sd();
    wr8(sd + SDCTL, 0);
    wr8(sd + SDCTL, 1);
    for(int t = 0; t < 100000 && !(rd8(sd + SDCTL) & 1); t++) ;
    wr8(sd + SDCTL, 0);
    for(int t = 0; t < 100000 && (rd8(sd + SDCTL) & 1); t++) ;
    wr32(sd + SDBDPL, (u32)(unsigned long)bdl);
    wr32(sd + SDBDPU, 0);
    wr32(sd + SDCBL, RING_BYTES);
    wr16(sd + SDLVI, RING_PAGES - 1);
    wr16(sd + SDFMT, 0x0011);                       /* 48 kHz, 16-bit, stereo */
    send(cmd12(dac_nid, 0x706, (1 << 4) | 0));
    wr8(sd + SDCTL + 2, (u8)(1 << 4));
    ring_w = 0; ring_written = 0;
    wr8(sd + SDCTL, 0x2);                           /* run */
    streaming = 1;
    return 0;
}

/* bytes written but not played yet */
static u32 ring_pending(void){
    u32 lpib = rd32(stream_sd() + SDLPIB) % RING_BYTES;
    return (ring_w + RING_BYTES - lpib) % RING_BYTES;
}

/* Copies up to bytes of 48 kHz 16-bit stereo PCM into the ring; returns how many fit. */
u32 hda_stream_write(const void *pcm, u32 bytes){
    if(!streaming) return 0;
    u32 room = RING_BYTES - ring_pending() - 64;      /* never catch up with the player */
    if(room > RING_BYTES) room = 0;
    if(bytes > room) bytes = room;
    bytes &= ~3u;                                    /* whole frames */
    const u8 *src = pcm;
    for(u32 done = 0; done < bytes; ){
        u32 page = ring_w / BUF_BYTES, in = ring_w % BUF_BYTES;
        u32 take = BUF_BYTES - in;
        if(take > bytes - done) take = bytes - done;
        memcpy(ring[page] + in, src + done, take);
        done += take;
        ring_w = (ring_w + take) % RING_BYTES;
    }
    ring_written += bytes;
    return bytes;
}

/* Space for more PCM right now, in bytes. */
u32 hda_stream_room(void){
    if(!streaming) return 0;
    u32 room = RING_BYTES - ring_pending() - 64;
    return room > RING_BYTES ? 0 : room & ~3u;
}

/* Bytes the speaker has actually played since hda_stream_start (the audio clock). */
u64 hda_stream_played(void){
    if(!streaming) return 0;
    u32 p = ring_pending();
    return ring_written > p ? ring_written - p : 0;
}

void hda_stream_stop(void){
    if(!streaming) return;
    wr8(stream_sd() + SDCTL, 0);
    streaming = 0;
}

u32 hda_stream_pending(void){ return streaming ? ring_pending() / 4 : 0; }   /* frames written, not played yet */
int hda_stream_active(void){ return streaming; }

int hda_present(void){ return ready || hda_init() == 0; }

/* ---- the "hda" command: what the codec is made of, and how the microphone is wired ---- */
static const char *wname(int t){
    switch(t){ case 0: return "out"; case 1: return "in "; case 2: return "mix"; case 3: return "sel"; case 4: return "pin";
               case 5: return "pwr"; case 6: return "vol"; case 7: return "bep"; default: return "???"; }
}
static const char *out_dev_name(int dev){ return dev == 1 ? "speaker" : dev == 2 ? "headphones" : "line out"; }
static void say_conns(int nid){
    int c[HDA_MAXCONN];
    int n = hda_conn_list(codec_verb, 0, nid, c, HDA_MAXCONN);
    if(n) console_puts(" <-");
    for(int i = 0; i < n; i++) console_printf(" %x", c[i]);
}
void hda_dump(int widgets){
    if(!ready && hda_init() != 0){ console_puts("hda: no sound card\n"); return; }
    console_printf("codec %d: id %08x, function group %x, widgets %x-%x\n", codec_cad, get_param(0, 0x00), afg_nid, first_w, first_w + count_w - 1);
    console_printf("speaker: DAC %x, pin %x (%s%s)\n", dac_nid, pin_nid, out_dev_name(out_best.dev),
                   out_best.fixed ? ", built in" : out_best.plugged == 1 ? ", plugged in" : out_best.plugged == 0 ? ", empty" : "");
    for(int i = 0; i < out_found && i < 8; i++){
        const hda_out_pin_t *o = &out_all[i];
        console_printf("  out %d: pin %x dac %x %s score %d%s%s\n", i + 1, o->nid, o->dac, out_dev_name(o->dev), o->score,
                       o->nid == pin_nid ? " <- using" : "", o->fixed ? " built in" : o->plugged == 1 ? " plugged" : o->plugged == 0 ? " empty" : "");
    }
    if(adc_nid < 0) console_printf("microphone: none (%d input paths)\n", in_found);
    else{
        console_printf("microphone: %d way%s; using", in_found, in_found == 1 ? "" : "s");
        for(int i = 0; i < in_best.hops; i++) console_printf(" %s%x", i ? "> " : "", in_best.hop[i].nid);
        console_printf(" (%s%s, %s)\n", in_best.fixed ? "built in" : in_best.plugged == 1 ? "jack, plugged in" : in_best.plugged == 0 ? "jack, empty" : "jack",
                       in_best.digital ? ", digital" : "", cap_mono ? "mono converter" : "stereo converter");
    }
    for(int i = 0; i < in_found && i < 8; i++){
        const hda_in_path_t *p = &in_all[i];
        console_printf("  way %d: pin %x cfg %08x score %d%s%s\n", i + 1, p->pin, p->defcfg, p->score,
                       p->fixed ? " built in" : p->plugged == 1 ? " plugged" : p->plugged == 0 ? " empty" : "", p->digital ? " digital" : "");
    }
    if(!widgets){ console_puts("(hda all: lists every widget)\n"); return; }
    for(int n = first_w; n < first_w + count_w; n++){
        int t = hda_wtype(codec_verb, 0, n);
        console_printf("%2x %s w=%05x", n, wname(t), get_param(n, 0x09) & 0xFFFFF);
        if(t == 4) console_printf(" cfg=%08x pc=%05x", (u32)send(cmd12(n, 0xF1C, 0)), get_param(n, 0x0C) & 0xFFFFF);
        say_conns(n);
        console_putc('\n');
    }
}
