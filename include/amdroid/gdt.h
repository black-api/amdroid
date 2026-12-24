#ifndef AMDROID_GDT_H
#define AMDROID_GDT_H
#include "amdroid/types.h"

/* Selectors. User selectors carry RPL 3. */
#define SEL_KCODE 0x08
#define SEL_KDATA 0x10
#define SEL_UCODE 0x1B   /* 0x18 | 3 */
#define SEL_UDATA 0x23   /* 0x20 | 3 */
/* sysretq pair (STAR user field 0x28: CS=field+16 -> idx7, SS=field+8 -> idx6) */
#define SEL_UCODE64 0x3B /* 0x38 | 3 */
#define SEL_UDATA64 0x33 /* 0x30 | 3 */
#define SEL_TSS   0x40

void gdt_init(void);
void gdt_load_ap(void);              /* the same GDT on another CPU core */
void gdt_set_rsp0(u64 rsp0);   /* kernel stack used when an interrupt arrives from user mode */
#endif
