/* qjs shim: <pthread.h> — cutils.h includes it and typedefs its thread wrappers to
 * pthread types. With CONFIG_ATOMICS disabled (-D__STDC_NO_ATOMICS__=1) none of the
 * wrappers are emitted, so only the opaque types need to exist. The declarations are
 * kept so the unused static-inline bodies parse cleanly. */
#ifndef QJS_SHIM_PTHREAD_H
#define QJS_SHIM_PTHREAD_H
#include <stddef.h>

typedef unsigned long pthread_t;
typedef int  pthread_once_t;
typedef struct { long _o[8]; } pthread_mutex_t;
typedef struct { long _o[8]; } pthread_cond_t;
typedef struct { long _o[8]; } pthread_attr_t;
typedef struct { long _o[2]; } pthread_condattr_t;

#define PTHREAD_ONCE_INIT 0
#define PTHREAD_CREATE_DETACHED 1
#define PTHREAD_CREATE_JOINABLE 0

int pthread_once(pthread_once_t *, void (*)(void));
int pthread_mutex_init(pthread_mutex_t *, const void *);
int pthread_mutex_destroy(pthread_mutex_t *);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_cond_init(pthread_cond_t *, const void *);
int pthread_cond_destroy(pthread_cond_t *);
int pthread_cond_signal(pthread_cond_t *);
int pthread_cond_broadcast(pthread_cond_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const void *);
int pthread_condattr_init(pthread_condattr_t *);
int pthread_condattr_destroy(pthread_condattr_t *);
int pthread_condattr_setclock(pthread_condattr_t *, int);
int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_attr_init(pthread_attr_t *);
int pthread_attr_destroy(pthread_attr_t *);
int pthread_attr_setdetachstate(pthread_attr_t *, int);
int pthread_attr_setstacksize(pthread_attr_t *, size_t);
#endif
