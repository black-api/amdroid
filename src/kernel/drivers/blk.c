/* blk.c — the list of disks, partition tables (MBR, GPT) and choosing the FAT32 volume. */
#include "amdroid/blk.h"
#include "amdroid/bootguard.h"
#include "amdroid/ata.h"
#include "amdroid/console.h"
#include "amdroid/heap.h"
#include <string.h>

static blkdev_t devs[BLK_MAX];
static int ndevs;

int blk_register(const blkdev_t *d){
    if(ndevs >= BLK_MAX) return -1;
    devs[ndevs] = *d;
    u64 mb = d->sectors / 2048;
    console_printf("[blk] %s: %s, %u MB\n", d->name, d->model[0] ? d->model : "disk", (u32)mb);
    return ndevs++;
}
int blk_count(void){ return ndevs; }
blkdev_t *blk_get(int i){ return i >= 0 && i < ndevs ? &devs[i] : 0; }

/* ---- the legacy IDE primary master, as a block device ---- */
static int ata_rd(void *c, u64 lba, u32 n, void *buf){
    (void)c;
    u8 *p = buf;
    while(n){
        u32 k = n > 128 ? 128 : n;
        if(lba + k > 0x0FFFFFFF || ata_read_sectors((u32)lba, (u8)k, p) != 0) return -1;
        lba += k; n -= k; p += k * 512;
    }
    return 0;
}
static int ata_wr(void *c, u64 lba, u32 n, const void *buf){
    (void)c;
    const u8 *p = buf;
    while(n){
        u32 k = n > 128 ? 128 : n;
        if(lba + k > 0x0FFFFFFF || ata_write_sectors((u32)lba, (u8)k, p) != 0) return -1;
        lba += k; n -= k; p += k * 512;
    }
    return 0;
}
static int ata_fl(void *c){ (void)c; return ata_flush(); }

static int step_ide(void){
    if(ata_init() == 0){
        u64 size = ata_capacity();                     /* (the most LBA28 reaches, if it will not say) */
        blkdev_t d = { .name = "ata0", .model = "IDE disk", .sectors = size ? size : 0x0FFFFFFF,
                       .read = ata_rd, .write = ata_wr, .flush = ata_fl };
        blk_register(&d);
    }
    return 0;
}

void blk_init(void){
    /* each driver is guarded on its own: a bad one is given up and the others still start */
    bg_run(BG_IDE, step_ide);
    bg_run(BG_AHCI, ahci_init);
    bg_run(BG_NVME, nvme_init);
    bg_run(BG_SDHCI, sdhci_init);  /* an SD card in a laptop's card reader is a disk too */
}

/* ---- finding a FAT32 volume ---- */
static u8 sec[512];

static u32 rd32(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 rd64(const u8 *p){ return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }

/* the sector at 'lba' starts a FAT32 file system: fills its label */
static int is_fat32(blkdev_t *d, u64 lba, char label[12]){
    if(d->read(d->ctx, lba, 1, sec) != 0) return 0;
    if(sec[510] != 0x55 || sec[511] != 0xAA) return 0;
    if(sec[11] != 0x00 || sec[12] != 0x02) return 0;           /* 512 bytes a sector */
    if(!sec[13] || !sec[16]) return 0;                          /* sectors a cluster, FATs */
    if(sec[17] || sec[18]) return 0;                            /* FAT32 has no fixed root */
    if(memcmp(sec + 82, "FAT32", 5) != 0 && rd32(sec + 36) == 0) return 0;
    for(int i = 0; i < 11; i++) label[i] = (char)sec[71 + i];
    label[11] = 0;
    for(int i = 10; i >= 0 && label[i] == ' '; i--) label[i] = 0;
    return 1;
}

typedef struct { blkdev_t *d; u64 lba; char label[12]; } cand_t;
#define CAND_MAX 16

static const u8 esp_guid[16] = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };

/* Every FAT32 volume on the disk whose label is want (NULL: any label). */
static void scan_disk(blkdev_t *d, cand_t *c, int *nc, const char *want){
    char label[12];
    if(is_fat32(d, 0, label)){                       /* the whole disk is one FAT32 */
        /* a whole-disk volume is used whatever its label (this is how an SD card or a
           stick erased as one FAT32 volume arrives); partitions need the wanted label */
        if(*nc < CAND_MAX){ c[*nc].d = d; c[*nc].lba = 0; memcpy(c[*nc].label, label, 12); (*nc)++; }
        return;
    }
    if(d->read(d->ctx, 0, 1, sec) != 0 || sec[510] != 0x55 || sec[511] != 0xAA) return;
    u8 mbr[64];
    memcpy(mbr, sec + 446, 64);
    if(mbr[4] == 0xEE){                              /* protective MBR: a GPT disk */
        if(d->read(d->ctx, 1, 1, sec) != 0 || memcmp(sec, "EFI PART", 8) != 0) return;
        u64 ents = rd64(sec + 72);
        u32 count = rd32(sec + 80), esz = rd32(sec + 84);
        if(esz < 128 || esz > 512 || count > 256) return;
        u8 *tab = kmalloc(512);
        if(!tab) return;
        u64 cur = (u64)-1;
        for(u32 i = 0; i < count; i++){
            u64 off = (u64)i * esz;
            if(ents + off / 512 != cur){ cur = ents + off / 512; if(d->read(d->ctx, cur, 1, tab) != 0) break; }
            const u8 *e = tab + off % 512;
            int empty = 1;
            for(int k = 0; k < 16; k++) if(e[k]){ empty = 0; break; }
            if(empty) continue;
            if(memcmp(e, esp_guid, 16) == 0) continue;            /* never the EFI system partition */
            u64 first = rd64(e + 32);
            if(*nc < CAND_MAX && is_fat32(d, first, label) && (!want || !strcmp(label, want))){
                c[*nc].d = d; c[*nc].lba = first; memcpy(c[*nc].label, label, 12); (*nc)++;
            }
        }
        kfree(tab);
        return;
    }
    for(int p = 0; p < 4; p++){                      /* MBR primary partitions */
        const u8 *e = mbr + p * 16;
        u8 type = e[4];
        if(type != 0x0B && type != 0x0C && type != 0x1B && type != 0x1C) continue;   /* FAT32 types; not 0xEF (EFI) */
        u64 first = rd32(e + 8);
        if(*nc < CAND_MAX && is_fat32(d, first, label) && (!want || !strcmp(label, want))){
            c[*nc].d = d; c[*nc].lba = first; memcpy(c[*nc].label, label, 12); (*nc)++;
        }
    }
}

int blk_find_volume_on(blkdev_t *d, const char *label, u64 *start){
    cand_t c[CAND_MAX];
    int nc = 0;
    scan_disk(d, c, &nc, label);
    for(int i = 0; i < nc; i++) if(!strcmp(c[i].label, label)){ *start = c[i].lba; return 0; }
    return -1;
}

/* The first FAT32 volume on the disk, whatever its label (a stick the user brought). */
int blk_find_fat32_any_on(blkdev_t *d, u64 *start, char label[12]){
    cand_t c[CAND_MAX];
    int nc = 0;
    scan_disk(d, c, &nc, NULL);
    if(!nc) return -1;
    *start = c[0].lba;
    if(label) memcpy(label, c[0].label, 12);
    return 0;
}

int blk_find_fat32(blkdev_t **dev, u64 *start, char label[12]){
    cand_t c[CAND_MAX];
    int nc = 0;
    for(int i = 0; i < ndevs; i++) scan_disk(&devs[i], c, &nc, "AMDROID");
    if(!nc) return -1;
    int pick = 0;
    for(int i = 0; i < nc; i++) if(!strcmp(c[i].label, "AMDROID")){ pick = i; break; }
    *dev = c[pick].d; *start = c[pick].lba;
    if(label) memcpy(label, c[pick].label, 12);
    return 0;
}
