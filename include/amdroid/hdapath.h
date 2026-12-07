#ifndef AMDROID_HDAPATH_H
#define AMDROID_HDAPATH_H
/* Finding the way from a microphone to an input converter inside an HD Audio codec.
 * This part never touches hardware: it asks the codec through one callback, so it can be tested on a PC
 * against made-up codecs (tools/hdatest). */
#include "amdroid/types.h"
#include <stdint.h>

#define HDA_NO_ANSWER 0xFFFFFFFFu
#define HDA_MAXHOP    6          /* converter, up to four mixers/selectors, pin */
#define HDA_MAXCONN   32

/* Runs one verb on a codec widget. verb is the 12-bit verb id (0xF00 get parameter, 0xF02 get connection
 * list entry, 0xF09 get pin sense, 0xF1C get pin configuration, 0x709 execute pin sense), payload its 8-bit
 * argument. Returns the 32-bit response, or HDA_NO_ANSWER when the codec did not answer. */
typedef u32 (*hda_verb_fn)(void *ctx, int nid, u32 verb, u32 payload);

typedef struct { int nid; int type; int sel; } hda_hop_t;    /* sel: which of its connections leads on toward the pin */

typedef struct {
    int hops;                    /* hop[0] is the input converter, hop[hops-1] the pin */
    hda_hop_t hop[HDA_MAXHOP];
    int pin;
    u32 defcfg;                  /* the pin's configuration default */
    int dev;                     /* 0xA microphone, 0x8 line in */
    int fixed;                   /* built in (not a jack) */
    int plugged;                 /* a jack: 1 something is plugged in, 0 nothing, -1 the pin cannot tell */
    int digital;                 /* a digital microphone */
    int score;                   /* higher is a better choice */
} hda_in_path_t;

/* widget type: 0 output converter, 1 input converter, 2 mixer, 3 selector, 4 pin, ... -1 no answer */
int hda_wtype(hda_verb_fn v, void *ctx, int nid);

/* The widgets a widget can take its signal from (ranges and the long form expanded; the index in out[]
 * is the number used to select a connection). Returns how many, at most max. */
int hda_conn_list(hda_verb_fn v, void *ctx, int nid, int *out, int max);

/* Looks at the widgets first..first+count-1: every input converter, down through mixers and selectors, to
 * every pin that can carry a microphone or line input. best gets the highest score (the built-in microphone,
 * or a jack with something plugged in). all[] (up to max_all) lists every way found.
 * Returns how many ways were found (0: no microphone). */
int hda_find_input(hda_verb_fn v, void *ctx, int first, int count, hda_in_path_t *best, hda_in_path_t *all, int max_all);

/* An output pin: the speaker, a headphone jack or line out, and the converter behind it. */
typedef struct {
    int nid;
    u32 defcfg;                  /* the pin's configuration default */
    int dev;                     /* 0 line out, 1 speaker, 2 headphones */
    int fixed;                   /* built in (not a jack) */
    int plugged;                 /* a jack: 1 something is plugged in, 0 nothing, -1 the pin cannot tell */
    int dac;                     /* the output converter that feeds it */
    int score;                   /* higher is a better choice */
} hda_out_pin_t;

/* Looks at the widgets first..first+count-1: every pin that can drive a speaker, headphones or line out,
 * through the output converter it lists. best gets the highest score (the built-in speaker, unless a jack has
 * something plugged into it). all[] (up to max_all) lists every output found. Returns how many were found
 * (0: no output path). */
int hda_find_output(hda_verb_fn v, void *ctx, int first, int count, hda_out_pin_t *best, hda_out_pin_t *all, int max_all);

/* The raw gain value of an amplifier (its capabilities word) that is db decibels above its 0 dB point,
 * kept within what the amplifier can do. */
int hda_amp_gain_for_db(u32 caps, int db);

/* Mono samples to stereo frames (the same sample on both sides). */
void hda_mono_to_stereo(const int16_t *in, int16_t *out, u32 frames);

#endif
