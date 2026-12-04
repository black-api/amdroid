#ifndef AMDROID_MP4FLAT_H
#define AMDROID_MP4FLAT_H
/* Ordinary MP4 files (what phones, cameras and editors write: one index, "moov", and one big
 * block of data) for Reel, which takes the fragmented kind that video sites stream.
 * The index is read here; the file is then handed out as an init segment followed by short
 * fragments made on the fly, so a long film never has to fit in memory, and a jump goes
 * straight to the right place. The sound and the pictures themselves are not changed. */
#include "amdroid/types.h"

/* reads exactly len bytes at off: 0, or -1 */
typedef int (*mp4_read_fn)(void *ctx, u32 off, void *buf, u32 len);
typedef struct mp4flat mp4flat_t;

/* NULL with *err NULL: not an ordinary MP4 (feed the file to Reel as it is).
 * NULL with *err set: an ordinary MP4 that cannot be played, and why. */
mp4flat_t *mp4flat_open(mp4_read_fn read, void *ctx, u32 size, const char **err);
void       mp4flat_close(mp4flat_t *m);
/* the init segment (owned by m) */
const u8  *mp4flat_init(const mp4flat_t *m, u32 *len);
/* The next fragment: 1 and *buf (the caller kfrees it), 0 at the end, -1 on a read or
 * memory error. */
int        mp4flat_next(mp4flat_t *m, u8 **buf, u32 *len);
/* go on from the key frame at or before `us` */
void       mp4flat_seek(mp4flat_t *m, i64 us);

#endif
