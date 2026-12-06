/* ccmp.c — CCMP (AES-CCM) data encapsulation for 802.11i (Milestone 5). Builds the CCMP nonce and
 * AAD from the MAC header per the standard (the field masking follows Linux mac80211) and uses the
 * RFC-3610 AES-CCM from M1 (verified). Handles the 3-address data frame, QoS or not; 4-address frames
 * are not used by a station. The TK is ptk[32:48] from the 4-way handshake. */
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"

static void mcpy(void *d, const void *s, u32 n){ u8 *a = d; const u8 *b = s; while(n--) *a++ = *b++; }

/* a QoS data frame has a 2-byte QoS control field after the 24-byte header */
static int is_qos(const u8 *hdr){ return (hdr[0] & 0x0C) == 0x08 && (hdr[0] & 0x80); }

/* Nonce (13) = flags || A2 || PN(MSB-first); flags = the TID for a QoS data frame, else 0. */
static void build_nonce(const u8 *hdr, const u8 pn[6], u8 nonce[13]){
    nonce[0] = is_qos(hdr) ? (u8)(hdr[24] & 0x0F) : 0;
    mcpy(nonce + 1, hdr + 10, 6);        /* A2 = addr2 (transmitter) */
    mcpy(nonce + 7, pn, 6);              /* PN, most-significant byte first */
}

/* AAD = maskedFC || A1 || A2 || A3 || maskedSC  (22 bytes, 3-address non-QoS). */
static u32 build_aad(const u8 *hdr, u8 aad[32]){
    u16 fc = (u16)(hdr[0] | (hdr[1] << 8));
    u16 mfc = fc & ~0x3800;              /* mask Retry | PwrMgmt | MoreData */
    int mgmt = ((fc >> 2) & 3) == 0;     /* type bits 2-3; 0 = management */
    if(!mgmt) mfc &= ~0x0070;            /* data: also mask subtype bits 4-6 */
    u16 sc = (u16)(hdr[22] | (hdr[23] << 8));
    u16 msc = sc & 0x000F;               /* keep fragment number, mask the sequence number */
    aad[0] = (u8)mfc; aad[1] = (u8)(mfc >> 8);
    mcpy(aad + 2, hdr + 4, 18);          /* A1, A2, A3 */
    aad[20] = (u8)msc; aad[21] = (u8)(msc >> 8);
    if(is_qos(hdr)){ aad[22] = (u8)(hdr[24] & 0x0F); aad[23] = 0; return 24; }   /* the TID is part of what is authenticated */
    return 22;
}

u32 ccmp_encrypt(const u8 tk[16], const u8 *hdr, u32 hlen, const u8 *body, u32 blen,
                 const u8 pn[6], int keyid, u8 *out, u32 outcap){
    (void)hlen;
    if(8u + blen + 8u > outcap) return 0;
    out[0] = pn[5]; out[1] = pn[4];                  /* CCMP header: PN0, PN1 */
    out[2] = 0;
    out[3] = (u8)(0x20 | ((keyid & 3) << 6));        /* ExtIV + key id */
    out[4] = pn[3]; out[5] = pn[2]; out[6] = pn[1]; out[7] = pn[0];
    u8 nonce[13]; build_nonce(hdr, pn, nonce);
    u8 aad[32]; u32 al = build_aad(hdr, aad);
    aes_ccm_encrypt(tk, nonce, 13, aad, al, body, blen, 8, out + 8);
    return 8u + blen + 8u;
}

int ccmp_decrypt(const u8 tk[16], const u8 *hdr, u32 hlen, const u8 *in, u32 inlen, u8 *out, u32 outcap){
    (void)hlen;
    if(inlen < 16) return -1;                        /* 8 CCMP header + 8 MIC minimum */
    u32 blen = inlen - 16;
    if(blen > outcap) return -1;
    u8 pn[6];                                         /* reconstruct PN (MSB-first) from the header */
    pn[0] = in[7]; pn[1] = in[6]; pn[2] = in[5]; pn[3] = in[4]; pn[4] = in[1]; pn[5] = in[0];
    u8 nonce[13]; build_nonce(hdr, pn, nonce);
    u8 aad[32]; u32 al = build_aad(hdr, aad);
    return aes_ccm_decrypt(tk, nonce, 13, aad, al, in + 8, blen, 8, out) == 0 ? (int)blen : -1;
}
