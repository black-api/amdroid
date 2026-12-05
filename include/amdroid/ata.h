#ifndef AMDROID_ATA_H
#define AMDROID_ATA_H
#include "amdroid/types.h"
int ata_init(void);
u64 ata_capacity(void);                                   /* sectors on the primary disk, 0 unknown */
int ata_read_sectors(u32 lba, u8 count, void *buf);
int ata_write_sectors(u32 lba, u8 count, const void *buf);
int ata_flush(void);
int ata_dev_present(int chan, int slave);                 /* chan 0 = primary IDE, 1 = secondary */
int ata_dev_read(int chan, int slave, u32 lba, u8 count, void *buf);
#endif
