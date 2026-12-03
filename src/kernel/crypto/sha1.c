/* sha1.c — SHA-1, HMAC-SHA1, PBKDF2-SHA1 and the 802.11 PRF, for WPA2 (RSN) key derivation.
 * Self-contained: only integer types and tiny local mem helpers. See include/amdroid/wpacrypto.h. */
#include "amdroid/wpacrypto.h"

static void mcpy(void *d, const void *s, u32 n){ u8 *a = d; const u8 *b = s; while(n--) *a++ = *b++; }
static void mset(void *d, u8 v, u32 n){ u8 *a = d; while(n--) *a++ = v; }

static u32 rol(u32 x, int n){ return (x << n) | (x >> (32 - n)); }

static void sha1_block(sha1_ctx *c, const u8 *p){
    u32 w[80];
    for(int i = 0; i < 16; i++)
        w[i] = ((u32)p[i*4] << 24) | ((u32)p[i*4+1] << 16) | ((u32)p[i*4+2] << 8) | (u32)p[i*4+3];
    for(int i = 16; i < 80; i++) w[i] = rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    u32 a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for(int i = 0; i < 80; i++){
        u32 f, k;
        if(i < 20){ f = (b & cc) | ((~b) & d); k = 0x5A827999; }
        else if(i < 40){ f = b ^ cc ^ d; k = 0x6ED9EBA1; }
        else if(i < 60){ f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
        else { f = b ^ cc ^ d; k = 0xCA62C1D6; }
        u32 t = rol(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

void sha1_init(sha1_ctx *c){
    c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE;
    c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0; c->len = 0; c->n = 0;
}
void sha1_update(sha1_ctx *c, const u8 *p, u32 n){
    c->len += n;
    while(n){
        u32 take = 64 - c->n; if(take > n) take = n;
        mcpy(c->buf + c->n, p, take); c->n += take; p += take; n -= take;
        if(c->n == 64){ sha1_block(c, c->buf); c->n = 0; }
    }
}
void sha1_final(sha1_ctx *c, u8 out[20]){
    u64 bits = c->len * 8;                       /* captured before padding changes len */
    u8 pad = 0x80; sha1_update(c, &pad, 1);
    u8 z = 0; while(c->n != 56) sha1_update(c, &z, 1);
    u8 lb[8]; for(int i = 0; i < 8; i++) lb[i] = (u8)(bits >> (56 - 8 * i));
    sha1_update(c, lb, 8);
    for(int i = 0; i < 5; i++){
        out[i*4] = (u8)(c->h[i] >> 24); out[i*4+1] = (u8)(c->h[i] >> 16);
        out[i*4+2] = (u8)(c->h[i] >> 8); out[i*4+3] = (u8)c->h[i];
    }
}
void sha1(const u8 *p, u32 n, u8 out[20]){ sha1_ctx c; sha1_init(&c); sha1_update(&c, p, n); sha1_final(&c, out); }

void hmac_sha1(const u8 *key, u32 klen, const u8 *msg, u32 mlen, u8 out[20]){
    u8 k[64]; mset(k, 0, 64);
    if(klen > 64) sha1(key, klen, k); else mcpy(k, key, klen);
    u8 ipad[64], opad[64];
    for(int i = 0; i < 64; i++){ ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5C; }
    sha1_ctx c; u8 inner[20];
    sha1_init(&c); sha1_update(&c, ipad, 64); sha1_update(&c, msg, mlen); sha1_final(&c, inner);
    sha1_init(&c); sha1_update(&c, opad, 64); sha1_update(&c, inner, 20); sha1_final(&c, out);
}

void pbkdf2_sha1(const u8 *pw, u32 pwlen, const u8 *salt, u32 saltlen, u32 iter, u8 *out, u32 outlen){
    u32 blocks = (outlen + 19) / 20;
    for(u32 b = 1; b <= blocks; b++){
        u8 asalt[260];                           /* salt (<=256) + 4-byte block index */
        u32 sl = saltlen; if(sl > 256) sl = 256;
        mcpy(asalt, salt, sl);
        asalt[sl] = (u8)(b >> 24); asalt[sl+1] = (u8)(b >> 16); asalt[sl+2] = (u8)(b >> 8); asalt[sl+3] = (u8)b;
        u8 u[20], t[20];
        hmac_sha1(pw, pwlen, asalt, sl + 4, u);
        mcpy(t, u, 20);
        for(u32 i = 1; i < iter; i++){
            hmac_sha1(pw, pwlen, u, 20, u);
            for(int j = 0; j < 20; j++) t[j] ^= u[j];
        }
        u32 off = (b - 1) * 20, take = outlen - off; if(take > 20) take = 20;
        mcpy(out + off, t, take);
    }
}

void sha1_prf(const u8 *key, u32 klen, const char *label, const u8 *data, u32 dlen, u8 *out, u32 outlen){
    u32 llen = 0; while(label[llen]) llen++;
    for(u32 i = 0; i * 20 < outlen; i++){
        u8 buf[256]; u32 p = 0;
        mcpy(buf, label, llen); p = llen;
        buf[p++] = 0;
        mcpy(buf + p, data, dlen); p += dlen;
        buf[p++] = (u8)i;
        u8 dig[20];
        hmac_sha1(key, klen, buf, p, dig);
        u32 off = i * 20, take = outlen - off; if(take > 20) take = 20;
        mcpy(out + off, dig, take);
    }
}

void wpa_pmk(const char *passphrase, const u8 *ssid, u32 ssid_len, u8 pmk[32]){
    u32 pl = 0; while(passphrase[pl]) pl++;
    pbkdf2_sha1((const u8 *)passphrase, pl, ssid, ssid_len, 4096, pmk, 32);
}
