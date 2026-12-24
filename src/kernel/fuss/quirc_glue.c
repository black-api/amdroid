/* quirc_glue.c — the libc gap-fill for the vendored quirc QR decoder
 * (src/kernel/fuss/quirc/, ISC-licensed, by Daniel Beer): malloc/free/calloc go to
 * the kernel heap, sqrt/fabs to kmath. Compiled into the kernel; used by the
 * qr_decode FUSS builtin. */
#include <stddef.h>
#include <string.h>
#include "amdroid/heap.h"
#include "amdroid/kmath.h"

void *malloc(size_t n){ return kmalloc(n); }
void free(void *p){ kfree(p); }
void *calloc(size_t n, size_t sz){
    size_t total = n * sz;
    void *p = kmalloc(total);
    if(p) memset(p, 0, total);
    return p;
}
double sqrt(double x){ return ksqrt(x); }
double fabs(double x){ return kfabs(x); }
int abs(int x){ return x < 0 ? -x : x; }
double rint(double x){ return x >= 0 ? kfloor(x + 0.5) : kceil(x - 0.5); }
