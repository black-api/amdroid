#include "amdroid/fat32.h"
#include "amdroid/ata.h"
#include "amdroid/console.h"
#include "amdroid/heap.h"
#include "amdroid/types.h"
#include "amdroid/usb.h"
#include "amdroid/blk.h"
#include "amdroid/logo.h"
#include "amdroid/fb.h"
#include <string.h>

/* The volume the driver works on: the FAT32 volume blk_find_fat32() chose (an IDE, SATA or
   NVMe disk, maybe a partition of it), or a USB disk after fat32_mount_usb(). Every disk
   access goes through these helpers; LBAs are relative to the volume. */
static int on_usb;
static blkdev_t *vol_dev;
static u64 vol_start;
/* The boot volume, kept so "back to the disk" works after visiting a USB stick. */
static blkdev_t *boot_dev;
static u64 boot_start;
/* A volume mounted to look at, not to change: a stick the user brought. */
static int read_only;
static int vol_read(u32 lba, u32 n, void *buf){
    if(on_usb) return usb_disk_read(lba, n, buf);
    return vol_dev ? vol_dev->read(vol_dev->ctx, vol_start + lba, n, buf) : -1;
}
static int vol_write(u32 lba, u32 n, const void *buf){
    if(read_only) return -1;
    if(on_usb) return usb_disk_write(lba, n, buf);
    return vol_dev ? vol_dev->write(vol_dev->ctx, vol_start + lba, n, buf) : -1;
}
static void vol_flush(void){
    if(!on_usb && vol_dev && vol_dev->flush) vol_dev->flush(vol_dev->ctx);
}

static u8 sector_buf[512];
static u8 fat_cache[512];
static u32 fat_cache_sec = 0xFFFFFFFFu;
static u32 alloc_hint = 2;            /* where the last free cluster was found */
static u32 bytes_per_sector, sectors_per_cluster, reserved_sectors, num_fats, fat_size, root_cluster;
static u32 fat_start, data_start, total_clusters, fsinfo_sector;

static int read_sector(u32 lba){ return vol_read(lba,1,sector_buf); }

/* reads the BPB of the current volume and sets up the driver's view of it */
static int mounted;                 /* a volume was read successfully */
int fat32_ready(void){ return mounted; }

static int mount_volume(void){
    mounted = 0;
    fat_cache_sec = 0xFFFFFFFFu; alloc_hint = 2;
    if(read_sector(0)!=0) return -1;
    /* BPB */
    bytes_per_sector = *(u16*)(sector_buf+11);
    sectors_per_cluster = sector_buf[13];
    reserved_sectors = *(u16*)(sector_buf+14);
    num_fats = sector_buf[16];
    /* total sectors 16/32 */
    u32 total16 = *(u16*)(sector_buf+19);
    u32 total32 = *(u32*)(sector_buf+32);
    u32 total = total16 ? total16 : total32;
    fat_size = *(u32*)(sector_buf+36);
    root_cluster = *(u32*)(sector_buf+44);
    if(bytes_per_sector != 512){ console_printf("[fat32] bad bps %u\n", bytes_per_sector); return -1; }
    /* geometry checks: a bad or non-FAT32 boot sector must fail the mount, not divide by zero
       or send the FAT walker off the end of the volume */
    if(sector_buf[510]!=0x55 || sector_buf[511]!=0xAA ||
       !sectors_per_cluster || sectors_per_cluster>128 || (sectors_per_cluster&(sectors_per_cluster-1)) ||
       !reserved_sectors || !num_fats || num_fats>2 || !fat_size){
        console_puts("[fat32] invalid boot sector\n"); return -1;
    }
    u64 data=(u64)reserved_sectors+(u64)num_fats*fat_size;
    if(!total || data>=total){ console_puts("[fat32] invalid volume geometry\n"); return -1; }
    fat_start = reserved_sectors;
    data_start = (u32)data;
    total_clusters = (total - data_start) / sectors_per_cluster;
    if(root_cluster<2 || (u64)root_cluster>=(u64)total_clusters+2 || (u64)fat_size*128 < (u64)total_clusters+2){
        console_puts("[fat32] invalid FAT/root geometry\n"); return -1;
    }
    fsinfo_sector = *(u16*)(sector_buf+48);
    console_printf("[fat32] mounted, root cluster %u\n", root_cluster);
    mounted = 1;
    return 0;
}

static char vol_label[12];                /* the label of the volume found at boot */

int fat32_init(void){
    on_usb = 0; read_only = 0;
    char label[12];
    if(blk_find_fat32(&vol_dev, &vol_start, label) != 0){ vol_dev = 0; return -1; }
    boot_dev = vol_dev; boot_start = vol_start;
    memcpy(vol_label, label, sizeof vol_label);
    console_printf("[fat32] using %s%s, volume \"%s\" at sector %u\n", vol_dev->name,
                   vol_start ? " (partition)" : "", label, (u32)vol_start);
    return mount_volume();
}

/* Switches the driver to a FAT32 file system on the USB disk (the shell's usbmount). A stick
   formatted as one volume is used as it is; a partitioned one uses its first FAT32 partition. */
int fat32_mount_usb(void){
    if(!usb_disk_present()) return -1;
    u32 bsz = 0;
    usb_disk_info(0, &bsz, 0, 0);
    if(bsz != 512) return -1;
    on_usb = 1; read_only = 0;
    if(mount_volume() == 0) return 0;
    on_usb = 0;
    return fat32_mount_usb_any(0);
}

static int usb_rd(void *c, u64 lba, u32 n, void *b){ (void)c; return lba > 0xFFFFFFFFull ? -1 : usb_disk_read((u32)lba, n, b); }
static int usb_wr(void *c, u64 lba, u32 n, const void *b){ (void)c; return lba > 0xFFFFFFFFull ? -1 : usb_disk_write((u32)lba, n, b); }
static blkdev_t usbdev;

int fat32_mount_usb_volume(void){
    if(mounted || !usb_disk_present()) return -1;
    u32 blocks = 0, bsz = 0;
    usb_disk_info(&blocks, &bsz, 0, 0);
    if(bsz != 512) return -1;
    memset(&usbdev, 0, sizeof usbdev);
    strcpy(usbdev.name, "usb0");
    usbdev.sectors = blocks; usbdev.read = usb_rd; usbdev.write = usb_wr;
    u64 start = 0;
    if(blk_find_volume_on(&usbdev, "AMDROID", &start) != 0) return -1;     /* only a volume made for Am-Droid: never someone's flash drive */
    on_usb = 0; vol_dev = &usbdev; vol_start = start; read_only = 0;
    memcpy(vol_label, "AMDROID", 8);
    if(mount_volume() != 0){ vol_dev = boot_dev; vol_start = boot_start; return -1; }
    boot_dev = &usbdev; boot_start = start;      /* booted from the stick: it is the boot disk */
    console_printf("[fat32] using the USB disk%s as the volume (nothing else to keep files on)\n", start ? " (partition)" : "");
    return 0;
}

/* Switches back to the boot disk. */
int fat32_mount_boot(void){
    on_usb = 0; read_only = 0;
    if(!boot_dev) return -1;
    vol_dev = boot_dev; vol_start = boot_start;
    return mount_volume();
}

/* Mounts the first FAT32 volume on the USB disk, whatever its label: the user's own stick.
   read_only keeps every write away from it; the Files app uses that. */
int fat32_mount_usb_any(int ro){
    if(!usb_disk_present()) return -1;
    u32 blocks = 0, bsz = 0;
    usb_disk_info(&blocks, &bsz, 0, 0);
    if(bsz != 512) return -1;
    memset(&usbdev, 0, sizeof usbdev);
    strcpy(usbdev.name, "usb0");
    usbdev.sectors = blocks; usbdev.read = usb_rd; usbdev.write = usb_wr;
    u64 start = 0;
    char label[12];
    if(blk_find_fat32_any_on(&usbdev, &start, label) != 0) return -1;   /* no FAT32 volume on it */
    blkdev_t *prev_dev = vol_dev;
    u64 prev_start = vol_start;
    on_usb = 0; vol_dev = &usbdev; vol_start = start; read_only = ro;
    memcpy(vol_label, label, 12);
    if(mount_volume() != 0){
        vol_dev = prev_dev; vol_start = prev_start; read_only = 0;
        return -1;
    }
    console_printf("[fat32] browsing the USB disk%s%s\n", start ? " (partition)" : "",
                   ro ? ", read-only" : "");
    return 0;
}

int fat32_usb_mounted(void){ return mounted && vol_dev == &usbdev; }
int fat32_read_only(void){ return read_only; }

int fat32_on_usb(void){ return on_usb; }

/* where the files live, in words for the screen: "SD card", "USB disk", "disk"; "" when nothing is mounted */
const char *fat32_volume_name(void){
    if(!mounted || !vol_dev) return "";
    if(on_usb || (vol_dev->name[0] == 'u' && vol_dev->name[1] == 's')) return "USB disk";
    if(vol_dev->name[0] == 's' && vol_dev->name[1] == 'd') return "SD card";
    return "disk";
}

static u32 cluster_to_lba(u32 c){ return data_start + (c-2)*sectors_per_cluster; }

/* One FAT sector holds 128 entries: keep the last one read, so walking a chain or looking for
 * free clusters reads each FAT sector once instead of once per cluster (saving a small file
 * on a used disk took ~50 s of single-sector reads). fat_set keeps it current; a mount drops it. */

static u32 fat_next(u32 c){
    /* read FAT entry (4 bytes per cluster in FAT32) */
    u32 fat_offset = c*4;
    u32 fat_sector = fat_start + fat_offset/512;
    u32 ent_offset = fat_offset % 512;
    if(fat_sector != fat_cache_sec){
        if(read_sector(fat_sector)!=0) return 0x0FFFFFFF;
        memcpy(fat_cache, sector_buf, 512);
        fat_cache_sec = fat_sector;
    }
    u32 val = *(u32*)(fat_cache + ent_offset);
    return val & 0x0FFFFFFF;
}

/* Returns 0 on success, -1 if any sector read fails (dst left unmodified). */
static int read_cluster(u32 c, u8 *dst){
    u32 lba = cluster_to_lba(c);
    for(u32 i=0;i<sectors_per_cluster;i++){
        if(read_sector(lba+i)!=0) return -1;
        memcpy(dst + i*512, sector_buf, 512);
    }
    return 0;
}

int fat32_list_root(void (*cb)(const char*,int,u32)){
    /* iterate root cluster chain */
    if(!mounted) return -1;                 /* nothing mounted: don't walk a bogus FAT */
    if(!sectors_per_cluster) return -1;     /* defensive: never size/zero-loop on garbage */
    u32 c = root_cluster, guard = 0;
    u8 *buf = kmalloc(sectors_per_cluster*512);
    if(!buf) return -1;                     /* never memcpy into a null/wild pointer */
    while(c < 0x0FFFFFF8 && guard++ <= total_clusters){
        if(read_cluster(c, buf)!=0){ kfree(buf); return -1; }
        /* directory entries: 32 bytes each */
        u32 entries = sectors_per_cluster*512/32;
        for(u32 i=0;i<entries;i++){
            u8 *e = buf + i*32;
            if(e[0]==0) { /* end */ 
                /* still continue cluster? break out */
                i=entries; continue;
            }
            if(e[0]==0xE5) continue; /* deleted */
            if(e[11]==0x0F) continue; /* LFN */
            if(e[11]&0x08) continue;  /* volume label */
            /* name */
            char name[13];
            int ni=0;
            for(int k=0;k<8;k++){ if(e[k]!=' ') name[ni++]=e[k]; }
            if(e[8]!=' '){ name[ni++]='.'; for(int k=8;k<11;k++){ if(e[k]!=' ') name[ni++]=e[k]; } }
            name[ni]=0;
            int is_dir = (e[11]&0x10)!=0;
            u32 size = *(u32*)(e+28);
            cb(name, is_dir, size);
        }
        c = fat_next(c);
    }
    kfree(buf);
    return 0;
}

int fat32_read_file(const char *name, void *buf, u32 max, u32 *out_size){
    u8 *clbuf = kmalloc(sectors_per_cluster*512);
    /* find entry */
    u32 first_cluster=0; u32 fsize=0; int found=0;
    u32 cc = root_cluster, guard = 0;
    while(cc < 0x0FFFFFF8 && !found && guard++ <= total_clusters){
        read_cluster(cc, clbuf);
        u32 entries = sectors_per_cluster*512/32;
        for(u32 i=0;i<entries;i++){
            u8 *e = clbuf + i*32;
            if(e[0]==0) { i=entries; continue; }
            if(e[0]==0xE5) continue;
            if(e[11]==0x0F) continue;
            char ename[13];
            int ni=0;
            for(int k=0;k<8;k++){ if(e[k]!=' ') ename[ni++]=e[k]; }
            if(e[8]!=' '){ ename[ni++]='.'; for(int k=8;k<11;k++){ if(e[k]!=' ') ename[ni++]=e[k]; } }
            ename[ni]=0;
            if(strcmp(ename,name)==0){
                first_cluster = (*(u16*)(e+26)) | ((*(u16*)(e+20))<<16);
                fsize = *(u32*)(e+28);
                found=1; break;
            }
        }
        cc = fat_next(cc);
    }
    if(!found){ kfree(clbuf); return -1; }
    /* read clusters */
    u32 toread = fsize; if(toread>max) toread=max;
    u32 done=0;
    cc = first_cluster; guard = 0;
    while(cc < 0x0FFFFFF8 && done < toread && guard++ <= total_clusters){
        read_cluster(cc, clbuf);
        u32 chunk = sectors_per_cluster*512;
        if(chunk > toread-done) chunk = toread-done;
        memcpy((char*)buf+done, clbuf, chunk);
        done += chunk;
        cc = fat_next(cc);
    }
    if(out_size) *out_size = fsize;
    kfree(clbuf);
    return 0;
}

/* ======================= writing =======================
   Only the root directory is supported, with 8.3 names. Every FAT copy is
   updated, so fsck.fat stays clean. A file is written before its directory
   entry, so a failure mid-write leaves the old entry in place. */

static u8 wbuf[512] __attribute__((aligned(4)));

static int write_sector(u32 lba, const void *buf){ return vol_write(lba, 1, buf); }

/* Sets one FAT entry in every FAT copy. */
static int fat_set(u32 c, u32 val){
    u32 off = c * 4;
    for(u32 f = 0; f < num_fats; f++){
        u32 sec = fat_start + f * fat_size + off / 512;
        if(read_sector(sec) != 0){ console_printf("[fat] fat_set: cannot read sector %u\n", sec); return -1; }
        memcpy(wbuf, sector_buf, 512);
        u32 *e = (u32*)(wbuf + off % 512);
        *e = (*e & 0xF0000000u) | (val & 0x0FFFFFFFu);
        if(write_sector(sec, wbuf) != 0){ console_printf("[fat] fat_set: cannot write sector %u\n", sec); fat_cache_sec = 0xFFFFFFFFu; return -1; }
        if(sec == fat_cache_sec) memcpy(fat_cache, wbuf, 512);
    }
    return 0;
}

static u32 fat_get(u32 c){ return fat_next(c); }

static void fat_free_chain(u32 c){
    u32 guard = 0;                          /* a corrupt FAT chain may loop: bound the walk */
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        u32 nxt = fat_get(c);
        fat_set(c, 0);
        c = nxt;
    }
}

/* ======================= formatting =======================
   Lays down a fresh FAT32 file system on a block device (whole disk at sector 0).
   Used only for an SD card on first boot, when its FAT is unusable or has no free
   clusters (so the system cannot save the accounts it creates). */

static int fat_alloc_chain(u32 n, u32 *first);   /* defined below */

static u8 fmt_zero[32768];                /* zeros, written 64 sectors at a time (an 8 GB card has a 15 MB FAT) */
static u32 fmt_total, fmt_done;           /* progress of a format, in sectors */

static void fmt_progress(void){
    static int shown = -1;
    if(!fmt_total) return;
    int pct = (int)((u64)fmt_done * 100 / fmt_total);
    if(pct > 100) pct = 100;
    if(pct == shown) return;
    shown = pct;
    boot_status("Preparing the SD card for Am-Droid (first start only)", pct);
}

static int fmt_fill(u32 lba, u32 n){
    for(u32 i = 0; i < n; ){
        u32 k = n - i; if(k > 64) k = 64;
        if(vol_write(lba + i, k, fmt_zero) != 0) return -1;
        i += k;
        fmt_done += k;
        fmt_progress();
    }
    return 0;
}

static blkdev_t *find_sd(void){
    for(int i = 0; i < blk_count(); i++){
        blkdev_t *d = blk_get(i);
        if(d && d->name[0] == 's' && d->name[1] == 'd') return d;
    }
    return 0;
}

static int format_whole_disk(blkdev_t *d){
    u64 total = d->sectors;
    if(total < 4096) return -1;
    u32 spc = 1;
    while(total / (u64)spc > 2600000u && spc < 128) spc <<= 1;
    u32 reserved = 32, numf = 2, fat_sz = 0, data_start = 0, clusters = 0;
    for(int i = 0; i < 8; i++){
        u64 tmp = total - reserved - (u64)numf * fat_sz;
        clusters = (u32)(tmp / spc);
        u32 need = (u32)((((u64)(clusters + 2)) * 4 + 511) / 512);
        if(need == fat_sz) break;
        fat_sz = need;
    }
    data_start = reserved + numf * fat_sz;
    clusters = (u32)((total - data_start) / spc);
    if(!fat_sz || clusters < 64) return -1;

    on_usb = 0; vol_dev = d; vol_start = 0;

    u8 b[512];
    memset(b, 0, 512);
    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
    memcpy(b + 3, "AMDROID ", 8);
    b[11] = 0; b[12] = 2;                       /* 512 bytes a sector */
    b[13] = (u8)spc;
    b[14] = (u8)reserved; b[15] = (u8)(reserved >> 8);
    b[16] = (u8)numf;
    b[21] = 0xF8;                               /* media descriptor */
    b[24] = 63; b[26] = 255;                    /* geometry (cosmetic) */
    *(u32*)(b + 32) = (u32)total;               /* total 32-bit sectors */
    *(u32*)(b + 36) = fat_sz;
    *(u32*)(b + 44) = 2;                        /* root cluster */
    *(u16*)(b + 48) = 1;                        /* FSInfo sector */
    *(u16*)(b + 50) = 6;                        /* backup boot sector */
    b[64] = 0x80; b[66] = 0x29;
    *(u32*)(b + 67) = 0x414D4452;               /* volume serial */
    memcpy(b + 71, "AMDROID    ", 11);
    memcpy(b + 82, "FAT32   ", 8);
    b[510] = 0x55; b[511] = 0xAA;

    u8 f[512];
    memset(f, 0, 512);
    *(u32*)(f + 0) = 0x41615252;
    *(u32*)(f + 484) = 0x61417272;
    *(u32*)(f + 488) = clusters - 1;            /* free clusters (cluster 2 is the root) */
    *(u32*)(f + 492) = 3;                       /* next free: after the root directory */
    *(u32*)(f + 508) = 0xAA550000;

    fmt_total = numf * fat_sz + spc + 8; fmt_done = 0;
    if(vol_write(0, 1, b) != 0) return -1;      /* BPB */
    if(vol_write(6, 1, b) != 0) return -1;      /* backup BPB */
    if(vol_write(1, 1, f) != 0) return -1;      /* FSInfo */
    if(vol_write(7, 1, f) != 0) return -1;      /* backup FSInfo */

    for(u32 i = 0; i < numf; i++)
        if(fmt_fill(reserved + i * fat_sz, fat_sz) != 0) return -1;  /* mark every cluster free */

    u8 fat0[512];
    memset(fat0, 0, 512);
    *(u32*)(fat0 + 0) = 0x0FFFFFF8;              /* media */
    *(u32*)(fat0 + 4) = 0x0FFFFFFF;              /* reserved */
    *(u32*)(fat0 + 8) = 0x0FFFFFFF;              /* cluster 2: the root directory (must be used) */
    for(u32 i = 0; i < numf; i++)
        if(vol_write(reserved + i * fat_sz, 1, fat0) != 0) return -1;

    if(fmt_fill(data_start, spc) != 0) return -1;   /* empty root directory */

    /* A volume label entry in the root directory, matching the boot sector.
       fsck.fat warns when the two disagree; readers skip 0x08 entries. */
    u8 lbl[512];
    memset(lbl, 0, 512);
    memcpy(lbl, "AMDROID    ", 11);
    lbl[11] = 0x08;
    if(vol_write(data_start, 1, lbl) != 0) return -1;

    vol_flush();
    return 0;
}

int fat32_format_sd(void){
    blkdev_t *d = find_sd();
    if(!d) return -1;
    console_printf("[fat] clearing SD card %s (%u MB)\n", d->name, (u32)(d->sectors / 2048));
    if(format_whole_disk(d) != 0 || mount_volume() != 0){
        console_puts("[fat] clearing the SD card failed\n");
        return -1;
    }
    console_puts("[fat] SD card cleared\n");
    return 0;
}

/* What is on the card: blank (nothing written to its first sectors), ours (an Am-Droid volume), or someone
 * else's (photos, a Windows disk, ...). Someone else's is never erased without asking. */
enum { SD_BLANK, SD_OURS, SD_OTHER };
static int sd_content(blkdev_t *d){
    static u8 s[512 * 4];
    if(d->read(d->ctx, 0, 4, s) != 0) return SD_OTHER;           /* cannot even read it: do not touch it */
    if(!memcmp(s + 3, "AMDROID ", 8) || !memcmp(s + 71, "AMDROID", 7)) return SD_OURS;
    int any = 0;
    for(u32 i = 0; i < sizeof s; i++) if(s[i]){ any = 1; break; }
    return any ? SD_OTHER : SD_BLANK;
}

/* Asks on the start-up screen before erasing a card that holds other things. No answer = leave it alone. */
static int sd_erase_ok(blkdev_t *d, const char *why){
    char l2[64];
    u32 mb = (u32)(d->sectors / 2048), n = 0;
    const char *a = "The SD card (", *b = " MB) will be erased.";
    while(*a) l2[n++] = *a++;
    char dg[12]; int k = 0;
    if(!mb) dg[k++] = '0';
    while(mb){ dg[k++] = (char)('0' + mb % 10); mb /= 10; }
    while(k) l2[n++] = dg[--k];
    while(*b) l2[n++] = *b++;
    l2[n] = 0;
    return boot_ask(why, l2, "Erase it so Am-Droid can keep its files there?", 30, 0);
}

/* On first boot, if an SD card is the volume and its FAT is unusable or full, lay
   down a fresh one so the system can save its files. A card that holds someone else's
   files is only erased when the person says so at the start-up screen. */
int fat32_autoformat_sd(void){
    blkdev_t *sd = find_sd();
    if(!sd) return 0;
    if(mounted){
        if(vol_dev && vol_dev->name[0] == 's' && vol_dev->name[1] == 'd'){
            u32 tmp;
            const char *why = 0;
            /* The root directory must own its cluster. A FAT that marks it free
               is damaged (an earlier build could hand it out for a file). */
            if(fat_next(root_cluster) == 0){
                console_puts("[fat] root directory cluster is free: the SD's FAT is damaged\n");
                why = "The SD card's file table is damaged.";
            } else if(fat_alloc_chain(1, &tmp) == 0){ fat_free_chain(tmp); return 0; }  /* healthy */
            else why = "The SD card is full.";
            if(memcmp(vol_label, "AMDROID", 7) != 0 && !sd_erase_ok(sd, why)){
                console_puts("[fat] the SD card holds other files; left alone\n");
                return 0;
            }
        } else {
            return 0;                           /* a different disk holds the volume */
        }
    } else {
        int what = sd_content(sd);
        if(what == SD_OTHER && !sd_erase_ok(sd, "The SD card holds something Am-Droid cannot use.")){
            console_puts("[fat] the SD card holds other data; left alone (no disk this time)\n");
            return 0;
        }
    }
    int r = fat32_format_sd();
    boot_status(0, -1);
    return r;
}

/* Allocates a chain of n clusters. Returns 0 and the first cluster. */
static int fat_alloc_chain(u32 n, u32 *first){
    u32 prev = 0, got = 0;
    *first = 0;
    if(alloc_hint < 2 || alloc_hint >= total_clusters + 2) alloc_hint = 2;
    /* from the hint to the end, then from the start: every cluster at most once */
    for(u32 k = 0, c = alloc_hint; got < n && k < total_clusters; k++, c = c + 1 < total_clusters + 2 ? c + 1 : 2){
        if(fat_get(c) != 0) continue;
        alloc_hint = c + 1;
        if(prev) { if(fat_set(prev, c) != 0) goto fail; }
        else *first = c;
        prev = c;
        got++;
    }
    if(got < n) goto fail;
    if(fat_set(prev, 0x0FFFFFFF) != 0) goto fail;
    return 0;
fail:
    console_printf("[fat] alloc: wanted %u cluster(s), linked %u\n", n, got);
    if(*first) fat_free_chain(*first);
    *first = 0;
    return -1;
}

static int write_cluster(u32 c, const u8 *src){
    u32 lba = cluster_to_lba(c);
    for(u32 i = 0; i < sectors_per_cluster; i++)
        if(write_sector(lba + i, src + i * 512) != 0){
            console_printf("[fat] write: sector %u of cluster %u failed\n", lba + i, c);
            return -1;
        }
    return 0;
}

/* Converts "NAME.EXT" (upper case, 8.3) to the 11-byte directory form. */
static int to_83(const char *name, u8 out[11]){
    memset(out, ' ', 11);
    const char *dot = strchr(name, '.');
    size_t base = dot ? (size_t)(dot - name) : strlen(name);
    size_t ext = dot ? strlen(dot + 1) : 0;
    if(base == 0 || base > 8 || ext > 3) return -1;
    memcpy(out, name, base);
    if(dot) memcpy(out + 8, dot + 1, ext);
    return 0;
}

struct dirloc { u32 lba, off; };
static struct dirloc dir_found, dir_free;
static int dir_has_found, dir_has_free;

/* Scans the root directory for a name (found) and for a reusable slot (free).
   Extends the directory with a new cluster when it is full. */
static int dir_scan_in(u32 start, const u8 n83[11]){
    dir_has_found = dir_has_free = 0;
    u32 c = start, last = 0, guard = 0;
    u32 per = sectors_per_cluster * 512 / 32;
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        for(u32 s = 0; s < sectors_per_cluster; s++){
            u32 lba = cluster_to_lba(c) + s;
            if(read_sector(lba) != 0) return -1;
            for(u32 i = 0; i < 512 / 32; i++){
                u8 *e = sector_buf + i * 32;
                if(e[0] == 0x00 || e[0] == 0xE5){
                    if(!dir_has_free){ dir_has_free = 1; dir_free.lba = lba; dir_free.off = i * 32; }
                    if(e[0] == 0x00) goto scan_done_chain;   /* rest of directory is empty */
                    continue;
                }
                if(e[11] == 0x0F || (e[11] & 0x08)) continue;
                if(!memcmp(e, n83, 11) && !dir_has_found){
                    dir_has_found = 1; dir_found.lba = lba; dir_found.off = i * 32;
                }
            }
        }
        last = c;
        c = fat_get(c);
    }
scan_done_chain:
    (void)per;
    if(!dir_has_free){
        /* directory full: add a zeroed cluster to the end of the chain */
        u32 nc;
        if(fat_alloc_chain(1, &nc) != 0) return -1;
        if(fat_set(last, nc) != 0) return -1;
        memset(wbuf, 0, 512);
        u32 lba = cluster_to_lba(nc);
        for(u32 s = 0; s < sectors_per_cluster; s++)
            if(write_sector(lba + s, wbuf) != 0) return -1;
        dir_has_free = 1;
        dir_free.lba = lba; dir_free.off = 0;
    }
    (void)last;
    return 0;
}

static int dir_scan(const u8 n83[11]){ return dir_scan_in(root_cluster, n83); }

static int dir_entry_write(struct dirloc *loc, const u8 *entry32){
    if(read_sector(loc->lba) != 0) return -1;
    memcpy(wbuf, sector_buf, 512);
    memcpy(wbuf + loc->off, entry32, 32);
    return write_sector(loc->lba, wbuf);
}

/* The free-cluster hints in FSInfo go stale after writes. 0xFFFFFFFF means
   "unknown", which the FAT32 spec allows, so mark them that way. */
static void fsinfo_invalidate(void){
    if(!fsinfo_sector) return;
    if(read_sector(fsinfo_sector) != 0) return;
    memcpy(wbuf, sector_buf, 512);
    *(u32*)(wbuf + 488) = 0xFFFFFFFFu;
    *(u32*)(wbuf + 492) = 0xFFFFFFFFu;
    write_sector(fsinfo_sector, wbuf);
}

static int delete_entry(void);

/* Writes a file whose directory has been scanned (dir_scan_in). */
static int write_entry(const void *data, u32 size, const u8 n83[11]){
    /* Crash-safe order: write the new data first, switch the directory entry
       (one sector write), and only then free the old clusters. A crash at any
       point leaves either the old file or the new one, never a dangling entry. */
    u32 old_first = 0;
    if(dir_has_found){
        if(read_sector(dir_found.lba) != 0) return -1;
        u8 *e = sector_buf + dir_found.off;
        old_first = (*(u16*)(e + 26)) | ((u32)(*(u16*)(e + 20)) << 16);
    }
    u32 csize = sectors_per_cluster * 512;
    u32 ncl = (size + csize - 1) / csize;
    u32 first = 0;
    if(ncl && fat_alloc_chain(ncl, &first) != 0){
        console_printf("[fat] write: no chain for %u cluster(s) of %u bytes\n", ncl, size);
        return -1;
    }

    u8 *cbuf = kmalloc(csize);
    if(!cbuf){
        console_printf("[fat] write: no memory for a %u-byte cluster buffer\n", csize);
        if(first) fat_free_chain(first);
        return -1;
    }
    const u8 *src = data;
    u32 left = size, c = first;
    for(u32 k = 0; k < ncl; k++){
        u32 n = left < csize ? left : csize;
        memset(cbuf, 0, csize);
        memcpy(cbuf, src, n);
        if(write_cluster(c, cbuf) != 0){ kfree(cbuf); if(first) fat_free_chain(first); return -1; }
        src += n; left -= n;
        c = fat_get(c);
    }
    kfree(cbuf);

    /* the data is on the medium before the directory entry says it is there */
    vol_flush();

    struct dirloc loc = dir_has_found ? dir_found : dir_free;
    u8 e[32];
    memset(e, 0, 32);
    memcpy(e, n83, 11);
    e[11] = 0x20;                      /* archive */
    *(u16*)(e + 20) = (u16)(first >> 16);
    *(u16*)(e + 26) = (u16)(first & 0xFFFF);
    *(u32*)(e + 28) = size;
    if(dir_entry_write(&loc, e) != 0){
        console_printf("[fat] write: directory entry for %u bytes failed\n", size);
        if(first) fat_free_chain(first);
        return -1;
    }
    if(old_first) fat_free_chain(old_first);
    fsinfo_invalidate();
    vol_flush();
    return 0;
}

int fat32_write_file(const char *name, const void *data, u32 size){
    u8 n83[11];
    if(to_83(name, n83) != 0) return -1;
    if(dir_scan(n83) != 0) return -1;
    return write_entry(data, size, n83);
}

/* ---- streaming writer (root 8.3 file, sequential chunks) ---- */
static int writer_grow(fat32_writer_t *w){
    u32 nc = 0;
    if(fat_alloc_chain(1, &nc) != 0) return -1;
    if(w->last){
        if(fat_set(w->last, nc) != 0){ fat_free_chain(nc); return -1; }
    } else w->first = nc;
    w->last = nc;
    w->cur = nc;
    return 0;
}

int fat32_writer_open(const char *name, u32 hint_bytes, fat32_writer_t *w){
    memset(w, 0, sizeof *w);
    if(to_83(name, w->n83) != 0) return -1;
    if(dir_scan(w->n83) != 0) return -1;
    if(dir_has_found){
        if(read_sector(dir_found.lba) != 0) return -1;
        u8 *e = sector_buf + dir_found.off;
        w->old_first = (*(u16*)(e + 26)) | ((u32)(*(u16*)(e + 20)) << 16);
        w->dir_lba = dir_found.lba; w->dir_off = dir_found.off;
    } else {
        if(!dir_has_free) return -1;
        w->dir_lba = dir_free.lba; w->dir_off = dir_free.off;
    }
    w->csize = sectors_per_cluster * 512;
    w->cbuf = kmalloc(w->csize);
    if(!w->cbuf) return -1;
    memset(w->cbuf, 0, w->csize);
    if(hint_bytes){
        u32 ncl = (hint_bytes + w->csize - 1) / w->csize;
        if(fat_alloc_chain(ncl, &w->first) != 0){ kfree(w->cbuf); w->cbuf = 0; return -1; }
        w->cur = w->first;
        for(u32 c = w->first;;){
            u32 nxt = fat_get(c);
            if(nxt >= 0x0FFFFFF8u){ w->last = c; break; }
            c = nxt;
        }
    }
    w->good = 1;
    return 0;
}

int fat32_writer_write(fat32_writer_t *w, const void *data, u32 len){
    if(!w->good) return -1;
    const u8 *src = data;
    while(len){
        if(!w->cur && writer_grow(w) != 0){ w->good = 0; return -1; }
        u32 take = w->csize - w->in_cluster;
        if(take > len) take = len;
        memcpy(w->cbuf + w->in_cluster, src, take);
        w->in_cluster += take; w->written += take;
        src += take; len -= take;
        if(w->in_cluster == w->csize){
            if(write_cluster(w->cur, w->cbuf) != 0){ w->good = 0; return -1; }
            memset(w->cbuf, 0, w->csize);
            w->in_cluster = 0;
            u32 nxt = fat_get(w->cur);
            w->cur = nxt >= 0x0FFFFFF8u ? 0 : nxt;
        }
    }
    return 0;
}

int fat32_writer_close(fat32_writer_t *w, int keep){
    int rc = 0;
    if(keep && w->good && w->in_cluster){
        if(!w->cur && writer_grow(w) != 0) w->good = 0;
        else if(write_cluster(w->cur, w->cbuf) != 0) w->good = 0;
    }
    if(w->cbuf){ kfree(w->cbuf); w->cbuf = 0; }
    if(!keep || !w->good){
        if(w->first) fat_free_chain(w->first);
        w->first = w->last = w->cur = 0;
        return w->good ? 0 : -1;
    }
    vol_flush();
    struct dirloc loc = { w->dir_lba, w->dir_off };
    u8 e[32];
    memset(e, 0, 32);
    memcpy(e, w->n83, 11);
    e[11] = 0x20;
    *(u16*)(e + 20) = (u16)(w->first >> 16);
    *(u16*)(e + 26) = (u16)(w->first & 0xFFFF);
    *(u32*)(e + 28) = w->written;
    if(dir_entry_write(&loc, e) != 0){ rc = -1; }
    else {
        if(w->old_first) fat_free_chain(w->old_first);
        fsinfo_invalidate();
    }
    if(rc && w->first) fat_free_chain(w->first);
    vol_flush();
    return rc;
}

static int delete_entry(void){
    if(!dir_has_found) return -1;
    if(read_sector(dir_found.lba) != 0) return -1;
    /* copy the entry first: fat_free_chain() reuses sector_buf */
    u8 gone[32];
    memcpy(gone, sector_buf + dir_found.off, 32);
    u32 first = (*(u16*)(gone + 26)) | ((u32)(*(u16*)(gone + 20)) << 16);
    fat_free_chain(first);
    gone[0] = 0xE5;
    if(dir_entry_write(&dir_found, gone) != 0) return -1;
    fsinfo_invalidate();
    return 0;
}

/* ======================= subdirectory reads =======================
   Paths like "LIB/UTIL.FAS" are walked one 8.3 component at a time. Reads
   only; writes stay in the root directory. */

/* Looks for an 8.3 name in one directory. Returns 1 and a copy of the entry,
   0 if absent, -1 on a disk error. */
static int dir_lookup(u32 dir, const u8 n83[11], u8 out[32]){
    u32 c = dir, guard = 0;
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        for(u32 s = 0; s < sectors_per_cluster; s++){
            if(read_sector(cluster_to_lba(c) + s) != 0) return -1;
            for(u32 i = 0; i < 512 / 32; i++){
                u8 *e = sector_buf + i * 32;
                if(e[0] == 0x00) return 0;
                if(e[0] == 0xE5 || e[11] == 0x0F) continue;
                if(!memcmp(e, n83, 11)){ memcpy(out, e, 32); return 1; }
            }
        }
        c = fat_next(c);
    }
    return 0;
}

/* Converts one path component (len bytes, upper case) to the 11-byte form. */
static int comp_to_83(const char *s, size_t len, u8 out[11]){
    memset(out, ' ', 11);
    size_t base = 0;
    while(base < len && s[base] != '.') base++;
    size_t ext = 0;
    if(base < len) ext = len - base - 1;
    if(base == 0 || base > 8 || ext > 3) return -1;
    memcpy(out, s, base);
    if(base < len) memcpy(out + 8, s + base + 1, ext);
    return 0;
}

int fat32_read_path(const char *path, void *buf, u32 max, u32 *out_size){
    u32 dir = root_cluster;
    const char *p = path;
    for(;;){
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        u8 n83[11], ent[32];
        if(comp_to_83(p, len, n83) != 0) return -1;
        if(dir_lookup(dir, n83, ent) != 1) return -1;
        if(!slash){
            if(ent[11] & 0x10) return -1;   /* a directory, not a file */
            u32 first = (*(u16*)(ent + 26)) | ((u32)(*(u16*)(ent + 20)) << 16);
            u32 fsize = *(u32*)(ent + 28);
            if(out_size) *out_size = fsize;
            u32 toread = fsize < max ? fsize : max;
            u32 done = 0;
            u32 c = first, guard = 0;
            while(c >= 2 && c < 0x0FFFFFF8 && done < toread && guard++ <= total_clusters){
                u8 *clbuf = kmalloc(sectors_per_cluster * 512);
                if(!clbuf) return -1;
                read_cluster(c, clbuf);
                u32 chunk = sectors_per_cluster * 512;
                if(chunk > toread - done) chunk = toread - done;
                memcpy((u8*)buf + done, clbuf, chunk);
                kfree(clbuf);
                done += chunk;
                c = fat_next(c);
            }
            return 0;
        }
        if(!(ent[11] & 0x10)) return -1;     /* not a directory */
        dir = (*(u16*)(ent + 26)) | ((u32)(*(u16*)(ent + 20)) << 16);
        p = slash + 1;
    }
}

/* ======================= open files: read any range =======================
   For big files (videos): the cluster chain is walked once at open and kept, so a
   read anywhere costs only the sectors it needs. */
int fat32_open(const char *path, fat32_file_t *f){
    memset(f, 0, sizeof *f);
    u32 dir = root_cluster;
    const char *p = path;
    for(;;){
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        u8 n83[11], ent[32];
        if(comp_to_83(p, len, n83) != 0) return -1;
        if(dir_lookup(dir, n83, ent) != 1) return -1;
        if(!slash){
            if(ent[11] & 0x10) return -1;
            u32 first = (*(u16*)(ent + 26)) | ((u32)(*(u16*)(ent + 20)) << 16);
            f->size = *(u32*)(ent + 28);
            f->cluster_bytes = sectors_per_cluster * 512;
            u32 n = (f->size + f->cluster_bytes - 1) / f->cluster_bytes;
            f->chain = kmalloc((n ? n : 1) * sizeof(u32));
            if(!f->chain) return -1;
            u32 c = first, k = 0, guard = 0;
            while(c >= 2 && c < 0x0FFFFFF8 && k < n && guard++ <= total_clusters){ f->chain[k++] = c; c = fat_next(c); }
            f->nclusters = k;
            return 0;
        }
        if(!(ent[11] & 0x10)) return -1;
        dir = (*(u16*)(ent + 26)) | ((u32)(*(u16*)(ent + 20)) << 16);
        p = slash + 1;
    }
}

/* Reads len bytes at off into buf; returns the bytes read (fewer at the end), -1 on error. */
int fat32_read_at(fat32_file_t *f, u32 off, void *buf, u32 len){
    if(!f->chain || off >= f->size) return 0;
    if(len > f->size - off) len = f->size - off;
    u8 *out = buf;
    u32 done = 0;
    while(done < len){
        u32 pos = off + done;
        u32 ci = pos / f->cluster_bytes, in = pos % f->cluster_bytes;
        if(ci >= f->nclusters) break;
        u32 sec = in / 512, so = in % 512;
        if(so == 0 && len - done >= 512 && !on_usb){
            /* whole sectors: straight into the caller's buffer, as many in one command as
               lie together (one command per sector is what made video files crawl) */
            u32 want = (len - done) / 512, n = sectors_per_cluster - sec, k = ci;
            if(want > 128) want = 128;
            while(n < want && k + 1 < f->nclusters && f->chain[k + 1] == f->chain[k] + 1){ n += sectors_per_cluster; k++; }
            if(n > want) n = want;
            if(vol_read(cluster_to_lba(f->chain[ci]) + sec, n, out + done) != 0) return -1;
            done += n * 512;
            continue;
        }
        if(read_sector(cluster_to_lba(f->chain[ci]) + sec) != 0) return -1;
        u32 take = 512 - so;
        if(take > len - done) take = len - done;
        memcpy(out + done, sector_buf + so, take);
        done += take;
    }
    return (int)done;
}

void fat32_close(fat32_file_t *f){
    if(f->chain) kfree(f->chain);
    memset(f, 0, sizeof *f);
}

/* ======================= paths anywhere in the disk =======================
   Walks the directories before the last component. Works for writes,
   deletes, new directories and listings. */

/* Cluster of a directory entry (0 for the root's ".." entries). */
static u32 entry_cluster(const u8 *e){
    return (*(u16*)(e + 26)) | ((u32)(*(u16*)(e + 20)) << 16);
}

/* Finds the directory that holds the last component of path. */
static int resolve_parent(const char *path, u32 *dir, u8 leaf[11]){
    u32 cl = root_cluster;
    const char *p = path;
    while(*p == '/') p++;
    for(;;){
        const char *slash = strchr(p, '/');
        if(!slash){
            if(comp_to_83(p, strlen(p), leaf) != 0) return -1;
            *dir = cl;
            return 0;
        }
        u8 n83[11], ent[32];
        if(comp_to_83(p, (size_t)(slash - p), n83) != 0) return -1;
        if(dir_lookup(cl, n83, ent) != 1 || !(ent[11] & 0x10)) return -1;
        cl = entry_cluster(ent);
        p = slash + 1;
        while(*p == '/') p++;
    }
}

int fat32_write_path(const char *path, const void *data, u32 size){
    u32 dir; u8 leaf[11];
    if(resolve_parent(path, &dir, leaf) != 0){ console_printf("[fat] write: no parent directory for %s\n", path); return -1; }
    if(dir_scan_in(dir, leaf) != 0){ console_printf("[fat] write: cannot scan the directory holding %s\n", path); return -1; }
    return write_entry(data, size, leaf);
}

int fat32_delete_path(const char *path){
    u32 dir; u8 leaf[11];
    if(resolve_parent(path, &dir, leaf) != 0) return -1;
    if(dir_scan_in(dir, leaf) != 0 || !dir_has_found) return -1;
    return delete_entry();
}

/* Renames a file or folder: only the directory entry's 11 name bytes change (one sector
 * write, so a crash leaves the old name or the new one, never a broken entry). */
int fat32_rename_path(const char *path, const char *new_name){
    if(read_only || !mounted) return -1;
    u32 dir; u8 leaf[11], want[11];
    if(resolve_parent(path, &dir, leaf) != 0) return -1;
    if(comp_to_83(new_name, strlen(new_name), want) != 0) return -1;
    if(dir_scan_in(dir, leaf) != 0 || !dir_has_found) return -1;
    struct dirloc loc = dir_found;
    if(dir_scan_in(dir, want) != 0 || dir_has_found) return -1;      /* the new name is taken */
    if(read_sector(loc.lba) != 0) return -1;
    memcpy(wbuf, sector_buf, 512);
    memcpy(wbuf + loc.off, want, 11);
    if(write_sector(loc.lba, wbuf) != 0) return -1;
    vol_flush();
    return 0;
}

u32 fat32_free_bytes(void){
    if(!mounted) return 0;
    u32 free_cl = 0;
    for(u32 c = 2; c < total_clusters + 2; c++) if(fat_get(c) == 0) free_cl++;
    return free_cl * sectors_per_cluster * 512u;
}

u32 fat32_total_bytes(void){
    if(!mounted || !sectors_per_cluster) return 0;
    return total_clusters * sectors_per_cluster * 512u;
}

u32 fat32_cluster_bytes(void){
    return sectors_per_cluster ? sectors_per_cluster * 512u : 4096;
}

static u32 scan_pos, scan_free_cl;
void fat32_free_scan_begin(void){ scan_pos = 2; scan_free_cl = 0; }
int fat32_free_scan_step(u32 n_clusters, u32 *bytes_so_far){
    if(!mounted) return 1;
    u32 end = scan_pos + n_clusters;
    if(end > total_clusters + 2 || end < scan_pos) end = total_clusters + 2;
    for(u32 c = scan_pos; c < end; c++) if(fat_get(c) == 0) scan_free_cl++;
    scan_pos = end;
    if(bytes_so_far) *bytes_so_far = scan_free_cl * sectors_per_cluster * 512u;
    return scan_pos >= total_clusters + 2;
}

/* Stages a new kernel on the AMDROID-UPD volume of the USB stick (tools/dell/make-usb.sh),
 * where GRUB finds it first at the next boot. The volume that was mounted before (the boot
 * disk) is mounted again afterwards, whatever happened. */
int fat32_write_upd_kernel(const u8 *data, u32 size){
    if(!usb_disk_present()) return -1;
    u32 blocks = 0, bsz = 0;
    usb_disk_info(&blocks, &bsz, 0, 0);
    if(bsz != 512) return -1;
    memset(&usbdev, 0, sizeof usbdev);
    strcpy(usbdev.name, "usb0");
    usbdev.sectors = blocks; usbdev.read = usb_rd; usbdev.write = usb_wr;
    u64 start = 0;
    if(blk_find_volume_on(&usbdev, "AMDROID-UPD", &start) != 0) return -1;
    blkdev_t *prev_dev = vol_dev;
    u64 prev_start = vol_start;
    int prev_ro = read_only, prev_usb = on_usb;
    on_usb = 0; vol_dev = &usbdev; vol_start = start; read_only = 0;
    memcpy(vol_label, "AMDROID-UPD", 11);
    int rc = -1;
    if(mount_volume() == 0){
        fat32_mkdir("BOOT");                            /* already there on a prepared stick */
        rc = fat32_write_path("BOOT/AMDROID.ELF", data, size);
    }
    vol_dev = prev_dev; vol_start = prev_start; read_only = prev_ro; on_usb = prev_usb;
    if(prev_dev) mount_volume();                        /* back to the disk that was mounted */
    return rc;
}

/* Creates an empty directory: one cluster holding "." and "..". */
int fat32_mkdir(const char *path){
    u32 dir; u8 leaf[11];
    if(resolve_parent(path, &dir, leaf) != 0) return -1;
    if(dir_scan_in(dir, leaf) != 0 || dir_has_found || !dir_has_free) return -1;
    u32 nc;
    if(fat_alloc_chain(1, &nc) != 0) return -1;
    /* zero the new directory's clusters, then write its two entries */
    memset(wbuf, 0, 512);
    u32 lba = cluster_to_lba(nc);
    for(u32 s = 0; s < sectors_per_cluster; s++)
        if(write_sector(lba + s, wbuf) != 0){ fat_free_chain(nc); return -1; }
    u8 dot[32], dotdot[32];
    memset(dot, ' ', 11); memset(dotdot, ' ', 11);
    dot[0] = '.';
    dotdot[0] = '.'; dotdot[1] = '.';
    dot[11] = dotdot[11] = 0x10;
    memset(dot + 12, 0, 20); memset(dotdot + 12, 0, 20);
    *(u16*)(dot + 20) = (u16)(nc >> 16);  *(u16*)(dot + 26) = (u16)(nc & 0xFFFF);
    u32 parent = dir == root_cluster ? 0 : dir;
    *(u16*)(dotdot + 20) = (u16)(parent >> 16); *(u16*)(dotdot + 26) = (u16)(parent & 0xFFFF);
    if(read_sector(lba) != 0) return -1;
    memcpy(wbuf, sector_buf, 512);
    memcpy(wbuf, dot, 32);
    memcpy(wbuf + 32, dotdot, 32);
    if(write_sector(lba, wbuf) != 0){ fat_free_chain(nc); return -1; }
    /* the entry in the parent directory */
    u8 e[32];
    memset(e, 0, 32);
    memcpy(e, leaf, 11);
    e[11] = 0x10;
    *(u16*)(e + 20) = (u16)(nc >> 16);
    *(u16*)(e + 26) = (u16)(nc & 0xFFFF);
    if(dir_entry_write(&dir_free, e) != 0){ fat_free_chain(nc); return -1; }
    fsinfo_invalidate();
    vol_flush();
    return 0;
}

/* Lists the names in a directory given by path ("" or "/" for the root). */
int fat32_list_path(const char *path, void (*cb)(const char *name, int is_dir, u32 size)){
    u32 cl = root_cluster;
    const char *p = path;
    while(*p == '/') p++;
    while(*p){
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        u8 n83[11], ent[32];
        if(comp_to_83(p, len, n83) != 0) return -1;
        if(dir_lookup(cl, n83, ent) != 1 || !(ent[11] & 0x10)) return -1;
        cl = entry_cluster(ent);
        if(!slash) break;
        p = slash + 1;
        while(*p == '/') p++;
    }
    u8 *buf = kmalloc(sectors_per_cluster * 512);
    if(!buf) return -1;
    u32 c = cl, guard = 0;
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        read_cluster(c, buf);
        u32 entries = sectors_per_cluster * 512 / 32;
        for(u32 i = 0; i < entries; i++){
            u8 *e = buf + i * 32;
            if(e[0] == 0) { i = entries; continue; }
            if(e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x08)) continue;
            if(e[0] == '.') continue;
            char name[13]; int ni = 0;
            for(int k = 0; k < 8; k++) if(e[k] != ' ') name[ni++] = (char)e[k];
            if(e[8] != ' '){ name[ni++] = '.'; for(int k = 8; k < 11; k++) if(e[k] != ' ') name[ni++] = (char)e[k]; }
            name[ni] = 0;
            cb(name, (e[11] & 0x10) != 0, *(u32*)(e + 28));
        }
        c = fat_next(c);
    }
    kfree(buf);
    return 0;
}

/* ======================= recovery =======================
 * A crash in the middle of a write can leave clusters that are marked as used
 * but belong to no file (the data itself is never lost: the directory entry is
 * written before the old data is released). fat32_recover() walks the whole
 * tree, marks what is referenced, and frees the rest. Returns the count freed,
 * or -1 on a disk error. */

static u8 *used_map;
static int recover_err;

static void mark_chain(u32 c){
    u32 guard = 0;
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        if(used_map[c >> 3] & (1u << (c & 7))) break;      /* already seen: stop */
        used_map[c >> 3] |= (u8)(1u << (c & 7));
        c = fat_next(c);
    }
}

static void walk_dir(u32 start, int depth){
    if(depth > 32) return;
    mark_chain(start);
    u8 *buf = kmalloc(sectors_per_cluster * 512);
    if(!buf){ recover_err = 1; return; }
    u32 c = start, guard = 0;
    while(c >= 2 && c < 0x0FFFFFF8 && guard++ <= total_clusters){
        read_cluster(c, buf);
        u32 entries = sectors_per_cluster * 512 / 32;
        for(u32 i = 0; i < entries; i++){
            u8 *e = buf + i * 32;
            if(e[0] == 0) break;
            if(e[0] == 0xE5 || e[11] == 0x0F || (e[11] & 0x08) || e[0] == '.') continue;
            u32 first = entry_cluster(e);
            if(e[11] & 0x10){
                walk_dir(first, depth + 1);
            } else {
                mark_chain(first);
            }
        }
        c = fat_next(c);
    }
    kfree(buf);
}

int fat32_recover(void){
    u32 words = (total_clusters + 2) / 8 + 1;
    used_map = kmalloc(words);
    if(!used_map) return -1;
    memset(used_map, 0, words);
    recover_err = 0;
    walk_dir(root_cluster, 0);
    if(recover_err){ kfree(used_map); return -1; }
    int freed = 0;
    for(u32 c = 2; c < total_clusters + 2; c++){
        if(used_map[c >> 3] & (1u << (c & 7))) continue;
        if(fat_get(c) == 0) continue;
        if(fat_set(c, 0) == 0) freed++;
    }
    kfree(used_map);
    if(freed) fsinfo_invalidate();
    return freed;
}
