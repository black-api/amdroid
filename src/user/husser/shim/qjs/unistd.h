/* qjs shim: <unistd.h> — cutils.h includes it; the browser engine needs none of its
 * calls, only the ssize_t type. */
#ifndef QJS_SHIM_UNISTD_H
#define QJS_SHIM_UNISTD_H
#include <stddef.h>
typedef long ssize_t;
ssize_t readlink(const char *path, char *buf, size_t bufsiz);
#endif
