/* wifi.c — Wi-Fi above the chip driver: the list of networks in range, joining one (open, or WPA2-PSK with CCMP), and the
 * network interface (nic_t) that carries Ethernet frames over 802.11.
 *
 * The chip driver (iwlwifi.c) hands this file every received 802.11 frame through a handler that only queues it; wifi_tick()
 * does the rest outside the handler, so nothing here runs inside the driver's receive loop. A join is a small state machine:
 *   AUTH (open-system authentication)  ->  ASSOC (association; the card is then told it is associated)
 *   ->  KEYS (WPA2: the four-way handshake, EAPOL frames carried as data frames)  ->  UP (the link carries traffic).
 * The card does no encryption for us: CCMP is done here (ccmp.c), with the pairwise key for unicast frames and the group
 * key for broadcasts. Every step logs to the console ring ("dmesg wifi"). */
#include "amdroid/wifi.h"
#include "amdroid/iwlwifi.h"
#include "amdroid/ieee80211.h"
#include "amdroid/wpacrypto.h"
#include "amdroid/net.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include "amdroid/fat32.h"
#include "amdroid/rand.h"
#include <string.h>

#define WLOG(fmt, ...) console_printf("[wifi] " fmt "\n", ##__VA_ARGS__)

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
    int rssi;
    int rejoin; u64 rejoin_at; char rejoin_ssid[33];
    int eapol_rx, eapol_tx, data_rx, keys_try;  /* the key exchange as it happened: messages from the router, answers sent, data frames seen */
    u32 n_ap_beacon, n_oth_beacon, n_mgmt, n_ctrl, n_data, n_logged, rx0_good, rx0_bad;   /* everything the card handed up since the association (to see whether it still listens) */
} J;

static void say(const char *a, const char *b, const char *c){
    u32 n = 0;
    const char *p[3] = { a, b, c };
    for(int i = 0; i < 3; i++) for(const char *s = p[i]; s && *s && n < sizeof text - 1; s++) text[n++] = *s;
    text[n] = 0;
    WLOG("%s", text);
}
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

static void saved_store(void){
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
    if(fat32_ready()) fat32_write_file(SAVED_FILE, buf, n);
}

static int saved_find(const char *ssid){ saved_load(); for(int i = 0; i < nsaved; i++) if(strcmp(saved[i].ssid, ssid) == 0) return i; return -1; }

static void saved_put(const char *ssid, const u8 *pmk){
    saved_load();
    if(strchr(ssid, '\t') || strchr(ssid, '\n')) return;
    int i = saved_find(ssid);
    if(i < 0){ if(nsaved == SAVED_MAX){ memmove(&saved[0], &saved[1], sizeof saved[0] * (SAVED_MAX - 1)); nsaved--; } i = nsaved++; }
    strcpy(saved[i].ssid, ssid);
    saved[i].open = pmk == 0;
    if(pmk) memcpy(saved[i].pmk, pmk, 32);
    saved_store();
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
int wifi_boot_wanted(void){ off_load(); return !off_flag && wifi_saved_count() > 0; }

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

static int send_mgmt(const u8 *frame, u32 len){ J.last_tx = timer_ticks(); return iwl_tx(frame, len, 0); }

/* an 802.11 data frame to the AP (ToDS): dst is the final destination, ethertype + payload follow an LLC/SNAP header */
static int tx_data(const u8 *dst, u16 ethertype, const u8 *pl, u32 plen, int encrypt){
    static u8 body[1700];
    if(plen + 8 > 1600) return -1;
    memset(hdrbuf, 0, sizeof hdrbuf);
    hdrbuf[0] = 0x08;                                              /* data */
    hdrbuf[1] = (u8)(0x01 | (encrypt ? 0x40 : 0));                 /* to the distribution system; protected */
    memcpy(hdrbuf + 4, J.ap.bssid, 6);
    memcpy(hdrbuf + 10, iwlwifi_mac(), 6);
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
    return iwl_tx2(txbuf, total, 1, ethertype == 0x888E);          /* the key handshake goes out at the lowest rate: the most likely to be heard */
}

static void send_auth(void){
    u8 f[40];
    u32 n = ieee80211_build_auth(f, sizeof f, J.ap.bssid, iwlwifi_mac());
    if(n) send_mgmt(f, n);
}
static void send_assoc(void){
    u8 f[200];
    u32 rl = 0; const u8 *rsn = J.secure ? wpa_sta_rsn_ie(&rl) : 0;
    u32 n = ieee80211_build_assoc_req2(f, sizeof f, J.ap.bssid, iwlwifi_mac(), J.ap.ssid, rsn, rl, J.ap.g5, J.secure);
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
    iwl_unassociate();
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

static void link_up(void){
    J.st = J_UP;
    J.last_beacon = timer_ticks(); J.last_tx = J.last_beacon;
    if(J.have_pass){ if(J.secure) saved_put(J.ssid, J.pmk); else saved_put(J.ssid, 0); }
    else if(!J.secure && saved_find(J.ssid) < 0) saved_put(J.ssid, 0);
    say("Connected to ", J.ssid, "");
    if(!wired_has_link()) net_attach(wifi_nic());
}

/* the start of a join (J.ap and J.ssid are set): tune the card to the router's channel and ask it to authenticate us */
static int join_start(void){
    J.aid = 0; J.sm_on = 0; J.ptk_on = J.gtk_on = 0; J.pn = 0; J.gtk_gen = 0;
    J.eapol_rx = J.eapol_tx = J.data_rx = 0;
    if(iwl_tune(J.ap.chan, J.ap.bssid) != 0) return -1;
    iwl_set_rate_from_rssi(J.ap.rssi);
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
    if(iwl_scan_busy()){ say("Wait for the scan to finish.", "", ""); return -1; }
    scan_stage = 0;
    J.ap = *ap;
    strcpy(J.ssid, ssid);
    J.keys_try = 0;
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
        f[0] = 0xC0; memcpy(f + 4, J.ap.bssid, 6); memcpy(f + 10, iwlwifi_mac(), 6); memcpy(f + 16, J.ap.bssid, 6); f[24] = 3;
        send_mgmt(f, 26);
        for(int i = 0; i < 20; i++){ iwl_poll(); timer_sleep(2); }  /* give the card a moment to send it */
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
        if(iwl_associate(J.aid, J.ap.beacon_int, J.ap.tsf, J.ap.dtim) != 0){ fail("The Wi-Fi card refused the association."); return; }
        WLOG("associated, AID %u", J.aid);
        J.n_ap_beacon = J.n_oth_beacon = J.n_mgmt = J.n_ctrl = J.n_data = J.n_logged = 0;
        iwl_rx_counts(&J.rx0_good, &J.rx0_bad);
        if(J.secure){
            u8 sn[32]; rand_fill(sn, 32);
            wpa_sm_init(&J.sm, J.pmk, J.ap.bssid, iwlwifi_mac(), sn);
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
            char keep[33]; strcpy(keep, J.ssid);
            drop_link(0);
            say("The router disconnected the Wi-Fi (reason ", n, ").");
            if(was_up){ J.rejoin = 3; J.rejoin_at = timer_ticks() + 200; strcpy(J.rejoin_ssid, keep); }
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
    if(same6(sa, iwlwifi_mac())) return;                             /* our own broadcast, sent back by the AP */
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
             f[4], f[5], f[6], f[7], f[8], f[9], same6(f + 4, iwlwifi_mac()) ? " (us)" : "", f[10], f[11], f[12], f[13], f[14], f[15]);
    }
}

static void handle_frame(const u8 *f, u32 len, int rssi, u8 chan){
    if(len < 10) return;
    int type = (f[0] >> 2) & 3, sub = f[0] >> 4;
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
        if(J.st != J_IDLE && same6(f + 16, J.ap.bssid) && same6(f + 4, iwlwifi_mac())) rx_mgmt_join(f, len);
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

nic_t *wifi_nic(void){ memcpy(wnic.mac, iwlwifi_mac(), 6); return &wnic; }

/* ---------------------------------------------------------------- the radio, scanning ---- */
int wifi_present(void){ return iwlwifi_state() >= 2; }

static int want_radio;                                             /* start the radio as soon as the wireless switch is on */

int wifi_start(void){
    if(iwlwifi_state() < 2){ say("No Wi-Fi card this OS knows.", "", ""); return -1; }
    if(radio) return 0;
    say("Starting the Wi-Fi card (loading its firmware)...", "", "");
    if(iwlwifi_state() < 3){
        int rc = iwlwifi_up();
        if(rc == -2){
            want_radio = 1;                                           /* it starts by itself when the switch is flipped */
            say("The Wi-Fi switch is off. Slide the wireless switch on the right side of the laptop to ON and it starts by itself.", "", "");
            return -1;
        }
        if(rc != 0){ say("The Wi-Fi card did not start. In the shell: dmesg iwl", "", ""); return -1; }
    }
    if(!iwl_radio_ready()){ say("The Wi-Fi card is running but could not be set up. In the shell: dmesg iwl", "", ""); return -1; }
    rq_w = rq_r = 0; eq_w = eq_r = 0;
    iwl_set_rx(on_rx);
    radio = 1;
    want_radio = 0;
    auto_on = 1;
    off_set(0);
    say("Wi-Fi is on.", "", "");
    return 0;
}

void wifi_stop(void){
    want_radio = 0;
    if(J.st != J_IDLE) wifi_disconnect();
    iwl_set_rx(0);
    radio = 0; scan_stage = 0; nnets = 0; auto_pending = 0;
    iwlwifi_down();
    off_set(1);
    say("Wi-Fi is off.", "", "");
}

void wifi_auto(int on){ auto_on = on; }

void wifi_scan(void){
    if(!radio || scan_stage || (J.st >= J_AUTH && J.st <= J_KEYS)) return;
    if(iwl_scan_start(0) == 0){ scan_stage = 1; if(J.st == J_IDLE) say("Looking for networks...", "", ""); }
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
    if(iwlwifi_state() < 2) return WS_NONE;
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
int wifi_rate(void){ return J.st == J_UP ? iwl_tx_rate_mbps() : 0; }

/* ---------------------------------------------------------------- the clock of it all ---- */
void wifi_tick(void){
    static int busy;
    if(want_radio && !radio && !busy){                                /* waiting for the wireless switch */
        static u64 next;
        u64 t = timer_ticks();
        if(t >= next){
            next = t + 100;
            if(iwlwifi_switch_on()){ busy = 1; wifi_start(); busy = 0; }
        }
    }
    if(!radio || busy) return;
    busy = 1;
    iwl_poll();
    while(rq_r != rq_w){
        u32 i = rq_r % RXQ;
        handle_frame(rxq[i].d, rxq[i].len, rxq[i].rssi, rxq[i].chan);
        rq_r++;
    }
    u64 now = timer_ticks();

    if(scan_stage && !iwl_scan_busy()){
        if(scan_stage == 1){
            iwl_chan_t ch[64]; int all = iwl_channels(ch, 64), has5 = 0;
            for(int i = 0; i < all; i++) if(ch[i].g5) has5 = 1;
            if(has5 && iwl_scan_start(1) == 0) scan_stage = 2;
            else scan_stage = 0;
        } else scan_stage = 0;
        if(!scan_stage){
            static wifi_net_t l[WIFI_MAX_NETS];
            char n[12]; num(n, (u32)wifi_nets(l, WIFI_MAX_NETS));
            WLOG("scan finished: %s networks", n);
            if(J.st == J_IDLE) say(n, " networks found.", "");
        }
    }
    if(auto_pending && !scan_stage && J.st == J_IDLE){              /* after the autostart scan: the first saved network in range */
        auto_pending = 0;
        static wifi_net_t l[WIFI_MAX_NETS];
        int n = wifi_nets(l, WIFI_MAX_NETS);
        for(int i = 0; i < n; i++) if(l[i].saved && l[i].sec != WIFI_SEC_OTHER){ wifi_connect(l[i].ssid, 0); break; }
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
            u32 g, b; iwl_rx_counts(&g, &b);
            if(J.keys_try < 1) iwl_post_mortem("the key exchange timed out");
            WLOG("the key exchange timed out: %d key messages from the router, %d answers sent, %d data frames seen", J.eapol_rx, J.eapol_tx, J.data_rx);
            WLOG("heard since the association: %u beacons from the router, %u beacons from other networks, %u other management, %u control, %u data; the card handed up %u frames and dropped %u with a bad checksum",
                 J.n_ap_beacon, J.n_oth_beacon, J.n_mgmt, J.n_ctrl, J.n_data, g - J.rx0_good, b - J.rx0_bad);
            if(J.keys_try < 1){                                      /* once more from the start: a lost first message is common right after joining */
                J.keys_try++;
                drop_link(0);
                if(join_start() == 0){ say("Joining ", J.ssid, " once more..."); break; }
                WLOG("the second try could not start: the card did not take the tuning (see wifi log)");
                iwl_post_mortem("the second try could not start");
            }
            if(J.eapol_rx == 0) say("The router did not start the key exchange. Move closer to it, or try again.", "", "");
            else if(J.eapol_tx == 0) say("The Wi-Fi card could not answer the router's key message. Try again.", "", "");
            else say("The password was not accepted: the router never finished the key exchange. Check the password.", "", "");
            drop_link(0);
        }
        break;
    case J_UP:
        if(now - J.last_beacon > 1000){
            WLOG("no beacon from the router for 10 s: the link is lost");
            char keep[33]; strcpy(keep, J.ssid);
            drop_link(0);
            say("The Wi-Fi signal was lost.", "", "");
            J.rejoin = 3; J.rejoin_at = now + 300; strcpy(J.rejoin_ssid, keep);
        } else if(now - J.last_tx > 2000){                            /* keep-alive: a null data frame, so the router does not forget us */
            u8 nf[24]; memset(nf, 0, sizeof nf);
            nf[0] = 0x48; nf[1] = 0x01;
            memcpy(nf + 4, J.ap.bssid, 6); memcpy(nf + 10, iwlwifi_mac(), 6); memcpy(nf + 16, J.ap.bssid, 6);
            J.last_tx = now;
            iwl_tx(nf, 24, 1);
        }
        break;
    default: break;
    }
    if(J.rejoin && J.st == J_IDLE && now >= J.rejoin_at && !scan_stage){
        J.rejoin--;
        J.rejoin_at = now + 600;
        wifi_scan();                                                  /* find it again, then join with the saved key */
        auto_pending = 1;
    }
    busy = 0;
}

/* The desktop calls this every frame. The radio itself is started at boot (main.c, inside the boot guard) when a network is
 * saved; a few seconds after the desktop appears this looks for networks and joins a saved one that is in range. */
void wifi_autostart(void){
    static int stage; static u64 at;
    if(stage >= 2) return;
    u64 now = timer_ticks();
    if(stage == 0){
        if(!radio){ if(iwlwifi_state() < 2 || wifi_saved_count() == 0) stage = 2; return; }
        at = now + 300; stage = 1; return;                            /* let the desktop settle first */
    }
    if(now < at) return;
    stage = 2;
    if(!auto_on || !radio) return;
    wifi_scan(); auto_pending = 1;
}
