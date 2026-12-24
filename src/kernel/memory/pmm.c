#include "amdroid/pmm.h"
#include "amdroid/console.h"
#include "amdroid/types.h"

#define PAGE_SIZE 4096
/* The bitmap covers up to 64 GB (2 MiB); the real total comes from the multiboot memory
 * map. Physical addresses are used as pointers (identity mapping), so a page the kernel
 * itself uses (heap, page tables, drivers' buffers) must be identity mapped: the first 1 GB
 * (boot.asm) and RAM from 2 GB up (mapped here with 2 MB pages).
 * Every process has its own memory at the virtual addresses 1..2 GB (vm.c), so RAM at those
 * PHYSICAL addresses cannot be identity mapped. It is not wasted: it is the "user pool", the
 * pages of a process's own memory (pmm_alloc_user_page). The kernel reaches them only through
 * an alias window (PMM_ALIAS + address) that every address space shares; pmm_phys_ptr() gives
 * the pointer. On a machine with 2 GB this gives the processes the second gigabyte. */
#define PMM_MAX_MEM (64ull * 1024 * 1024 * 1024)
#define LOW_END     (1ull << 30)                    /* identity mapped by boot.asm */
#define HIGH_START  (2ull << 30)                    /* identity mapped by pmm_init */
#define MAX_PAGES (PMM_MAX_MEM / PAGE_SIZE)
#define BITMAP_BYTES (MAX_PAGES / 8)

static u8 bitmap[BITMAP_BYTES];
static u64 total_pages = 0;
static u64 free_pages = 0;
static u64 alloc_hint = 0;
static u64 usable_pages = 0;          /* RAM the allocator can hand out (for "total") */
static u64 user_free = 0;             /* free pages in the user pool (1..2 GB) */
static u64 user_hint = 0;
#define LOW_PG  (LOW_END / PAGE_SIZE)
#define HIGH_PG (HIGH_START / PAGE_SIZE)
extern int vmm_map_alias(u64 start, u64 end, u64 alias);
extern int vmm_map_huge(u64 start, u64 end);

/* Allocator lock: bitmap test+set must be atomic against timer preemption
 * and other CPUs, or two allocations can be handed the same page (seen as
 * intermittent corruption when a long loader run allocated thousands of
 * pages: the loader task got preempted mid-scan and another task took the
 * page being allocated). IRQ-saving spinlock; never held across calls into
 * other locked allocators (alloc_user_page drops it before the fallback). */
static volatile int pmm_lock_v;
static u64 pmm_lock_acquire(void){
    u64 f;
    __asm__ volatile("pushf; pop %0; cli":"=r"(f));
    while(__sync_lock_test_and_set(&pmm_lock_v, 1)) __asm__ volatile("pause");
    return f;
}
static void pmm_lock_release(u64 f){
    __sync_lock_release(&pmm_lock_v);
    __asm__ volatile("push %0; popf"::"r"(f):"memory");
}

static void bitmap_set(u64 i){ bitmap[i/8] |= (1<<(i%8)); }
static void bitmap_clear(u64 i){ bitmap[i/8] &= ~(1<<(i%8)); }
static int bitmap_test(u64 i){ return bitmap[i/8] & (1<<(i%8)); }

/* mark region [start,end) pages used */
static void mark_used(u64 start_page, u64 num){
    for(u64 i=0;i<num;i++) if(!bitmap_test(start_page+i)){ bitmap_set(start_page+i); if(free_pages) free_pages--; }
}
static void mark_free(u64 start_page, u64 num){
    for(u64 i=0;i<num;i++) if(bitmap_test(start_page+i)){ bitmap_clear(start_page+i); free_pages++; }
}

void pmm_init(u32 mbi){
    static u64 high[32][2];            /* RAM ranges from 2 GB, mapped at the end */
    static u64 uranges[8][2];          /* RAM ranges inside 1..2 GB: the user pool */
    int nhigh = 0, nuser = 0;
    /* zero bitmap => all free initially */
    for(u64 i=0;i<BITMAP_BYTES;i++) bitmap[i]=0;
    free_pages=0; total_pages=0; alloc_hint=0;

    /* parse multiboot2 */
    u8 *ptr = (u8*)(u64)mbi;
    u32 total_size = *(u32*)ptr; (void)total_size;
    ptr += 8; /* skip total_size + reserved */
    u64 max_addr = 0;
    /* first pass: determine max available memory */
    u8 *end = (u8*)(u64)mbi + total_size;
    u8 *p = ptr;
    while(p < end){
        u32 type = *(u32*)p;
        u32 size = *(u32*)(p+4);
        if(size==0) break;
        if(type==6){ /* mmap */
            u32 entry_size = *(u32*)(p+8);
            /* entries start at p+16 */
            u8 *e = p+16;
            u8 *eend = p+size;
            while(e < eend){
                u64 base = *(u64*)e;
                u64 len = *(u64*)(e+8);
                u32 mtype = *(u32*)(e+16);
                if(mtype==1){
                    u64 top = base+len;
                    if(top>max_addr) max_addr=top;
                }
                e += entry_size;
            }
        }
        p += ALIGN_UP(size,8);
    }
    if(max_addr > PMM_MAX_MEM) max_addr = PMM_MAX_MEM;    /* the bitmap's reach */
    total_pages = max_addr / PAGE_SIZE;
    /* initially mark all pages used, then free available regions */
    for(u64 i=0;i<total_pages;i++){ bitmap_set(i); }
    free_pages = 0;

    /* second pass: free available regions */
    p = ptr;
    while(p < end){
        u32 type = *(u32*)p;
        u32 size = *(u32*)(p+4);
        if(size==0) break;
        if(type==6){
            u32 entry_size = *(u32*)(p+8);
            u8 *e = p+16;
            u8 *eend = p+size;
            while(e < eend){
                u64 base = *(u64*)e;
                u64 len = *(u64*)(e+8);
                u32 mtype = *(u32*)(e+16);
                if(mtype==1){
                    u64 top = base + len;
                    if(top > PMM_MAX_MEM) top = PMM_MAX_MEM;
                    /* below 1 GB: already mapped */
                    if(base < LOW_END){
                        u64 e2 = top < LOW_END ? top : LOW_END;
                        u64 sp = (base + PAGE_SIZE - 1) / PAGE_SIZE, ep = e2 / PAGE_SIZE;
                        if(ep > sp){ mark_free(sp, ep - sp); usable_pages += ep - sp; }
                    }
                    /* 1..2 GB: whole 2 MB pages, the user pool (mapped through the alias window below) */
                    {
                        u64 ub = base < LOW_END ? LOW_END : base;
                        u64 ue = top < HIGH_START ? top : HIGH_START;
                        ub = (ub + 0x1FFFFF) & ~0x1FFFFFULL;
                        ue &= ~0x1FFFFFULL;
                        if(ue > ub && nuser < 8){ uranges[nuser][0] = ub; uranges[nuser][1] = ue; nuser++; }
                    }
                    /* from 2 GB: whole 2 MB pages of RAM, mapped once the kernel is reserved */
                    u64 hb = base < HIGH_START ? HIGH_START : base;
                    hb = (hb + 0x1FFFFF) & ~0x1FFFFFULL;
                    u64 he = top & ~0x1FFFFFULL;
                    if(he > hb && nhigh < 32){ high[nhigh][0] = hb; high[nhigh][1] = he; nhigh++; }
                }
                e += entry_size;
            }
        }
        p += ALIGN_UP(size,8);
    }

    /* reserve kernel region */
    extern char __kernel_start[], __kernel_end[];
    u64 ks = (u64)__kernel_start / PAGE_SIZE;
    u64 ke = ((u64)__kernel_end + PAGE_SIZE - 1) / PAGE_SIZE;
    mark_used(0, ke); /* reserve up to kernel end (includes low mem) */
    /* (the kernel image stays in the total: it is RAM in use) */
    /* now RAM above 2 GB: its page directories come from free low memory, never the kernel's */
    for(int i = 0; i < nhigh; i++)
        if(vmm_map_huge(high[i][0], high[i][1]) == 0){
            mark_free(high[i][0] / PAGE_SIZE, (high[i][1] - high[i][0]) / PAGE_SIZE);
            usable_pages += (high[i][1] - high[i][0]) / PAGE_SIZE;
        }
    (void)ks;
    for(int i = 0; i < nuser; i++){
        if(vmm_map_alias(uranges[i][0], uranges[i][1], PMM_ALIAS) != 0) continue;     /* not reachable: leave it unused */
        for(u64 a = uranges[i][0]; a < uranges[i][1]; a += PAGE_SIZE){
            u64 pg = a / PAGE_SIZE;
            if(bitmap_test(pg)){ bitmap_clear(pg); user_free++; usable_pages++; }
        }
    }
    /* GRUB's boot information (memory map, framebuffer, command line, the ACPI pointer) may sit in RAM that is now
     * free, including the user pool: keep it until the kernel has read it all. */
    {
        u64 a = (u64)mbi / PAGE_SIZE, b = ((u64)mbi + total_size + PAGE_SIZE - 1) / PAGE_SIZE;
        for(u64 pg = a; pg < b && pg < total_pages; pg++){
            if(bitmap_test(pg)) continue;
            bitmap_set(pg);
            if(pg >= LOW_PG && pg < HIGH_PG){ if(user_free) user_free--; }
            else if(free_pages) free_pages--;
        }
    }
    /* also reserve pages for bitmap? bitmap is in BSS (kernel) already covered by kernel region; skip */

    console_printf("[pmm] total pages: %llu free: %llu (%llu MB), of which %llu MB are process memory only\n",
        (unsigned long long)total_pages, (unsigned long long)(free_pages + user_free),
        (unsigned long long)((free_pages + user_free)*4096/1024/1024), (unsigned long long)(user_free*4096/1024/1024));
}

/* The search starts where the last one ended (alloc_hint) and skips full bytes of the
 * bitmap, so handing out thousands of pages for a new process stays quick. */
void *pmm_alloc_page(void){
    u64 f = pmm_lock_acquire();
    void *res = NULL;
    if(free_pages){
        for(int pass = 0; pass < 2 && !res; pass++){
            u64 i = pass ? 0 : alloc_hint, stop = pass ? alloc_hint : total_pages;
            while(i < stop){
                if(i >= LOW_PG && i < HIGH_PG){ i = HIGH_PG; continue; }      /* the user pool is not for the kernel */
                if((i & 7) == 0 && bitmap[i / 8] == 0xFF){ i += 8; continue; }
                if(!bitmap_test(i)){
                    bitmap_set(i);
                    free_pages--;
                    alloc_hint = i + 1;
                    res = (void*)(i*PAGE_SIZE);
                    break;
                }
                i++;
            }
        }
    }
    pmm_lock_release(f);
    return res;
}

/* A page for a process's own memory: from the user pool when it has one, else like pmm_alloc_page.
 * Returns the PHYSICAL address (0 if none); reach it with pmm_phys_ptr(). */
u64 pmm_alloc_user_page(void){
    u64 res = 0;
    int have = 0;
    u64 f = pmm_lock_acquire();
    if(user_free){
        u64 n = HIGH_PG - LOW_PG;
        for(u64 k = 0; k < n; k++){
            u64 i = LOW_PG + (user_hint + k) % n;
            if(i < total_pages && !bitmap_test(i)){
                bitmap_set(i);
                user_free--;
                user_hint = i - LOW_PG + 1;
                res = i * PAGE_SIZE;
                have = 1;
                break;
            }
        }
    }
    pmm_lock_release(f);
    if(have) return res;
    return (u64)(unsigned long)pmm_alloc_page();
}

void *pmm_phys_ptr(u64 pa){
    if(pa >= LOW_END && pa < HIGH_START) return (void *)(unsigned long)(PMM_ALIAS + pa);
    return (void *)(unsigned long)pa;
}

/* 'n' pages that are physically next to each other, the first 'align' pages aligned (a power of two), below 1 GB.
 * For devices that DMA into one ring (the Wi-Fi card's queues). Never freed. NULL if no such run is free. */
void *pmm_alloc_contig(u64 n, u64 align){
    if(!n || !align) return NULL;
    u64 f = pmm_lock_acquire();
    u64 top = total_pages < LOW_PG ? total_pages : LOW_PG;
    u64 found = 0;
    for(u64 i = 256; i + n <= top; i += align){            /* above the first MB */
        u64 k = 0;
        while(k < n && !bitmap_test(i + k)) k++;
        if(k < n) continue;
        for(k = 0; k < n; k++){ bitmap_set(i + k); if(free_pages) free_pages--; }
        found = i;
        break;
    }
    pmm_lock_release(f);
    if(!found) return NULL;
    u8 *p = (u8*)(found * PAGE_SIZE);
    for(u64 b = 0; b < n * PAGE_SIZE; b++) p[b] = 0;
    return p;
}

void pmm_free_page(void *p){
    u64 f = pmm_lock_acquire();
    u64 i = (u64)p / PAGE_SIZE;
    if(i < total_pages && bitmap_test(i)){
        bitmap_clear(i);
        if(i >= LOW_PG && i < HIGH_PG){ user_free++; }
        else { free_pages++; if(i < alloc_hint) alloc_hint = i; }
    }
    pmm_lock_release(f);
}

u64 pmm_total_pages(void){ return usable_pages; }
u64 pmm_free_pages(void){ return free_pages + user_free; }
u64 pmm_user_pool_free(void){ return user_free; }
