#ifndef AMDROID_RECORDER_H
#define AMDROID_RECORDER_H
#include "amdroid/types.h"

/* Screen recorder: the drawn screen as Motion JPEG in an AVI, saved as VIDEOS/RECnnn.AVI.
 * The frames are kept in memory while recording (about 40 MB at most) and written when it stops. */
int  rec_active(void);
int  rec_start(char *msg, u32 cap);                 /* 0 started; else msg says why not */
int  rec_stop(char *msg, u32 cap);                  /* 0 saved (msg = file name); else why not */
void rec_frame(u64 now, int changed);               /* the GUI, once a turn, after the screen is drawn */
int  rec_full(void);                                /* recording stopped growing (memory/size limit): stop it */
u32  rec_seconds(void);                             /* how long it has been recording */
/* a JPEG of w x h pixels (0xRRGGBB rows) in kmalloc memory, or NULL; used by the recorder */
u8  *jpeg_encode(const u32 *px, u32 w, u32 h, u32 *size);
#endif
