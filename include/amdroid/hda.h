#ifndef AMDROID_HDA_H
#define AMDROID_HDA_H
#include "amdroid/types.h"
#include <stdint.h>
int hda_init(void);            /* finds and starts an Intel HD Audio controller; 0 on success */
int hda_play_tone(int hz, int ms);   /* plays a sine tone (48 kHz, 16-bit stereo) */
int hda_record(int ms, int16_t *out, u32 *frames);   /* captures audio: out holds ms*192 bytes */
/* streaming playback (48 kHz, 16-bit, stereo): start, keep writing, stop */
int hda_present(void);                          /* 1 if there is a sound card */
int hda_stream_start(void);
u32 hda_stream_write(const void *pcm, u32 bytes);   /* returns the bytes that fit */
u32 hda_stream_room(void);
u64 hda_stream_played(void);                     /* bytes played so far (the audio clock) */
void hda_stream_stop(void);
void hda_stop_output(void);                      /* silence the output stream (tone or caller) */
u32 hda_stream_pending(void);                   /* frames written but not played yet */
int hda_stream_active(void);                    /* 1 while someone is streaming */
/* microphone: continuous capture, 48 kHz 16-bit stereo */
int hda_mic_present(void);                      /* 1 if the card has an input path */
int hda_capture_start(void);
u32 hda_capture_read(int16_t *out, u32 max_frames);  /* new frames since the last call */
void hda_capture_stop(void);
int hda_out_test(int pin, int hz, int ms);       /* plays a tone through an output pin (0: the one chosen), re-programming it first */
int hda_out_gain_db(int db);                     /* sets the DAC amplifier gain in dB (pin stays 0 dB) */
int hda_output_count(void);                      /* how many output pins the codec reported */
int hda_output_pin(int i);                       /* NID of output pin i (0-based) */
void hda_dump(int widgets);                     /* prints how the codec and the microphone are wired (1: every widget too) */
#endif
