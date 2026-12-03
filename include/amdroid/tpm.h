#ifndef AMDROID_TPM_H
#define AMDROID_TPM_H
#include "amdroid/types.h"
int tpm_init(void);
int tpm_present(void);
u32 tpm_vendor_id(void);
u32 tpm_version(void); /* 12 or 20 */
int tpm_get_random(void *buffer, u16 requested, u16 *received);
#endif
