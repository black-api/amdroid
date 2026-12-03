/* qjs shim: <string.h> — the freestanding mem and str functions the project already
 * provides (src/lib/string.c), plus memchr and strnlen which quickjs-ng needs. Only on
 * the include path of the vendored QuickJS objects. */
#ifndef QJS_SHIM_STRING_H
#define QJS_SHIM_STRING_H
#include <stddef.h>

size_t strlen(const char *s);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strcpy(char *d, const char *s);
char  *strcat(char *d, const char *s);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *h, const char *n);
char  *strdup(const char *s);
char  *strndup(const char *s, size_t n);
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int v, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
/* provided by qjs_shim.c */
void  *memchr(const void *s, int c, size_t n);
size_t strnlen(const char *s, size_t n);
#endif
