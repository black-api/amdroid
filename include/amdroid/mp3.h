#ifndef AMDROID_MP3_H
#define AMDROID_MP3_H
/* The one MP3 decoder/player every surface shares: the Music app, Fuss programs
 * (mp3_play/mp3_pump/mp3_stop builtins), the Browser's audio and App Store app-page
 * trailers all feed this. Decoding is minimp3 (src/kernel/mp3/minimp3.h, public
 * domain), resampled to the 48 kHz stereo the HDA stream wants, through the same
 * output programming as the Settings test tone. One stream at a time — the speaker
 * is one — and a new play() replaces the old one. The caller keeps the data alive
 * until playback ends (mp3_playing() == 0). */
#include "amdroid/types.h"

int  mp3_play(const u8 *data, u32 len);   /* 0 playing, -1 no sound card / a call owns the speaker */
void mp3_pump(void);                      /* feed the speaker; called from the GUI loop and Fuss pumps */
void mp3_stop(void);
int  mp3_playing(void);
int  mp3_progress(void);                  /* 0..1000 per mille of the file consumed */

#endif
