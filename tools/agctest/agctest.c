/* PC test of src/kernel/tel/micagc.c: quiet speech is lifted, loud speech never clips, hiss is left alone,
 * the gain moves smoothly. tools/agctest/run.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "amdroid/micagc.h"

static int checks, failed;
#define CHECK(c, ...) do { checks++; if(!(c)){ failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

#define FRAME 160
static long phase;
static void tone(i16 *f, double amp, double hz){      /* 8 kHz samples */
    for(int i = 0; i < FRAME; i++, phase++) f[i] = (i16)lrint(amp * sin(2 * M_PI * hz * phase / 8000.0));
}
static void noise(i16 *f, int amp){ for(int i = 0; i < FRAME; i++) f[i] = (i16)((rand() % (2 * amp + 1)) - amp); }
static int peak_of(const i16 *f){ int p = 0; for(int i = 0; i < FRAME; i++){ int v = abs(f[i]); if(v > p) p = v; } return p; }

static void t_quiet_speech(void){
    mic_agc_t a; micagc_reset(&a);
    CHECK(a.gain == MICAGC_START, "starts at 4x");
    i16 f[FRAME]; int out = 0;
    for(int n = 0; n < 50 * 6; n++){ tone(f, 1500, 300); micagc_apply(&a, f, FRAME); out = peak_of(f); }
    CHECK(out > 5500 && out < 9500, "after 6 s of quiet speech (peak 1500) the output peak is near the target: %d", out);
    CHECK(a.gain > 1024 && a.gain <= MICAGC_MAX, "gain rose above the start: %d", a.gain);
    micagc_reset(&a);
    for(int n = 0; n < 50 * 10; n++){ tone(f, 300, 300); micagc_apply(&a, f, FRAME); out = peak_of(f); }
    CHECK(a.gain == MICAGC_MAX && out > 4000, "a very quiet microphone gets at most 16x: gain %d, out %d", a.gain, out);
}
static void t_loud_never_clips(void){
    mic_agc_t a; micagc_reset(&a);
    i16 f[FRAME];
    for(int n = 0; n < 50 * 10; n++){ tone(f, 300, 300); micagc_apply(&a, f, FRAME); }      /* gain is now 16x */
    int worst = 0;
    for(int n = 0; n < 50; n++){                                                            /* then somebody shouts */
        tone(f, 20000, 250); micagc_apply(&a, f, FRAME);
        int p = peak_of(f); if(p > worst) worst = p;
    }
    CHECK(worst <= MICAGC_CEIL + 20, "the first loud frame is already held at the ceiling: %d", worst);
    CHECK(a.gain <= 256 * 24000 / 20000 + 2, "gain came down at once: %d", a.gain);
    tone(f, 32767, 100); micagc_apply(&a, f, FRAME);
    CHECK(peak_of(f) <= 32767 && a.gain == MICAGC_UNITY, "a signal already past the ceiling is left at 1x, never boosted: gain %d", a.gain);
}
static void t_hiss_untouched(void){
    mic_agc_t a; micagc_reset(&a);
    i16 f[FRAME];
    for(int n = 0; n < 50 * 30; n++){ noise(f, 100); micagc_apply(&a, f, FRAME); }
    CHECK(a.gain == MICAGC_START, "30 s of hiss (peak 100) leaves the gain alone: %d", a.gain);
    for(int n = 0; n < 50 * 5; n++){ tone(f, 1500, 300); micagc_apply(&a, f, FRAME); }
    int g = a.gain;
    for(int n = 0; n < 50 * 30; n++){ noise(f, 100); micagc_apply(&a, f, FRAME); }          /* a long pause after talking */
    CHECK(a.gain == g, "a pause keeps the gain: %d then %d", g, a.gain);
}
static void t_smooth(void){
    mic_agc_t a; micagc_reset(&a);
    i16 f[FRAME]; int prev = a.gain, maxup = 0, maxdown = 0;
    for(int n = 0; n < 50 * 20; n++){
        tone(f, n < 50 * 8 ? 400 : 2500, 300);                  /* quiet, then a normal-volume speaker */
        int g = micagc_apply(&a, f, FRAME);
        if(g - prev > maxup) maxup = g - prev;
        if(prev - g > maxdown) maxdown = prev - g;
        prev = g;
    }
    CHECK(maxup <= MICAGC_MAX / 32 + 1, "gain never rises by more than 1/32 a frame: %d", maxup);
    CHECK(a.gain >= 256 * 8000 / 2500 - 2 && a.gain < 1024, "ends near the gain a 2500 peak needs (about 3.2x): %d", a.gain);
}
static void t_random(void){
    mic_agc_t a; micagc_reset(&a);
    i16 f[FRAME];
    srand(7);
    int bad = 0, badg = 0;
    for(int n = 0; n < 20000; n++){
        int amp = rand() % 33000;
        for(int i = 0; i < FRAME; i++) f[i] = (i16)((rand() % (2 * amp + 1)) - amp);
        int g = micagc_apply(&a, f, FRAME);
        if(g < MICAGC_UNITY || g > MICAGC_MAX) badg++;
        for(int i = 0; i < FRAME; i++) if(f[i] < -32767) bad++;
    }
    CHECK(!bad && !badg, "20000 random frames: %d samples out of range, %d gains out of range", bad, badg);
}
static void t_unity(void){
    mic_agc_t a; a.gain = MICAGC_UNITY;
    i16 f[FRAME]; for(int i = 0; i < FRAME; i++) f[i] = (i16)(i * 100 - 8000);
    i16 g[FRAME]; memcpy(g, f, sizeof f);
    micagc_apply(&a, f, FRAME);        /* peak 7900: want 8000/7900 -> 256 unity */
    CHECK(a.gain == MICAGC_UNITY && !memcmp(f, g, sizeof f), "a normal-volume signal at unity passes unchanged");
}

int main(void){
    t_quiet_speech(); t_loud_never_clips(); t_hiss_untouched(); t_smooth(); t_random(); t_unity();
    printf("agctest: %d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
