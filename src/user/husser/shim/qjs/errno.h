/* qjs shim: <errno.h> */
#ifndef QJS_SHIM_ERRNO_H
#define QJS_SHIM_ERRNO_H
extern int errno;
#define EPERM   1
#define ENOENT  2
#define EINTR   4
#define EIO     5
#define ENOMEM 12
#define EINVAL 22
#define ERANGE 34
#define EAGAIN 11
#define ETIMEDOUT 110
#endif
