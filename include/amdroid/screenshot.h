#ifndef AMDROID_SCREENSHOT_H
#define AMDROID_SCREENSHOT_H
#include "amdroid/types.h"

/* A picture of the screen, saved as PICTURES/SHOTnnn.PNG on the disk. */
void shot_request(u32 delay_ticks);       /* take one after this long (100 ticks = 1 s) */
int  shot_due(u64 now);                   /* the GUI: is this the frame to take? */
u8  *shot_png(u32 *size);                 /* the drawn screen as a PNG in kmalloc memory (kfree it), or NULL */
int  shot_save(char *msg, u32 cap);       /* writes the drawn screen; msg = file name or why not; 0 saved */
#endif
