/* iwl_fw.c — parse an iwlwifi firmware file (.ucode). Self-contained, so it can be tested on the host.
 *
 * Old format (API 1-4, the 6000-series firmware iwlwifi-6000-4.ucode is API 4):
 *   ver(4) [build(4), API >= 3 only] inst_size(4) data_size(4) init_size(4) init_data_size(4) boot_size(4)
 *   then the images in that order: inst, data, init, init_data, boot.  ver = major<<24 | minor<<16 | api<<8 | serial.
 * TLV format (API >= 5): zero(4) | magic 0x0a4c5749 | human_readable[64] | ver(4) | build(4) | ignore(8) = 88 bytes, then
 * type(4) | length(4) | data, each padded to 4 bytes. */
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
static char *put_num(char *o, u32 v){
    char t[12]; int n = 0;
    if(!v) t[n++] = '0';
    while(v){ t[n++] = (char)('0' + v % 10); v /= 10; }
    while(n) *o++ = t[--n];
    return o;
}

static int parse_old(const u8 *blob, u32 len, iwl_fw_t *fw){
    if(len < 24) return -1;
    u32 ver = le32(blob);
    u32 api = (ver >> 8) & 0xFF;
    if(api < 1 || api > 4) return -1;
    u32 hdr = api >= 3 ? 28 : 24;
    if(len < hdr) return -1;
    u32 o = api >= 3 ? 8 : 4;
    u32 inst = le32(blob + o), data = le32(blob + o + 4), init = le32(blob + o + 8), idata = le32(blob + o + 12), boot = le32(blob + o + 16);
    u64 total = (u64)hdr + inst + data + init + idata + boot;
    if(total > len || !inst || !data) return -1;
    const u8 *p = blob + hdr;
    fw->inst = p;        fw->inst_len = inst;       p += inst;
    fw->data = p;        fw->data_len = data;       p += data;
    fw->init_inst = init ? p : 0;  fw->init_inst_len = init;   p += init;
    fw->init_data = idata ? p : 0; fw->init_data_len = idata;  p += idata;
    fw->boot = boot ? p : 0;       fw->boot_len = boot;
    fw->ver = ver; fw->api = api;
    char *o2 = fw->version;
    o2 = put_num(o2, ver >> 24); *o2++ = '.'; o2 = put_num(o2, (ver >> 16) & 0xFF); *o2++ = '.';
    o2 = put_num(o2, api); *o2++ = '.'; o2 = put_num(o2, ver & 0xFF); *o2 = 0;
    return 0;
}

static int parse_tlv(const u8 *blob, u32 len, iwl_fw_t *fw){
    if(len < 88 || le32(blob + 4) != IWL_TLV_MAGIC) return -1;
    mcpy(fw->version, blob + 8, 63); fw->version[63] = 0;
    fw->ver = le32(blob + 72);
    fw->api = (fw->ver >> 8) & 0xFF;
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
            default: break;                                  /* API/capability TLVs: not needed yet */
        }
        p += 8 + ((tlen + 3u) & ~3u);                        /* advance, 4-byte aligned */
    }
    return (fw->inst && fw->data) ? 0 : -1;                  /* need the runtime image at least */
}

int iwl_fw_parse(const u8 *blob, u32 len, iwl_fw_t *fw){
    mset(fw, 0, sizeof *fw);
    if(len >= 8 && le32(blob + 4) == IWL_TLV_MAGIC && le32(blob) == 0) return parse_tlv(blob, len, fw);
    return parse_old(blob, len, fw);
}
