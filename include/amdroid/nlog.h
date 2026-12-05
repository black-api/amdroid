#ifndef AMDROID_NLOG_H
#define AMDROID_NLOG_H
#include "amdroid/types.h"
/* The notification history: every notification ever announced, kept on the disk (NOTIFY.LOG)
 * across restarts. Unlike the list in the notification panel it is not emptied by "Clear all"
 * or by swiping a card away; only "Clear history" in Settings empties it. */
#define NLOG_MAX 200
typedef struct { char when[13]; char app[20]; char title[40]; char body[72]; } nlog_t;   /* when: YYYYMMDDHHMM (clock time) */
void         nlog_add(int app, const char *title, const char *body);
int          nlog_count(void);
const nlog_t *nlog_at(int i);                /* 0 is the newest; NULL out of range */
void         nlog_clear(void);
void         nlog_tick(void);                /* writes the file a moment after something changed */
#endif
