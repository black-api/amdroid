/* wifimock.c — a made-up Wi-Fi chip with made-up networks, for trying the Wi-Fi screens in an emulator (QEMU has no Intel Wi-Fi).
 * Only built with  make WIFI_MOCK=1 ; the OS that is shipped never contains it.
 *
 * The chip "hears" a handful of networks, answers authentication and association like an access point, sends a beacon now and then, and
 * stays silent after that: an open network joins and is "up" (no DHCP answer comes), a password network gets as far as the key exchange and
 * then nothing answers (the join logic with a real handshake is tested on the PC by tools/wifitest). */
#include "amdroid/wifidrv.h"
#include "amdroid/console.h"
#include "amdroid/timer.h"
#include "amdroid/fat32.h"
#include "amdroid/iwlwifi.h"
#include <string.h>

#ifdef WIFI_MOCK

static const u8 MY_MAC[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
static int mstate = WD_READY, scan_pend, tuned = -1, assoc;
static wd_rx_fn rxfn;
static u64 last_beacon;

typedef struct { const char *ssid; u8 chan; int rssi; int kind; /* 0 open, 1 WPA2, 2 WEP */ } mnet_t;
static const mnet_t nets[] = {
    { "Home WiFi",         6,  -48, 1 },
    { "starlink 2.4GHz",   3,  -60, 1 },
    { "Cafe Open",         1,  -57, 0 },
    { "Neighbour 5G",      36, -66, 1 },
    { "Old Router (WEP)",  11, -71, 2 },
    { "Library",           9,  -74, 0 },
    { "DIRECT-roku-1234",  6,  -78, 1 },
    { "AndroidAP",         11, -80, 1 },
    { "Printer",           1,  -85, 1 },
};
#define NNETS ((int)(sizeof nets / sizeof nets[0]))

static void bssid_of(int i, u8 *b){ b[0] = 0x02; b[1] = 0xAA; b[2] = 0; b[3] = 0; b[4] = 0; b[5] = (u8)(i + 1); }

static u32 build_beacon(u8 *b, int i){
    const mnet_t *a = &nets[i];
    memset(b, 0, 24);
    b[0] = 0x80; memset(b + 4, 0xFF, 6); bssid_of(i, b + 10); bssid_of(i, b + 16);
    u32 p = 24;
    memset(b + p, 0x11, 8); p += 8;                                  /* timestamp */
    b[p++] = 100; b[p++] = 0;                                        /* beacon interval */
    u16 cap = (u16)(0x0401 | (a->kind ? 0x10 : 0));                  /* ESS, short slot; privacy for WPA2 and WEP */
    b[p++] = (u8)cap; b[p++] = (u8)(cap >> 8);
    b[p++] = 0; b[p++] = (u8)strlen(a->ssid); memcpy(b + p, a->ssid, strlen(a->ssid)); p += (u32)strlen(a->ssid);
    static const u8 rates[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 0x24, 0x30, 0x48, 0x6c };
    memcpy(b + p, rates, sizeof rates); p += sizeof rates;
    b[p++] = 3; b[p++] = 1; b[p++] = a->chan;                        /* DS parameter set: the channel */
    b[p++] = 5; b[p++] = 4; b[p++] = 0; b[p++] = 3; b[p++] = 0; b[p++] = 0;   /* TIM: DTIM period 3 */
    if(a->kind == 1){
        static const u8 rsn[] = { 48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
        memcpy(b + p, rsn, sizeof rsn); p += sizeof rsn;
    }
    return p;
}

static void send_mgmt_to_sta(int i, u8 fc0, const u8 *body, u32 n){
    u8 f[64]; memset(f, 0, 24);
    f[0] = fc0; memcpy(f + 4, MY_MAC, 6); bssid_of(i, f + 10); bssid_of(i, f + 16);
    memcpy(f + 24, body, n);
    if(rxfn) rxfn(f, 24 + n, nets[i].rssi, nets[i].chan);
}

static int m_match(u16 v, u16 d){ return v == 0x1234 && d == 0x7777; }
static const char *m_chip_name(u16 v, u16 d){ (void)v; (void)d; return "Made-up Wi-Fi chip"; }
static int m_probe(void){ mstate = WD_READY; console_puts("[mockwifi] a made-up Wi-Fi chip, for trying the screens\n"); return 0; }
static int m_state(void){ return mstate; }
static int m_up(void){ mstate = WD_RUNNING; return 0; }
static void m_down(void){ mstate = WD_READY; assoc = 0; tuned = -1; scan_pend = 0; }
static int m_switch_on(void){ return 1; }
static void m_force(int on){ (void)on; }
static const u8 *m_mac(void){ return MY_MAC; }
static void m_status(void){ console_puts("  (a made-up chip: make WIFI_MOCK=1)\n"); }
#ifdef WIFI_MOCK_FW
/* make WIFI_MOCK=1 WIFI_MOCK_FW=1: the made-up chip needs the Intel firmware file (IWL6000.UCO on the data disk, or fetched with `wifi firmware`),
 * to try the "firmware missing" screens, the disk loader and the download in an emulator */
static iwl_fw_t mfw; static int mfw_ok; static u64 mfw_at; static const char *mfw_bad;
static const char *m_missing(void){
    if(mfw_ok) return 0;
    if(!fat32_ready()) return "Intel's firmware is not built into this OS, and there is no disk to read it from";
    u64 now = timer_ticks();
    if(!mfw_at || now - mfw_at >= 100){
        mfw_at = now ? now : 1;
        const char *why = 0;
        int rc = iwl_fw_from_disk(&mfw, &why);
        mfw_bad = rc == -2 ? why : 0;
        if(rc == 0){ mfw_ok = 1; console_printf("[mockwifi] firmware %s read from the %s\n", mfw.version, fat32_volume_name()); return 0; }
    }
    return mfw_bad ? mfw_bad : "Intel's firmware file is missing (" IWL_FW_FILE ")";
}
static const char *m_get_firmware(void){ const char *e = iwl_fw_download(); mfw_at = 0; return e; }
#else
static int mock_missing;
static const char *m_missing(void){ return mock_missing ? "the firmware file is missing (made-up)" : 0; }
#define m_get_firmware 0
#endif
static int m_radio_ready(void){ return mstate >= WD_RUNNING; }
static int m_channels(wd_chan_t *o, int max){ (void)max; o[0].num = 1; o[0].flags = 9; o[0].g5 = 0; o[1].num = 36; o[1].flags = 9; o[1].g5 = 1; return 2; }
static void m_set_rx(wd_rx_fn f){ rxfn = f; }
static int m_scan_busy(void){ return scan_pend != 0; }
static int m_scan_start(int g5){ scan_pend = g5 + 1; return 0; }
static int m_tune(u8 chan, const u8 *bssid){
    tuned = -1; assoc = 0;
    for(int i = 0; i < NNETS; i++){ u8 b[6]; bssid_of(i, b); if(nets[i].chan == chan && bssid && !memcmp(b, bssid, 6)) tuned = i; }
    return 0;
}
static int m_associate(u16 aid, u16 bi, u64 tsf, u8 dtim){ (void)aid; (void)bi; (void)tsf; (void)dtim; assoc = 1; last_beacon = timer_ticks(); return 0; }
static int m_unassociate(void){ assoc = 0; return 0; }
static int m_tx(const u8 *f, u32 len, int data, int robust){
    (void)len; (void)data; (void)robust;
    if(tuned < 0) return 0;
    int type = (f[0] >> 2) & 3, sub = f[0] >> 4;
    if(type == 0 && sub == 0xB){ u8 b[6] = { 0, 0, 2, 0, 0, 0 }; send_mgmt_to_sta(tuned, 0xB0, b, 6); }          /* authentication: accepted */
    else if(type == 0 && sub == 0){ u8 b[6] = { 0x11, 0, 0, 0, 1, 0xC0 }; send_mgmt_to_sta(tuned, 0x10, b, 6); }  /* association: accepted, AID 1 */
    return 0;
}
static void m_poll(void){
    u64 now = timer_ticks();
    if(scan_pend){
        int g5 = scan_pend - 1; scan_pend = 0;
        for(int i = 0; i < NNETS; i++){
            if((nets[i].chan > 14) != g5) continue;
            u8 b[300]; u32 n = build_beacon(b, i);
            if(rxfn) rxfn(b, n, nets[i].rssi, nets[i].chan);
        }
    }
    if(assoc && tuned >= 0 && now - last_beacon >= 10){            /* the joined router keeps beaconing */
        last_beacon = now;
        u8 b[300]; u32 n = build_beacon(b, tuned);
        if(rxfn) rxfn(b, n, nets[tuned].rssi, nets[tuned].chan);
    }
}
static void m_set_rate(int r){ (void)r; }
static int m_rate(void){ return 54; }
static void m_counts(u32 *g, u32 *b){ *g = 0; *b = 0; }
static void m_pm(const char *why){ console_printf("[mockwifi] post-mortem: %s\n", why); }

const wifi_drv_t mock_wifi_drv = {
    .name = "Made-up Wi-Fi (test only)", .chips = "none: only built with WIFI_MOCK=1", .match = m_match, .chip_name = m_chip_name,
    .probe = m_probe, .state = m_state, .up = m_up, .down = m_down, .switch_on = m_switch_on, .force = m_force, .mac = m_mac,
    .status = m_status, .missing = m_missing, .get_firmware = m_get_firmware, .radio_ready = m_radio_ready, .channels = m_channels, .set_rx = m_set_rx, .poll = m_poll,
    .scan_start = m_scan_start, .scan_busy = m_scan_busy, .tune = m_tune, .associate = m_associate, .unassociate = m_unassociate,
    .tx = m_tx, .set_rate_from_rssi = m_set_rate, .tx_rate_mbps = m_rate, .rx_counts = m_counts, .post_mortem = m_pm,
};
#else
typedef int wifimock_not_built;      /* the file is empty unless WIFI_MOCK is defined */
#endif
