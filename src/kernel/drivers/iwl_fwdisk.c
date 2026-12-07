/* iwl_fwdisk.c — the Intel Wi-Fi firmware when it was not built into the OS.
 *
 * The firmware is Intel's file, so it cannot be part of the public source. An OS built without it looks for it on the data
 * disk (the SD card, or a USB disk with an AMDROID volume) and can fetch it over the network once:
 *   iwl_fw_from_disk()   finds IWL6000.UCO (or FIRMWARE/IWL6000.UCO, or IWLWIF~1.UCO, the short name Windows and Linux give a
 *                        copy of iwlwifi-6000-4.ucode), reads it and checks that it is a firmware image for this card
 *   iwl_fw_download()    fetches it from the Linux firmware archive over HTTPS, compares it with the SHA-256 of the file this OS
 *                        was tested with, and keeps it on the data disk under the name above
 * The file system keeps 8.3 names, which is why the file is called IWL6000.UCO on the disk. */
#include "amdroid/iwlwifi.h"
#include "amdroid/fat32.h"
#include "amdroid/fetch.h"
#include "amdroid/sha256.h"
#include "amdroid/heap.h"
#include "string.h"

#define FW_MAX (2u * 1024 * 1024)        /* the real file is 454,608 bytes: anything much bigger is not it */
#define FW_MIN 1024u

/* the places looked in, in this order */
static const char *const places[] = { IWL_FW_FILE, "FIRMWARE/" IWL_FW_FILE, "IWLWIF~1.UCO", "FIRMWARE/IWLWIF~1.UCO" };

/* linux-firmware, tag 20250211 (the newest release that still has this file) and the SHA-256 of iwlwifi-6000-4.ucode as this OS
 * has been tested with it. Whatever comes from the network must hash to exactly this, so which server answers does not matter. */
#define FW_URL "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/iwlwifi-6000-4.ucode?id=20250211"
static const u8 fw_sha256[32] = {
    0x5b, 0xab, 0xe5, 0x9e, 0xda, 0x10, 0x22, 0xa4, 0x5b, 0x2a, 0xe0, 0x46, 0x0e, 0x13, 0x30, 0x2e,
    0xff, 0x0b, 0x35, 0x75, 0xb7, 0x76, 0xe8, 0x6f, 0xa6, 0x8e, 0x50, 0xdf, 0xce, 0x62, 0xf9, 0x4f
};

/* the file as it was read: the parsed image points into it, so it stays for as long as the card may need it */
static u8 *held;

int iwl_fw_from_disk(iwl_fw_t *fw, const char **why){
    *why = 0;
    int found = 0;
    const char *first_bad = 0;
    for(u32 i = 0; i < sizeof places / sizeof places[0]; i++){
        fat32_file_t f;
        if(fat32_open(places[i], &f) != 0) continue;
        found = 1;
        u32 size = f.size;
        u8 *buf = 0;
        const char *bad = 0;
        if(size < FW_MIN || size > FW_MAX) bad = "the firmware file on the disk has the wrong size";
        else if(!(buf = kmalloc(size))) bad = "there is not enough memory to read the firmware file";
        else if(fat32_read_at(&f, 0, buf, size) != (int)size) bad = "the firmware file on the disk could not be read";
        fat32_close(&f);
        iwl_fw_t t;
        if(!bad){
            if(iwl_fw_parse(buf, size, &t) != 0) bad = "the firmware file on the disk is damaged or not Intel's";
            else if(t.api != 4) bad = "the firmware file is for another card (needs iwlwifi-6000-4.ucode)";
        }
        if(bad){
            if(buf) kfree(buf);
            if(!first_bad) first_bad = bad;
            continue;
        }
        if(held) kfree(held);                  /* a copy that was used before is replaced: the pointers in *fw move to the new one */
        held = buf;
        *fw = t;
        return 0;
    }
    if(!found) return -1;
    *why = first_bad;
    return -2;
}

const char *iwl_fw_download(void){
    if(!fat32_ready()) return "there is no disk to keep the file on";
    u8 *d = 0;
    u32 n = 0;
    const char *e = net_fetch(FW_URL, &d, &n, FW_MAX);
    if(e) return e;
    u8 h[32];
    sha256(d, n, h);
    if(memcmp(h, fw_sha256, 32) != 0){
        kfree(d);
        return "what came is not the Intel firmware this OS was tested with (its checksum is different)";
    }
    int rc = fat32_write_file(IWL_FW_FILE, d, n);
    kfree(d);
    return rc == 0 ? 0 : "the file could not be written to the disk";
}
