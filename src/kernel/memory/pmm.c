#include "amdroid/pmm.h"
#include "amdroid/console.h"
#include "amdroid/types.h"

#define PAGE_SIZE 4096
/* The bitmap covers up to 64 GB (2 MiB); the real total comes from the multiboot memory
 * map. Physical addresses are used as pointers (identity mapping), so a page is usable only
 * where it is identity mapped: the first 1 GB (boot.asm) and RAM from 2 GB up (mapped here
 * with 2 MB pages). 1..2 GB is skipped: every process has its own memory at those virtual
 * addresses (vm.c), so RAM there could not be reached through its own address. */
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
extern int vmm_map_huge(u64 start, u64 end);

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
    int nhigh = 0;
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
    /* also reserve pages for bitmap? bitmap is in BSS (kernel) already covered by kernel region; skip */

    console_printf("[pmm] total pages: %llu free: %llu (%llu MB)\n",
        (unsigned long long)total_pages, (unsigned long long)free_pages,
        (unsigned long long)(free_pages*4096/1024/1024));
}

/* The search starts where the last one ended (alloc_hint) and skips full bytes of the
 * bitmap, so handing out thousands of pages for a new process stays quick. */
void *pmm_alloc_page(void){
    if(!free_pages) return NULL;
    for(int pass = 0; pass < 2; pass++){
        u64 i = pass ? 0 : alloc_hint, stop = pass ? alloc_hint : total_pages;
        while(i < stop){
            if((i & 7) == 0 && bitmap[i / 8] == 0xFF){ i += 8; continue; }
            if(!bitmap_test(i)){
                bitmap_set(i);
                free_pages--;
                alloc_hint = i + 1;
                return (void*)(i*PAGE_SIZE);
            }
            i++;
        }
    }
    return NULL;
}

void pmm_free_page(void *p){
    u64 i = (u64)p / PAGE_SIZE;
    if(i < total_pages && bitmap_test(i)){
        bitmap_clear(i);
        free_pages++;
        if(i < alloc_hint) alloc_hint = i;
    }
}

u64 pmm_total_pages(void){ return usable_pages; }
u64 pmm_free_pages(void){ return free_pages; }
