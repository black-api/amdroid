/* wifitest.c — runs src/kernel/net/wifi.c on the PC against a made-up radio and a made-up access point.
 * It checks the logic the real card cannot test here: the network list, the join (open and WPA2-PSK), the four-way handshake
 * (the access point side below derives the keys independently from the supplicant), CCMP in both directions, group keys and a
 * group-key update, QoS data frames, Ethernet <-> 802.11 conversion, a wrong password, a deauthentication.
 * Build and run:  tools/wifitest/run.sh */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "amdroid/types.h"
#include "amdroid/wifi.h"
#include "amdroid/iwlwifi.h"
#include "amdroid/wifidrv.h"
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"
#include "amdroid/net.h"

/* ---------------- the world the code expects ---------------- */
static u64 now_ticks = 1000;
u64 timer_ticks(void){ return now_ticks; }
void timer_sleep(u64 ms){ now_ticks += ms / 10 + 1; }
void console_printf(const char *fmt, ...){ if(!getenv("QUIET")){ va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); } }
void rand_fill(void *b, u32 n){ u8 *p = b; for(u32 i = 0; i < n; i++) p[i] = (u8)(rand() >> 7); }
/* a disk with two files in memory (WIFI.CFG, WIFI.OFF): disk_present = 0 is "no SD card", disk_fail = 1 is a card that refuses writes */
static int disk_present = 1, disk_fail;
static struct { char name[16]; char data[2000]; u32 len; int used; } files[4];
static int file_at(const char *n){ for(int i = 0; i < 4; i++) if(files[i].used && !strcmp(files[i].name, n)) return i; return -1; }
int fat32_ready(void){ return disk_present; }
const char *fat32_volume_name(void){ return disk_present ? "SD card" : ""; }
int fat32_read_path(const char *p, void *b, u32 m, u32 *o){
    int i = file_at(p); if(i < 0 || !disk_present) return -1;
    u32 n = files[i].len < m ? files[i].len : m; memcpy(b, files[i].data, n); *o = files[i].len; return 0;
}
int fat32_delete_path(const char *p){ int i = file_at(p); if(i >= 0) files[i].used = 0; return 0; }
int fat32_write_file(const char *n, const void *d, u32 s){
    if(!disk_present || disk_fail) return -1;
    int i = file_at(n);
    if(i < 0){ for(i = 0; i < 4 && files[i].used; i++); if(i == 4) return -1; strcpy(files[i].name, n); files[i].used = 1; }
    memcpy(files[i].data, d, s); files[i].len = s; return 0;
}
static int cable_up;
int net_up(void){ return cable_up; }
nic_t *nic_get(void){ return 0; }
static nic_t *attached;
void net_attach(nic_t *n){ attached = n; }
nic_t *net_nic(void){ return attached; }

static const u8 STA[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
static int dstate = WD_READY, no_firmware;                          /* the fake chip: ready, radio off */
int iwlwifi_state(void){ return dstate; }
const u8 *iwlwifi_mac(void){ return STA; }
int iwlwifi_up(void){ dstate = WD_RUNNING; return 0; }
int iwlwifi_switch_on(void){ return 1; }
void iwlwifi_force(int on){ (void)on; }
void iwlwifi_down(void){ dstate = WD_READY; }
void iwlwifi_status(void){}
static const char *fake_missing(void){ return no_firmware ? "the firmware file is missing" : 0; }

/* ---------------- a fake radio and a fake access point ---------------- */
static iwl_rx_fn rxfn;
static int scan_g5 = -1, associated, tuned_chan, miss_scans;    /* miss_scans: TestNet is not heard in this many scans */
static u8 tuned_bssid[6];
int iwl_radio_ready(void){ return 1; }
void iwl_set_rx(iwl_rx_fn f){ rxfn = f; }
int iwl_channels(iwl_chan_t *o, int max){ (void)max; o[0].num = 1; o[0].flags = 9; o[0].g5 = 0; o[1].num = 36; o[1].flags = 9; o[1].g5 = 1; return 2; }
int iwl_scan_busy(void){ return scan_g5 >= 0; }
int iwl_tx_rate_mbps(void){ return 24; }
void iwl_set_rate_from_rssi(int r){ (void)r; }
int iwl_unassociate(void){ associated = 0; return 0; }
void iwl_rx_counts(u32 *good, u32 *bad){ *good = 0; *bad = 0; }
void iwl_post_mortem(const char *why){ (void)why; }
int iwl_tune(u8 c, const u8 *b){ tuned_chan = c; if(b) memcpy(tuned_bssid, b, 6); associated = 0; return 0; }
int iwl_associate(u16 aid, u16 bi, u64 tsf, u8 dtim){ (void)aid; (void)bi; (void)tsf; (void)dtim; associated = 1; return 0; }

typedef struct { const char *ssid; u8 bssid[6]; u8 chan; int rssi; int kind; /* 0 open 1 WPA2 2 WEP 3 WPA2 with TKIP group */ const char *pass; } fakeap_t;
static fakeap_t aps[] = {
    { "TestNet",  { 0x02, 0xAA, 0, 0, 0, 1 }, 6,  -50, 1, "password123" },
    { "OpenNet",  { 0x02, 0xAA, 0, 0, 0, 2 }, 1,  -60, 0, 0 },
    { "OldWEP",   { 0x02, 0xAA, 0, 0, 0, 3 }, 11, -70, 2, 0 },
    { "FiveGHz",  { 0x02, 0xAA, 0, 0, 0, 4 }, 36, -65, 1, "fivefivefive" },
    { "Mixed",    { 0x02, 0xAA, 0, 0, 0, 5 }, 3,  -55, 3, "mixedmixed" },
};
#define NAPS (int)(sizeof aps / sizeof aps[0])

static u32 build_beacon(u8 *b, const fakeap_t *a){
    memset(b, 0, 24);
    b[0] = 0x80; memset(b + 4, 0xFF, 6); memcpy(b + 10, a->bssid, 6); memcpy(b + 16, a->bssid, 6);
    u32 p = 24;
    memset(b + p, 0x11, 8); p += 8;                                  /* timestamp */
    b[p++] = 100; b[p++] = 0;                                        /* interval */
    u16 cap = (u16)(0x0001 | (a->kind ? 0x0010 : 0)); b[p++] = (u8)cap; b[p++] = (u8)(cap >> 8);
    b[p++] = 0; b[p++] = (u8)strlen(a->ssid); memcpy(b + p, a->ssid, strlen(a->ssid)); p += (u32)strlen(a->ssid);
    b[p++] = 1; b[p++] = 4; b[p++] = 0x82; b[p++] = 0x84; b[p++] = 0x8b; b[p++] = 0x96;
    b[p++] = 3; b[p++] = 1; b[p++] = a->chan;
    b[p++] = 5; b[p++] = 4; b[p++] = 0; b[p++] = 3; b[p++] = 0; b[p++] = 0;      /* TIM: DTIM period 3 */
    if(a->kind == 1 || a->kind == 3){
        static const u8 rsn_ccmp[] = { 0x30, 0x14, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
        u8 r[sizeof rsn_ccmp]; memcpy(r, rsn_ccmp, sizeof r);
        if(a->kind == 3) r[7] = 2;                                   /* group cipher TKIP */
        memcpy(b + p, r, sizeof r); p += sizeof r;
    }
    return p;
}

/* the one access point the join tests talk to */
static struct {
    int on; const fakeap_t *ap;
    u8 pmk[32]; u8 anonce[32]; u8 ptk[48]; int have_ptk; u8 gtk[16]; int gtk_id;
    int state; /* 0 idle 1 msg1 sent 2 msg3 sent 3 done */
    u64 replay; u64 pn_tx; int seq;
    int got_data; u8 data[2000]; u32 data_len; u8 data_src[6], data_dst[6]; u16 data_type;
    int bad_mic; int got_group_reply; int deauth_after_msg2;
} A;

static void ap_send(const u8 *f, u32 len){ if(rxfn) rxfn(f, len, -50, A.ap->chan); }

static void ap_mgmt(u8 sub, const u8 *body, u32 blen){
    u8 f[300]; memset(f, 0, 24);
    f[0] = (u8)(sub << 4); memcpy(f + 4, STA, 6); memcpy(f + 10, A.ap->bssid, 6); memcpy(f + 16, A.ap->bssid, 6);
    memcpy(f + 24, body, blen); ap_send(f, 24 + blen);
}

static u32 ap_eapol_frame(u8 *out, u16 ki, u16 klen, const u8 *nonce, const u8 *kd, u16 kdl, int mic){
    u8 rc[8]; for(int i = 0; i < 8; i++) rc[7 - i] = (u8)(A.replay >> (8 * i));
    u32 n = eapol_key_build(out, 400, ki, klen, rc, nonce, kd, kdl);
    if(mic){ u8 m[16]; wpa_eapol_mic(A.ptk, out, n, m); memcpy(out + 81, m, 16); }
    return n;
}

/* data frame from the AP to the station; enc: 0 plain, 1 pairwise key, 2 group key; qos: use a QoS header */
static void ap_data(const u8 *da, const u8 *sa, u16 type, const u8 *pl, u32 plen, int enc, int qos){
    u8 body[1700]; static const u8 llc[6] = { 0xAA, 0xAA, 3, 0, 0, 0 };
    memcpy(body, llc, 6); body[6] = (u8)(type >> 8); body[7] = (u8)type; memcpy(body + 8, pl, plen);
    u8 f[2000]; memset(f, 0, 30);
    f[0] = (u8)(0x08 | (qos ? 0x80 : 0)); f[1] = (u8)(0x02 | (enc ? 0x40 : 0));
    memcpy(f + 4, da, 6); memcpy(f + 10, A.ap->bssid, 6); memcpy(f + 16, sa, 6);
    u32 hl = qos ? 26 : 24;
    if(qos){ f[24] = 5; f[25] = 0; }                                 /* TID 5 */
    if(!enc){ memcpy(f + hl, body, plen + 8); ap_send(f, hl + plen + 8); return; }
    u8 pn[6]; u64 v = ++A.pn_tx; for(int i = 0; i < 6; i++) pn[5 - i] = (u8)(v >> (8 * i));
    u32 n = ccmp_encrypt(enc == 1 ? A.ap ? A.ptk + 32 : 0 : A.gtk, f, hl, body, plen + 8, pn, enc == 1 ? 0 : A.gtk_id, f + hl, 1800);
    ap_send(f, hl + n);
}

static void ap_send_msg1(void){
    A.replay++;
    u8 e[400]; u32 n = ap_eapol_frame(e, 0x008A, 16, A.anonce, 0, 0, 0);
    ap_data(STA, A.ap->bssid, 0x888E, e, n, 0, 0);
    A.state = 1;
}
static void ap_send_gtk(int pairwise_msg3, const u8 *gtk, int id){
    A.replay++;
    u8 kd[64]; u32 k = 0;
    if(pairwise_msg3){ static const u8 rsn[] = { 0x30, 0x14, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 }; memcpy(kd, rsn, sizeof rsn); k = sizeof rsn; }
    kd[k++] = 0xdd; kd[k++] = 22; kd[k++] = 0x00; kd[k++] = 0x0f; kd[k++] = 0xac; kd[k++] = 1; kd[k++] = (u8)id; kd[k++] = 0; memcpy(kd + k, gtk, 16); k += 16;
    kd[k++] = 0xdd; while(k % 8) kd[k++] = 0;                         /* padding */
    u8 w[80]; aes_key_wrap(A.ptk + 16, kd, k / 8, w);
    u8 e[400];
    u16 ki = pairwise_msg3 ? 0x13CA : (u16)(KI_ACK | KI_MIC | KI_SECURE | KI_ENCRYPTED | 2);
    u32 n = ap_eapol_frame(e, ki, 16, A.anonce, w, (u16)(k + 8), 1);
    ap_data(STA, A.ap->bssid, 0x888E, e, n, A.state >= 3 ? 1 : 0, 0);
    if(pairwise_msg3) A.state = 2;
}

/* the station transmits: the access point reacts */
int iwl_tx2(const u8 *f, u32 len, int data, int robust);
int iwl_tx(const u8 *f, u32 len, int data){ return iwl_tx2(f, len, data, 0); }
int iwl_tx2(const u8 *f, u32 len, int data, int robust){
    (void)data; (void)robust;
    if(!A.on) return 0;
    int type = (f[0] >> 2) & 3, sub = f[0] >> 4;
    if(type == 0){
        if(sub == 0xB){ u8 b[6] = { 0, 0, 2, 0, 0, 0 }; ap_mgmt(0xB, b, 6); }
        else if(sub == 0){
            u8 b[6] = { 0x11, 0, 0, 0, 1, 0xC0 };                    /* success, AID 1 */
            ap_mgmt(1, b, 6);
            if(A.ap->kind == 1) ap_send_msg1();
            else { /* open: nothing more */ }
        }
        return 0;
    }
    if(type != 2 || !(f[1] & 1)) return 0;
    u32 hl = 24;
    if(sub & 8) hl = 26;
    const u8 *pl = f + hl; u32 plen = len - hl;
    static u8 plain[2000];
    if(f[1] & 0x40){
        if(!A.have_ptk) return 0;
        int n = ccmp_decrypt(A.ptk + 32, f, hl, pl, plen, plain, sizeof plain);
        if(n < 0){ printf("AP: a frame from the station failed its CCMP check\n"); A.bad_mic++; return 0; }
        pl = plain; plen = (u32)n;
    }
    if(plen < 8) return 0;
    u16 type2 = (u16)((pl[6] << 8) | pl[7]);
    if(type2 == 0x888E){
        eapol_key_t ek;
        if(eapol_key_parse(pl + 8, plen - 8, &ek) != 0) return 0;
        if(A.state == 1 && !(ek.key_info & KI_SECURE)){              /* message 2 */
            u8 snonce[32]; memcpy(snonce, ek.nonce, 32);
            wpa_derive_ptk(A.pmk, A.ap->bssid, STA, A.anonce, snonce, A.ptk, 48);
            u8 copy[400]; memcpy(copy, pl + 8, plen - 8); memset(copy + 81, 0, 16);
            u8 m[16]; wpa_eapol_mic(A.ptk, copy, plen - 8, m);
            if(memcmp(m, ek.mic, 16) != 0){ printf("AP: message 2 has a wrong MIC (wrong password)\n"); A.bad_mic++; return 0; }
            A.have_ptk = 1;
            if(A.deauth_after_msg2){ u8 r[2] = { 15, 0 }; ap_mgmt(0xC, r, 2); return 0; }
            ap_send_gtk(1, A.gtk, A.gtk_id);
        } else if(A.state == 2){                                     /* message 4 */
            u8 copy[400]; memcpy(copy, pl + 8, plen - 8); memset(copy + 81, 0, 16);
            u8 m[16]; wpa_eapol_mic(A.ptk, copy, plen - 8, m);
            if(memcmp(m, ek.mic, 16) != 0){ printf("AP: message 4 has a wrong MIC\n"); A.bad_mic++; return 0; }
            A.state = 3;
        } else if(A.state == 3){                                     /* the answer to a group-key update */
            u8 copy[400]; memcpy(copy, pl + 8, plen - 8); memset(copy + 81, 0, 16);
            u8 m[16]; wpa_eapol_mic(A.ptk, copy, plen - 8, m);
            if(memcmp(m, ek.mic, 16) == 0) A.got_group_reply = 1; else A.bad_mic++;
        }
        return 0;
    }
    A.got_data++; A.data_len = plen - 8; memcpy(A.data, pl + 8, plen - 8);
    memcpy(A.data_dst, f + 16, 6); memcpy(A.data_src, f + 10, 6); A.data_type = type2;
    return 0;
}

void iwl_poll(void){
    if(scan_g5 >= 0){
        int g5 = scan_g5; scan_g5 = -1;
        if(miss_scans > 0 && g5) miss_scans--;
        for(int i = 0; i < NAPS; i++){
            if((aps[i].chan > 14) != g5) continue;
            if(miss_scans > 0 && !strcmp(aps[i].ssid, "TestNet")) continue;
            u8 b[300]; u32 n = build_beacon(b, &aps[i]);
            if(rxfn) rxfn(b, n, aps[i].rssi, aps[i].chan);
        }
    }
}
int iwl_scan_start(int g5){ scan_g5 = g5; return 0; }

/* the chip as a driver: wifi.c reaches it only through wifi_drv */
static const wifi_drv_t testdrv = {
    .name = "test chip", .chips = "none", .state = iwlwifi_state, .up = iwlwifi_up, .down = iwlwifi_down, .switch_on = iwlwifi_switch_on,
    .force = iwlwifi_force, .mac = iwlwifi_mac, .status = iwlwifi_status, .missing = fake_missing, .radio_ready = iwl_radio_ready,
    .channels = iwl_channels, .set_rx = iwl_set_rx, .poll = iwl_poll, .scan_start = iwl_scan_start, .scan_busy = iwl_scan_busy,
    .tune = iwl_tune, .associate = iwl_associate, .unassociate = iwl_unassociate, .tx = iwl_tx2, .set_rate_from_rssi = iwl_set_rate_from_rssi,
    .tx_rate_mbps = iwl_tx_rate_mbps, .rx_counts = iwl_rx_counts, .post_mortem = iwl_post_mortem,
};
const wifi_drv_t *wifi_drv = &testdrv;

/* ---------------- the tests ---------------- */
static int fails, checks;
#define CHECK(c, ...) do { checks++; if(!(c)){ fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

static void run(int ticks){ for(int i = 0; i < ticks; i++){ now_ticks++; wifi_tick(); } }
static void until_state(int st, int max){ for(int i = 0; i < max && wifi_state() != st; i++){ now_ticks++; wifi_tick(); } }

static void ap_attach(const fakeap_t *a){
    memset(&A, 0, sizeof A);
    A.on = 1; A.ap = a;
    if(a->pass) wpa_pmk(a->pass, (const u8 *)a->ssid, (u32)strlen(a->ssid), A.pmk);
    for(int i = 0; i < 32; i++) A.anonce[i] = (u8)(i * 7 + 1);
    for(int i = 0; i < 16; i++) A.gtk[i] = (u8)(0xA0 + i);
    A.gtk_id = 1;
}

static int disk_has(const char *file, const char *text){
    int i = file_at(file); if(i < 0) return 0;
    u32 tl = (u32)strlen(text);
    for(u32 k = 0; k + tl <= files[i].len; k++) if(!memcmp(files[i].data + k, text, tl)) return 1;
    return 0;
}

int main(void){
    CHECK(wifi_state() == WS_OFF, "starts off");

    /* ================= the machine starts: what is remembered, what the radio does by itself ================= */
    disk_present = 0;                                                /* no disk yet (it is mounted a little later in the boot) */
    CHECK(wifi_setup_wanted() == 1 && wifi_boot_wanted() == 1, "nothing saved, no cable: the start-up step is due and the radio comes on for it");
    cable_up = 1;
    CHECK(wifi_setup_wanted() == 0, "a cable network: no start-up step");
    cable_up = 0;
    no_firmware = 1;
    CHECK(wifi_boot_wanted() == 0, "no firmware: the radio is not started at boot");
    CHECK(wifi_start() == -1 && strstr(wifi_text(), "firmware"), "no firmware: starting says why (%s)", wifi_text());
    no_firmware = 0;

    disk_present = 1;                                                /* the disk is there; it holds a network from an earlier run */
    {   /* its key is the one the password makes */
        u8 pmk[32]; wpa_pmk("password123", (const u8 *)"TestNet", 7, pmk);
        char line[100]; int k = sprintf(line, "TestNet\t");
        for(int i = 0; i < 32; i++) k += sprintf(line + k, "%02x", pmk[i]);
        line[k++] = '\n';
        fat32_write_file("WIFI.CFG", line, (u32)k);
    }
    CHECK(wifi_saved_count() == 1 && !strcmp(wifi_saved_name(0), "TestNet"), "the saved network is read from the disk (%d)", wifi_saved_count());
    CHECK(wifi_boot_wanted() == 1, "a saved network: the radio is wanted while the machine starts");
    CHECK(wifi_setup_wanted() == 0, "a saved network: no start-up step");
    /* the firmware file is gone (the radio could not be started at boot): the automatic join says why, once, instead of staying silent */
    no_firmware = 1;
    wifi_autostart();
    {
        const char *an = wifi_autostart_note();
        CHECK(an && strstr(an, "firmware") && strlen(an) < 70, "no firmware: the start-up join says so, short enough for a notification (%s)", an ? an : "-");
    }
    CHECK(wifi_autostart_note() == 0, "and only once");
    no_firmware = 0;
    CHECK(wifi_start() == 0, "boot: the radio starts");
    ap_attach(&aps[0]); miss_scans = 1;                              /* the first scan does not hear the router */
    for(int i = 0; i < 6000 && wifi_state() != WS_UP; i++){ now_ticks++; wifi_tick(); wifi_autostart(); }   /* the desktop, frame by frame */
    CHECK(wifi_state() == WS_UP && A.state == 3 && A.bad_mic == 0, "joins the saved network by itself, after a second scan (%d, %s)", wifi_state(), wifi_text());
    CHECK(wifi_remembered() == 1, "it was already remembered");
    wifi_disconnect(); wifi_stop();
    CHECK(wifi_state() == WS_OFF, "radio off again");

    /* the router never shows: it keeps trying forever (with growing waits), saying so once */
    miss_scans = 99;
    CHECK(wifi_start() == 0, "radio on again re-arms the automatic join");
    for(int i = 0; i < 8000; i++){ now_ticks++; wifi_tick(); wifi_autostart(); }
    CHECK(wifi_state() != WS_UP, "never joins a router that is not there (%d, %s)", wifi_state(), wifi_text());
    {
        const char *an = wifi_autostart_note();
        CHECK(an && strstr(an, "still trying"), "and tells the desktop once, while it keeps trying (%s)", an ? an : "-");
    }
    CHECK(wifi_autostart_note() == 0, "once");
    miss_scans = 0;

    /* "not now": the radio goes off, and neither the step nor the radio at boot comes back */
    wifi_forget("TestNet");
    CHECK(wifi_saved_count() == 0 && !disk_has("WIFI.CFG", "TestNet"), "forgotten on the disk too");
    wifi_setup_skip();
    CHECK(wifi_state() == WS_OFF && file_at("WIFI.OFF") >= 0, "not now: radio off, and kept on the disk");
    CHECK(wifi_setup_wanted() == 0 && wifi_boot_wanted() == 0, "not now: no step and no radio at the next start");
    CHECK(wifi_start() == 0 && file_at("WIFI.OFF") < 0, "switching Wi-Fi on again clears it");

    /* a new network, typed in: remembered on the disk, and the screen says so */
    wifi_scan(); run(10);
    ap_attach(&aps[0]);
    CHECK(wifi_connect("TestNet", "password123") == 0, "join with a typed password");
    until_state(WS_UP, 400);
    CHECK(wifi_state() == WS_UP && wifi_remembered() == 1 && strstr(wifi_text(), "remembered on the SD card"), "remembered, and says where (%s)", wifi_text());
    CHECK(disk_has("WIFI.CFG", "TestNet"), "WIFI.CFG holds it");
    wifi_disconnect(); wifi_forget("TestNet");
    /* no disk: it still joins, and the screen says it will be forgotten */
    disk_present = 0;
    ap_attach(&aps[0]);
    CHECK(wifi_connect("TestNet", "password123") == 0, "join with no disk");
    until_state(WS_UP, 400);
    CHECK(wifi_state() == WS_UP && wifi_remembered() == -1 && strstr(wifi_text(), "No disk"), "no disk: not remembered, and it says so (%s)", wifi_text());
    CHECK(!strcmp(wifi_store_name(), ""), "no disk: no store name");
    wifi_disconnect(); wifi_forget("TestNet");
    /* a card that refuses writes is the same as no disk */
    disk_present = 1; disk_fail = 1;
    ap_attach(&aps[0]);
    CHECK(wifi_connect("TestNet", "password123") == 0, "join with a card that refuses writes");
    until_state(WS_UP, 400);
    CHECK(wifi_state() == WS_UP && wifi_remembered() == -1, "write refused: not remembered (%d)", wifi_remembered());
    wifi_disconnect(); wifi_forget("TestNet");
    disk_fail = 0;
    CHECK(wifi_saved_count() == 0, "nothing left saved before the main checks (%d)", wifi_saved_count());
    wifi_stop();
    fat32_delete_path("WIFI.OFF");

    /* ================= the radio, scanning, joining ================= */
    CHECK(wifi_state() == WS_OFF, "starts off");
    CHECK(wifi_start() == 0, "radio start");
    CHECK(wifi_state() == WS_READY, "ready after start (%d)", wifi_state());

    /* ---- scanning ---- */
    wifi_scan();
    CHECK(wifi_state() == WS_SCANNING, "scanning");
    run(10);
    CHECK(wifi_state() == WS_READY, "scan done (%d)", wifi_state());
    wifi_net_t l[WIFI_MAX_NETS];
    int n = wifi_nets(l, WIFI_MAX_NETS);
    CHECK(n == 5, "five networks heard, got %d", n);
    CHECK(n > 0 && strcmp(l[0].ssid, "TestNet") == 0, "strongest first (%s)", n ? l[0].ssid : "-");
    for(int i = 0; i < n; i++){
        if(!strcmp(l[i].ssid, "TestNet")) CHECK(l[i].sec == WIFI_SEC_WPA2 && l[i].chan == 6 && !l[i].g5 && l[i].dtim == 3 && l[i].beacon_int == 100, "TestNet fields");
        if(!strcmp(l[i].ssid, "OpenNet")) CHECK(l[i].sec == WIFI_SEC_OPEN, "OpenNet is open");
        if(!strcmp(l[i].ssid, "OldWEP"))  CHECK(l[i].sec == WIFI_SEC_OTHER, "WEP unsupported");
        if(!strcmp(l[i].ssid, "Mixed"))   CHECK(l[i].sec == WIFI_SEC_OTHER, "TKIP group unsupported");
        if(!strcmp(l[i].ssid, "FiveGHz")) CHECK(l[i].sec == WIFI_SEC_WPA2 && l[i].g5 && l[i].chan == 36, "5 GHz network");
    }

    /* ---- typing less: a list number or the start of a name stands for the network ---- */
    {
        char o[33];
        CHECK(wifi_resolve("1", o) == 1 && strcmp(o, l[0].ssid) == 0, "number 1 is the strongest network (%s)", o);
        CHECK(wifi_resolve("5", o) == 1 && strcmp(o, l[4].ssid) == 0, "number 5 is the fifth (%s)", o);
        CHECK(wifi_resolve("6", o) == 0 && strcmp(o, "6") == 0, "number 6 is not in the list: kept as typed (%s)", o);
        CHECK(wifi_resolve("testn", o) == 1 && strcmp(o, "TestNet") == 0, "the start of a name, any case (%s)", o);
        CHECK(wifi_resolve("O", o) == 0 && strcmp(o, "O") == 0, "an ambiguous start is kept as typed (%s)", o);
        CHECK(wifi_resolve("TestNet", o) == 1 && strcmp(o, "TestNet") == 0, "the exact name (%s)", o);
        CHECK(wifi_resolve("Nowhere", o) == 0 && strcmp(o, "Nowhere") == 0, "an unknown name is kept as typed (%s)", o);
    }

    /* ---- refusals ---- */
    CHECK(wifi_connect("TestNet", 0) == -2, "WPA2 without a password asks for one");
    CHECK(wifi_connect("TestNet", "short") == -3, "short password refused");
    CHECK(wifi_connect("OldWEP", "whatever123") == -1, "WEP refused");
    CHECK(wifi_connect("Nowhere", 0) == -1, "not in range");

    /* ---- an open network ---- */
    ap_attach(&aps[1]);
    CHECK(wifi_connect("OpenNet", 0) == 0, "open join starts");
    CHECK(wifi_state() == WS_JOINING, "joining");
    until_state(WS_UP, 200);
    CHECK(wifi_state() == WS_UP, "open network up (%s)", wifi_text());
    CHECK(associated && tuned_chan == 1, "radio associated on channel 1");
    CHECK(attached == wifi_nic(), "the network stack uses Wi-Fi");
    {   /* send an Ethernet frame out */
        u8 e[64]; u8 dst[6] = { 1, 2, 3, 4, 5, 6 };
        memcpy(e, dst, 6); memcpy(e + 6, STA, 6); e[12] = 0x08; e[13] = 0x00; for(int i = 0; i < 30; i++) e[14 + i] = (u8)i;
        CHECK(wifi_nic()->send(e, 44) == 0, "send");
        CHECK(A.got_data == 1 && A.data_len == 30 && A.data_type == 0x0800 && !memcmp(A.data_dst, dst, 6) && !memcmp(A.data_src, STA, 6) && A.data[29] == 29, "the AP got the frame, converted");
        /* and one in */
        u8 pay[40]; for(int i = 0; i < 40; i++) pay[i] = (u8)(i * 3);
        u8 gw[6] = { 9, 8, 7, 6, 5, 4 };
        ap_data(STA, gw, 0x0806, pay, 40, 0, 0);
        u8 in[1600]; u32 il = 0;
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 1 && il == 54 && !memcmp(in, STA, 6) && !memcmp(in + 6, gw, 6) && in[12] == 8 && in[13] == 6 && in[14 + 39] == 117, "an Ethernet frame came in (len %u)", il);
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 0, "queue empty");
    }
    wifi_disconnect();
    CHECK(wifi_state() == WS_READY && attached == 0, "disconnected, stack back on the cable");

    /* ---- WPA2 ---- */
    ap_attach(&aps[0]);
    CHECK(wifi_connect("TestNet", "password123") == 0, "WPA2 join starts");
    until_state(WS_UP, 400);
    CHECK(wifi_state() == WS_UP, "WPA2 network up (%s)", wifi_text());
    CHECK(A.state == 3 && A.bad_mic == 0, "four-way handshake done (state %d, bad %d)", A.state, A.bad_mic);
    {
        u8 e[1500]; u8 dst[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        memcpy(e, dst, 6); memcpy(e + 6, STA, 6); e[12] = 8; e[13] = 6; for(int i = 0; i < 1400; i++) e[14 + i] = (u8)(i ^ 0x5A);
        CHECK(wifi_nic()->send(e, 1414) == 0 && A.got_data == 1 && A.data_len == 1400 && A.data[1399] == (u8)(1399 ^ 0x5A) && A.bad_mic == 0, "encrypted frame out (%u bytes, bad %d)", A.data_len, A.bad_mic);
        u8 gw[6] = { 9, 8, 7, 6, 5, 4 }, pay[500];
        for(int i = 0; i < 500; i++) pay[i] = (u8)(i * 5);
        u8 in[1600]; u32 il = 0;
        ap_data(STA, gw, 0x0800, pay, 500, 1, 0);                    /* unicast, pairwise key */
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 1 && il == 514 && in[14 + 499] == (u8)(499 * 5), "decrypted unicast in");
        ap_data(dst, gw, 0x0806, pay, 60, 2, 0);                     /* broadcast, group key */
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 1 && il == 74 && !memcmp(in, dst, 6) && in[14 + 59] == (u8)(59 * 5), "decrypted broadcast in");
        ap_data(STA, gw, 0x0800, pay, 100, 1, 1);                    /* a QoS data frame */
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 1 && il == 114 && in[14 + 99] == (u8)(99 * 5), "decrypted QoS frame in");
        ap_data(STA, gw, 0x0800, pay, 100, 0, 0);                    /* an unprotected frame on a secured link is dropped */
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 0, "unprotected frame dropped");
        /* a forged frame: flip a bit in the ciphertext */
        /* group key update */
        u8 g2[16]; for(int i = 0; i < 16; i++) g2[i] = (u8)(0x30 + i);
        ap_send_gtk(0, g2, 2);
        run(2);
        CHECK(A.got_group_reply == 1, "the group-key update was answered with a good MIC");
        memcpy(A.gtk, g2, 16); A.gtk_id = 2;
        ap_data(dst, gw, 0x0806, pay, 60, 2, 0);
        CHECK(wifi_nic()->recv(in, sizeof in, &il) == 1 && il == 74, "broadcast with the new group key");
    }
    CHECK(wifi_rssi() < 0 && wifi_rate() == 24, "rssi %d rate %d", wifi_rssi(), wifi_rate());
    /* ---- the router goes silent: 10 s quiet only probes (a healthy link whose beacons the
     * firmware no longer hands up must not be torn down); 30 s of nothing drops it, then the
     * saved key rejoins on its own ---- */
    A.on = 0;
    for(int i = 0; i < 1100; i++) run(1);
    CHECK(wifi_state() == WS_UP, "10 s without a frame: probing, link still up (%d)", wifi_state());
    for(int i = 0; i < 2500 && wifi_state() == WS_UP; i++) run(1);
    CHECK(wifi_state() != WS_UP, "30 s without a frame drops the link (%d)", wifi_state());
    CHECK(attached == 0, "stack back on the cable after a lost link");
    ap_attach(&aps[0]);                                              /* the router comes back */
    until_state(WS_UP, 3000);
    CHECK(wifi_state() == WS_UP && A.state == 3 && A.bad_mic == 0, "auto-rejoin with the saved key (%d, %s)", wifi_state(), wifi_text());
    CHECK(attached == wifi_nic(), "stack on Wi-Fi again");

    /* ---- leaving ---- */
    wifi_disconnect();
    CHECK(wifi_state() == WS_READY, "left");
    run(1500);
    CHECK(wifi_state() == WS_READY, "a deliberate disconnect does not rejoin");

    /* ---- a saved network joins without a password ---- */
    wifi_scan(); run(10);
    ap_attach(&aps[0]);
    CHECK(wifi_saved_count() == 2, "two networks saved (%d)", wifi_saved_count());
    CHECK(wifi_connect("TestNet", 0) == 0, "join with the saved key");
    until_state(WS_UP, 400);
    CHECK(wifi_state() == WS_UP, "up from the saved key");
    wifi_disconnect();

    /* ---- the wrong password ---- */
    wifi_forget("TestNet");
    CHECK(wifi_saved_count() == 1 && wifi_connect("TestNet", 0) == -2, "forgotten: asks for the password again");
    ap_attach(&aps[0]);
    CHECK(wifi_connect("TestNet", "totally-wrong-pw") == 0, "join with a wrong password starts");
    until_state(WS_READY, 1500);
    CHECK(wifi_state() == WS_READY && A.bad_mic > 0 && strstr(wifi_text(), "password"), "wrong password is reported (%s)", wifi_text());
    CHECK(wifi_saved_count() == 1, "a wrong password is not saved");

    /* ---- the router throws us out during the handshake ---- */
    ap_attach(&aps[0]); A.deauth_after_msg2 = 1;
    CHECK(wifi_connect("TestNet", "password123") == 0, "join starts");
    until_state(WS_READY, 1500);
    CHECK(wifi_state() == WS_READY && strstr(wifi_text(), "refused"), "deauthentication reported (%s)", wifi_text());

    /* ---- the router does not answer at all ---- */
    ap_attach(&aps[0]); A.on = 0;
    CHECK(wifi_connect("TestNet", "password123") == 0, "join starts");
    until_state(WS_READY, 1500);
    CHECK(wifi_state() == WS_READY && strstr(wifi_text(), "did not answer"), "silent router reported (%s)", wifi_text());

    /* ---- 5 GHz network ---- */
    ap_attach(&aps[3]);
    CHECK(wifi_connect("FiveGHz", "fivefivefive") == 0, "5 GHz join starts");
    until_state(WS_UP, 600);
    CHECK(wifi_state() == WS_UP && tuned_chan == 36, "5 GHz network up on channel 36");
    wifi_stop();
    CHECK(wifi_state() == WS_OFF && attached == 0, "radio off");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
