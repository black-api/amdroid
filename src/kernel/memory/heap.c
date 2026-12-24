#include "amdroid/heap.h"
#include "amdroid/types.h"

#define HEAP_SIZE (192*1024*1024)   /* the browser buffers big pages and, in ultra mode, caches resources.
                                   * Must also fit a windowed Fuss app's arena (Settings: up to 90 MB,
                                   * fuss/gc.c arena_init): at 96 MB total the arena request could
                                   * never be satisfied contiguously and silently halved away. */
static char heap_buf[HEAP_SIZE];

typedef struct block {
    size_t size;
    int free;
    int owner;                  /* who asked for it: 0 the kernel, n+1 the GUI app n (heap_owner) */
    struct block *next;
} block_t;

int heap_owner = 0;             /* set by the GUI while an app's code runs */

static block_t *head = NULL;

/* IRQ-saving spinlock: kmalloc/kfree walk and mutate one shared free list;
 * a timer preemption mid-walk lets another task allocate/free the same
 * blocks (corruption seen during long ELF loads). */
static volatile int heap_lock_v;
static u64 heap_lock_acquire(void){
    u64 f;
    __asm__ volatile("pushf; pop %0; cli":"=r"(f));
    while(__sync_lock_test_and_set(&heap_lock_v, 1)) __asm__ volatile("pause");
    return f;
}
static void heap_lock_release(u64 f){
    __sync_lock_release(&heap_lock_v);
    __asm__ volatile("push %0; popf"::"r"(f):"memory");
}

void heap_init(void){
    head = (block_t*)heap_buf;
    head->size = HEAP_SIZE - sizeof(block_t);
    head->free = 1;
    head->next = NULL;
}

void *kmalloc(size_t size){
    if(size==0) return NULL;
    size = ALIGN_UP(size, 8);
    u64 f = heap_lock_acquire();
    void *res = NULL;
    block_t *cur = head;
    while(cur){
        if(cur->free && cur->size >= size){
            if(cur->size >= size + sizeof(block_t) + 8){
                block_t *nb = (block_t*)((char*)cur + sizeof(block_t) + size);
                nb->size = cur->size - size - sizeof(block_t);
                nb->free = 1;
                nb->next = cur->next;
                cur->size = size;
                cur->next = nb;
            }
            cur->free = 0;
            cur->owner = heap_owner;
            res = (char*)cur + sizeof(block_t);
            break;
        }
        cur = cur->next;
    }
    heap_lock_release(f);
    return res;
}

void kfree(void *ptr){
    if(!ptr) return;
    u64 f = heap_lock_acquire();
    block_t *b = (block_t*)((char*)ptr - sizeof(block_t));
    b->free = 1;
    /* coalesce */
    block_t *cur = head;
    while(cur && cur->next){
        if(cur->free && cur->next->free){
            cur->size += sizeof(block_t) + cur->next->size;
            cur->next = cur->next->next;
        } else {
            cur = cur->next;
        }
    }
    heap_lock_release(f);
}

/* Bytes in use (with headers), in all and for each owner below nowners. */
void heap_stats(u64 *used, u64 *total, u64 *by_owner, int nowners){
    u64 lf = heap_lock_acquire();
    u64 u = 0;
    for(int i = 0; i < nowners; i++) by_owner[i] = 0;
    for(block_t *b = head; b; b = b->next){
        if(b->free) continue;
        u64 n = b->size + sizeof(block_t);
        u += n;
        if(b->owner >= 0 && b->owner < nowners) by_owner[b->owner] += n;
    }
    if(used) *used = u;
    if(total) *total = HEAP_SIZE;
    heap_lock_release(lf);
}

void *kcalloc(size_t n, size_t sz){
    size_t t = n*sz;
    void *p = kmalloc(t);
    if(p) for(size_t i=0;i<t;i++) ((char*)p)[i]=0;
    return p;
}

void *krealloc(void *ptr, size_t size){
    if(!ptr) return kmalloc(size);
    if(size==0){ kfree(ptr); return NULL; }
    block_t *b = (block_t*)((char*)ptr - sizeof(block_t));
    if(b->size >= size) return ptr;
    void *np = kmalloc(size);
    if(np){ for(size_t i=0;i<b->size;i++) ((char*)np)[i]=((char*)ptr)[i]; kfree(ptr); }
    return np;
}
