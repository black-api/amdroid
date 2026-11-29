#ifndef AMDROID_AHCI_H
#define AMDROID_AHCI_H
#include "amdroid/types.h"
int ahci_init(void);
int ahci_disk_present(void);
int ahci_read_sectors(u32 lba, u8 count, void *buf);
int ahci_write_sectors(u32 lba, u8 count, const void *buf);
int ahci_flush(void);
#endif
