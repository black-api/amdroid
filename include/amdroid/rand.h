#ifndef AMDROID_RAND_H
#define AMDROID_RAND_H
#include "amdroid/types.h"
/* Random bytes for keys: the kernel's pool (RDRAND when the CPU has it, timer jitter always),
 * XORed with the TPM's generator when there is a TPM. Under QEMU's default CPU there is no
 * RDRAND, so there the bytes rest on jitter alone: fine for testing, not for a real key. */
void rand_fill(void *buf, u32 n);
#endif
