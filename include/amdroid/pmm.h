#ifndef AMDROID_PMM_H
#define AMDROID_PMM_H
#include "amdroid/types.h"

void pmm_init(u32 mbi);
void *pmm_alloc_page(void);
void pmm_free_page(void *p);
void *pmm_alloc_contig(u64 n, u64 align);   /* n zeroed pages in a row below 1 GB, aligned to 'align' pages; for DMA rings */
/* Process memory: a page that may lie in the 1..2 GB range the kernel cannot identity map. Returns its physical
 * address; pmm_phys_ptr() turns a physical address into a pointer the kernel can use. */
#define PMM_ALIAS 0x8000000000ULL
u64   pmm_alloc_user_page(void);
void *pmm_phys_ptr(u64 pa);
u64 pmm_total_pages(void);
u64 pmm_free_pages(void);
u64 pmm_user_pool_free(void);              /* of those, pages only a process's own memory can use */

#endif
