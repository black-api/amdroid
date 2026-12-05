#ifndef AMDROID_APPICON_H
#define AMDROID_APPICON_H
#include "amdroid/types.h"

/* The colourful app icons of the phone: a rounded square in the app's own colour with a
 * white symbol, smooth at any size. 'icon' is a UI_ICO_* number. */
void ui_app_icon(int icon, int x, int y, int size);
/* the same, stretched from the picture made for size 'from' (for sizes that keep changing) */
void ui_app_icon_stretch(int icon, int x, int y, int size, int from);
/* a package's own icon: its drawing (the ICON file) on a tile of 'color' */
void ui_art_icon(const char *art, u32 color, int x, int y, int size);
/* an installed app's icon wherever it is shown: its drawing, or the first letter of its name */
void ui_pkg_tile(const char *name, const char *art, u32 color, int x, int y, int size);
#endif
