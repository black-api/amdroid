#ifndef AMDROID_APPICON_H
#define AMDROID_APPICON_H
#include "amdroid/types.h"

/* The colourful app icons of the phone: a rounded square in the app's own colour with a
 * white symbol, smooth at any size. 'icon' is a UI_ICO_* number. */
void ui_app_icon(int icon, int x, int y, int size);
/* the same, stretched from the picture made for size 'from' (for sizes that keep changing) */
void ui_app_icon_stretch(int icon, int x, int y, int size, int from);
#endif
