/* wifi.c — Wi-Fi above the chip driver: the list of networks in range, joining one (open, or WPA2-PSK with CCMP), and the
 * network interface (nic_t) that carries Ethernet frames over 802.11.
 *
 * The chip driver (wifidrv.h: iwlwifi.c for Intel) hands this file every received 802.11 frame through a handler that only queues it; wifi_tick()
 * does the rest outside the handler, so nothing here runs inside the driver's receive loop. A join is a small state machine:
 *   AUTH (open-system authentication)  ->  ASSOC (association; the card is then told it is associated)
 *   ->  KEYS (WPA2: the four-way handshake, EAPOL frames carried as data frames)  ->  UP (the link carries traffic).
 * The card does no encryption for us: CCMP is done here (ccmp.c), with the pairwise key for unicast frames and the group
 * key for broadcasts. Every step logs to the console ring ("dmesg wifi"). */
#include "amdroid/wifi.h"
#include "amdroid/wifidrv.h"
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"
#include "amdroid/net.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include "amdroid/fat32.h"
#include "amdroid/rand.h"
#include <string.h>

#define WLOG(fmt, ...) console_printf("[wifi] " fmt "\n", ##__VA_ARGS__)

/* ---------------------------------------------------------------- the chip driver, whichever it is ---- */
/* wifi_drv (wifidrv.c) is the driver that runs the chip. These wrappers keep every call safe when there is none. */
#define WD wifi_drv
static const u8 no_mac[6];
static const u8 *drv_mac(void){ return WD ? WD->mac() : no_mac; }
static int  drv_state(void){ return WD ? WD->state() : WD_NONE; }
static int  drv_up(void){ return WD ? WD->up() : -1; }
static void drv_down(void){ if(WD) WD->down(); }
static int  drv_switch_on(void){ return WD ? WD->switch_on() : 0; }
static int  drv_tx2(const u8 *f, u32 len, int data, int robust){ return WD ? WD->tx(f, len, data, robust) : -1; }
static void drv_set_rx(wd_rx_fn fn){ if(WD) WD->set_rx(fn); }
static int  drv_scan_start(int g5){ return WD ? WD->scan_start(g5) : -1; }
static int  drv_scan_busy(void){ return WD ? WD->scan_busy() : 0; }
static void drv_rx_counts(u32 *g, u32 *b){ if(WD) WD->rx_counts(g, b); else { *g = 0; *b = 0; } }
static void drv_post_mortem(const char *why){ if(WD) WD->post_mortem(why); }
static void drv_poll(void){ if(WD) WD->poll(); }
static int  drv_unassociate(void){ return WD ? WD->unassociate() : -1; }
static int  drv_tx_rate(void){ return WD ? WD->tx_rate_mbps() : 0; }
static int  drv_tune(u8 chan, const u8 *bssid){ return WD ? WD->tune(chan, bssid) : -1; }
static void drv_set_rate(int rssi){ if(WD) WD->set_rate_from_rssi(rssi); }
static int  drv_radio_ready(void){ return WD ? WD->radio_ready() : 0; }
static int  drv_channels(wd_chan_t *o, int max){ return WD ? WD->channels(o, max) : 0; }
static int  drv_associate(u16 aid, u16 bi, u64 tsf, u8 dtim){ return WD ? WD->associate(aid, bi, tsf, dtim) : -1; }

static u16 le16(const u8 *p){ return (u16)(p[0] | (p[1] << 8)); }
static u64 le64(const u8 *p){ return (u64)p[0] | ((u64)p[1] << 8) | ((u64)p[2] << 16) | ((u64)p[3] << 24) | ((u64)p[4] << 32) | ((u64)p[5] << 40) | ((u64)p[6] << 48) | ((u64)p[7] << 56); }
static int same6(const u8 *a, const u8 *b){ return memcmp(a, b, 6) == 0; }

/* ---------------------------------------------------------------- the received-frame queue ---- */
#define RXQ 48
#define RXQ_FRAME 2400
static struct { u16 len; i8 rssi; u8 chan; u8 d[RXQ_FRAME]; } rxq[RXQ];
static volatile u32 rq_w, rq_r;

static void on_rx(const u8 *f, u32 len, int rssi, u8 chan){      /* called by the driver: queue only */
    if(len > RXQ_FRAME || rq_w - rq_r >= RXQ) return;
    /* beacons and probe answers from the neighbours must not push out the frames that matter (the router's answers, the key handshake):
     * once the queue is three quarters full, only the other frames get in */
    if(len >= 1 && rq_w - rq_r >= (RXQ * 3) / 4 && ((f[0] & 0xFC) == 0x80 || (f[0] & 0xFC) == 0x50)) return;
    u32 i = rq_w % RXQ;
    memcpy(rxq[i].d, f, len);
    rxq[i].len = (u16)len; rxq[i].rssi = (i8)(rssi < -127 ? -127 : rssi > 0 ? 0 : rssi); rxq[i].chan = chan;
    rq_w++;
}

/* Ethernet frames for the network stack (what wnic_recv hands out) */
#define EQ 24
static struct { u16 len; u8 d[1600]; } eq[EQ];
static u32 eq_w, eq_r;

/* ---------------------------------------------------------------- state ---- */
static int radio;                       /* the radio runs and the driver delivers frames */
static wifi_net_t nets[WIFI_MAX_NETS];
static int nnets;
static int scan_stage;                  /* 0 idle, 1 scanning 2.4 GHz, 2 scanning 5 GHz */
static int auto_on = 1;
static int auto_pending;                /* after the autostart scan: join a saved network that is in range */
static char text[112];

enum { J_IDLE, J_AUTH, J_ASSOC, J_KEYS, J_UP };
static struct {
    int st;
    wifi_net_t ap;
    char ssid[33];
    u8 pmk[32]; int secure; int have_pass;      /* have_pass: the user typed it (so it is worth saving) */
    u64 t0; int tries;
    u16 aid;
    wpa_sm_t sm; int sm_on;
    u8 tk[16], gtk[16]; int ptk_on, gtk_on; u32 gtk_gen;
    u64 pn;                                     /* packet number of the next encrypted frame */
    u64 last_beacon, last_tx;
    u64 last_seen, last_probe, up_since;        /* constant-connection watch: ANY frame from the AP (beacon, probe answer, data) is the link speaking; beacons alone are not, because a firmware that is associated may stop handing beacons to the host while the link is perfectly healthy */
    int probe_out, drops, rejoins; u32 rejoin_backoff;
    int rssi;
    int rejoin; u64 rejoin_at; char rejoin_ssid[33];
    int eapol_rx, eapol_tx, data_rx, keys_try;  /* the key exchange as it happened: messages from the router, answers sent, data frames seen */
    u32 n_ap_beacon, n_oth_beacon, n_mgmt, n_ctrl, n_data, n_logged, rx0_good, rx0_bad;   /* everything the card handed up since the association (to see whether it still listens) */
} J;

static void say_q(const char *a, const char *b, const char *c){          /* the line the screens show, not written to the log */
    u32 n = 0;
    const char *p[3] = { a, b, c };
    for(int i = 0; i < 3; i++) for(const char *s = p[i]; s && *s && n < sizeof text - 1; s++) text[n++] = *s;
    text[n] = 0;
}
static void say(const char *a, const char *b, const char *c){ say_q(a, b, c); WLOG("%s", text); }
static void num(char *o, u32 v){ char t[12]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while(v); for(int i = 0; i < n; i++) o[i] = t[n - 1 - i]; o[n] = 0; }

/* ---------------------------------------------------------------- networks in range ---- */
static const u8 OUI_RSN[3] = { 0x00, 0x0f, 0xac };

static int parse_bss(const u8 *f, u32 len, wifi_net_t *n, u8 rxchan){
    if(len < 24 + 12) return -1;
    memset(n, 0, sizeof *n);
    memcpy(n->bssid, f + 16, 6);
    const u8 *body = f + 24;
    u32 blen = len - 24;
    n->tsf = le64(body);
    n->beacon_int = le16(body + 8);
    u16 cap = le16(body + 10);
    int have_rsn = 0, group_ccmp = 0, pw_ccmp = 0, akm_psk = 0, mfpr = 0, wpa1 = 0;
    u8 dschan = 0;
    for(u32 p = 12; p + 2 <= blen; ){
        u8 id = body[p], l = body[p + 1];
        if(p + 2 + l > blen) break;
        const u8 *d = body + p + 2;
        if(id == IE_SSID){ u32 k = l > 32 ? 32 : l; memcpy(n->ssid, d, k); n->ssid[k] = 0; }
        else if(id == IE_DSSS && l >= 1) dschan = d[0];
        else if(id == 5 && l >= 2) n->dtim = d[1];                       /* TIM: DTIM period */
        else if(id == IE_RSN && l >= 8){
            have_rsn = 1;
            u32 q = 2;                                                    /* version */
            if(q + 4 <= l){ group_ccmp = memcmp(d + q, OUI_RSN, 3) == 0 && d[q + 3] == 4; q += 4; }
            if(q + 2 <= l){
                u32 pc = le16(d + q); q += 2;
                for(u32 i = 0; i < pc && q + 4 <= l; i++, q += 4) if(memcmp(d + q, OUI_RSN, 3) == 0 && d[q + 3] == 4) pw_ccmp = 1;
            }
            if(q + 2 <= l){
                u32 ac = le16(d + q); q += 2;
                for(u32 i = 0; i < ac && q + 4 <= l; i++, q += 4) if(memcmp(d + q, OUI_RSN, 3) == 0 && d[q + 3] == 2) akm_psk = 1;
            }
            if(q + 2 <= l) mfpr = (le16(d + q) & 0x40) != 0;             /* management frame protection required: not supported */
        }
        else if(id == 221 && l >= 4 && d[0] == 0x00 && d[1] == 0x50 && d[2] == 0xf2 && d[3] == 1) wpa1 = 1;
        p += 2u + l;
    }
    n->chan = dschan ? dschan : rxchan;
    n->g5 = n->chan > 14;
    if(have_rsn) n->sec = (group_ccmp && pw_ccmp && akm_psk && !mfpr) ? WIFI_SEC_WPA2 : WIFI_SEC_OTHER;
    else if(wpa1 || (cap & 0x10)) n->sec = WIFI_SEC_OTHER;
    else n->sec = WIFI_SEC_OPEN;
    return 0;
}

static void note_net(const u8 *f, u32 len, int rssi, u8 chan){
    wifi_net_t n;
    if(parse_bss(f, len, &n, chan) != 0 || !n.ssid[0]) return;
    n.rssi = rssi; n.seen = (u32)timer_ticks();
    int at = -1, worst = 0;
    for(int i = 0; i < nnets; i++){
        if(same6(nets[i].bssid, n.bssid)){ at = i; break; }
        if(nets[i].seen < nets[worst].seen) worst = i;
    }
    if(at >= 0){
        if(n.seen - nets[at].seen < 300) n.rssi = (nets[at].rssi * 2 + rssi) / 3;
        nets[at] = n;
    } else if(nnets < WIFI_MAX_NETS) nets[nnets++] = n;
    else nets[worst] = n;
}

/* ---------------------------------------------------------------- saved networks ---- */
#define SAVED_MAX 8
#define SAVED_FILE "WIFI.CFG"
static struct { char ssid[33]; u8 pmk[32]; int open; } saved[SAVED_MAX];
static int nsaved, saved_loaded;

static int hexv(char c){ return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static void saved_load(void){
    if(saved_loaded || !fat32_ready()) return;
    saved_loaded = 1;
    static char buf[1500];
    u32 n = 0;
    if(fat32_read_path(SAVED_FILE, buf, sizeof buf - 1, &n) != 0) return;
    if(n > sizeof buf - 1) n = sizeof buf - 1;
    buf[n] = 0;
    for(char *p = buf; *p && nsaved < SAVED_MAX; ){
        char *e = p; while(*e && *e != '\n') e++;
        char *tab = p; while(tab < e && *tab != '\t') tab++;
        if(tab < e && tab - p > 0 && tab - p <= 32){
            memcpy(saved[nsaved].ssid, p, (u32)(tab - p)); saved[nsaved].ssid[tab - p] = 0;
            char *h = tab + 1;
            if(*h == '-') { saved[nsaved].open = 1; nsaved++; }
            else {
                int ok = 1;
                for(int i = 0; i < 32 && ok; i++){ int a = hexv(h[2 * i]), b = hexv(h[2 * i + 1]); if(a < 0 || b < 0) ok = 0; else saved[nsaved].pmk[i] = (u8)(a * 16 + b); }
                if(ok){ saved[nsaved].open = 0; nsaved++; }
            }
        }
        p = *e ? e + 1 : e;
    }
}

static int saved_store(void){
    static char buf[1500];
    u32 n = 0;
    const char *hx = "0123456789abcdef";
    for(int i = 0; i < nsaved; i++){
        u32 l = (u32)strlen(saved[i].ssid);
        if(n + l + 70 > sizeof buf) break;
        memcpy(buf + n, saved[i].ssid, l); n += l;
        buf[n++] = '\t';
        if(saved[i].open) buf[n++] = '-';
        else for(int k = 0; k < 32; k++){ buf[n++] = hx[saved[i].pmk[k] >> 4]; buf[n++] = hx[saved[i].pmk[k] & 15]; }
        buf[n++] = '\n';
    }
    if(!fat32_ready()) return -1;
    return fat32_write_file(SAVED_FILE, buf, n) == 0 ? 0 : -1;
}

static int saved_find(const char *ssid){ saved_load(); for(int i = 0; i < nsaved; i++) if(strcmp(saved[i].ssid, ssid) == 0) return i; return -1; }

/* remembers a network (in memory, and in WIFI.CFG when there is a disk). 0 = kept on the disk, -1 = only until the power goes off */
static int saved_put(const char *ssid, const u8 *pmk){
    saved_load();
    if(strchr(ssid, '\t') || strchr(ssid, '\n')) return -1;
    int i = saved_find(ssid);
    if(i < 0){ if(nsaved == SAVED_MAX){ memmove(&saved[0], &saved[1], sizeof saved[0] * (SAVED_MAX - 1)); nsaved--; } i = nsaved++; }
    strcpy(saved[i].ssid, ssid);
    saved[i].open = pmk == 0;
    if(pmk) memcpy(saved[i].pmk, pmk, 32);
    return saved_store();
}

/* "Wi-Fi off" is remembered across boots with an empty marker file */
#define OFF_FILE "WIFI.OFF"
static int off_known, off_flag;
static void off_load(void){
    if(off_known || !fat32_ready()) return;
    off_known = 1;
    char c; u32 n = 0;
    off_flag = fat32_read_path(OFF_FILE, &c, 1, &n) == 0;
}
static void off_set(int off){
    off_load();
    if(off == off_flag || !fat32_ready()) return;
    off_flag = off;
    if(off) fat32_write_file(OFF_FILE, "1", 1); else fat32_delete_path(OFF_FILE);
}
/* where saved networks go: the disk the files live on ("SD card", "USB disk"), or "" when there is none */
const char *wifi_store_name(void){ return fat32_ready() ? fat32_volume_name() : ""; }
static int remembered;                                             /* 1: the network joined last is kept on the disk, -1: it is not, 0: nothing joined yet */
int wifi_remembered(void){ return remembered; }

/* The start-up Wi-Fi step is for a machine that has a Wi-Fi chip with a driver, no network saved yet, no cable network, and
 * where nobody said "not now" (that is the same marker as "Wi-Fi off": WIFI.OFF). */
int wifi_setup_wanted(void){
    off_load();
    if(off_flag || drv_state() < WD_READY) return 0;
    if(wifi_saved_count() > 0 || net_up()) return 0;
    return 1;
}
/* the radio comes on while the machine starts when a network is saved (it joins by itself a few seconds after the desktop appears),
 * or when the start-up step is going to offer Wi-Fi (and there is a firmware to start it with) */
int wifi_boot_wanted(void){
    off_load();
    if(off_flag || drv_state() != WD_READY) return 0;
    if(WD->missing && WD->missing()) return 0;
    return wifi_saved_count() > 0 || wifi_setup_wanted();
}

int wifi_saved_count(void){ saved_load(); return nsaved; }
const char *wifi_saved_name(int i){ saved_load(); return i >= 0 && i < nsaved ? saved[i].ssid : ""; }
void wifi_forget(const char *ssid){
    int i = saved_find(ssid);
    if(i < 0) return;
    memmove(&saved[i], &saved[i + 1], sizeof saved[0] * (u32)(nsaved - i - 1));
    nsaved--;
    saved_store();
}

/* ---------------------------------------------------------------- sending ---- */
static u8 hdrbuf[24];
static u8 txbuf[2400];

static int send_mgmt(const u8 *frame, u32 len){ J.last_tx = timer_ticks(); return drv_tx2(frame, len, 0, 0); }

/* an 802.11 data frame to the AP (ToDS): dst is the final destination, ethertype + payload follow an LLC/SNAP header */
static int tx_data(const u8 *dst, u16 ethertype, const u8 *pl, u32 plen, int encrypt){
    static u8 body[1700];
    if(plen + 8 > 1600) return -1;
    memset(hdrbuf, 0, sizeof hdrbuf);
    hdrbuf[0] = 0x08;                                              /* data */
    hdrbuf[1] = (u8)(0x01 | (encrypt ? 0x40 : 0));                 /* to the distribution system; protected */
    memcpy(hdrbuf + 4, J.ap.bssid, 6);
    memcpy(hdrbuf + 10, drv_mac(), 6);
    memcpy(hdrbuf + 16, dst, 6);
    static const u8 llc[6] = { 0xAA, 0xAA, 0x03, 0, 0, 0 };
    memcpy(body, llc, 6); body[6] = (u8)(ethertype >> 8); body[7] = (u8)ethertype;
    memcpy(body + 8, pl, plen);
    memcpy(txbuf, hdrbuf, 24);
    u32 total;
    if(encrypt){
        u8 pn[6]; u64 v = ++J.pn;
        for(int i = 0; i < 6; i++) pn[5 - i] = (u8)(v >> (8 * i));
        u32 n = ccmp_encrypt(J.tk, hdrbuf, 24, body, plen + 8, pn, 0, txbuf + 24, sizeof txbuf - 24);
        if(!n) return -1;
        total = 24 + n;
    } else { memcpy(txbuf + 24, body, plen + 8); total = 24 + plen + 8; }
    J.last_tx = timer_ticks();
    return drv_tx2(txbuf, total, 1, ethertype == 0x888E);          /* the key handshake goes out at the lowest rate: the most likely to be heard */
}

static void send_auth(void){
    u8 f[40];
    u32 n = ieee80211_build_auth(f, sizeof f, J.ap.bssid, drv_mac());
    if(n) send_mgmt(f, n);
}
/* a unicast probe request to our AP: the router answers it even while associated, so a
 * silent stretch can be told from a dead link without tearing the link down */
static void send_probe(void){
    u8 f[64]; memset(f, 0, sizeof f);
    f[0] = 0x40;                                                  /* probe request */
    memcpy(f + 4, J.ap.bssid, 6); memcpy(f + 10, drv_mac(), 6); memcpy(f + 16, J.ap.bssid, 6);
    u32 n = 24, sl = (u32)strlen(J.ap.ssid);
    if(sl > 32) sl = 32;
    f[n++] = 0; f[n++] = (u8)sl; memcpy(f + n, J.ap.ssid, sl); n += sl;
    f[n++] = 1; f[n++] = 4; f[n++] = 0x82; f[n++] = 0x84; f[n++] = 0x8B; f[n++] = 0x96;   /* supported rates */
    send_mgmt(f, n);
}

static void send_assoc(void){
    u8 f[200];
    u32 rl = 0; const u8 *rsn = J.secure ? wpa_sta_rsn_ie(&rl) : 0;
    u32 n = ieee80211_build_assoc_req2(f, sizeof f, J.ap.bssid, drv_mac(), J.ap.ssid, rsn, rl, J.ap.g5, J.secure);
    if(n) send_mgmt(f, n);
}

/* ---------------------------------------------------------------- the join ---- */
#define NET_AGE 30000                    /* ticks (100 per second): how long a scan result stays valid: 5 minutes, so a slow typist still finds it */

static wifi_net_t *find_ap(const char *ssid){
    wifi_net_t *best = 0;
    u32 now = (u32)timer_ticks();
    for(int i = 0; i < nnets; i++)
        if(strcmp(nets[i].ssid, ssid) == 0 && now - nets[i].seen < NET_AGE && (!best || nets[i].rssi > best->rssi)) best = &nets[i];
    return best;
}

static void drop_link(int keep_radio_assoc){
    (void)keep_radio_assoc;
    J.st = J_IDLE; J.sm_on = 0; J.ptk_on = J.gtk_on = 0; J.pn = 0; J.rssi = 0;
    eq_r = eq_w = 0;
    if(net_nic() == wifi_nic()) net_attach(0);                     /* the cable (if any) is the interface again */
    drv_unassociate();
}

static void fail(const char *why){
    char t[112]; u32 n = 0;
    for(const char *s = why; *s && n < sizeof t - 1; s++) t[n++] = *s;
    t[n] = 0;
    drop_link(0);
    say(t, "", "");
}

static int wired_has_link(void){
    nic_t *w = nic_get();
    return w && w != wifi_nic() && w->link && w->link();
}

/* The link went away: say why in the log, remember the network and come back with growing
 * patience — 3 s, 6 s, 12 s ... up to a minute — forever while the radio is on. A router that
 * reboots or a momentary fade must never leave the machine offline until somebody notices. */
static void schedule_rejoin(const char *why){
    char len[16]; num(len, (u32)(J.last_seen ? (timer_ticks() - J.last_seen) / 100 : 0));
    WLOG("link lost (%s): last frame from the router %s s ago, drop #%d; rejoining %s in %u ms (try #%d)",
         why, len, J.drops + 1, J.ssid, (unsigned)(J.rejoin_backoff ? J.rejoin_backoff : 300u) * 10u, J.rejoins + 1);
    J.drops++;
    if(!J.rejoin_backoff) J.rejoin_backoff = 300;                 /* 300 ticks = 3 s */
    J.rejoin = 1; J.rejoin_at = timer_ticks() + J.rejoin_backoff; strcpy(J.rejoin_ssid, J.ssid);
    J.rejoin_backoff *= 2; if(J.rejoin_backoff > 6000) J.rejoin_backoff = 6000;
}

static void link_up(void){
    J.st = J_UP;
    J.last_beacon = timer_ticks(); J.last_tx = J.last_beacon;
    J.last_seen = J.last_beacon; J.last_probe = 0; J.probe_out = 0; J.rejoin_backoff = 0; J.up_since = J.last_beacon;
    int fresh = 0;                                                  /* a network that was typed in or is new: say whether it is kept */
    if(J.have_pass){ fresh = 1; remembered = (J.secure ? saved_put(J.ssid, J.pmk) : saved_put(J.ssid, 0)) == 0 ? 1 : -1; }
    else if(!J.secure && saved_find(J.ssid) < 0){ fresh = 1; remembered = saved_put(J.ssid, 0) == 0 ? 1 : -1; }
    else remembered = fat32_ready() ? 1 : -1;
    if(fresh && remembered > 0){
        char tail[48] = ". It is remembered on the ";
        strcpy(tail + strlen(tail), wifi_store_name());
        strcat(tail, ".");
        say("Connected to ", J.ssid, tail);
    }
    else if(fresh) say("Connected to ", J.ssid, ". No disk to keep it on: enter it again after a restart.");
    else say("Connected to ", J.ssid, "");
    if(!wired_has_link()) net_attach(wifi_nic());
}

/* the start of a join (J.ap and J.ssid are set): tune the card to the router's channel and ask it to authenticate us */
static int join_start(void){
    J.aid = 0; J.sm_on = 0; J.ptk_on = J.gtk_on = 0; J.pn = 0; J.gtk_gen = 0;
    J.eapol_rx = J.eapol_tx = J.data_rx = 0;
    if(drv_tune(J.ap.chan, J.ap.bssid) != 0) return -1;
    drv_set_rate(J.ap.rssi);
    J.st = J_AUTH; J.t0 = timer_ticks(); J.tries = 0; J.rssi = J.ap.rssi;
    J.last_beacon = J.t0;
    send_auth();
    return 0;
}

int wifi_connect(const char *ssid, const char *pass){
    if(!radio) return -1;
    if(J.st >= J_AUTH && J.st <= J_KEYS) return -1;                /* already joining */
    if(J.st == J_UP) wifi_disconnect();
    wifi_net_t *ap = find_ap(ssid);
    if(!ap){ say(ssid, " is not in range. Scan again.", ""); return -1; }
    if(ap->sec == WIFI_SEC_OTHER){ say(ssid, " uses a security type this OS cannot join (WEP, WPA1, WPA3 or enterprise).", ""); return -1; }
    J.secure = ap->sec == WIFI_SEC_WPA2;
    J.have_pass = 0;
    if(J.secure){
        int si = saved_find(ssid);
        if(pass && *pass){
            u32 pl = (u32)strlen(pass);
            if(pl < 8 || pl > 63){ say("A WPA2 password has 8 to 63 characters.", "", ""); return -3; }
            wpa_pmk(pass, (const u8 *)ssid, (u32)strlen(ssid), J.pmk);
            J.have_pass = 1;
        } else if(si >= 0 && !saved[si].open) memcpy(J.pmk, saved[si].pmk, 32);
        else return -2;
    } else if(pass && *pass) J.have_pass = 0;
    if(drv_scan_busy()){ say("Wait for the scan to finish.", "", ""); return -1; }
    scan_stage = 0;
    J.ap = *ap;
    strcpy(J.ssid, ssid);
    J.keys_try = 0;
    J.rejoin = 0; J.rejoin_ssid[0] = 0; J.rejoin_backoff = 0;       /* a deliberate join replaces any pending rejoin */
    if(join_start() != 0){ say("The Wi-Fi card refused to tune to the channel.", "", ""); return -1; }
    say("Joining ", ssid, "...");
    WLOG("%s: channel %u, %s, signal %d dBm", ssid, ap->chan, J.secure ? "WPA2" : "open", ap->rssi);
    return 0;
}

void wifi_disconnect(void){
    J.rejoin = 0;
    if(J.st == J_IDLE) return;
    if(J.st >= J_ASSOC){
        u8 f[26]; memset(f, 0, sizeof f);                          /* tell the AP: deauthentication, reason 3 (leaving) */
        f[0] = 0xC0; memcpy(f + 4, J.ap.bssid, 6); memcpy(f + 10, drv_mac(), 6); memcpy(f + 16, J.ap.bssid, 6); f[24] = 3;
        send_mgmt(f, 26);
        for(int i = 0; i < 20; i++){ drv_poll(); timer_sleep(2); }  /* give the card a moment to send it */
    }
    drop_link(0);
    say("Wi-Fi is on. Not connected.", "", "");
}

/* the AP sent a frame that belongs to the join */
static void rx_mgmt_join(const u8 *f, u32 len){
    int sub = f[0] >> 4;
    const u8 *b = f + 24;
    if(sub == 0x0B && J.st == J_AUTH && len >= 30){                 /* authentication answer */
        u16 seq = le16(b + 2), st = le16(b + 4);
        if(seq != 2) return;
        if(st != 0){ char n[12]; num(n, st); say("The router refused the connection (authentication code ", n, ")."); drop_link(0); return; }
        J.st = J_ASSOC; J.t0 = timer_ticks(); J.tries = 0;
        send_assoc();
    } else if((sub == 0x01 || sub == 0x03) && J.st == J_ASSOC && len >= 30){   /* association answer */
        u16 st = le16(b + 2);
        if(st != 0){
            char n[12]; num(n, st);
            if(st == 17) say("The router is full: it cannot take another device.", "", "");
            else say("The router refused the connection (association code ", n, ").");
            drop_link(0);
            return;
        }
        J.aid = le16(b + 4) & 0x3FFF;
        if(drv_associate(J.aid, J.ap.beacon_int, J.ap.tsf, J.ap.dtim) != 0){ fail("The Wi-Fi card refused the association."); return; }
        WLOG("associated, AID %u", J.aid);
        J.n_ap_beacon = J.n_oth_beacon = J.n_mgmt = J.n_ctrl = J.n_data = J.n_logged = 0;
        drv_rx_counts(&J.rx0_good, &J.rx0_bad);
        if(J.secure){
            u8 sn[32]; rand_fill(sn, 32);
            wpa_sm_init(&J.sm, J.pmk, J.ap.bssid, drv_mac(), sn);
            J.sm_on = 1; J.st = J_KEYS; J.t0 = timer_ticks();
            say("Joining ", J.ssid, ": checking the password...");
        } else link_up();
    } else if(sub == 0x0C || sub == 0x0A){                          /* deauthenticated / disassociated */
        u16 reason = len >= 26 ? le16(b) : 0;
        char n[12]; num(n, reason);
        WLOG("the router ended the connection (reason %u)", reason);
        if(J.st == J_KEYS || J.st == J_ASSOC || J.st == J_AUTH){
            say("The router refused the connection. Is the password right? (reason ", n, ")");
            drop_link(0);
        } else {
            int was_up = J.st == J_UP;
            drop_link(0);
            say("The router disconnected the Wi-Fi (reason ", n, ").");
            if(was_up) schedule_rejoin("router deauthenticated us");
        }
    }
}

/* EAPOL (the key handshake) received as the payload of a data frame */
static void rx_eapol(const u8 *e, u32 len){
    if(!J.secure || !J.sm_on) return;
    u8 out[300];
    J.eapol_rx++;
    WLOG("key message %d from the router: key info 0x%x, %u bytes", J.eapol_rx, len >= 7 ? (u32)((e[5] << 8) | e[6]) : 0u, len);
    int n = wpa_sm_rx_eapol(&J.sm, e, len, out, sizeof out);
    if(n < 0){ WLOG("a key-handshake frame was rejected (wrong password, or a damaged frame)"); return; }
    if(n > 0){                                                       /* the first answers go out unencrypted: the key is installed after message 4 */
        int rc = tx_data(J.ap.bssid, 0x888E, out, (u32)n, J.ptk_on);
        J.eapol_tx++;
        WLOG("answered with a %d-byte key message: %s", n, rc == 0 ? "handed to the card" : "the card would not take it");
    }
    if(J.sm.state == WPA_DONE && !J.ptk_on){ memcpy(J.tk, J.sm.ptk + 32, 16); J.ptk_on = 1; J.pn = 0; WLOG("pairwise key installed"); }
    if(J.sm.gtk_gen != J.gtk_gen){ J.gtk_gen = J.sm.gtk_gen; memcpy(J.gtk, J.sm.gtk, 16); J.gtk_on = 1; WLOG("group key installed (id %d)", J.sm.gtk_keyid); }
    if(J.st == J_KEYS && J.ptk_on && J.gtk_on) link_up();
}

static void rx_data(const u8 *f, u32 len){
    u8 fc0 = f[0], fc1 = f[1];
    if(J.st == J_KEYS && J.data_rx < 12){                            /* anything at all that arrives while the keys are being agreed */
        J.data_rx++;
        WLOG("data frame while joining: frame control %02x%02x, %u bytes, sent by %02x:%02x:%02x:%02x:%02x:%02x", fc0, fc1, len, f[10], f[11], f[12], f[13], f[14], f[15]);
    }
    if(!(fc1 & 2) || (fc1 & 1)) return;                              /* only frames from the AP to us (FromDS, not ToDS) */
    int sub = fc0 >> 4;
    if(sub & 4) return;                                              /* null frames carry nothing */
    int qos = sub & 8;
    u32 hl = 24 + (qos ? 2 : 0) + ((qos && (fc1 & 0x80)) ? 4 : 0);
    if(len < hl + 8) return;
    const u8 *da = f + 4, *ta = f + 10, *sa = f + 16;
    if(!same6(ta, J.ap.bssid)) return;
    if(same6(sa, drv_mac())) return;                             /* our own broadcast, sent back by the AP */
    static u8 plain[2400];
    const u8 *pl; u32 plen;
    if(fc1 & 0x40){                                                  /* protected */
        if(len < hl + 16) return;
        int keyid = (f[hl + 3] >> 6) & 3;
        const u8 *key = 0;
        if(keyid == 0 && J.ptk_on) key = J.tk;
        else if(keyid != 0 && J.gtk_on) key = J.gtk;
        if(!key) return;
        int n = ccmp_decrypt(key, f, hl, f + hl, len - hl, plain, sizeof plain);
        if(n < 8){ WLOG("a frame failed its integrity check (key id %d)", keyid); return; }
        pl = plain; plen = (u32)n;
    } else {
        if(J.secure && J.ptk_on) return;                             /* a secured link takes only protected frames (except the handshake before the keys) */
        pl = f + hl; plen = len - hl;
    }
    if(plen < 8 || pl[0] != 0xAA || pl[1] != 0xAA || pl[2] != 0x03) return;
    u16 type = (u16)((pl[6] << 8) | pl[7]);
    if(type == 0x888E){ rx_eapol(pl + 8, plen - 8); return; }
    if(J.st != J_UP || plen - 8 + 14 > sizeof eq[0].d) return;
    u32 i = eq_w % EQ;
    if(eq_w - eq_r >= EQ) return;
    memcpy(eq[i].d, da, 6); memcpy(eq[i].d + 6, sa, 6);
    eq[i].d[12] = (u8)(type >> 8); eq[i].d[13] = (u8)type;
    memcpy(eq[i].d + 14, pl + 8, plen - 8);
    eq[i].len = (u16)(plen - 8 + 14);
    eq_w++;
}

/* while the keys are being agreed: count every frame the card hands up, so a silent router can be told from a deaf card */
static void tally(const u8 *f, u32 len, int type, int sub){
    if(type == 0 && (sub == 8 || sub == 5)){
        if(len >= 24 && same6(f + 16, J.ap.bssid)) J.n_ap_beacon++; else J.n_oth_beacon++;
        return;
    }
    if(type == 0) J.n_mgmt++; else if(type == 1) J.n_ctrl++; else if(type == 2){ J.n_data++; return; }
    if(J.n_logged < 8 && len >= 16){
        J.n_logged++;
        WLOG("frame while waiting for the keys: type %d subtype %d, %u bytes, to %02x:%02x:%02x:%02x:%02x:%02x%s, from %02x:%02x:%02x:%02x:%02x:%02x", type, sub, len,
             f[4], f[5], f[6], f[7], f[8], f[9], same6(f + 4, drv_mac()) ? " (us)" : "", f[10], f[11], f[12], f[13], f[14], f[15]);
    }
}

static void handle_frame(const u8 *f, u32 len, int rssi, u8 chan){
    if(len < 10) return;
    int type = (f[0] >> 2) & 3, sub = f[0] >> 4;
    /* the transmitter address is at offset 10 in every 802.11 header flavour we take:
     * any AP frame at all — beacon, probe answer, acknowledged data — proves the link lives */
    if(J.st >= J_ASSOC && len >= 16 && same6(f + 10, J.ap.bssid)) J.last_seen = timer_ticks();
    if(J.st == J_KEYS) tally(f, len, type, sub);
    if(type == 0){
        if(len < 24) return;
        if(sub == 8 || sub == 5){
            note_net(f, len, rssi, chan);
            if(J.st != J_IDLE && same6(f + 16, J.ap.bssid)){
                J.last_beacon = timer_ticks();
                J.rssi = J.rssi ? (J.rssi * 3 + rssi) / 4 : rssi;
                if(len >= 24 + 12 && sub == 8) J.ap.tsf = le64(f + 24);
            }
            return;
        }
        if(J.st != J_IDLE && same6(f + 16, J.ap.bssid) && same6(f + 4, drv_mac())) rx_mgmt_join(f, len);
    } else if(type == 2 && len >= 24 && J.st >= J_KEYS) rx_data(f, len);
}

/* ---------------------------------------------------------------- the network interface ---- */
static int wnic_send(const u8 *f, u32 n){
    if(J.st != J_UP || n < 14) return -1;
    return tx_data(f, (u16)((f[12] << 8) | f[13]), f + 14, n - 14, J.ptk_on);
}
static int wnic_recv(u8 *f, u32 max, u32 *n){
    wifi_tick();
    if(eq_r == eq_w) return 0;
    u32 i = eq_r % EQ;
    u32 l = eq[i].len; if(l > max) l = max;
    memcpy(f, eq[i].d, l); *n = l;
    eq_r++;
    return 1;
}
static int wnic_link(void){ return J.st == J_UP; }
static nic_t wnic = { "wifi", { 0 }, wnic_send, wnic_recv, wnic_link };

nic_t *wifi_nic(void){ memcpy(wnic.mac, drv_mac(), 6); return &wnic; }

/* ---------------------------------------------------------------- the radio, scanning ---- */
int wifi_present(void){ return drv_state() >= WD_READY; }

/* what the chip lacks before it can start (its firmware file), as the end of a sentence; 0 when it lacks nothing */
const char *wifi_missing(void){ return WD && drv_state() >= WD_READY && WD->missing ? WD->missing() : 0; }

/* fetch that file over the network onto the data disk (blocks while it downloads): NULL when the chip has what it needs now, else why not */
const char *wifi_get_firmware(void){
    if(!WD || drv_state() < WD_READY) return "there is no Wi-Fi chip with a driver in this computer";
    if(!WD->get_firmware) return "this Wi-Fi chip needs no extra file";
    if(!wifi_missing()) return "the firmware is already there";
    const char *e = WD->get_firmware();
    if(e) return e;
    return wifi_missing();                              /* saved: it must load now (or say what is wrong with it) */
}

static int want_radio;                                             /* start the radio as soon as the wireless switch is on */
static int a_stage, a_tries; static u64 a_at;                    /* wifi_autostart(): where it is (3 = done); wifi_start() re-arms it */
static char a_note[96]; static int a_note_set;                    /* why the start-up join gave up, for one notification */
static void a_gave_up(const char *a, const char *b){
    u32 n = 0;
    for(const char *p = a; p && *p && n < sizeof a_note - 1; p++) a_note[n++] = *p;
    for(const char *p = b; p && *p && n < sizeof a_note - 1; p++) a_note[n++] = *p;
    a_note[n] = 0; a_note_set = 1;
}
const char *wifi_autostart_note(void){ if(!a_note_set) return 0; a_note_set = 0; return a_note; }

int wifi_start(void){
    if(drv_state() < WD_READY){ say("No Wi-Fi card this OS knows.", "", ""); return -1; }
    if(radio) return 0;
    if(WD->missing && WD->missing()){ say("Wi-Fi cannot start: ", WD->missing(), "."); return -1; }
    say("Starting the Wi-Fi card (loading its firmware)...", "", "");
    if(drv_state() < WD_RUNNING){
        int rc = drv_up();
        if(rc == -2){
            want_radio = 1;                                           /* it starts by itself when the switch is flipped */
            say("The Wi-Fi switch is off. Slide the wireless switch on the right side of the laptop to ON and it starts by itself.", "", "");
            return -1;
        }
        if(rc != 0){ say("The Wi-Fi card did not start. In the shell: dmesg iwl", "", ""); return -1; }
    }
    if(!drv_radio_ready()){ say("The Wi-Fi card is running but could not be set up. In the shell: dmesg iwl", "", ""); return -1; }
    rq_w = rq_r = 0; eq_w = eq_r = 0;
    drv_set_rx(on_rx);
    radio = 1;
    want_radio = 0;
    auto_on = 1;
    off_set(0);
    a_stage = 0; a_tries = 0;                                      /* a saved network in range is joined a few seconds from now */
    say("Wi-Fi is on.", "", "");
    return 0;
}

void wifi_stop(void){
    want_radio = 0;
    if(J.st != J_IDLE) wifi_disconnect();
    drv_set_rx(0);
    radio = 0; scan_stage = 0; nnets = 0; auto_pending = 0;
    drv_down();
    off_set(1);
    say("Wi-Fi is off.", "", "");
}

void wifi_auto(int on){ auto_on = on; }

void wifi_scan(void){
    if(!radio || scan_stage || (J.st >= J_AUTH && J.st <= J_KEYS)) return;
    if(drv_scan_start(0) == 0){ scan_stage = 1; if(J.st == J_IDLE) say_q("Looking for networks...", "", ""); }
}
int wifi_scanning(void){ return scan_stage != 0; }

int wifi_nets(wifi_net_t *out, int max){
    u32 now = (u32)timer_ticks();
    int n = 0;
    for(int i = 0; i < nnets; i++){
        if(now - nets[i].seen >= NET_AGE) continue;
        int dup = -1;
        for(int k = 0; k < n; k++) if(strcmp(out[k].ssid, nets[i].ssid) == 0){ dup = k; break; }
        if(dup >= 0){ if(nets[i].rssi > out[dup].rssi) out[dup] = nets[i]; continue; }
        if(n < max) out[n++] = nets[i];
    }
    for(int i = 0; i < n; i++) out[i].saved = saved_find(out[i].ssid) >= 0;
    for(int i = 0; i < n; i++)                                       /* strongest first */
        for(int k = i + 1; k < n; k++)
            if(out[k].rssi > out[i].rssi){ wifi_net_t t = out[i]; out[i] = out[k]; out[k] = t; }
    return n;
}

int wifi_resolve(const char *typed, char *out){
    static wifi_net_t l[WIFI_MAX_NETS];
    int n = wifi_nets(l, WIFI_MAX_NETS);
    u32 tl = (u32)strlen(typed);
    for(int i = 0; i < n; i++) if(strcmp(l[i].ssid, typed) == 0){ strcpy(out, l[i].ssid); return 1; }       /* the exact name always wins (a network may be called "2") */
    int digits = tl > 0 && tl <= 3, num = 0;
    for(u32 i = 0; i < tl && digits; i++){ if(typed[i] < '0' || typed[i] > '9') digits = 0; else num = num * 10 + (typed[i] - '0'); }
    if(digits && num >= 1 && num <= n){ strcpy(out, l[num - 1].ssid); return 1; }                              /* the number `wifi scan` printed */
    int hit = -1, hits = 0;
    for(int i = 0; i < n && tl > 0; i++){                                                                       /* the start of a name, upper or lower case */
        u32 k = 0;
        while(k < tl && l[i].ssid[k]){
            char a = l[i].ssid[k], b = typed[k];
            if(a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if(b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if(a != b) break;
            k++;
        }
        if(k == tl){ hit = i; hits++; }
    }
    if(hits == 1){ strcpy(out, l[hit].ssid); return 1; }
    u32 m = tl < 32 ? tl : 32;
    memcpy(out, typed, m); out[m] = 0;
    return 0;
}

int wifi_state(void){
    if(drv_state() < 2) return WS_NONE;
    if(!radio) return WS_OFF;
    if(J.st == J_UP) return WS_UP;
    if(J.st != J_IDLE) return WS_JOINING;
    if(scan_stage) return WS_SCANNING;
    return WS_READY;
}
const char *wifi_text(void){
    if(!text[0]){
        int s = wifi_state();
        return s == WS_NONE ? "No Wi-Fi card." : s == WS_OFF ? "Wi-Fi is off." : "Wi-Fi is on.";
    }
    return text;
}
const char *wifi_ssid(void){ return J.st != J_IDLE ? J.ssid : ""; }
int wifi_rssi(void){ return J.st == J_UP ? J.rssi : 0; }
int wifi_rate(void){ return J.st == J_UP ? drv_tx_rate() : 0; }

/* ---------------------------------------------------------------- the clock of it all ---- */
void wifi_tick(void){
    static int busy;
    if(want_radio && !radio && !busy){                                /* waiting for the wireless switch */
        static u64 next;
        u64 t = timer_ticks();
        if(t >= next){
            next = t + 100;
            if(drv_switch_on()){ busy = 1; wifi_start(); busy = 0; }
        }
    }
    if(!radio || busy) return;
    busy = 1;
    drv_poll();
    while(rq_r != rq_w){
        u32 i = rq_r % RXQ;
        handle_frame(rxq[i].d, rxq[i].len, rxq[i].rssi, rxq[i].chan);
        rq_r++;
    }
    u64 now = timer_ticks();

    if(scan_stage && !drv_scan_busy()){
        if(scan_stage == 1){
            wd_chan_t ch[64]; int all = drv_channels(ch, 64), has5 = 0;
            for(int i = 0; i < all; i++) if(ch[i].g5) has5 = 1;
            if(has5 && drv_scan_start(1) == 0) scan_stage = 2;
            else scan_stage = 0;
        } else scan_stage = 0;
        if(!scan_stage){
            static wifi_net_t l[WIFI_MAX_NETS];
            static int last_count = -1;                              /* scans repeat by themselves while a list is on the screen: log a scan only when the result changed */
            int cnt = wifi_nets(l, WIFI_MAX_NETS);
            char n[12]; num(n, (u32)cnt);
            if(cnt != last_count){ WLOG("scan finished: %s networks", n); last_count = cnt; }
            if(J.st == J_IDLE) say_q(n, " networks found.", "");
        }
    }
    if(auto_pending && !scan_stage && J.st == J_IDLE){              /* after the autostart scan: the first saved network in range */
        auto_pending = 0;
        static wifi_net_t l[WIFI_MAX_NETS];
        int n = wifi_nets(l, WIFI_MAX_NETS);
        int joined = 0;
        if(J.rejoin_ssid[0])                                        /* a rejoin after a drop: the same network first */
            for(int i = 0; i < n && !joined; i++)
                if(strcmp(l[i].ssid, J.rejoin_ssid) == 0 && l[i].sec != WIFI_SEC_OTHER){ joined = wifi_connect(l[i].ssid, 0) == 0; }
        if(!joined)
            for(int i = 0; i < n; i++) if(l[i].saved && l[i].sec != WIFI_SEC_OTHER){ wifi_connect(l[i].ssid, 0); break; }
        if(!joined && J.rejoin){                                    /* not heard this scan: keep trying forever while the radio is on */
            J.rejoin_at = now + J.rejoin_backoff; if(J.rejoin_backoff < 6000) J.rejoin_backoff *= 2;
            WLOG("the network was not heard: trying again in %u ms", (unsigned)J.rejoin_backoff * 10u);
        } else if(joined) J.rejoin_ssid[0] = 0;
    }

    switch(J.st){
    case J_AUTH:
        if(now - J.t0 > 100){
            if(++J.tries >= 4){ say("The router did not answer. Move closer, or try again.", "", ""); drop_link(0); }
            else { send_auth(); J.t0 = now; }
        }
        break;
    case J_ASSOC:
        if(now - J.t0 > 100){
            if(++J.tries >= 4){ say("The router did not accept the connection (association timed out).", "", ""); drop_link(0); }
            else { send_assoc(); J.t0 = now; }
        }
        break;
    case J_KEYS:
        if(now - J.t0 > 600){
            u32 g, b; drv_rx_counts(&g, &b);
            if(J.keys_try < 1) drv_post_mortem("the key exchange timed out");
            WLOG("the key exchange timed out: %d key messages from the router, %d answers sent, %d data frames seen", J.eapol_rx, J.eapol_tx, J.data_rx);
            WLOG("heard since the association: %u beacons from the router, %u beacons from other networks, %u other management, %u control, %u data; the card handed up %u frames and dropped %u with a bad checksum",
                 J.n_ap_beacon, J.n_oth_beacon, J.n_mgmt, J.n_ctrl, J.n_data, g - J.rx0_good, b - J.rx0_bad);
            if(J.keys_try < 1){                                      /* once more from the start: a lost first message is common right after joining */
                J.keys_try++;
                drop_link(0);
                if(join_start() == 0){ say("Joining ", J.ssid, " once more..."); break; }
                WLOG("the second try could not start: the card did not take the tuning (see wifi log)");
                drv_post_mortem("the second try could not start");
            }
            if(J.eapol_rx == 0) say("The router did not start the key exchange. Move closer to it, or try again.", "", "");
            else if(J.eapol_tx == 0) say("The Wi-Fi card could not answer the router's key message. Try again.", "", "");
            else say("The password was not accepted: the router never finished the key exchange. Check the password.", "", "");
            drop_link(0);
        }
        break;
    case J_UP: {
        u64 quiet = now - J.last_seen;
        if(quiet > 3000){                                       /* 30 s without a single frame from the AP, probes included: truly gone */
            drop_link(0);
            say("The Wi-Fi signal was lost. Reconnecting...", "", "");
            schedule_rejoin("no frame from the router for 30 s");
        } else if(quiet > 1000 && now - J.last_probe > 300){    /* 10 s quiet: ask before believing it */
            if(!J.probe_out) WLOG("no frame from the router for %u s: probing (not dropping the link yet)", (unsigned)(quiet / 100));
            J.probe_out = 1; J.last_probe = now;
            send_probe();
        } else if(J.probe_out && quiet <= 1000){
            J.probe_out = 0; WLOG("the router answered the probe: the link is fine");
        }
        if(J.st == J_UP && now - J.last_tx > 500){              /* keep-alive every 5 s: a null data frame, so the router does not forget us */
            u8 nf[24]; memset(nf, 0, sizeof nf);
            nf[0] = 0x48; nf[1] = 0x01;
            memcpy(nf + 4, J.ap.bssid, 6); memcpy(nf + 10, drv_mac(), 6); memcpy(nf + 16, J.ap.bssid, 6);
            J.last_tx = now;
            drv_tx2(nf, 24, 1, 0);
        }
        break; }
    default: break;
    }
    if(J.rejoin && J.st == J_IDLE && now >= J.rejoin_at && !scan_stage){
        J.rejoins++;
        J.rejoin_at = now + 60000;                                  /* safety net only: the scan-end handler re-arms sooner (above) */
        wifi_scan();                                                  /* find it again, then join with the saved key */
        auto_pending = 1;
    }
    busy = 0;
}

/* The desktop calls this every frame. The radio itself is started at boot (main.c, inside the boot guard) when a network is
 * saved. A few seconds after the desktop appears this looks for networks and joins a saved one that is in range; if the
 * network is not heard (the router was still starting, a scan missed it) or the join fails, it tries again, three times in all.
 * When the radio was not started at boot (the disk showed up late) it is started here first. */
void wifi_autostart(void){
    if(a_stage >= 3) return;
    u64 now = timer_ticks();
    if(a_stage == 0){
        off_load();
        if(!auto_on || off_flag || drv_state() < WD_READY || wifi_saved_count() == 0 || J.st != J_IDLE){ a_stage = 3; return; }
        if(!radio){
            const char *miss = WD->missing ? WD->missing() : 0;
            if(miss){ a_stage = 3; a_gave_up(miss, ""); return; }
            if(wifi_start() != 0){ a_stage = 3; a_gave_up(want_radio ? "The wireless switch is off: slide it to ON." : wifi_text(), ""); return; }
        }
        a_at = now + 300; a_stage = 1; a_tries = 0; return;           /* let the desktop settle first */
    }
    if(now < a_at) return;
    if(!auto_on || !radio){ a_stage = 3; return; }
    if(a_stage == 1){
        if(J.st != J_IDLE || scan_stage){ a_at = now + 100; return; }
        wifi_scan(); auto_pending = 1; a_stage = 2; a_at = now + 1200; /* give the scan and the join 12 s */
        return;
    }
    /* stage 2: did it work? */
    if(J.st == J_UP){ a_stage = 3; return; }
    if(J.st != J_IDLE || scan_stage || auto_pending){ a_at = now + 100; return; }
    /* Never give up for good while the radio is on: routers reboot, the switch gets flipped,
     * a scan misses. The wait grows to a minute and stays there; the note is said once. */
    a_tries++;
    if(a_tries == 3){ say("Could not join a saved network yet. It keeps trying; look in Settings > Network.", "", ""); a_gave_up("Wi-Fi is still trying to connect in the background.", ""); }
    { u32 wait = 200u << (a_tries > 4 ? 4 : a_tries); if(wait > 6000) wait = 6000; a_stage = 1; a_at = now + wait; }
}

/* "Not now" at the start-up step: Wi-Fi stays off until it is switched on in Settings */
void wifi_setup_skip(void){ wifi_stop(); }
