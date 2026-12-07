/* fwtest.c — the Intel firmware from the data disk and from the network (src/kernel/drivers/iwl_fwdisk.c) on the PC, against a
 * made-up disk and a made-up network. Build and run:  tools/wifitest/run.sh
 * The download test uses the real firmware file when firmware/iwlwifi-6000-4.ucode exists (its checksum is what the OS expects);
 * without it that one test is skipped. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amdroid/types.h"
#include "amdroid/iwlwifi.h"
#include "amdroid/fat32.h"
#include "amdroid/fetch.h"
#include "amdroid/heap.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if(!(c)){ fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

/* ---- a made-up disk: a few named files ---- */
#define NFILES 8
static struct { char name[40]; u8 *data; u32 len; } disk[NFILES];
static int disk_up = 1;
static void put(const char *name, const u8 *data, u32 len){
    for(int i = 0; i < NFILES; i++) if(!disk[i].name[0] || !strcmp(disk[i].name, name)){
        free(disk[i].data);
        strcpy(disk[i].name, name); disk[i].data = malloc(len ? len : 1); memcpy(disk[i].data, data, len); disk[i].len = len; return;
    }
    abort();
}
static void wipe(void){ for(int i = 0; i < NFILES; i++){ free(disk[i].data); memset(&disk[i], 0, sizeof disk[i]); } }
static int find(const char *name){ for(int i = 0; i < NFILES; i++) if(disk[i].name[0] && !strcmp(disk[i].name, name)) return i; return -1; }

int fat32_ready(void){ return disk_up; }
const char *fat32_volume_name(void){ return "SD card"; }
int fat32_open(const char *path, fat32_file_t *f){
    memset(f, 0, sizeof *f);
    int i = disk_up ? find(path) : -1;
    if(i < 0) return -1;
    f->size = disk[i].len; f->nclusters = 1; f->chain = malloc(4);
    f->cluster_bytes = (u32)i + 1;                       /* which file (the real one holds a cluster size here) */
    return 0;
}
int fat32_read_at(fat32_file_t *f, u32 off, void *buf, u32 len){
    int i = (int)f->cluster_bytes - 1;
    if(off >= f->size) return 0;
    if(len > f->size - off) len = f->size - off;
    memcpy(buf, disk[i].data + off, len);
    return (int)len;
}
void fat32_close(fat32_file_t *f){ free(f->chain); f->chain = 0; }
static int write_fails;
int fat32_write_file(const char *name, const void *data, u32 size){ if(!disk_up || write_fails) return -1; put(name, data, size); return 0; }

/* ---- memory: counted, so a leak shows ---- */
static int allocs, frees;
void *kmalloc(size_t n){ allocs++; return malloc(n); }
void kfree(void *p){ if(p){ frees++; free(p); } }

/* ---- a made-up network ---- */
static const char *net_error;        /* what net_fetch answers when it fails */
static const u8 *net_body; static u32 net_len;
static char last_url[512];
const char *net_fetch(const char *url, u8 **data, u32 *len, u32 max){
    snprintf(last_url, sizeof last_url, "%s", url);
    *data = 0; *len = 0;
    if(net_error) return net_error;
    if(net_len > max) return "the file is too big";
    *data = kmalloc(net_len ? net_len : 1); memcpy(*data, net_body, net_len); *len = net_len;
    return 0;
}

/* an old-format firmware image (API `api`): header 28 bytes, then inst, data, init, init data, boot */
static u8 *image(u32 api, u32 inst, u32 data, u32 init, u32 idata, u32 boot, u32 *len){
    u32 total = 28 + inst + data + init + idata + boot;
    u8 *b = calloc(1, total);
    u32 ver = (9u << 24) | (221u << 16) | (api << 8) | 1u;
    u32 h[7] = { ver, 1234, inst, data, init, idata, boot };
    memcpy(b, h, sizeof h);
    for(u32 i = 28; i < total; i++) b[i] = (u8)(i * 7);
    *len = total;
    return b;
}

static u8 *slurp(const char *path, u32 *len){
    FILE *f = fopen(path, "rb"); if(!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *b = malloc((size_t)n); if(fread(b, 1, (size_t)n, f) != (size_t)n){ fclose(f); free(b); return 0; }
    fclose(f); *len = (u32)n; return b;
}

int main(void){
    u32 n;
    iwl_fw_t fw; const char *why;
    u8 *good = image(4, 1000, 500, 800, 400, 300, &n); u32 good_len = n;

    /* an empty disk: no file, and that is not an error */
    CHECK(iwl_fw_from_disk(&fw, &why) == -1 && !why, "no file: -1 and no reason");

    /* the file in the root */
    put(IWL_FW_FILE, good, good_len);
    CHECK(iwl_fw_from_disk(&fw, &why) == 0, "the file in the root is read");
    CHECK(fw.api == 4 && fw.inst_len == 1000 && fw.data_len == 500 && fw.init_inst_len == 800 && fw.init_data_len == 400 && fw.boot_len == 300, "its sections (%u %u %u %u %u)", fw.inst_len, fw.data_len, fw.init_inst_len, fw.init_data_len, fw.boot_len);
    CHECK(!strcmp(fw.version, "9.221.4.1"), "its version (%s)", fw.version);
    CHECK(fw.inst && !memcmp(fw.inst, good + 28, 1000), "the instructions are the bytes of the file");
    /* loading again replaces the copy that was kept; the old bytes are freed */
    int a0 = allocs, f0 = frees;
    CHECK(iwl_fw_from_disk(&fw, &why) == 0 && allocs == a0 + 1 && frees == f0 + 1, "a second load replaces the first copy (alloc %d, free %d)", allocs - a0, frees - f0);
    CHECK(fw.inst && !memcmp(fw.inst, good + 28, 1000), "and the sections point into the new copy");

    /* in a FIRMWARE folder */
    wipe(); put("FIRMWARE/" IWL_FW_FILE, good, good_len);
    CHECK(iwl_fw_from_disk(&fw, &why) == 0, "the file in FIRMWARE/ is found");
    /* under the short name a copy of iwlwifi-6000-4.ucode gets */
    wipe(); put("IWLWIF~1.UCO", good, good_len);
    CHECK(iwl_fw_from_disk(&fw, &why) == 0, "the short name IWLWIF~1.UCO is found");

    /* a damaged file: cut short */
    wipe(); put(IWL_FW_FILE, good, good_len - 100);
    a0 = allocs; f0 = frees;
    CHECK(iwl_fw_from_disk(&fw, &why) == -2 && why && strstr(why, "damaged or not Intel"), "a cut-short file is refused (%s)", why ? why : "-");
    CHECK(allocs - a0 == frees - f0, "and its memory is given back (alloc %d, free %d)", allocs - a0, frees - f0);
    /* a file that is too small */
    wipe(); put(IWL_FW_FILE, good, 100);
    CHECK(iwl_fw_from_disk(&fw, &why) == -2 && why && strstr(why, "wrong size"), "a tiny file is refused (%s)", why ? why : "-");
    /* a firmware for another card (another API) */
    u8 *other = image(3, 1000, 500, 800, 400, 300, &n);
    wipe(); put(IWL_FW_FILE, other, n);
    CHECK(iwl_fw_from_disk(&fw, &why) == -2 && why && strstr(why, "another card"), "another card's firmware is refused (%s)", why ? why : "-");
    /* a bad file in the root does not hide a good one under another name */
    put("IWLWIF~1.UCO", good, good_len);
    CHECK(iwl_fw_from_disk(&fw, &why) == 0 && fw.api == 4, "a bad first file does not hide a good second one");
    free(other);

    /* the download */
    wipe(); disk_up = 0;
    CHECK(iwl_fw_download() && strstr(iwl_fw_download(), "no disk"), "no disk: nothing to keep the file on");
    disk_up = 1;
    net_error = "there is no network";
    CHECK(iwl_fw_download() && !strcmp(iwl_fw_download(), "there is no network"), "no network: the reason of the download is passed on");
    CHECK(!strncmp(last_url, "https://git.kernel.org/", 23) && strstr(last_url, "iwlwifi-6000-4.ucode?id=20250211"), "it asks the Linux firmware archive, tag 20250211 (%s)", last_url);
    net_error = 0;
    net_body = good; net_len = good_len;
    a0 = allocs; f0 = frees;
    const char *e = iwl_fw_download();
    CHECK(e && strstr(e, "checksum"), "a file with another checksum is refused (%s)", e ? e : "-");
    CHECK(find(IWL_FW_FILE) < 0, "and nothing is written");
    CHECK(allocs - a0 == frees - f0, "and its memory is given back (alloc %d, free %d)", allocs - a0, frees - f0);

    u32 rl = 0; u8 *real = slurp("firmware/iwlwifi-6000-4.ucode", &rl);
    if(real){
        net_body = real; net_len = rl;
        a0 = allocs; f0 = frees;
        e = iwl_fw_download();
        CHECK(!e, "the real firmware: downloaded and accepted (%s)", e ? e : "-");
        int i = find(IWL_FW_FILE);
        CHECK(i >= 0 && disk[i].len == rl && !memcmp(disk[i].data, real, rl), "and kept on the disk under %s", IWL_FW_FILE);
        CHECK(allocs - a0 == frees - f0, "and its memory is given back (alloc %d, free %d)", allocs - a0, frees - f0);
        CHECK(iwl_fw_from_disk(&fw, &why) == 0 && fw.api == 4 && !strcmp(fw.version, "9.221.4.1") && fw.inst_len > 100000, "and it loads: %s, runtime %u bytes", fw.version, fw.inst_len);
        /* the same bytes with one bit changed: refused */
        real[rl / 2] ^= 1; wipe();
        e = iwl_fw_download();
        CHECK(e && strstr(e, "checksum") && find(IWL_FW_FILE) < 0, "one changed bit is caught (%s)", e ? e : "-");
        /* the disk refuses the write (full, or write-protected) */
        real[rl / 2] ^= 1; wipe(); write_fails = 1;
        e = iwl_fw_download();
        CHECK(e && strstr(e, "could not be written") && find(IWL_FW_FILE) < 0, "a disk that refuses the file: said so (%s)", e ? e : "-");
        write_fails = 0;
        free(real);
    } else printf("(firmware/iwlwifi-6000-4.ucode is not here: the download-accepted test is skipped)\n");

    wipe(); free(good);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
