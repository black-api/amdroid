#ifndef AMDROID_WPACRYPTO_H
#define AMDROID_WPACRYPTO_H
/* Crypto primitives WPA2 (RSN) needs: SHA-1, HMAC-SHA1, PBKDF2, the 802.11 PRF, AES-128 and
 * AES-CCM (CCMP). Self-contained (only integer types); verified against RFC/FIPS test vectors.
 * Milestone 1 of Wi-Fi support ([[second-screen]] is unrelated). */
#include "amdroid/types.h"

/* ---- SHA-1 (FIPS 180) ---- */
#define SHA1_LEN 20
typedef struct { u32 h[5]; u64 len; u8 buf[64]; u32 n; } sha1_ctx;
void sha1_init(sha1_ctx *c);
void sha1_update(sha1_ctx *c, const u8 *p, u32 n);
void sha1_final(sha1_ctx *c, u8 out[SHA1_LEN]);
void sha1(const u8 *p, u32 n, u8 out[SHA1_LEN]);

/* ---- HMAC-SHA1 (RFC 2104) ---- */
void hmac_sha1(const u8 *key, u32 klen, const u8 *msg, u32 mlen, u8 out[SHA1_LEN]);

/* ---- PBKDF2-HMAC-SHA1 (RFC 2898) ---- */
void pbkdf2_sha1(const u8 *pw, u32 pwlen, const u8 *salt, u32 saltlen, u32 iter, u8 *out, u32 outlen);

/* ---- 802.11 PRF (HMAC-SHA1 based), used to derive the PTK ---- */
void sha1_prf(const u8 *key, u32 klen, const char *label, const u8 *data, u32 dlen, u8 *out, u32 outlen);

/* ---- WPA2-PSK: PMK = PBKDF2(passphrase, SSID, 4096, 32) ---- */
void wpa_pmk(const char *passphrase, const u8 *ssid, u32 ssid_len, u8 pmk[32]);

/* ---- AES-128 (FIPS 197), encrypt only (all CCM needs) ---- */
typedef struct { u8 rk[176]; } aes128_ctx;      /* 11 round keys x 16 bytes */
void aes128_init(aes128_ctx *c, const u8 key[16]);
void aes128_encrypt(const aes128_ctx *c, const u8 in[16], u8 out[16]);
void aes128_decrypt(const aes128_ctx *c, const u8 in[16], u8 out[16]);

/* AES Key Wrap (RFC 3394), used to carry the GTK in EAPOL msg 3. nblk = 64-bit blocks of the key. */
void aes_key_wrap(const u8 kek[16], const u8 *in, u32 nblk, u8 *out);     /* out = nblk*8 + 8 */
int  aes_key_unwrap(const u8 kek[16], const u8 *in, u32 nblk, u8 *out);   /* in = nblk*8 + 8; 0 ok, -1 bad */

/* ---- AES-CCM (RFC 3610); CCMP uses nlen=13, M=8 ---- */
/* encrypt+auth: writes plen ciphertext bytes then M MIC bytes to out. AAD up to 62 bytes. */
int aes_ccm_encrypt(const u8 key[16], const u8 *nonce, u32 nlen, const u8 *aad, u32 alen,
                    const u8 *pt, u32 plen, u32 M, u8 *out);
/* decrypt+verify: in = plen ciphertext bytes + M MIC bytes; writes plen plaintext bytes to pt.
 * Returns 0 if the MIC checks out, -1 if not (and pt is still filled). */
int aes_ccm_decrypt(const u8 key[16], const u8 *nonce, u32 nlen, const u8 *aad, u32 alen,
                    const u8 *in, u32 plen, u32 M, u8 *pt);
#endif
