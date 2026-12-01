#ifndef AMDROID_TEL_INTERNAL_H
#define AMDROID_TEL_INTERNAL_H
/* Shared between the telephony service's own files (not for apps). */
#include "amdroid/tel.h"

/* telstore.c */
void tel_store_load(void);
void tel_store_tick(u64 now);
void tel_store_flush(void);
void tel_log_add(const tel_log_t *e);

#endif
