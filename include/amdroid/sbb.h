#ifndef AMDROID_SBB_H
#define AMDROID_SBB_H
#include "amdroid/types.h"
#include "amdroid/sbb_gen.h"

/* SBB (Shimba Bominater): the Am-Droid security layer. Config: config/sbb.conf,
 * through sbb_gen.h. Every function here exists in every build; with
 * SBB_ENABLE 0 they do nothing. */

int  sbb_enabled(void);      /* SBB_ENABLE of this build */
int  sbb_code_ok(void);      /* kernel code check: 1 verified, 0 changed, -1 not checked */
void sbb_init(void);        /* called once, early in the boot */
void sbb_status(char *out, u32 cap);   /* human-readable state, for `sbb` and dmesg */

#endif
