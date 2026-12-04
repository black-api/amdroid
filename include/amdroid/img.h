#ifndef AMDROID_IMG_H
#define AMDROID_IMG_H
#include "amdroid/types.h"
/* Picture files (PNG, JPEG, BMP, GIF, WebP, SVG), for wallpapers and the Files app. The
 * decoders are the browser's (src/kernel/web). */

/* The picture's own width and height, read from its headers. 0 on success; SVG has none
 * until it is drawn (-1, like a file that is not a picture). */
int img_probe(const u8 *d, u32 len, u32 *w, u32 *h);

/* Decodes into a kmalloc'd buffer of 0xTTRRGGBB pixels (TT = 255 - alpha). A JPEG much
 * larger than want_w x want_h is decoded smaller; *full_w x *full_h is always the file's
 * own size. NULL on success, else why not. */
const char *img_decode(const u8 *d, u32 len, u32 want_w, u32 want_h,
                       u32 **px, u32 *w, u32 *h, u32 *full_w, u32 *full_h);

/* Scales src into the dw x dh picture dst (0x00RRGGBB): fit 0 fills it and crops the rest,
 * fit 1 shows all of it with bars of colour back. Transparent parts show back. */
void img_scale(const u32 *src, u32 sw, u32 sh, u32 *dst, u32 dw, u32 dh, int fit, u32 back);
#endif
