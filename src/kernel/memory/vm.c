/* vm.c — per-process address spaces.
 *
 * Layout of a process PML4:
 *   PML4[0] -> private PDPT (U=1). Entries 0..3 of the PDPT point at the
 *              kernel's page directories, which have no U bit, so user code
 *              cannot touch kernel memory. Entry 1 (1-2 GB) is private and
 *              holds the user region.
 *   PML4[1..511] are shared with the kernel.
 */
#include "amdroid/vm.h"
#include "amdroid/pmm.h"
#include "amdroid/types.h"
#include "amdroid/pmm.h"
#include <string.h>

static u64 kernel_cr3;

u64 vm_read_cr3(void){
    u64 v;
    __asm__ volatile("movq %%cr3, %0" : "=r"(v));
    return v & ~0xFFFULL;
}

static u64 *table_new(void){
    u64 p = (u64)(unsigned long)pmm_alloc_page();   /* identity mapped */
    if(!p) return NULL;
    memset((void*)(unsigned long)p, 0, 4096);
    return (u64*)(unsigned long)p;
}

u64 vm_kernel_cr3(void){
    if(!kernel_cr3) kernel_cr3 = vm_read_cr3();
    return kernel_cr3;
}

u64 vm_new_space(void){
    u64 kcr3 = vm_kernel_cr3();
    u64 *kpml4 = (u64*)(unsigned long)kcr3;
    u64 *pml4 = table_new();
    u64 *pdpt = table_new();
    if(!pml4 || !pdpt) return 0;
    /* share the kernel's page directories through a private PDPT */
    u64 *kpdpt = (u64*)(unsigned long)(kpml4[0] & ~0xFFFULL);
    for(int i = 0; i < 512; i++) pdpt[i] = kpdpt[i];
    pdpt[1] = 0;                                    /* private user region */
    pml4[0] = (u64)(unsigned long)pdpt | PTE_P | PTE_W | PTE_U;
    for(int i = 1; i < 512; i++) pml4[i] = kpml4[i];
    return (u64)(unsigned long)pml4;
}

/* Returns the next-level table at index, creating it if needed. */
static u64 *walk(u64 *tbl, int idx){
    if(!(tbl[idx] & PTE_P)){
        u64 *t = table_new();
        if(!t) return NULL;
        tbl[idx] = (u64)(unsigned long)t | PTE_P | PTE_W | PTE_U;
    }
    return (u64*)(unsigned long)(tbl[idx] & ~0xFFFULL);
}

static inline void invlpg(u64 va){ __asm__ volatile("invlpg (%0)"::"r"(va):"memory"); }

int vm_map_user(u64 cr3, u64 virt, u64 phys, u64 flags){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    u64 *pdpt = walk(pml4, (virt >> 39) & 511);
    if(!pdpt) return -1;
    u64 *pd = walk(pdpt, (virt >> 30) & 511);
    if(!pd) return -1;
    u64 *pt = walk(pd, (virt >> 21) & 511);
    if(!pt) return -1;
    u64 *slot = &pt[(virt >> 12) & 511];
    int replace = (*slot & PTE_P) && ((*slot & ~0xFFFULL) != (phys & ~0xFFFULL));
    *slot = (phys & ~0xFFFULL) | flags | PTE_P;
    /* Overwriting a present PTE with a different page must drop any stale
     * TLB entry for this VA in the current CR3 (threads share a CR3 and a
     * switch between them does not reload CR3). */
    if(replace && cr3 == vm_read_cr3()) invlpg(virt);
    return 0;
}

u64 vm_alloc_user_page(u64 cr3, u64 virt){
    u64 p = pmm_alloc_user_page();           /* may be in 1..2 GB: reach it with pmm_phys_ptr() */
    if(!p) return 0;
    memset(pmm_phys_ptr(p), 0, 4096);
    if(vm_map_user(cr3, virt, p, PTE_W | PTE_U) != 0){ pmm_free_page((void*)(unsigned long)p); return 0; }
    return p;
}

void vm_switch(u64 cr3){
    __asm__ volatile("movq %0, %%cr3" :: "r"(cr3) : "memory");
}

/* Returns the physical page mapped at virt in cr3, or 0. */
u64 vm_lookup(u64 cr3, u64 virt){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    if(!(pml4[(virt >> 39) & 511] & PTE_P)) return 0;
    u64 *pdpt = (u64*)(unsigned long)(pml4[(virt >> 39) & 511] & ~0xFFFULL);
    if(!(pdpt[(virt >> 30) & 511] & PTE_P)) return 0;
    u64 *pd = (u64*)(unsigned long)(pdpt[(virt >> 30) & 511] & ~0xFFFULL);
    if(!(pd[(virt >> 21) & 511] & PTE_P)) return 0;
    u64 *pt = (u64*)(unsigned long)(pd[(virt >> 21) & 511] & ~0xFFFULL);
    u64 e = pt[(virt >> 12) & 511];
    return (e & PTE_P) ? (e & ~0xFFFULL) : 0;
}

#define LAZY_MAX 8
static struct { u64 cr3, lo, hi; } lazy[LAZY_MAX];

void vm_lazy_range(u64 cr3, u64 lo, u64 hi){
    for(int i = 0; i < LAZY_MAX; i++)
        if(!lazy[i].cr3){ lazy[i].cr3 = cr3; lazy[i].lo = lo; lazy[i].hi = hi; return; }
}

int vm_demand(u64 cr3, u64 va){
    for(int i = 0; i < LAZY_MAX; i++){
        if(lazy[i].cr3 != cr3 || va < lazy[i].lo || va >= lazy[i].hi) continue;
        u64 page = va & ~0xFFFULL;
        if(vm_lookup(cr3, page)) return 1;
        return vm_alloc_user_page(cr3, page) != 0;
    }
    return 0;
}

/* A Linux process's address space: like vm_new_space, but PDPT slot 0 (the
 * shared kernel window, VA 0..1GB) is privately cloned with deep-copied
 * page tables over the Linux image window (VA 0x400000..0x1000000), so the
 * loader can map a Linux ET_EXEC at its own link addresses without touching
 * the kernel's identity-mapped tables. The cloned PD PTs in that window are
 * freed by vm_free_space_linux; everything else stays shared. */
u64 vm_new_space_linux(void){
    u64 kcr3 = vm_kernel_cr3();
    u64 *kpml4 = (u64*)(unsigned long)kcr3;
    u64 *pml4 = table_new();
    u64 *pdpt = table_new();
    if(!pml4 || !pdpt) return 0;
    u64 *kpdpt = (u64*)(unsigned long)(kpml4[0] & ~0xFFFULL);
    for(int i = 1; i < 512; i++) pml4[i] = kpml4[i];
    /* PDPT: start as a copy of the kernel's, then privatize the window */
    for(int i = 0; i < 512; i++) pdpt[i] = kpdpt[i];
    pdpt[1] = 0;                                /* private Am-Droid user region */
    /* Privatize slot 0. Levels: pml4[0] -> pdpt -> pdpt[0] is a PD array
     * (512 entries, each covering 2MB); pdarray[d] -> PTs (or a 2MB large
     * page when PS is set). Clone the PD array, then for the Linux image
     * window (d = 2..7, VA 0x400000..0x1000000) deep-copy each PT — splitting
     * 2MB large pages into 512 PTEs — so vm_map_user writes only into our
     * copies. Leaf flags are preserved; loader-installed pages get PTE_U. */
    {
        u64 *kpdarray = (u64*)(unsigned long)(kpdpt[0] & ~0xFFFULL);
        u64 *npdarray = table_new();
        if(!npdarray){ pmm_free_page(pml4); pmm_free_page(pdpt); return 0; }
        for(int i = 0; i < 512; i++) npdarray[i] = kpdarray ? kpdarray[i] : 0;
        pdpt[0] = (u64)(unsigned long)npdarray | PTE_P | PTE_W | PTE_U;
        for(int d = 2; d <= 7; d++){
            u64 de = npdarray[d];
            if(!(de & PTE_P)) continue;
            if(de & 0x80u){   /* 2MB large page: expand into a private PT */
                u64 *npt = table_new();
                if(!npt) continue;
                u64 base = de & ~0x1FFFFFULL;
                u64 fl = (de & 0xFFFULL) & ~0x80ULL;
                for(int j = 0; j < 512; j++)
                    npt[j] = (base + (u64)j * 4096) | fl | PTE_P | PTE_KEEP;
                npdarray[d] = (u64)(unsigned long)npt | PTE_P | PTE_W | PTE_U;
                continue;
            }
            u64 *spt = (u64*)(unsigned long)(de & ~0xFFFULL);
            u64 *npt = table_new();
            if(!npt) continue;
            for(int j = 0; j < 512; j++) npt[j] = spt[j];
            npdarray[d] = (u64)(unsigned long)npt | (de & 0xFFFULL);
        }
    }
    pml4[0] = (u64)(unsigned long)pdpt | PTE_P | PTE_W | PTE_U;
    return (u64)(unsigned long)pml4;
}

void vm_free_space_linux(u64 cr3){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    if(!pml4) return;
    for(int i = 0; i < LAZY_MAX; i++) if(lazy[i].cr3 == cr3) lazy[i].cr3 = 0;
    if(pml4[0] & PTE_P){
        u64 *pdpt = (u64*)(unsigned long)(pml4[0] & ~0xFFFULL);
        /* free deep-cloned PTs 2..7 under slot 0 (our PT copies only;
         * PTE_KEEP pages are split kernel mappings, never freed) */
        if(pdpt[0] & PTE_P){
            u64 *pdarray = (u64*)(unsigned long)(pdpt[0] & ~0xFFFULL);
            for(int d = 2; d <= 7; d++){
                if(!(pdarray[d] & PTE_P) || (pdarray[d] & 0x80u)) continue;
                u64 *pt = (u64*)(unsigned long)(pdarray[d] & ~0xFFFULL);
                for(int j = 0; j < 512; j++)
                    if((pt[j] & PTE_P) && !(pt[j] & PTE_KEEP) && (pt[j] & PTE_U))
                        pmm_free_page((void*)(unsigned long)(pt[j] & ~0xFFFULL));
                pmm_free_page(pt);
            }
            pmm_free_page(pdarray);
        }
        if(pdpt[1] & PTE_P){
            u64 *pd = (u64*)(unsigned long)(pdpt[1] & ~0xFFFULL);
            for(int i = 0; i < 512; i++){
                if(!(pd[i] & PTE_P)) continue;
                u64 *pt = (u64*)(unsigned long)(pd[i] & ~0xFFFULL);
                for(int j = 0; j < 512; j++)
                    if((pt[j] & PTE_P) && !(pt[j] & PTE_KEEP)) pmm_free_page((void*)(unsigned long)(pt[j] & ~0xFFFULL));
                pmm_free_page(pt);
            }
            pmm_free_page(pd);
        }
        pmm_free_page(pdpt);
    }
    pmm_free_page(pml4);
}

/* Frees everything a process owns: its private user region (pages and page
 * tables), its private PDPT and its PML4. The kernel's shared directories are
 * left alone. The space must not be the one loaded in CR3. */
void vm_free_space(u64 cr3){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    if(!pml4) return;
    for(int i = 0; i < LAZY_MAX; i++) if(lazy[i].cr3 == cr3) lazy[i].cr3 = 0;
    if(pml4[0] & PTE_P){
        u64 *pdpt = (u64*)(unsigned long)(pml4[0] & ~0xFFFULL);
        if(pdpt[1] & PTE_P){
            u64 *pd = (u64*)(unsigned long)(pdpt[1] & ~0xFFFULL);
            for(int i = 0; i < 512; i++){
                if(!(pd[i] & PTE_P)) continue;
                u64 *pt = (u64*)(unsigned long)(pd[i] & ~0xFFFULL);
                for(int j = 0; j < 512; j++)
                    if((pt[j] & PTE_P) && !(pt[j] & PTE_KEEP)) pmm_free_page((void*)(unsigned long)(pt[j] & ~0xFFFULL));
                pmm_free_page(pt);
            }
            pmm_free_page(pd);
        }
        pmm_free_page(pdpt);
    }
    pmm_free_page(pml4);
}

/* How many pages a process's private region holds (its pages and their page tables). */
u64 vm_user_pages(u64 cr3){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    u64 n = 0;
    if(!pml4 || !(pml4[0] & PTE_P)) return 0;
    u64 *pdpt = (u64*)(unsigned long)(pml4[0] & ~0xFFFULL);
    if(!(pdpt[1] & PTE_P)) return 0;
    u64 *pd = (u64*)(unsigned long)(pdpt[1] & ~0xFFFULL);
    n++;
    for(int i = 0; i < 512; i++){
        if(!(pd[i] & PTE_P)) continue;
        u64 *pt = (u64*)(unsigned long)(pd[i] & ~0xFFFULL);
        n++;
        for(int j = 0; j < 512; j++) if(pt[j] & PTE_P) n++;
    }
    return n;
}

int vm_pte_is_user(u64 cr3, u64 virt){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    if(!(pml4[(virt >> 39) & 511] & PTE_P)) return 0;
    u64 *pdpt = (u64*)(unsigned long)(pml4[(virt >> 39) & 511] & ~0xFFFULL);
    if(!(pdpt[(virt >> 30) & 511] & PTE_P)) return 0;
    if(pdpt[(virt >> 30) & 511] & 0x80u) return (pdpt[(virt >> 30) & 511] & PTE_U) != 0; /* 1GB page */
    u64 *pd = (u64*)(unsigned long)(pdpt[(virt >> 30) & 511] & ~0xFFFULL);
    if(!(pd[(virt >> 21) & 511] & PTE_P)) return 0;
    if(pd[(virt >> 21) & 511] & 0x80u) return (pd[(virt >> 21) & 511] & PTE_U) != 0;      /* 2MB page */
    u64 *pt = (u64*)(unsigned long)(pd[(virt >> 21) & 511] & ~0xFFFULL);
    return (pt[(virt >> 12) & 511] & PTE_P) && (pt[(virt >> 12) & 511] & PTE_U);
}

/* Clears [va, va+len) in cr3 without creating tables; pages that are
 * private to the process (PTE_U, not borrowed PTE_KEEP pages) go back to
 * the pool. Used by the Linux ABI's munmap. */
void vm_unmap_range(u64 cr3, u64 va, u64 len){
    u64 *pml4 = (u64*)(unsigned long)cr3;
    if(!pml4 || !(pml4[0] & PTE_P)) return;
    u64 *pdpt = (u64*)(unsigned long)(pml4[0] & ~0xFFFULL);
    u64 end = (va + len + 4095) & ~0xFFFULL;
    for(u64 a = va & ~0xFFFULL; a < end; a += 4096){
        u64 *pd = NULL, *pt = NULL;
        u64 e1 = pdpt[(a >> 30) & 511];
        if(!(e1 & PTE_P) || (e1 & 0x80u)) continue;          /* 1GB page: leave */
        pd = (u64*)(unsigned long)(e1 & ~0xFFFULL);
        u64 e2 = pd[(a >> 21) & 511];
        if(!(e2 & PTE_P) || (e2 & 0x80u)) continue;          /* 2MB page: leave */
        pt = (u64*)(unsigned long)(e2 & ~0xFFFULL);
        u64 *slot = &pt[(a >> 12) & 511];
        if((*slot & PTE_P) && (*slot & PTE_U) && !(*slot & PTE_KEEP))
            pmm_free_page((void*)(unsigned long)(*slot & ~0xFFFULL));
        if(*slot) *slot = 0;
        /* Threads share this CR3 without a reload on switch: drop stale
         * translations for the unmapped VA range in the current TLB. */
        if(cr3 == vm_read_cr3()) invlpg(a);
    }
}

/* Copies bytes into or out of a user address space, one page at a time. */
int vm_copy_to_user(u64 cr3, u64 va, const void *src, u64 len){
    const u8 *s = src;
    while(len){
        u64 page = vm_lookup(cr3, va & ~0xFFFULL);
        if(!page && vm_demand(cr3, va)) page = vm_lookup(cr3, va & ~0xFFFULL);
        if(!page) return -1;
        u64 off = va & 0xFFF;
        u64 n = 4096 - off;
        if(n > len) n = len;
        memcpy(pmm_phys_ptr(page + off), s, (size_t)n);
        s += n; va += n; len -= n;
    }
    return 0;
}

int vm_copy_from_user(u64 cr3, u64 va, void *dst, u64 len){
    u8 *d = dst;
    while(len){
        u64 page = vm_lookup(cr3, va & ~0xFFFULL);
        if(!page && vm_demand(cr3, va)) page = vm_lookup(cr3, va & ~0xFFFULL);
        if(!page) return -1;
        u64 off = va & 0xFFF;
        u64 n = 4096 - off;
        if(n > len) n = len;
        memcpy(d, pmm_phys_ptr(page + off), (size_t)n);
        d += n; va += n; len -= n;
    }
    return 0;
}

/* The page every process maps for signal handlers: a call to sigreturn, then
 * a spin (sigreturn never returns). */
void vm_map_trampoline(u64 cr3){
    static const u8 code[] = {
        0x48, 0xC7, 0xC0, 0x0E, 0x00, 0x00, 0x00,   /* mov $14, %rax  (SYS_SIGRETURN) */
        0xCD, 0x80,                                 /* int $0x80 */
        0xEB, 0xFE                                  /* jmp . */
    };
    u64 p = vm_alloc_user_page(cr3, VM_SIG_TRAMPOLINE);
    if(p) memcpy(pmm_phys_ptr(p), code, sizeof code);
}
