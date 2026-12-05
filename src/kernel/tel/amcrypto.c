#include "amcrypto.h"
#include "amdroid/rand.h"
#include "amdroid/sha256.h"
#include "string.h"
#include "bearssl.h"

/* ---- X25519 ---- */
void am_x25519_keygen(u8 priv[32], u8 pub[32]){
    rand_fill(priv, 32);
    priv[0] &= 248; priv[31] &= 127; priv[31] |= 64;                  /* RFC 7748 clamping */
    br_ec_c25519_m31.mulgen(pub, priv, 32, BR_EC_curve25519);
}
int am_x25519(const u8 priv[32], const u8 peer[32], u8 out[32]){
    u8 k[32];
    memcpy(k, priv, 32);
    k[0] &= 248; k[31] &= 127; k[31] |= 64;
    memcpy(out, peer, 32);
    if(!br_ec_c25519_m31.mul(out, 32, k, 32, BR_EC_curve25519)){ memset(k, 0, 32); return -1; }
    memset(k, 0, 32);
    u8 z = 0;
    for(int i = 0; i < 32; i++) z |= out[i];
    return z ? 0 : -1;                                                /* a low-order point gives all zeros */
}

/* ---- keys for one call ---- */
int am_session(amsess_t *s, int initiator, const u8 my_priv[32], const u8 peer_pub[32],
               const u8 transcript[32], const u8 cid[4]){
    u8 dh[32];
    if(am_x25519(my_priv, peer_pub, dh) != 0) return -1;
    br_hkdf_context hc;
    br_hkdf_init(&hc, &br_sha256_vtable, transcript, 32);             /* salt = what both signed */
    br_hkdf_inject(&hc, dh, 32);
    br_hkdf_flip(&hc);
    u8 okm[32 + 32 + 4 + 4 + 16];
    br_hkdf_produce(&hc, "amtel2 keys", 11, okm, sizeof okm);
    memset(dh, 0, 32);
    memset(s, 0, sizeof *s);
    const u8 *i2r = okm, *r2i = okm + 32, *si = okm + 64, *sr = okm + 68;
    memcpy(s->key_tx, initiator ? i2r : r2i, 32);
    memcpy(s->key_rx, initiator ? r2i : i2r, 32);
    memcpy(s->salt_tx, initiator ? si : sr, 4);
    memcpy(s->salt_rx, initiator ? sr : si, 4);
    memcpy(s->cid, cid, 4);
    /* the safety code: 16 digits, the same on both ends because it comes from the shared secret
     * and the signed transcript (which names both identities), never from anything one side picked */
    const u8 *sc = okm + 72;
    char *o = s->safety;
    for(int g = 0; g < 4; g++){
        u32 v = ((u32)sc[g * 4] << 8 | sc[g * 4 + 1]) % 10000u;
        if(g) *o++ = ' ';
        *o++ = (char)('0' + v / 1000); *o++ = (char)('0' + (v / 100) % 10);
        *o++ = (char)('0' + (v / 10) % 10); *o++ = (char)('0' + v % 10);
    }
    *o = 0;
    memset(okm, 0, sizeof okm);
    return 0;
}

/* ---- packets ---- */
static void nonce_of(u8 n[12], const u8 salt[4], u64 seq){
    memcpy(n, salt, 4);
    for(int i = 0; i < 8; i++) n[4 + i] = (u8)(seq >> (56 - 8 * i));
}
static void aad_of(u8 aad[14], const u8 hdr[AM_HDR], const u8 cid[4]){
    memcpy(aad, hdr, AM_HDR);
    memcpy(aad + AM_HDR, cid, 4);
}
int am_seal(amsess_t *s, u8 type, const void *pt, u32 n, u8 *out){
    u64 seq = s->tx_seq++;
    out[0] = 0xA2; out[1] = type;
    for(int i = 0; i < 8; i++) out[2 + i] = (u8)(seq >> (56 - 8 * i));
    u8 nonce[12], aad[14];
    nonce_of(nonce, s->salt_tx, seq);
    aad_of(aad, out, s->cid);
    memcpy(out + AM_HDR, pt, n);
    br_poly1305_ctmul_run(s->key_tx, nonce, out + AM_HDR, n, aad, sizeof aad, out + AM_HDR + n,
                          br_chacha20_ct_run, 1);
    return (int)(AM_HDR + n + AM_TAG);
}
int am_open(amsess_t *s, const u8 *pkt, u32 n, u8 *pt, u8 *type){
    if(n < AM_HDR + AM_TAG || pkt[0] != 0xA2) return -1;
    u32 len = n - AM_HDR - AM_TAG;
    u64 seq = 0;
    for(int i = 0; i < 8; i++) seq = seq << 8 | pkt[2 + i];
    /* anti-replay: refuse what is too old or already seen, but only record it once it is authentic */
    if(s->rx_any){
        if(seq <= s->rx_max){
            u64 back = s->rx_max - seq;
            if(back >= 64 || (s->rx_bits >> back & 1)) return -1;
        }
    }
    u8 nonce[12], aad[14], tag[AM_TAG];
    nonce_of(nonce, s->salt_rx, seq);
    aad_of(aad, pkt, s->cid);
    memcpy(pt, pkt + AM_HDR, len);
    br_poly1305_ctmul_run(s->key_rx, nonce, pt, len, aad, sizeof aad, tag, br_chacha20_ct_run, 0);
    u8 d = 0;
    for(int i = 0; i < AM_TAG; i++) d |= (u8)(tag[i] ^ pkt[AM_HDR + len + i]);
    if(d){ memset(pt, 0, len); return -1; }
    if(!s->rx_any){ s->rx_any = 1; s->rx_max = seq; s->rx_bits = 1; }
    else if(seq > s->rx_max){
        u64 sh = seq - s->rx_max;
        s->rx_bits = sh >= 64 ? 1 : (s->rx_bits << sh) | 1;
        s->rx_max = seq;
    } else s->rx_bits |= 1ull << (s->rx_max - seq);
    *type = pkt[1];
    return (int)len;
}

/* ---- G.711 mu-law ---- */
u8 am_ulaw_enc(i16 sample){
    int s = sample, sign = 0;
    if(s < 0){ s = -s; sign = 0x80; }
    if(s > 32635) s = 32635;
    s += 0x84;
    int exp = 7;
    for(int m = 0x4000; (s & m) == 0 && exp > 0; m >>= 1) exp--;
    int mant = (s >> (exp + 3)) & 0x0F;
    return (u8)~(sign | (exp << 4) | mant);
}
i16 am_ulaw_dec(u8 u){
    u = (u8)~u;
    int t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4);
    return (i16)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

/* ---- hex ---- */
void am_hex(const u8 *in, u32 n, char *out){
    static const char hx[] = "0123456789abcdef";
    for(u32 i = 0; i < n; i++){ out[i * 2] = hx[in[i] >> 4]; out[i * 2 + 1] = hx[in[i] & 15]; }
    out[n * 2] = 0;
}
int am_unhex(const char *s, u8 *out, u32 n){
    for(u32 i = 0; i < n; i++){
        int v = 0;
        for(int k = 0; k < 2; k++){
            char c = s[i * 2 + k];
            int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if(d < 0) return -1;
            v = v * 16 + d;
        }
        out[i] = (u8)v;
    }
    return s[n * 2] ? -1 : 0;
}

/* ---- selftest: vectors made with Python's `cryptography` (X25519, HKDF, ChaCha20-Poly1305) ---- */
static int T(const char *name, int ok, char *why, u32 cap){
    if(ok) return 0;
    u32 i = 0;
    for(; name[i] && i + 1 < cap; i++) why[i] = name[i];
    why[i] = 0;
    return -1;
}
int am_selftest(char *why, u32 cap){
    static const char *PRIV = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20";
    static const char *PUB  = "07a37cbc142093c8b755dc1b10e86cb426374ad16aa853ed0bdfc0b2b86d1c7c";
    static const char *PPRIV= "65666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f8081828384";
    static const char *PPUB = "5714769d116bf76436ae74bc793d2c30ad1903c59ac5273805c7e2698b410c36";
    static const char *DH   = "c9ea6a3f79a000b60b076d4afc990b272f3f0b5aaa3f0b8713c209273e363863";
    static const char *TR   = "54e6289e14c7b0e7ad9acc2dfc4c1e3d027d0eef7f5c4c3fe7c292761d0e06a6";
    static const char *PKT  = "a2010000000000000005b103244a29e0940fa68b2400ff36529d35d722c7a64b9bc204a12fbbbccb505ce483af32c0592a933a966b6a0d4dde48a6424135bec15ea0582cd4fabc1d07b2184a28146ad3a8150994cdaed156cdc404be21518af1113f34169469846870ef7c28f816f3008b68b9d7edc5b96cc793de5ecd821d7eec9afca59b82b188f707b14be96e8ffa978fe1851bead0a66507a19cfcb5c4e839fefaeabb843ac70ea02463d9f6eaef89aa645dc7c5ac9647c7";
    u8 priv[32], ppriv[32], pub[32], ppub[32], tr[32], dh[32], want[32];
    am_unhex(PRIV, priv, 32); am_unhex(PPRIV, ppriv, 32); am_unhex(TR, tr, 32);
    u8 k[32]; memcpy(k, priv, 32); k[0] &= 248; k[31] &= 127; k[31] |= 64;
    br_ec_c25519_m31.mulgen(pub, k, 32, BR_EC_curve25519);
    am_unhex(PUB, want, 32);
    if(T("x25519 public key", !memcmp(pub, want, 32), why, cap)) return -1;
    am_unhex(PPUB, ppub, 32);
    if(T("x25519 exchange", am_x25519(priv, ppub, dh) == 0, why, cap)) return -1;
    am_unhex(DH, want, 32);
    if(T("x25519 shared secret", !memcmp(dh, want, 32), why, cap)) return -1;

    static const u8 cid[4] = { 1, 2, 3, 4 };
    amsess_t a, b;
    if(T("session (initiator)", am_session(&a, 1, priv, ppub, tr, cid) == 0, why, cap)) return -1;
    if(T("session (responder)", am_session(&b, 0, ppriv, pub, tr, cid) == 0, why, cap)) return -1;
    if(T("safety code from Python HKDF", !strcmp(a.safety, "4176 5531 0331 3913"), why, cap)) return -1;
    if(T("safety code equal on both sides", !strcmp(a.safety, b.safety), why, cap)) return -1;
    u8 pt[160], out[AM_HDR + 160 + AM_TAG], hexo[2 * sizeof out + 1], back[160], type;
    for(int i = 0; i < 160; i++) pt[i] = (u8)i;
    a.tx_seq = 5;
    int n = am_seal(&a, AM_T_AUDIO, pt, 160, out);
    am_hex(out, (u32)n, (char *)hexo);
    if(T("packet equals Python's ChaCha20-Poly1305", n == (int)sizeof out && !strcmp((char *)hexo, PKT), why, cap)) return -1;
    if(T("responder opens it", am_open(&b, out, (u32)n, back, &type) == 160 && !memcmp(back, pt, 160) && type == AM_T_AUDIO, why, cap)) return -1;
    if(T("a replayed packet is refused", am_open(&b, out, (u32)n, back, &type) < 0, why, cap)) return -1;
    a.tx_seq = 6; n = am_seal(&a, AM_T_AUDIO, pt, 160, out);
    out[AM_HDR + 3] ^= 1;
    if(T("a changed byte is refused", am_open(&b, out, (u32)n, back, &type) < 0, why, cap)) return -1;
    out[AM_HDR + 3] ^= 1;
    if(T("...and the intact one still opens", am_open(&b, out, (u32)n, back, &type) == 160, why, cap)) return -1;
    static const u8 cid2[4] = { 9, 9, 9, 9 };
    amsess_t c; am_session(&c, 0, ppriv, pub, tr, cid2);
    a.tx_seq = 7; n = am_seal(&a, AM_T_AUDIO, pt, 160, out);
    if(T("another call id is refused", am_open(&c, out, (u32)n, back, &type) < 0, why, cap)) return -1;
    for(int i = 0; i < 32; i++) k[i] = 0;
    if(T("an all-zero peer key is refused", am_x25519(priv, k, dh) < 0, why, cap)) return -1;

    int worst = 0;
    for(int s = -32768; s < 32768; s += 7){
        int d = am_ulaw_dec(am_ulaw_enc((i16)s)) - s; if(d < 0) d = -d;
        int lim = (s < 0 ? -s : s) / 16 + 8;
        if(d > lim) worst = 1;
    }
    if(T("mu-law round trip stays within its step size", !worst && am_ulaw_enc(0) == 0xFF && am_ulaw_dec(0xFF) == 0, why, cap)) return -1;
    return 0;
}
