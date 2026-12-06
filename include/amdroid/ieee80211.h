#ifndef AMDROID_IEEE80211_H
#define AMDROID_IEEE80211_H
/* 802.11 frames + WPA2/RSN 4-way-handshake glue (Milestone 2 of Wi-Fi). Uses the crypto in
 * wpacrypto.h. Self-contained; the PTK/MIC are verified against an independent reference. */
#include "amdroid/types.h"

/* ---- 802.11 frame control (little-endian 2 bytes: version|type|subtype|flags) ---- */
#define FC_TYPE_MGMT   0x0
#define FC_SUB_ASSOC_REQ  0x0
#define FC_SUB_ASSOC_RESP 0x1
#define FC_SUB_PROBE_REQ  0x4
#define FC_SUB_PROBE_RESP 0x5
#define FC_SUB_BEACON     0x8
#define FC_SUB_AUTH       0xB
#define FC_SUB_DEAUTH     0xC

/* Information element IDs */
#define IE_SSID   0
#define IE_RATES  1
#define IE_DSSS   3
#define IE_RSN    48

/* A parsed beacon / probe-response: what a scan needs. */
typedef struct {
    char ssid[33];         /* NUL-terminated (hidden network -> "") */
    u8   bssid[6];
    u8   channel;          /* 0 if unknown */
    int  privacy;          /* the Privacy bit in the capability field */
    int  rsn;              /* has an RSN (WPA2) element */
    int  akm_psk;          /* RSN advertises PSK (WPA2-Personal) */
} wifi_bss_t;

/* Parse a management-frame body (after the 24-byte MAC header) of a beacon/probe-resp.
 * `hdr` is the 24-byte MAC header (for the BSSID), `body`/`blen` the fixed fields + IEs.
 * Returns 0 on success. */
int ieee80211_parse_beacon(const u8 *hdr, const u8 *body, u32 blen, wifi_bss_t *out);

/* ---- WPA2 4-way handshake ---- */
/* PTK = PRF-384(PMK, "Pairwise key expansion", min(AA,SPA)|max|min(ANonce,SNonce)|max).
 * ptk_len is 48 for CCMP (KCK=ptk[0:16], KEK=ptk[16:32], TK=ptk[32:48]). */
void wpa_derive_ptk(const u8 pmk[32], const u8 aa[6], const u8 spa[6],
                    const u8 anonce[32], const u8 snonce[32], u8 *ptk, u32 ptk_len);

/* EAPOL-Key MIC (RSN, HMAC-SHA1 truncated to 16): the caller zeroes the MIC field first. */
void wpa_eapol_mic(const u8 kck[16], const u8 *frame, u32 len, u8 mic[16]);

/* ---- EAPOL-Key frame (802.1X / 802.11) ---- */
#define EAPOL_TYPE_KEY   3
#define KEY_DESC_RSN     2
/* key_info bits */
#define KI_VERSION   0x0007      /* 2 = HMAC-SHA1 + AES key-wrap */
#define KI_PAIRWISE  0x0008
#define KI_INSTALL   0x0040
#define KI_ACK       0x0080
#define KI_MIC       0x0100
#define KI_SECURE    0x0200
#define KI_ENCRYPTED 0x1000

typedef struct {
    u8  desc_type;
    u16 key_info;
    u16 key_len;
    u8  replay[8];
    u8  nonce[32];
    u8  iv[16];
    u8  rsc[8];
    u8  reserved[8];
    u8  mic[16];
    u16 data_len;
    const u8 *data;          /* points into the source frame */
    const u8 *mic_field;     /* where the MIC sits in the source frame (for verify/zero) */
    const u8 *frame;         /* start of the EAPOL frame */
    u32 frame_len;
} eapol_key_t;

/* Parse an EAPOL frame (starting at the EAPOL version byte). Returns 0 on success. */
int eapol_key_parse(const u8 *frame, u32 len, eapol_key_t *out);

/* Build an EAPOL-Key frame into `out` (caller-sized). Returns the length, or 0 on overflow.
 * The MIC field is left zero; call wpa_eapol_mic over the result and patch it in if KI_MIC. */
u32 eapol_key_build(u8 *out, u32 cap, u16 key_info, u16 key_len, const u8 replay[8],
                    const u8 nonce[32], const u8 *key_data, u16 data_len);

/* ---- WPA2-PSK supplicant: the 4-way handshake ---- */
enum { WPA_IDLE, WPA_PTK_START, WPA_DONE };
typedef struct {
    u8  pmk[32];
    u8  aa[6], spa[6];           /* authenticator (AP/BSSID) and supplicant (own) MACs */
    u8  anonce[32], snonce[32];
    u8  ptk[48];                 /* KCK = ptk[0:16], KEK = ptk[16:32], TK = ptk[32:48] */
    u8  gtk[32]; u32 gtk_len; int gtk_keyid; u32 gtk_gen;   /* gtk_gen counts group-key installs */
    u8  replay[8];
    int state;
} wpa_sm_t;

/* Set up the supplicant. `snonce` is the random nonce the caller generated (the chip's RNG). */
void wpa_sm_init(wpa_sm_t *sm, const u8 pmk[32], const u8 bssid[6], const u8 own_mac[6], const u8 snonce[32]);
/* Feed an incoming EAPOL-Key frame; writes the reply into `out`. Returns the reply length,
 * 0 if no reply, -1 on error (bad MIC, parse). On msg1 -> msg2; on msg3 -> msg4 (+ installs GTK). */
int  wpa_sm_rx_eapol(wpa_sm_t *sm, const u8 *frame, u32 len, u8 *out, u32 outcap);

/* ---- CCMP data path (802.11i): encrypt/decrypt a data frame with the TK (= ptk[32:48]) ---- */
/* Encrypt: hdr/hlen = the 802.11 MAC header (24 for 3-address non-QoS), body/blen the plaintext.
 * pn = the 6-byte packet number, most-significant byte first. Writes CCMP-header(8) + ciphertext
 * + MIC(8) to out. Returns the total length, or 0 on overflow. */
u32 ccmp_encrypt(const u8 tk[16], const u8 *hdr, u32 hlen, const u8 *body, u32 blen,
                 const u8 pn[6], int keyid, u8 *out, u32 outcap);
/* Decrypt + verify: in/inlen = CCMP-header(8) + ciphertext + MIC(8). Writes the plaintext body to
 * out. Returns the body length, or -1 if the MIC fails (frame forged/corrupt). */
int ccmp_decrypt(const u8 tk[16], const u8 *hdr, u32 hlen, const u8 *in, u32 inlen, u8 *out, u32 outcap);

/* ---- Management frame builders (open-system auth, association request) ---- */
u32 ieee80211_build_auth(u8 *buf, u32 cap, const u8 bssid[6], const u8 sa[6]);
u32 ieee80211_build_assoc_req(u8 *buf, u32 cap, const u8 bssid[6], const u8 sa[6],
                              const char *ssid, const u8 *rsn_ie, u32 rsn_len);
/* The same for a real network: g5 = a 5 GHz AP (no 1-11 Mbit/s rates there), secure = the Privacy bit. */
u32 ieee80211_build_assoc_req2(u8 *buf, u32 cap, const u8 bssid[6], const u8 sa[6],
                               const char *ssid, const u8 *rsn_ie, u32 rsn_len, int g5, int secure);
/* The RSN element this supplicant puts in its association request and in message 2 (CCMP, PSK). */
const u8 *wpa_sta_rsn_ie(u32 *len);

#endif
