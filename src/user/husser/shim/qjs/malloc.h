/* qjs shim: <malloc.h> — quickjs-ng asks the allocator for a block's usable size for
 * its GC accounting; heap_shim stores it in the block header. */
#ifndef QJS_SHIM_MALLOC_H
#define QJS_SHIM_MALLOC_H
#include <stddef.h>
size_t malloc_usable_size(void *ptr);
#endif
