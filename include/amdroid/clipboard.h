#ifndef AMDROID_CLIPBOARD_H
#define AMDROID_CLIPBOARD_H
#include "amdroid/types.h"
/* The clipboard: text copied in one app can be pasted in another (this device only).
 * The last CLIP_KEEP things copied are kept, newest first; item 0 is what Paste puts in.
 * Text only, printable ASCII and newlines, at most CLIP_MAX bytes an item. */
#define CLIP_KEEP 8
#define CLIP_MAX  1024
void        clip_set(const char *text, u32 len);   /* a new item 0 (the same text again just moves up) */
int         clip_count(void);
const char *clip_get(int i);                       /* item i, newest first, or "" */
void        clip_use(int i);                       /* bring item i to the front */
void        clip_remove(int i);
void        clip_clear(void);
#endif
