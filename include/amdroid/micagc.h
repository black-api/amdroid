#ifndef AMDROID_MICAGC_H
#define AMDROID_MICAGC_H
/* Automatic volume for the microphone in a call: a quiet laptop microphone is lifted up to 16 times (+24 dB)
 * so the other side hears it, loud speech is never pushed into clipping, and silence (just the microphone's
 * own hiss) does not get louder. One call per 20 ms frame of 8 kHz samples. Pure arithmetic, tested on a PC
 * (tools/agctest). */
#include "amdroid/types.h"

#define MICAGC_UNITY   256       /* gains are in 1/256: 256 is 1x */
#define MICAGC_MAX     4096      /* 16x */
#define MICAGC_START   1024      /* a call starts at 4x: the Dell's microphone peaked at 1/40 of full scale when talking */
#define MICAGC_TARGET  8000      /* the peak speech is brought to */
#define MICAGC_CEIL    24000     /* the loudest a frame may come out, even on the first frame of a shout */
#define MICAGC_GATE    200       /* a frame whose peak is below this is hiss or a pause: the gain stays where it is */

typedef struct { int gain; } mic_agc_t;

void micagc_reset(mic_agc_t *a);

/* Changes the n samples in place; returns the gain used (1/256). */
int micagc_apply(mic_agc_t *a, i16 *x, int n);

#endif
