#ifndef AMDROID_LOGO_H
#define AMDROID_LOGO_H
#include "amdroid/types.h"
/* The Am-Droid logo, "Wings": three sweeps, drawn smooth at any size. size is the width and
 * height of the square it sits in. */
void ui_logo(int x, int y, int size);                    /* in its own colours, on the screen */
/* in its own colours onto an opaque 0x00RRGGBB picture, strength 0..256 */
void logo_paint(u32 *dst, int dw, int dh, int x, int y, int size, int strength);
void logo_mono(int x, int y, int size, u32 color);       /* in one colour (icons) */
/* the wings with each sweep moved down by dy[k] 256ths of a pixel (for the live ball) */
void logo_wings(int x, int y, int size, const int dy[3]);
void boot_splash(void);                                  /* logo and name, while the system starts */
#endif
