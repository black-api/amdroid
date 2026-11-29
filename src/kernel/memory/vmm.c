#include "amdroid/vmm.h"
#include "amdroid/pmm.h"
#include "amdroid/types.h"

extern unsigned long pml4[512];
#define PTE_P 0x001ul
#define PTE_W 0x002ul
#define PTE_PS 0x080ul
#define ADDR_4K 0x000FFFFFFFFFF000ull
#define ADDR_2M 0x000FFFFFFFE00000ull
#define ADDR_1G 0x000FFFFFC0000000ull

static unsigned long *alloc_table(void){
    unsigned long *t=(unsigned long *)pmm_alloc_page();
    if(!t) return NULL;
    for(int i=0;i<512;i++) t[i]=0;
    return t;
}

/* Obtain a child page table. If boot established a large identity mapping,
   split it without changing the physical mapping or cache attributes. */
static unsigned long *get_table(unsigned long *parent,int index,int large_shift){
    unsigned long e=parent[index];
    if(!(e&PTE_P)){
        unsigned long *t=alloc_table(); if(!t) return NULL;
        parent[index]=(unsigned long)t|PTE_P|PTE_W;
        return t;
    }
    if((e&PTE_PS) && large_shift){
        unsigned long *t=alloc_table(); if(!t) return NULL;
        if(large_shift==30){
            unsigned long base=e&ADDR_1G;
            unsigned long attr=(e&0xFFFul)&~PTE_PS;
            for(int i=0;i<512;i++) t[i]=(base+(unsigned long)i*0x200000ull)|attr|PTE_PS;
        } else {
            unsigned long base=e&ADDR_2M;
            unsigned long attr=(e&0xFFFul)&~PTE_PS;
            /* PAT for a 2 MiB mapping is bit 12; it maps to PTE bit 7. */
            if(e&(1ul<<12)) attr|=PTE_PS;
            for(int i=0;i<512;i++) t[i]=(base+(unsigned long)i*0x1000ull)|attr;
        }
        parent[index]=(unsigned long)t|PTE_P|PTE_W;
        return t;
    }
    return (unsigned long *)(e&ADDR_4K);
}

static void map_region(u64 virt,u64 phys,u64 size,u64 flags){
    u64 v=virt&~0xFFFull, p=phys&~0xFFFull, end=virt+size;
    while(v<end){
        int i4=(v>>39)&0x1FF, i3=(v>>30)&0x1FF;
        int i2=(v>>21)&0x1FF, i1=(v>>12)&0x1FF;
        unsigned long *pdpt=get_table(pml4,i4,0); if(!pdpt)return;
        unsigned long *pd=get_table(pdpt,i3,30); if(!pd)return;
        unsigned long *pt=get_table(pd,i2,21); if(!pt)return;
        pt[i1]=p|PTE_P|PTE_W|flags;
        v+=0x1000; p+=0x1000;
    }
    __asm__ volatile("mov %0, %%cr3" :: "r"(pml4) : "memory");
}
void vmm_map_region(u64 virt,u64 phys,u64 size){ map_region(virt,phys,size,0); }
void vmm_map_mmio_region(u64 virt,u64 phys,u64 size){ map_region(virt,phys,size,0x18); }
