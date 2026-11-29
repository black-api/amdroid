#ifndef AMDROID_NVME_H
#define AMDROID_NVME_H
#include "amdroid/types.h"
int nvme_init(void);
int nvme_disk_present(void);
int nvme_read_sectors(u32 lba, u8 count, void *buf);
int nvme_write_sectors(u32 lba, u8 count, const void *buf);
int nvme_flush(void);
#endif
