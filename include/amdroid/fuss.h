#ifndef AMDROID_FUSS_H
#define AMDROID_FUSS_H
#include "amdroid/types.h"

/* Runs a Fuss program stored in the FAT32 root directory (8.3 name, e.g.
   "HELLO.FAS"; case does not matter). Returns 0 on success, 1 after a compile
   or runtime error (the error is already printed). */
int fuss_run_file(const char *name);

/* Programs running in windows (fuss/task.c). The desktop calls fuss_task_run every tick;
   the program runs a slice and draws into 'canvas' (w x h pixels). */
typedef struct fz_task fz_task_t;
fz_task_t  *fuss_task_new(const char *path, u32 *canvas, u32 w, u32 h);
int         fuss_task_run(fz_task_t *t);        /* runs a slice; 1 once the program has ended */
int         fuss_task_frame(fz_task_t *t);      /* 1 if it presented a frame since the last call */
int         fuss_task_done(fz_task_t *t);
int         fuss_task_code(fz_task_t *t);       /* 0 ok, 1 error */
const char *fuss_task_error(fz_task_t *t);      /* the first error message, or "" */
void        fuss_task_key(fz_task_t *t, int c);
void        fuss_task_click(fz_task_t *t, int x, int y);   /* canvas coordinates */
void        fuss_task_mouse(fz_task_t *t, int x, int y, int down); /* pointer state, canvas coords (x < 0: away) */
int         fuss_task_hide_cursor(fz_task_t *t);                   /* 1 when the program hid the cursor */
void        fuss_task_resize(fz_task_t *t, u32 *canvas, u32 w, u32 h); /* window changed size: draw into the new canvas from now on */
void        fuss_task_free(fz_task_t *t);
extern int  fz_task_arena_mb;   /* heap per windowed Fuss app, MB (Settings: Developer; default 90) */

#endif
