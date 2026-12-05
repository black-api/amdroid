#ifndef AMDROID_AMCRYPTO_H
#define AMDROID_AMCRYPTO_H
/* The cryptography of AMTEL/2: an ephemeral X25519 exchange, HKDF-SHA256 key derivation,
 * ChaCha20-Poly1305 for every media packet, G.711 mu-law for the voice, and the safety code
 * both people read out. Built on BearSSL; no state beyond what the caller holds. */
#include "amdroid/types.h"

/* ---- X25519 ---- */
void am_x25519_keygen(u8 priv[32], u8 pub[32]);
int  am_x25519(const u8 priv[32], const u8 peer[32], u8 out[32]);   /* 0 ok; -1 for a bad (all-zero) result */

/* ---- one call's keys ---- */
typedef struct {
    u8  key_tx[32], key_rx[32];     /* ChaCha20-Poly1305 keys, one per direction */
    u8  salt_tx[4], salt_rx[4];     /* the first 4 bytes of each nonce */
    u8  cid[4];                     /* the call id, bound into every packet */
    u64 tx_seq;                     /* next sequence number to send */
    u64 rx_max, rx_bits;            /* anti-replay window: highest seq seen, bit i = rx_max - i seen */
    int rx_any;
    char safety[24];                /* "1234 5678 9012 3456" */
} amsess_t;

/* transcript: the 32-byte hash both sides computed over everything that was signed. */
int  am_session(amsess_t *s, int initiator, const u8 my_priv[32], const u8 peer_pub[32],
                const u8 transcript[32], const u8 cid[4]);

/* Packet: 0xA2 | type | seq (8, big endian) | ciphertext | tag (16). */
#define AM_HDR   10
#define AM_TAG   16
enum { AM_T_AUDIO = 1, AM_T_CTRL = 2, AM_T_PUNCH = 3 };
int  am_seal(amsess_t *s, u8 type, const void *pt, u32 n, u8 *out);          /* bytes written */
int  am_open(amsess_t *s, const u8 *pkt, u32 n, u8 *pt, u8 *type);          /* plaintext length, or -1 */

/* ---- G.711 mu-law: 8 kHz, one byte a sample ---- */
u8   am_ulaw_enc(i16 s);
i16  am_ulaw_dec(u8 u);

/* ---- hex for the signalling text ---- */
void am_hex(const u8 *in, u32 n, char *out);                  /* out gets 2n+1 bytes */
int  am_unhex(const char *s, u8 *out, u32 n);                 /* exactly n bytes, or -1 */

/* Checks all of the above against fixed vectors. 0 when everything matches. */
int  am_selftest(char *why, u32 cap);
#endif
