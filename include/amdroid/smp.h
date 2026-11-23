#ifndef AMDROID_SMP_H
#define AMDROID_SMP_H
/* The other CPU cores. They are started at boot (smp_init) and then wait, halted, for
 * parallel jobs: smp_parallel() splits one job across every core, the calling one included,
 * and returns when all parts are done.
 *
 * The rest of the kernel is single-core (no locks), so a job part must only compute: no
 * kmalloc/kfree, no console, no drawing through fb_* (which keeps clip state), no I/O. Each
 * part should work on its own slice of the data. */
#include "amdroid/types.h"

typedef void (*smp_fn)(void *arg, int part, int nparts);

void smp_init(void);                       /* after acpi_init */
int  smp_cpus(void);                       /* cores running (1 = only the boot core) */
void smp_parallel(smp_fn fn, void *arg);   /* fn(arg, part, nparts) on every core at once */
#endif
