#ifndef AMDROID_PHWIDGETS_H
#define AMDROID_PHWIDGETS_H
#include "amdroid/types.h"
#include "amdroid/ui.h"

/* The phone's home screen widgets, chosen in Settings > Widgets, and the weather behind one
 * of them (Open-Meteo, only once a city has been typed). Kept in PHWID.CFG. */
enum { PHW_WEATHER, PHW_CLOCK, PHW_CALENDAR, PHW_SYSTEM, PHW_NETWORK, PHW_NOTES, PHW_N };

u32         phw_mask(void);                          /* 1 << PHW_* for those shown */
void        phw_toggle(int w);
const char *phw_name(int w);
void        phw_span(int w, int *cols, int *rows);   /* how much of the home grid it takes */
void        phw_draw(int w, rect_t r);
u32         phw_sig(void);                           /* changes when a widget would look different */

const char *wx_city(void);                           /* "" until one is set */
void        wx_set_city(const char *name);           /* fetched on the next tick */
void        wx_refresh(void);                        /* fetch again soon */
const char *wx_status(void);                         /* what happened last, for Settings */
void        phw_tick(u64 now, int idle);             /* fetches when it is time (blocks a moment) */
#endif
