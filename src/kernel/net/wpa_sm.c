/* wpa_sm.c — WPA2-PSK supplicant: the 4-way handshake (Milestone 4). Pure logic over the crypto in
 * wpacrypto.h and the frame helpers in ieee80211.h; the chip driver (M3) ferries the EAPOL frames.
 *   msg1 (AP->STA): ANonce          -> derive PTK, send msg2 (SNonce + STA RSN IE + MIC)
 *   msg3 (AP->STA): GTK (encrypted) -> verify MIC, unwrap GTK, send msg4 (MIC); keys installed. */
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"

static void mcpy(void *d, const void *s, u32 n){ u8 *a = d; const u8 *b = s; while(n--) *a++ = *b++; }
static void mset(void *d, u8 v, u32 n){ u8 *a = d; while(n--) *a++ = v; }
static int  mcmp(const u8 *a, const u8 *b, u32 n){ for(u32 i = 0; i < n; i++) if(a[i] != b[i]) return 1; return 0; }

/* The STA's RSN element: CCMP pairwise + group, AKM = PSK. */
static const u8 sta_rsn_ie[] = {
    0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
    0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
    0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };

const u8 *wpa_sta_rsn_ie(u32 *len){ if(len) *len = sizeof sta_rsn_ie; return sta_rsn_ie; }

/* the GTK sits in a KDE (type 00-0F-AC:01) in the key data of message 3 and of every later group-key update */
static void take_gtk(wpa_sm_t *sm, const u8 *kd, u32 kdlen){
    for(u32 p = 0; p + 2 <= kdlen; ){
        u8 id = kd[p];
        u8 l = kd[p + 1]; if(p + 2 + l > kdlen) break;
        const u8 *d = kd + p + 2;
        if(id == 0xdd && l >= 6 && d[0] == 0x00 && d[1] == 0x0f && d[2] == 0xac && d[3] == 0x01){
            sm->gtk_keyid = d[4] & 3;
            sm->gtk_len = (u32)l - 6; if(sm->gtk_len > 32) sm->gtk_len = 32;
            mcpy(sm->gtk, d + 6, sm->gtk_len);
            sm->gtk_gen++;
        }
        p += 2u + l;
    }
}

/* check the MIC of a received EAPOL-Key frame and (when encrypted) unwrap its key data into kd */
static int check_and_unwrap(wpa_sm_t *sm, const u8 *frame, u32 len, const eapol_key_t *ek, u8 *kd, u32 *kdlen){
    u8 copy[600]; if(len > sizeof copy) return -1;
    mcpy(copy, frame, len); mset(copy + 81, 0, 16);
    u8 mic[16]; wpa_eapol_mic(sm->ptk, copy, len, mic);
    if(mcmp(mic, ek->mic, 16) != 0) return -1;             /* bad MIC */
    if(ek->key_info & KI_ENCRYPTED){
        if(ek->data_len < 16 || (ek->data_len % 8) != 0 || ek->data_len > 520) return -1;
        u32 nblk = ek->data_len / 8 - 1;
        if(aes_key_unwrap(sm->ptk + 16 /*KEK*/, ek->data, nblk, kd) != 0) return -1;
        *kdlen = nblk * 8;
    } else {
        if(ek->data_len > 512) return -1;
        mcpy(kd, ek->data, ek->data_len); *kdlen = ek->data_len;
    }
    return 0;
}

void wpa_sm_init(wpa_sm_t *sm, const u8 pmk[32], const u8 bssid[6], const u8 own_mac[6], const u8 snonce[32]){
    mset(sm, 0, sizeof *sm);
    mcpy(sm->pmk, pmk, 32);
    mcpy(sm->aa, bssid, 6);
    mcpy(sm->spa, own_mac, 6);
    mcpy(sm->snonce, snonce, 32);
    sm->state = WPA_IDLE;
}

int wpa_sm_rx_eapol(wpa_sm_t *sm, const u8 *frame, u32 len, u8 *out, u32 outcap){
    /* the MIC covers exactly the EAPOL frame (4-byte header + the length it announces): bytes after that (padding, a trailing FCS) must not count */
    if(len >= 4){ u32 el = 4u + (u32)((frame[2] << 8) | frame[3]); if(el < len) len = el; }
    eapol_key_t ek;
    if(eapol_key_parse(frame, len, &ek) != 0) return -1;
    int has_mic = (ek.key_info & KI_MIC) != 0;
    int has_ack = (ek.key_info & KI_ACK) != 0;

    if(!has_mic && has_ack){                               /* ---- msg 1: ANonce ---- */
        mcpy(sm->anonce, ek.nonce, 32);
        mcpy(sm->replay, ek.replay, 8);
        wpa_derive_ptk(sm->pmk, sm->aa, sm->spa, sm->anonce, sm->snonce, sm->ptk, 48);
        u32 fl = eapol_key_build(out, outcap, KI_PAIRWISE | KI_MIC | 2, 0, sm->replay,
                                 sm->snonce, sta_rsn_ie, sizeof sta_rsn_ie);
        if(!fl) return -1;
        u8 mic[16]; wpa_eapol_mic(sm->ptk /*KCK*/, out, fl, mic);
        mcpy(out + 81, mic, 16);                           /* patch the MIC field */
        sm->state = WPA_PTK_START;
        return (int)fl;
    }

    if(has_mic && has_ack && !(ek.key_info & KI_PAIRWISE)){   /* ---- the AP changes the group key ---- */
        if(sm->state != WPA_DONE) return -1;
        u8 kd[512]; u32 kdlen;
        if(check_and_unwrap(sm, frame, len, &ek, kd, &kdlen) != 0) return -1;
        take_gtk(sm, kd, kdlen);
        mcpy(sm->replay, ek.replay, 8);
        u8 zero[32]; mset(zero, 0, 32);
        u32 fl = eapol_key_build(out, outcap, KI_MIC | KI_SECURE | 2, 0, sm->replay, zero, 0, 0);
        if(!fl) return -1;
        u8 m[16]; wpa_eapol_mic(sm->ptk, out, fl, m);
        mcpy(out + 81, m, 16);
        return (int)fl;
    }

    if(has_mic && has_ack){                                /* ---- msg 3: GTK (install); a repeat of it is answered again ---- */
        if(sm->state != WPA_PTK_START && sm->state != WPA_DONE) return -1;
        u8 kd[512]; u32 kdlen;
        if(check_and_unwrap(sm, frame, len, &ek, kd, &kdlen) != 0) return -1;
        if(sm->state == WPA_PTK_START) take_gtk(sm, kd, kdlen);
        mcpy(sm->replay, ek.replay, 8);
        u8 zero[32]; mset(zero, 0, 32);
        u32 fl = eapol_key_build(out, outcap, KI_PAIRWISE | KI_MIC | KI_SECURE | 2, 0, sm->replay, zero, 0, 0);
        if(!fl) return -1;
        u8 m4[16]; wpa_eapol_mic(sm->ptk, out, fl, m4);
        mcpy(out + 81, m4, 16);
        sm->state = WPA_DONE;                              /* PTK + GTK installed */
        return (int)fl;
    }
    return 0;
}
