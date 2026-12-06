#ifndef AMDROID_VOICECMD_H
#define AMDROID_VOICECMD_H
#include "amdroid/types.h"
/* The calls Needle made for a voice command, put into words ("Open Notes, Volume 40%";
 * past = "Opened ...") and run. Both return how many calls there were, or 0 when any of
 * them is not a valid Am-Droid action (then nothing runs). *next_vt is set to switch console. */
int vc_describe(const char *calls, char *out, u32 cap, int past);
int vc_execute(const char *calls, int *next_vt);
/* Fixed phrases (call X, hang up, answer, start/stop recording, screenshot) read straight from
 * what was said: 1 = calls written into 'calls'; 0 = not one of these (ask Needle); -1 = nothing
 * to run, 'msg' says why ("No contact called ...", "You said not to"). */
int vc_phrase(const char *heard, char *calls, u32 ccap, char *msg, u32 mcap);
int vc_needs_confirm(const char *calls);     /* the calls dial someone: the Island asks first */
#endif
