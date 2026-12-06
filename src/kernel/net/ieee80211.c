/* ieee80211.c — 802.11 beacon/RSN parsing and the WPA2 4-way-handshake glue (PTK, EAPOL-Key MIC,
 * EAPOL-Key frame build/parse). Milestone 2 of Wi-Fi; uses wpacrypto.h. Self-contained. */
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"

static void mcpy(void *d, const void *s, u32 n){ u8 *a = d; const u8 *b = s; while(n--) *a++ = *b++; }
static void mset(void *d, u8 v, u32 n){ u8 *a = d; while(n--) *a++ = v; }
static int  mcmp(const u8 *a, const u8 *b, u32 n){ for(u32 i = 0; i < n; i++){ if(a[i] != b[i]) return a[i] < b[i] ? -1 : 1; } return 0; }

int ieee80211_parse_beacon(const u8 *hdr, const u8 *body, u32 blen, wifi_bss_t *out){
    mset(out, 0, sizeof *out);
    if(hdr) mcpy(out->bssid, hdr + 16, 6);          /* addr3 = BSSID */
    if(blen < 12) return -1;
    u16 cap = (u16)(body[10] | (body[11] << 8));    /* after 8-byte timestamp + 2-byte interval */
    out->privacy = (cap & 0x0010) ? 1 : 0;
    u32 p = 12;
    while(p + 2 <= blen){
        u8 id = body[p], len = body[p + 1];
        if(p + 2 + len > blen) break;
        const u8 *d = body + p + 2;
        if(id == IE_SSID){
            u32 n = len; if(n > 32) n = 32;
            mcpy(out->ssid, d, n); out->ssid[n] = 0;
        } else if(id == IE_DSSS && len >= 1){
            out->channel = d[0];
        } else if(id == IE_RSN && len >= 8){
            out->rsn = 1;
            u32 q = 2 + 4;                           /* skip version (2) + group cipher (4) */
            if(q + 2 <= len){ u16 pc = (u16)(d[q] | (d[q+1] << 8)); q += 2 + 4u * pc; }
            if(q + 2 <= len){
                u16 ac = (u16)(d[q] | (d[q+1] << 8)); q += 2;
                for(u16 i = 0; i < ac && q + 4 <= len; i++, q += 4)
                    if(d[q] == 0x00 && d[q+1] == 0x0f && d[q+2] == 0xac && d[q+3] == 0x02) out->akm_psk = 1;
            }
        }
        p += 2 + len;
    }
    return 0;
}

void wpa_derive_ptk(const u8 pmk[32], const u8 aa[6], const u8 spa[6],
                    const u8 anonce[32], const u8 snonce[32], u8 *ptk, u32 ptk_len){
    u8 data[76]; u32 p = 0;
    const u8 *lo, *hi;
    if(mcmp(aa, spa, 6) < 0){ lo = aa; hi = spa; } else { lo = spa; hi = aa; }
    mcpy(data + p, lo, 6); p += 6; mcpy(data + p, hi, 6); p += 6;
    if(mcmp(anonce, snonce, 32) < 0){ lo = anonce; hi = snonce; } else { lo = snonce; hi = anonce; }
    mcpy(data + p, lo, 32); p += 32; mcpy(data + p, hi, 32); p += 32;
    sha1_prf(pmk, 32, "Pairwise key expansion", data, p, ptk, ptk_len);
}

void wpa_eapol_mic(const u8 kck[16], const u8 *frame, u32 len, u8 mic[16]){
    u8 d[20]; hmac_sha1(kck, 16, frame, len, d); mcpy(mic, d, 16);
}

int eapol_key_parse(const u8 *f, u32 len, eapol_key_t *o){
    if(len < 99 || f[1] != EAPOL_TYPE_KEY) return -1;
    o->frame = f; o->frame_len = len;
    o->desc_type = f[4];
    o->key_info = (u16)((f[5] << 8) | f[6]);
    o->key_len  = (u16)((f[7] << 8) | f[8]);
    mcpy(o->replay, f + 9, 8);
    mcpy(o->nonce, f + 17, 32);
    mcpy(o->iv, f + 49, 16);
    mcpy(o->rsc, f + 65, 8);
    mcpy(o->reserved, f + 73, 8);
    mcpy(o->mic, f + 81, 16);
    o->mic_field = f + 81;
    o->data_len = (u16)((f[97] << 8) | f[98]);
    o->data = f + 99;
    if(99u + o->data_len > len) return -1;
    return 0;
}

static u32 slen(const char *s){ u32 n = 0; while(s[n]) n++; return n; }

u32 ieee80211_build_auth(u8 *b, u32 cap, const u8 bssid[6], const u8 sa[6]){
    if(cap < 30) return 0;
    mset(b, 0, 30);
    b[0] = 0xB0;                              /* mgmt, subtype auth (0xB) */
    mcpy(b + 4, bssid, 6);                    /* addr1 = DA  */
    mcpy(b + 10, sa, 6);                      /* addr2 = SA  */
    mcpy(b + 16, bssid, 6);                   /* addr3 = BSSID */
    b[24] = 0; b[25] = 0;                     /* auth algorithm 0 = open system */
    b[26] = 1; b[27] = 0;                     /* auth transaction seq = 1 */
    b[28] = 0; b[29] = 0;                     /* status = 0 */
    return 30;
}

u32 ieee80211_build_assoc_req(u8 *b, u32 cap, const u8 bssid[6], const u8 sa[6],
                              const char *ssid, const u8 *rsn_ie, u32 rsn_len){
    static const u8 rates[] = { 0x82,0x84,0x8b,0x96,0x0c,0x12,0x18,0x24 };  /* 1..18 Mbps */
    u32 sl = slen(ssid); if(sl > 32) sl = 32;
    u32 need = 24 + 4 + (2 + sl) + (2 + sizeof rates) + rsn_len;
    if(need > cap) return 0;
    mset(b, 0, 24);
    b[0] = 0x00;                              /* mgmt, subtype assoc req (0x0) */
    mcpy(b + 4, bssid, 6); mcpy(b + 10, sa, 6); mcpy(b + 16, bssid, 6);
    u32 p = 24;
    b[p++] = 0x11; b[p++] = 0x00;             /* capability: ESS | Privacy */
    b[p++] = 0x0a; b[p++] = 0x00;             /* listen interval = 10 */
    b[p++] = IE_SSID; b[p++] = (u8)sl; mcpy(b + p, ssid, sl); p += sl;
    b[p++] = IE_RATES; b[p++] = sizeof rates; mcpy(b + p, rates, sizeof rates); p += sizeof rates;
    if(rsn_ie && rsn_len){ mcpy(b + p, rsn_ie, rsn_len); p += rsn_len; }
    return p;
}

u32 ieee80211_build_assoc_req2(u8 *b, u32 cap, const u8 bssid[6], const u8 sa[6],
                               const char *ssid, const u8 *rsn_ie, u32 rsn_len, int g5, int secure){
    static const u8 r24[] = { 0x82,0x84,0x8b,0x96,0x0c,0x12,0x18,0x24 }, x24[] = { 0x30,0x48,0x60,0x6c };   /* 1 2 5.5 11 6 9 12 18 + 24 36 48 54 */
    static const u8 r5[]  = { 0x8c,0x12,0x98,0x24,0xb0,0x48,0x60,0x6c };                                      /* 6 9 12 18 24 36 48 54 */
    u32 sl = slen(ssid); if(sl > 32) sl = 32;
    u32 need = 24 + 4 + (2 + sl) + (2 + 8) + (g5 ? 0 : 2 + 4) + rsn_len;
    if(need > cap) return 0;
    mset(b, 0, 24);
    b[0] = 0x00;
    mcpy(b + 4, bssid, 6); mcpy(b + 10, sa, 6); mcpy(b + 16, bssid, 6);
    u32 p = 24;
    b[p++] = (u8)(0x01 | (secure ? 0x10 : 0)); b[p++] = 0x00;       /* capability: ESS, and Privacy for a protected network */
    b[p++] = 0x0a; b[p++] = 0x00;                                    /* listen interval 10 */
    b[p++] = IE_SSID; b[p++] = (u8)sl; mcpy(b + p, ssid, sl); p += sl;
    b[p++] = IE_RATES; b[p++] = 8; mcpy(b + p, g5 ? r5 : r24, 8); p += 8;
    if(!g5){ b[p++] = 50; b[p++] = 4; mcpy(b + p, x24, 4); p += 4; }
    if(rsn_ie && rsn_len){ mcpy(b + p, rsn_ie, rsn_len); p += rsn_len; }
    return p;
}

u32 eapol_key_build(u8 *out, u32 cap, u16 key_info, u16 key_len, const u8 replay[8],
                    const u8 nonce[32], const u8 *key_data, u16 data_len){
    u32 need = 99u + data_len;
    if(need > cap) return 0;
    mset(out, 0, need);
    out[0] = 2;                                      /* EAPOL version 2 */
    out[1] = EAPOL_TYPE_KEY;
    u16 body = (u16)(need - 4);
    out[2] = (u8)(body >> 8); out[3] = (u8)body;
    out[4] = KEY_DESC_RSN;
    out[5] = (u8)(key_info >> 8); out[6] = (u8)key_info;
    out[7] = (u8)(key_len >> 8); out[8] = (u8)key_len;
    if(replay) mcpy(out + 9, replay, 8);
    if(nonce) mcpy(out + 17, nonce, 32);
    out[97] = (u8)(data_len >> 8); out[98] = (u8)data_len;
    if(data_len) mcpy(out + 99, key_data, data_len);
    return need;                                     /* MIC field stays 0; patch after wpa_eapol_mic */
}
