#ifndef AMDROID_BLK_H
#define AMDROID_BLK_H
/* Block devices: every disk driver (legacy IDE, AHCI SATA, NVMe) registers its disks here,
 * and the file system picks the volume it mounts through blk_find_fat32(). Sectors are 512
 * bytes; LBAs are 64-bit. */
#include "amdroid/types.h"

#define BLK_MAX 8

typedef struct blkdev {
    char name[8];                 /* "ata0", "sata0", "nvme0" */
    char model[41];
    u64  sectors;                 /* 512-byte sectors */
    void *ctx;
    int (*read)(void *ctx, u64 lba, u32 count, void *buf);
    int (*write)(void *ctx, u64 lba, u32 count, const void *buf);
    int (*flush)(void *ctx);
} blkdev_t;

void      blk_init(void);                 /* finds the disks: IDE, AHCI, NVMe (after pci_init) */
int       blk_register(const blkdev_t *d);
int       blk_count(void);
blkdev_t *blk_get(int i);

/* A FAT32 volume to use as Am-Droid's disk: a disk that is one FAT32 volume, or a FAT32
 * partition (MBR or GPT) labelled AMDROID. Other partitions (an installed OS's EFI system
 * partition, a vendor's recovery partition) are never chosen, so Am-Droid writes nothing to
 * them. A volume labelled AMDROID wins. Returns 0 and the disk and first sector. */
int       blk_find_fat32(blkdev_t **dev, u64 *start, char label[12]);
/* The same search on one disk, accepting only a volume with this label. Returns 0 and its first sector. */
int       blk_find_volume_on(blkdev_t *d, const char *label, u64 *start);
/* The first FAT32 volume on this disk, whatever its label (a stick the user brought). */
int       blk_find_fat32_any_on(blkdev_t *d, u64 *start, char label[12]);

int ahci_init(void);
int nvme_init(void);
int sdhci_init(void);            /* SD cards through an SD Host Controller (PCI 08.05) */
#endif
