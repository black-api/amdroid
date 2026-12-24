/* mp3.c — the shared MP3 player (see include/amdroid/mp3.h).
 * minimp3 decodes frame by frame; each frame is resampled (linear interpolation) to
 * 48 kHz stereo and pushed into the HDA ring, soft-limited and scaled by the system
 * volume, exactly like every other sound in the OS. */
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include "amdroid/mp3.h"
#include "amdroid/hda.h"
#include "amdroid/ui.h"
#include <string.h>

static mp3dec_t dec;
static const u8 *src;
static u32 src_len, src_pos;
static int active, src_done;
static mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static short outbuf[2304 * 2];

static double soft(double x){
    double a = x < 0 ? -x : x;
    if(a <= 0.7) return x;
    double y = 0.7 + 0.3 * (1.0 - 1.0 / (1.0 + (a - 0.7)));
    return x < 0 ? -y : y;
}

int mp3_play(const u8 *data, u32 len){
    if(!data || len < 4) return -1;
    if(!hda_present()) return -1;
    if(active){                            /* replace whatever is playing */
        hda_stream_stop();
        active = 0;
    } else if(hda_stream_active()) return -1;   /* a call owns the speaker */
    mp3dec_init(&dec);
    src = data; src_len = len; src_pos = 0; src_done = 0;
    if(hda_stream_start() != 0) return -1;
    active = 1;
    mp3_pump();
    return active ? 0 : -1;
}

void mp3_stop(void){
    if(!active) return;
    active = 0;
    hda_stream_stop();
}

int mp3_playing(void){ return active; }
int mp3_progress(void){ return (active && src_len) ? (int)((u64)src_pos * 1000 / src_len) : (src_done ? 1000 : 0); }

void mp3_pump(void){
    if(!active) return;
    double vol = ui_prefs.volume / 100.0;
    for(;;){
        u32 pending = hda_stream_pending();            /* frames */
        if(pending > 48000 - 2304) break;              /* keep ~0.8 s buffered, never overrun the ring */
        if(src_pos >= src_len){ src_done = 1; break; }
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&dec, src + src_pos, (int)(src_len - src_pos), pcm, &info);
        if(info.frame_bytes > 0) src_pos += (u32)info.frame_bytes;
        else if(src_pos < src_len) src_pos++;          /* resync past a damaged byte */
        if(samples <= 0){
            if(src_pos >= src_len){ src_done = 1; break; }
            continue;
        }
        int hz = info.hz > 0 ? info.hz : 44100;
        int chans = info.channels == 2 ? 2 : 1;
        int n_out = samples * 48000 / hz;
        if(n_out > 2304) n_out = 2304;
        for(int i = 0; i < n_out; i++){
            double sp = (double)i * hz / 48000.0;
            int j = (int)sp;
            if(j > samples - 2) j = samples - 2;
            if(j < 0) j = 0;
            double fr = sp - j;
            for(int c = 0; c < 2; c++){
                int ch = c < chans ? c : 0;
                double v = pcm[j * chans + ch] * (1.0 - fr) + pcm[(j + 1) * chans + ch] * fr;
                v = soft(v / 32768.0 * vol) * 32767.0;
                outbuf[i * 2 + c] = (short)(v < -32768 ? -32768 : v > 32767 ? 32767 : (int)v);
            }
        }
        u32 written = hda_stream_write(outbuf, (u32)n_out * 4);
        if(written < (u32)n_out * 4) break;            /* ring full; the next pump continues */
    }
    if(src_done && active && hda_stream_pending() < 2400){
        active = 0;
        hda_stream_stop();
    }
}
