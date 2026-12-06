#ifndef AMDROID_VMM_H
#define AMDROID_VMM_H
#include "amdroid/types.h"
int vmm_map_region(u64 virt, u64 phys, u64 size);
/* Write-combining for the screen: the BIOS usually leaves the video memory uncached, where every store is its own
 * bus cycle and a full-screen redraw takes tens of milliseconds. With the page attribute table set up for
 * write-combining, stores are gathered into bursts. vmm_pat_init() runs on every CPU core. */
int vmm_map_alias(u64 start, u64 end, u64 alias);       /* map [start, end) (2 MB aligned) again at alias + address */
void vmm_pat_init(void);
int  vmm_pat_ok(void);                                 /* 1 when write-combining is available */
int  vmm_map_wc(u64 virt, u64 phys, u64 size);         /* like vmm_map_region, write-combining (plain if there is no PAT) */
#endif
