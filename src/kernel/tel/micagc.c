/* micagc.c — automatic volume for the microphone in a call (see micagc.h). */
#include "amdroid/micagc.h"

void micagc_reset(mic_agc_t *a){ a->gain = MICAGC_START; }

int micagc_apply(mic_agc_t *a, i16 *x, int n){
    int peak = 0;
    for(int i = 0; i < n; i++){ int v = x[i] < 0 ? -x[i] : x[i]; if(v > peak) peak = v; }
    if(peak >= MICAGC_GATE){
        int want = (int)((i64)MICAGC_TARGET * MICAGC_UNITY / peak);
        if(want > MICAGC_MAX) want = MICAGC_MAX;
        if(want < MICAGC_UNITY) want = MICAGC_UNITY;
        if(want > a->gain){                                     /* too quiet: come up slowly (about 13 dB a second) */
            a->gain += a->gain / 32 + 1;
            if(a->gain > want) a->gain = want;
        } else if(want < a->gain){                              /* too loud */
            int lim = (int)((i64)MICAGC_CEIL * MICAGC_UNITY / peak);   /* the gain at which this frame would pass the ceiling */
            if(a->gain > lim) a->gain = lim;                    /* at once: no frame comes out louder than the ceiling */
            else { a->gain -= a->gain / 64 + 1; if(a->gain < want) a->gain = want; }   /* otherwise go down slowly */
        }
        if(a->gain < MICAGC_UNITY) a->gain = MICAGC_UNITY;
        if(a->gain > MICAGC_MAX) a->gain = MICAGC_MAX;
    }
    int g = a->gain;
    for(int i = 0; i < n; i++){
        i32 v = (i32)x[i] * g / MICAGC_UNITY;
        x[i] = (i16)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
    }
    return g;
}
