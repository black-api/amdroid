#include "amdroid/vmm.h"
#include "amdroid/pmm.h"
#include "amdroid/types.h"
#include "amdroid/console.h"

extern unsigned long pml4[512];

static unsigned long *get_table(unsigned long *parent, int index){
    if(!(parent[index] & 1)){
        void *p = pmm_alloc_page();
        if(!p) return NULL;
        /* zero */
        unsigned long *t = (unsigned long*)p; /* identity mapped */
        for(int i=0;i<512;i++) t[i]=0;
        parent[index] = (unsigned long)p | 0x3; /* present, writable */
        return t;
    }
    return (unsigned long*)(parent[index] & ~0xFFF);
}

/* Returns 0 on success, -1 if a page-table page could not be allocated (nothing
 * further is mapped; callers must not assume the region is fully mapped). */
static int map_region(u64 virt, u64 phys, u64 size, unsigned long flags){
    u64 v = virt & ~0xFFF;
    u64 p = phys & ~0xFFF;
    u64 end = virt + size;
    while(v < end){
        int i4 = (v >> 39) & 0x1FF;
        int i3 = (v >> 30) & 0x1FF;
        int i2 = (v >> 21) & 0x1FF;
        int i1 = (v >> 12) & 0x1FF;
        unsigned long *pdpt = get_table(pml4, i4);
        if(!pdpt) return -1;
        unsigned long *pd = get_table(pdpt, i3);
        if(!pd) return -1;
        /* a 2 MB page already maps this (RAM, or the first 1 GB): identity already, skip it */
        if((pd[i2] & 0x81) == 0x81 && v == p){ v = (v | 0x1FFFFF) + 1; p = (p | 0x1FFFFF) + 1; continue; }
        /* use 4K pages */
        unsigned long *pt = get_table(pd, i2);
        if(!pt) return -1;
        pt[i1] = p | flags; /* present, writable (+ the memory type) */
        v += 0x1000;
        p += 0x1000;
    }
    /* flush TLB */
    __asm__ volatile("mov %0, %%cr3" :: "r"(pml4) : "memory");
    return 0;
}

int vmm_map_region(u64 virt, u64 phys, u64 size){ return map_region(virt, phys, size, 0x3); }

/* ---- write-combining (PAT) ---- */
#define MSR_PAT 0x277
static int pat_ok;
static int pat_supported(void){
    u32 a = 1, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return (d >> 16) & 1;
}
void vmm_pat_init(void){
    if(!pat_supported()) return;
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_PAT));
    hi = (hi & ~0xFFu) | 0x01;                /* entry 4 (PAT bit set, PCD and PWT clear) = write-combining */
    __asm__ volatile("wbinvd; wrmsr" :: "c"(MSR_PAT), "a"(lo), "d"(hi) : "memory");
    pat_ok = 1;
}
int vmm_pat_ok(void){ return pat_ok; }
int vmm_map_wc(u64 virt, u64 phys, u64 size){
    if(!pat_ok) return map_region(virt, phys, size, 0x3);
    int r = map_region(virt, phys, size, 0x3 | 0x80);    /* bit 7 of a 4 KB entry is the PAT bit */
    __asm__ volatile("wbinvd" ::: "memory");
    return r;
}

/* Identity maps [start, end) with 2 MB pages (both 2 MB aligned), for RAM above 2 GB. The
 * page directories come from low memory, so they are reachable at once. Shared with every
 * process (vm.c copies the kernel's PDPT entries). 0 on success. */
int vmm_map_huge(u64 start, u64 end){
    for(u64 a = start; a < end; a += 0x200000){
        int i4 = (a >> 39) & 0x1FF, i3 = (a >> 30) & 0x1FF, i2 = (a >> 21) & 0x1FF;
        unsigned long *pdpt = get_table(pml4, i4);
        if(!pdpt) return -1;
        unsigned long *pd = get_table(pdpt, i3);
        if(!pd) return -1;
        if(pd[i2] & 1) continue;                   /* already mapped: leave it */
        pd[i2] = a | 0x83;                         /* present, writable, 2 MB */
    }
    __asm__ volatile("mov %%cr3, %%rax\n\tmov %%rax, %%cr3" ::: "rax", "memory");
    return 0;
}

/* Maps RAM [start, end) a second time, at alias + its address, with 2 MB pages. The alias lives in its own PML4 entry,
 * which every address space copies from the kernel's, so it is the same in all of them. */
int vmm_map_alias(u64 start, u64 end, u64 alias){
    for(u64 a = start; a < end; a += 0x200000){
        u64 v = alias + a;
        int i4 = (v >> 39) & 0x1FF, i3 = (v >> 30) & 0x1FF, i2 = (v >> 21) & 0x1FF;
        unsigned long *pdpt = get_table(pml4, i4);
        if(!pdpt) return -1;
        unsigned long *pd = get_table(pdpt, i3);
        if(!pd) return -1;
        pd[i2] = a | 0x83;
    }
    __asm__ volatile("mov %%cr3, %%rax\n\tmov %%rax, %%cr3" ::: "rax", "memory");
    return 0;
}
