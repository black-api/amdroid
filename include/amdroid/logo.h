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
/* A line of text (and, when pct is 0..100, a progress bar) under the name while the system starts.
 * It shows what the machine is doing, so a stop is never a silent black screen. msg NULL clears it. */
void boot_status(const char *msg, int pct);
/* A question on the start-up screen: Enter / Y = 1, Esc / N = 0, nothing for 'secs' seconds = def. */
int  boot_ask(const char *l1, const char *l2, const char *l3, int secs, int def);
void boot_splash_end(void);                              /* the desktop takes over: boot_status does nothing from now on */
#endif
