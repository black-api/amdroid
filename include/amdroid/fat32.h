#ifndef AMDROID_FAT32_H
#define AMDROID_FAT32_H
#include "amdroid/types.h"
/* An open file: its size and cluster chain (fat32_open / fat32_read_at / fat32_close). */
typedef struct { u32 size, cluster_bytes, nclusters; u32 *chain; } fat32_file_t;
int fat32_open(const char *path, fat32_file_t *f);                 /* 0 on success */
int fat32_read_at(fat32_file_t *f, u32 off, void *buf, u32 len);   /* bytes read, or -1 */
void fat32_close(fat32_file_t *f);
int fat32_init(void);                 /* returns 0 on success */
int fat32_ready(void);                /* 1 when a FAT32 volume is mounted */
int fat32_list_root(void (*cb)(const char *name, int is_dir, u32 size));
int fat32_read_file(const char *name, void *buf, u32 max, u32 *out_size);
int fat32_write_file(const char *name, const void *data, u32 size); /* 8.3 root file */
int fat32_read_path(const char *path, void *buf, u32 max, u32 *out_size); /* "DIR/NAME.EXT" */
int fat32_write_path(const char *path, const void *data, u32 size);   /* any directory */
/* Streaming writer for a root 8.3 file: open (hint = expected size, 0 if
 * unknown), write sequential chunks, then close(1) to publish the file or
 * close(0) to abandon it (a previous file of the same name stays intact).
 * For downloads bigger than RAM: the data lands on disk as it arrives. */
typedef struct {
    u32 first, last, cur;              /* cluster chain being built (cur 0 = allocate next) */
    u32 written, csize, in_cluster;
    u32 old_first;
    u32 dir_lba, dir_off;
    u8 *cbuf;
    u8 n83[11];
    int good;
} fat32_writer_t;
int fat32_writer_open(const char *name, u32 hint_bytes, fat32_writer_t *w);
int fat32_writer_write(fat32_writer_t *w, const void *data, u32 len);
int fat32_writer_close(fat32_writer_t *w, int keep);   /* 0 ok, -1 failed */
int fat32_delete_path(const char *path);
int fat32_rename_path(const char *path, const char *new_name);   /* new_name: the new leaf name, 8.3 */
u32 fat32_free_bytes(void);                 /* free space on the mounted volume, 0 when unmounted (slow on a big card: scans the FAT) */
u32 fat32_total_bytes(void);                /* total data-region bytes, 0 when unmounted */
u32 fat32_cluster_bytes(void);              /* bytes per cluster (statfs block size), 4096 when unknown */
/* Chunked free-space scan for callers that must not stall (the Files window on a polled SD reader):
 * begin, then step(n_clusters) per frame until it returns 1; *bytes_so_far tracks the count. */
void fat32_free_scan_begin(void);
int  fat32_free_scan_step(u32 n_clusters, u32 *bytes_so_far);
/* Writes data as /boot/amdroid.elf on the USB stick's AMDROID-UPD volume (the volume GRUB
 * boots first, see grub.cfg), restoring the previously mounted volume afterwards.
 * 0 on success, -1 when there is no such volume or the write failed. */
int fat32_write_upd_kernel(const u8 *data, u32 size);
int fat32_mkdir(const char *path);
int fat32_list_path(const char *path, void (*cb)(const char *name, int is_dir, u32 size));
int fat32_mount_usb(void);     /* use the FAT32 file system on the USB disk */
/* When nothing else holds the volume: use a FAT32 volume labelled AMDROID on the USB disk (a card in a USB reader that
 * the machine booted from can keep its settings there). 0 when mounted. */
int fat32_mount_usb_volume(void);
int fat32_mount_boot(void);    /* back to the boot disk */
int fat32_mount_usb_any(int read_only);   /* any FAT32 volume on the USB disk (the user's stick) */
int fat32_usb_mounted(void);   /* 1 when the mounted volume came from that call */
int fat32_read_only(void);     /* 1 while a read-only volume is mounted */
int fat32_on_usb(void);
const char *fat32_volume_name(void);   /* where the files live: "SD card", "USB disk", "disk"; "" when nothing is mounted */
int fat32_recover(void);     /* frees clusters that no file uses (after a crash); count or -1 */
int fat32_format_sd(void);   /* lay a fresh FAT32 on the SD card; 0 on success */
int fat32_autoformat_sd(void); /* clear the SD card on first boot if its FAT is unusable/full */
#endif
