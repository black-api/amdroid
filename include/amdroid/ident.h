#ifndef AMDROID_IDENT_H
#define AMDROID_IDENT_H
#include "amdroid/types.h"

/* This device's identity, for AMTEL/2 (private calling).
 *
 * Nobody hands an ID out. On first boot the device makes a 16-byte secret seed, derives an
 * ECDSA P-256 keypair from it, and keeps the seed in IDENT.KEY. The device ID is the hash of
 * the public key, so it cannot be claimed without the private key and it is the same on every
 * boot. The short phone number is the one thing a server assigns (ident_set_number).
 *
 * The seed doubles as the optional recovery code: writing it down and typing it into a wiped
 * or new machine brings back the same key, so the same ID and the same number.
 *
 * No writable disk (a live ISO): the identity lives in RAM for this boot only - a guest, with
 * ident_persistent() == 0. IDENT.KEY is not encrypted: whoever can read the disk can be you. */

const char *ident_id(void);                  /* "XXXX-XXXX-XXXX": 48 bits of the fingerprint */
void ident_fingerprint(u8 out[32]);          /* SHA-256 of the public key: the real identity */
void ident_pub(u8 out[65]);                  /* uncompressed P-256 point, 0x04 | X | Y */
int  ident_persistent(void);                 /* 1 if the key is on disk, 0 for a guest */

/* ECDSA over SHA-256(ctx 0x00 msg); ctx names what is being signed so a signature made for one
 * purpose is worthless for another. sig is r|s, 64 bytes. 0 on success. */
int  ident_sign(const char *ctx, const void *msg, u32 len, u8 sig[64]);
int  ident_verify(const u8 pub[65], const char *ctx, const void *msg, u32 len, const u8 sig[64]);

/* The short number: 9 digits, 0 = none yet. A guest's number is kept in RAM only. */
u32  ident_number(void);
void ident_set_number(u32 n);
void ident_number_text(char out[16]);        /* "123-456-789", or "none" */

/* Recovery: "XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX" (160 bits: 128 of seed, 32 of check). */
void ident_recovery_code(char out[48]);
int  ident_recovery_shown(void);             /* the person has been shown the code */
int  ident_recover(const char *code);        /* 0 = the identity is now that one; -1 = bad code */
int  ident_forget(void);                     /* delete the key and make a new one */
#endif
