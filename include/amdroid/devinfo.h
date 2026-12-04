#ifndef AMDROID_DEVINFO_H
#define AMDROID_DEVINFO_H
#include "amdroid/types.h"
/* What this machine is, in short strings for the About screens. */
const char *dev_cpu(void);          /* the processor's own name */
const char *dev_memory(void);       /* "1 GB" */
const char *dev_storage(void);      /* all disks together, or "No disk" */
const char *dev_screen(void);       /* "600 x 800" */
/* XXXX-XXXX-XXXX, made from the network card's address (the processor's name without one).
 * The same on every boot; virtual machines that share both share the ID. */
const char *dev_id(void);
#endif
