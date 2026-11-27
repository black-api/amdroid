/* qjs shim: <stdlib.h> — allocation routes to heap_shim (kmalloc family); the few
 * numeric/process helpers quickjs-ng uses are in qjs_shim.c. */
#ifndef QJS_SHIM_STDLIB_H
#define QJS_SHIM_STDLIB_H
#include <stddef.h>

/* heap_shim.c */
void *kmalloc(size_t size);
void  kfree(void *ptr);
void *kcalloc(size_t n, size_t sz);
void *krealloc(void *ptr, size_t size);

static inline void *malloc(size_t n)            { return kmalloc(n); }
static inline void  free(void *p)               { kfree(p); }
static inline void *calloc(size_t n, size_t sz) { return kcalloc(n, sz); }
static inline void *realloc(void *p, size_t n)  { return krealloc(p, n); }

/* qjs_shim.c */
void   abort(void) __attribute__((noreturn));
void   exit(int status) __attribute__((noreturn));
int    abs(int x);
long   labs(long x);
long long llabs(long long x);
int    atoi(const char *s);
double strtod(const char *s, char **end);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
void   qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *));

/* alloca is a compiler builtin; quickjs.c does not include <alloca.h> on this target */
#define alloca(n) __builtin_alloca(n)

#ifndef EXIT_SUCCESS
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#endif
#endif
