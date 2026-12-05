#ifndef AMDROID_DEVINFO_H
#define AMDROID_DEVINFO_H
#include "amdroid/types.h"
/* What this machine is, in short strings for the About screens. */
const char *dev_cpu(void);          /* the processor's own name */
const char *dev_memory(void);       /* "1 GB" */
const char *dev_storage(void);      /* all disks together, or "No disk" */
const char *dev_screen(void);       /* "600 x 800" */
/* XXXX-XXXX-XXXX, the device's identity from ident.h (a hash of its public key). The same on
 * every boot; every machine has its own. */
const char *dev_id(void);
#endif
