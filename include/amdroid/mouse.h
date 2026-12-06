#ifndef AMDROID_MOUSE_H
#define AMDROID_MOUSE_H
#include "amdroid/types.h"

/* What the mouse did since the last poll. Buttons: bit 0 left, 1 right, 2 middle. */
typedef struct {
    int dx, dy;          /* movement, right and down positive */
    int wheel;           /* wheel steps, positive towards the user (scroll down) */
    int btns;            /* buttons held now */
    int pressed;         /* buttons that went down, even if already let go */
    int abs;             /* 1: ax/ay are an absolute position, not a movement */
    int ax, ay;          /* absolute position, 0..32767 (USB tablet) */
    int drag;            /* about how many pixels it moved with a button held */
} mouse_event_t;

void mouse_init(void);
int  mouse_poll(mouse_event_t *ev);            /* returns 1 if there is new data */
void mouse_stats(u32 *irq, u32 *pkt, u32 *drop);  /* counters for `hw perf` */
void mouse_sums(long *raw, long *acc);          /* horizontal counts as the touchpad sent them / as moved on screen */
void mouse_irq(void);                          /* IRQ 12: drain the PS/2 mouse */
void mouse_feed(u8 raw);                       /* one aux-port byte (used by the keyboard IRQ) */
void mouse_inject(int dx, int dy, int btns);   /* USB mouse reports */
void mouse_abs_inject(int x, int y, int btns); /* USB tablet: absolute, 0..32767 */
void mouse_disable(void);                      /* the GUI exits: ask the mouse to stop, keep draining its bytes */
void mouse_drain(void);                        /* read any mouse bytes out of the controller so the keyboard is not blocked */
#endif
