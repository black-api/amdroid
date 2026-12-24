/* gc.c — arena and conservative mark-sweep collector for Fuss runtime values
 * (strings, arrays, structs). The AST and compile tables use the kernel heap
 * and are never collected.
 *
 * Roots are found by the caller (eval.c): the value stack, the globals, and
 * the C stack. Every aligned word that points into a live block keeps it.
 * Interior pointers count, so a pointer into the middle of a string is safe. */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/serial.h"
#include <string.h>

#define FZ_ARENA_BYTES (16u << 20)
#define HDR 16u
#define F_USED 1u
#define F_MARK 2u

typedef struct Blk { u32 size; u32 flags; struct Blk *next; } Blk;   /* next: free list only */

static unsigned char *arena_mem, *arena_lo, *arena_hi;   /* arena_mem: what kmalloc gave */
static Blk *freelist;
static u32 arena_want;           /* 0: the default size; a windowed program asks for less */

static Blk **blkindex;          /* all blocks, in address order (collection only) */
static size_t nblk;
static size_t blkcap;           /* entries blkindex holds; grow-only: reallocating it exact-size every
                                   collection needs a fresh contiguous heap block each time the arena
                                   fragments, which fails (and kills the program) once the heap is full */
static Blk **mstack;            /* mark stack */
static size_t nmstack, capmstack;

static void arena_init(void){
    /* Prefer a big arena, but fall back to smaller blocks: the kernel heap is
     * much fuller when a program is launched from the GUI (the framebuffer
     * back-buffer alone is several MB) than from the empty-heap text shell. */
    u32 want = arena_want ? arena_want : FZ_ARENA_BYTES;
    u32 floor = want < (2u << 20) ? want : (2u << 20);
    unsigned char *mem = NULL;
    while(want >= floor){                      /* down to 2 MB (or the size asked for) */
        mem = kmalloc(want + 16);
        if(mem) break;
        want /= 2;
    }
    if(!mem) fz_die("out of memory (interpreter arena)");
    {   /* say what we got: the halving above can land far below the ask */
        char num[16]; int nn = 0; u32 v = arena_want;
        char rev[16]; int nr = 0;
        if(!v) rev[nr++] = '0';
        while(v){ rev[nr++] = (char)('0' + v % 10); v /= 10; }
        while(nr) num[nn++] = rev[--nr];
        num[nn] = 0;
        const char *msg = "[fuss] arena ask=";
        while(*msg) serial_putc(*msg++);
        for(int i = 0; num[i]; i++) serial_putc(num[i]);
        msg = " got=";
        while(*msg) serial_putc(*msg++);
        v = want; nn = 0;
        if(!v) rev[nr++] = '0';
        while(v){ rev[nr++] = (char)('0' + v % 10); v /= 10; }
        while(nr) num[nn++] = rev[--nr];
        num[nn] = 0;
        for(int i = 0; num[i]; i++) serial_putc(num[i]);
        msg = " bytes\n";
        while(*msg) serial_putc(*msg++);
    }
    arena_mem = mem;
    arena_lo = (unsigned char*)(((unsigned long)mem + 15) & ~15ul);
    arena_hi = arena_lo + want;
    Blk *b = (Blk*)arena_lo;
    b->size = want - HDR;
    b->flags = 0;
    b->next = NULL;
    freelist = b;
    /* Preallocate the GC index while the heap is still empty: growing it later,
     * mid-collection under heap pressure, is how programs died with
     * "out of memory (gc index)". Best effort — growth still works without it. */
    blkcap = 0;
    blkindex = kmalloc(65536 * sizeof(Blk*));
    if(blkindex) blkcap = 65536;
}

static void *try_alloc(size_t n){
    size_t need = (n + 15) & ~(size_t)15;
    if(need < 16) need = 16;
    Blk **pp = &freelist;
    for(Blk *b = freelist; b; pp = &b->next, b = b->next){
        if(b->size < need) continue;
        if(b->size >= need + HDR + 16){
            /* split: the tail stays free in b's place on the list */
            Blk *r = (Blk*)((unsigned char*)(b + 1) + need);
            r->size = (u32)(b->size - need - HDR);
            r->flags = 0;
            r->next = b->next;
            b->size = (u32)need;
            *pp = r;
        } else {
            *pp = b->next;
        }
        b->flags = F_USED;
        b->next = NULL;
        memset(b + 1, 0, b->size);
        return b + 1;
    }
    return NULL;
}

/* The size the arena should grow to on first use (run.c sets it from the
 * Settings arena size for plain fuss_run_file runs, which otherwise fall
 * back to the 16 MiB default; windowed tasks set it per-state instead). */
void fz_gc_arena_want(u32 want){
    if(!arena_lo) arena_want = want;
}

/* Allocates zeroed memory for a runtime value. Collects garbage when full. */
void *fz_alloc(size_t n){
    if(!arena_lo) arena_init();
    void *p = try_alloc(n);
    if(p) return p;
    fz_gc_collect();
    p = try_alloc(n);
    if(!p) fz_die("out of memory (%u bytes needed, arena %u KiB)", (unsigned)n, (unsigned)((arena_hi - arena_lo) >> 10));
    return p;
}

void *fz_realloc_copy(void *old, size_t oldn, size_t newn){
    void *p = fz_alloc(newn);
    if(old && oldn) memcpy(p, old, oldn < newn ? oldn : newn);
    return p;
}

char *fz_strndup(const char *s, size_t n){
    size_t l = 0;
    while(l < n && s[l]) l++;
    char *d = fz_alloc(l + 1);
    memcpy(d, s, l);
    d[l] = 0;
    return d;
}
char *fz_strdup(const char *s){ return fz_strndup(s, (size_t)-1 >> 1); }

/* ---------- collection primitives ---------- */

void fz_gc_begin(void){
    size_t n = 0;
    for(Blk *b = (Blk*)arena_lo; (unsigned char*)b < arena_hi; b = (Blk*)((unsigned char*)(b + 1) + b->size)) n++;
    if(n > blkcap){                                /* grow (doubling), never shrink */
        size_t need = blkcap ? blkcap * 2 : 1024;
        while(need < n) need *= 2;
        Blk **nb = krealloc(blkindex, need * sizeof(Blk*));
        if(nb){ blkindex = nb; blkcap = need; }
        else if((nb = krealloc(blkindex, n * sizeof(Blk*))) != NULL){ blkindex = nb; blkcap = n; }
        else fz_die("out of memory (gc index)");
    }
    nblk = 0;
    for(Blk *b = (Blk*)arena_lo; (unsigned char*)b < arena_hi; b = (Blk*)((unsigned char*)(b + 1) + b->size))
        blkindex[nblk++] = b;
    nmstack = 0;
}

static void push_mark(Blk *b){
    if(nmstack == capmstack){
        capmstack = capmstack ? capmstack * 2 : 256;
        mstack = krealloc(mstack, capmstack * sizeof(Blk*));
        if(!mstack) fz_die("out of memory (gc stack)");
    }
    mstack[nmstack++] = b;
}

/* Marks the used block that contains address w, if there is one. */
static void consider(unsigned long w){
    if(w < (unsigned long)arena_lo || w >= (unsigned long)arena_hi) return;
    size_t lo = 0, hi = nblk;                 /* last block starting at or before w */
    while(hi - lo > 1){
        size_t mid = (lo + hi) / 2;
        if((unsigned long)blkindex[mid] <= w) lo = mid; else hi = mid;
    }
    Blk *b = blkindex[lo];
    if(!(b->flags & F_USED) || (b->flags & F_MARK)) return;
    if(w >= (unsigned long)(b + 1) + b->size) return;
    b->flags |= F_MARK;
    push_mark(b);
}

void fz_gc_mark_range(const void *lo, const void *hi){
    unsigned long a = ((unsigned long)lo + 7) & ~7ul;
    unsigned long end = (unsigned long)hi;
    for(; a + 8 <= end; a += 8) consider(*(unsigned long*)a);
}

void fz_gc_drain(void){
    while(nmstack){
        Blk *b = mstack[--nmstack];
        unsigned long p = (unsigned long)(b + 1);
        for(u32 i = 0; i + 8 <= b->size; i += 8) consider(*(unsigned long*)(p + i));
    }
}

/* Frees every unmarked block and rebuilds the free list (coalescing neighbours). */
void fz_gc_sweep(void){
    freelist = NULL;
    Blk *tail = NULL;
    Blk *b = (Blk*)arena_lo;
    while((unsigned char*)b < arena_hi){
        Blk *nb = (Blk*)((unsigned char*)(b + 1) + b->size);
        if(b->flags & F_USED){
            if(b->flags & F_MARK) b->flags &= ~F_MARK;
            else b->flags = 0;
        }
        if(!(b->flags & F_USED)){
            while((unsigned char*)nb < arena_hi && !(nb->flags & F_USED)){
                b->size += HDR + nb->size;
                nb = (Blk*)((unsigned char*)(b + 1) + b->size);
            }
            b->next = NULL;
            if(tail) tail->next = b; else freelist = b;
            tail = b;
        }
        b = nb;
    }
}

/* ---------- one program's heap, for programs running in windows ---------- */
void fz_gc_swap(fz_state_t *st, int save){
    if(save){
        st->arena_mem = arena_mem; st->arena_lo = arena_lo; st->arena_hi = arena_hi;
        st->freelist = freelist; st->blkindex = blkindex; st->nblk = nblk; st->blkcap = blkcap;
        st->mstack = mstack; st->nmstack = nmstack; st->capmstack = capmstack; st->arena_want = arena_want;
    } else {
        arena_mem = st->arena_mem; arena_lo = st->arena_lo; arena_hi = st->arena_hi;
        freelist = st->freelist; blkindex = st->blkindex; nblk = st->nblk; blkcap = st->blkcap;
        mstack = st->mstack; nmstack = st->nmstack; capmstack = st->capmstack; arena_want = st->arena_want;
    }
}

void fz_gc_release(fz_state_t *st){
    if(st->arena_mem) kfree(st->arena_mem);
    if(st->blkindex) kfree(st->blkindex);
    if(st->mstack) kfree(st->mstack);
    st->arena_mem = st->arena_lo = st->arena_hi = 0;
    st->freelist = st->blkindex = st->mstack = 0;
    st->nblk = st->blkcap = st->nmstack = st->capmstack = 0;
}
