/* iwl_fw.c — parse the iwlwifi TLV firmware image (.ucode). Self-contained (host-testable); the
 * driver (iwlwifi.c) hands the sections to the device over DMA once the card is powered up.
 *
 * Format (iwl-fw-file.h): header = zero(4) | magic(4)=0x0a4c5749 | human_readable[64] | ver(4) |
 * build(4) | ignore(8)  = 88 bytes, then a stream of TLVs: type(4) | length(4) | data[length],
 * each padded so the next TLV starts 4-byte aligned. */
#include "amdroid/iwlwifi.h"

#define IWL_TLV_MAGIC   0x0a4c5749u
#define TLV_INST        1
#define TLV_DATA        2
#define TLV_INIT        3
#define TLV_INIT_DATA   4
#define TLV_BOOT        5

static u32 le32(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static void mset(void *d, u8 v, u32 n){ u8 *a = d; while(n--) *a++ = v; }
static void mcpy(void *d, const void *s, u32 n){ u8 *a = d; const u8 *b = s; while(n--) *a++ = *b++; }

int iwl_fw_parse(const u8 *blob, u32 len, iwl_fw_t *fw){
    mset(fw, 0, sizeof *fw);
    if(len < 88 || le32(blob + 4) != IWL_TLV_MAGIC) return -1;
    mcpy(fw->version, blob + 8, 63); fw->version[63] = 0;

    u32 p = 88;
    while(p + 8 <= len){
        u32 type = le32(blob + p), tlen = le32(blob + p + 4);
        if((u64)p + 8 + tlen > len) break;                 /* truncated TLV */
        const u8 *d = blob + p + 8;
        switch(type){
            case TLV_INST:      fw->inst = d;      fw->inst_len = tlen;      break;
            case TLV_DATA:      fw->data = d;      fw->data_len = tlen;      break;
            case TLV_INIT:      fw->init_inst = d; fw->init_inst_len = tlen; break;
            case TLV_INIT_DATA: fw->init_data = d; fw->init_data_len = tlen; break;
            case TLV_BOOT:      fw->boot = d;      fw->boot_len = tlen;      break;
            default: break;                                  /* API/capability TLVs: skipped for now */
        }
        p += 8 + ((tlen + 3u) & ~3u);                        /* advance, 4-byte aligned */
    }
    return (fw->inst && fw->data) ? 0 : -1;                  /* need the runtime image at least */
}
