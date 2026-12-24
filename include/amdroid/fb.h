#ifndef AMDROID_FB_H
#define AMDROID_FB_H
#include "amdroid/types.h"

/* Drawing goes to a back buffer; fb_swap or fb_present puts it on the screen. */
void fb_init(void *addr, u32 pitch, u32 w, u32 h, u32 bpp);
int  fb_ready(void);
u32  fb_width(void);
u32  fb_height(void);

/* Clipping. The base clip is the part of the screen being redrawn (the GUI repaints only
 * what changed); an app's clip narrows it while the app draws, so nothing leaves its window. */
void fb_set_base_clip(u32 x, u32 y, u32 w, u32 h);
void fb_clear_base_clip(void);
void fb_set_clip(u32 x, u32 y, u32 w, u32 h);
void fb_clear_clip(void);
int  fb_clip_hits(i32 x, i32 y, i32 w, i32 h);    /* 1 when part of the rectangle would be drawn */

void fb_putpixel(u32 x, u32 y, u32 color);
/* Alpha-blend 'color' over the existing back-buffer pixel. a is 0..256 (256 = opaque). */
void fb_blend(u32 x, u32 y, u32 color, u32 a);
/* Blend 'color' through a w x h coverage mask (a byte per pixel, 255 = opaque). */
void fb_blend_mask(i32 x, i32 y, u32 w, u32 h, const u8 *mask, u32 color);
void fb_fill_rect(u32 x, u32 y, u32 w, u32 h, u32 color);
/* Glass: the rectangle shows 'bd' (a blurred picture of the desktop, bp pixels a row, laid out
 * like the screen) mixed with 'tint' by ta (0..256); mask (w x h bytes, or NULL) is its coverage. */
void fb_glass_rect(i32 x, i32 y, u32 w, u32 h, const u8 *mask, const u32 *bd, u32 bp, u32 tint, u32 ta,
                   i32 panel_y, u32 sheen_h, u32 sheen_a, u32 dim);   /* plus a white sheen fading from sheen_a (0..256) at panel_y over sheen_h rows; dim (0..256) darkens the backdrop first (Liquid Glass Clear's dimming layer) */
void fb_blend_rect(u32 x, u32 y, u32 w, u32 h, u32 color, u32 a);   /* a: 0..256 */
/* Lay a w x h picture over what is drawn: each pixel is a colour weighted by its coverage,
 * with the share of the background that shows through in the top byte (255 = all). */
void fb_blit_over(i32 x, i32 y, u32 w, u32 h, const u32 *src);
/* ...stretched from sw x sh to dw x dh (bilinear) */
void fb_blit_over_scaled(i32 x, i32 y, u32 dw, u32 dh, u32 sw, u32 sh, const u32 *src);
/* Screen brightness 20..100 (%), applied when the picture is shown. */
void fb_set_brightness(int percent);
/* Draw into another buffer of w x h pixels for a while, then into the screen again. */
void fb_target(u32 *buf, u32 w, u32 h);
void fb_target_screen(void);
u32 *fb_target_buf(void);          /* the buffer drawing currently goes to */
void fb_touch_range(u32 y0, u32 y1); /* mark target rows changed (after writing it directly) */
/* Copies rows from physical pages (not contiguous) into the back buffer. */
void fb_copy_region_pages(u32 x, u32 y, u32 w, u32 h, const u64 *pages, u32 pitch_px);
/* the same, stretching a sw x sh picture to dw x dh (nearest pixel) */
void fb_scale_region_pages(i32 x, i32 y, u32 dw, u32 dh, const u64 *pages, u32 sw, u32 sh, u32 pitch_px);
void fb_clear(u32 color);
void fb_draw_char(u32 x, u32 y, char c, u32 fg, u32 bg);
void fb_draw_text(u32 x, u32 y, const char *s, u32 fg, u32 bg);
void fb_blit(const u32 *src);        /* the clipped part of a screen-sized picture */
/* rows [y, y+h) of a cross-fade between two screen-sized pictures; t: 0 = a .. 256 = b */
void fb_blit_fade(const u32 *a, const u32 *b, u32 y, u32 h, u32 t);
void fb_scroll_up(u32 dy, u32 bg);   /* scroll the back buffer up by dy rows */

u32  fb_bench(void);                              /* full-screen presents a second (about half a second of them) */
void fb_swap(void);                              /* show the rows drawn since the last swap */
void fb_present(u32 x, u32 y, u32 w, u32 h);     /* show one rectangle */
const u32 *fb_backbuffer(void);                  /* what is drawn: width x height pixels, 0xRRGGBB */

/* Bochs/QEMU VGA only: sets a linear mode of w x h x 32 and returns its base, pitch and
   the size the card actually took (ow/oh, either may be NULL). Returns 0 when the card is
   not present or refuses the mode. */
int fb_bochs_set_mode(u32 w, u32 h, u64 *base, u32 *pitch, u32 *ow, u32 *oh);

/* Cupi virtual GPU only: sets a mode on the Cupi PCI device (BAR1 framebuffer)
   and returns its base/pitch/size like fb_bochs_set_mode. Returns 0 when no
   Cupi device is present, so real hardware boot is unchanged. */
int fb_cupi_set_mode(u32 w, u32 h, u64 *base, u32 *pitch, u32 *ow, u32 *oh);

#endif
