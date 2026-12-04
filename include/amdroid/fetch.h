#ifndef AMDROID_FETCH_H
#define AMDROID_FETCH_H
#include "amdroid/types.h"
/* Downloads one file over HTTP or HTTPS, following redirects. Blocks until it is here or
 * has failed. url may leave out "https://". On success returns NULL and *data is a kmalloc'd
 * buffer of *len bytes (the caller frees it); else why not, in words for the screen. */
const char *net_fetch(const char *url, u8 **data, u32 *len, u32 max);
#endif
