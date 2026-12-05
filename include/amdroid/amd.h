#ifndef AMDROID_AMD_H
#define AMDROID_AMD_H
#include "amdroid/types.h"

/* AMD, the Am-Droid debug bridge: a computer on the same network runs `amd` (tools/amd.py) to open a
 * shell, take screenshots, tap, swipe, type, and copy files. It is off until it is switched on
 * (`amd on`), listens on TCP 5555, and every computer has to prove it holds its own key; the first
 * time, the screen asks "Allow debugging from this computer?" and shows the key's fingerprint. */
#define AMD_PORT 5555

void amd_tick(int gui);               /* every turn; gui = 1 when the desktop/phone shell is up (it can show the popup) */
int  amd_enabled(void);
void amd_set_enabled(int on);         /* kept in AMD.CFG */
int  amd_keys(void);                  /* how many computers are allowed for good (AMDKEYS.DB) */
void amd_revoke_all(void);
const char *amd_state(void);          /* "off", "waiting for a computer", "connected", ... */

/* the popup, drawn above everything while it asks */
int  amd_ui_active(void);
void amd_ui_draw(void);
void amd_ui_click(int x, int y);
void amd_ui_key(int c);

void shell_exec(char *line);          /* shell.c: runs one command line */
#endif
