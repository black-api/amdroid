#ifndef AMDROID_WIFI_H
#define AMDROID_WIFI_H
/* Wi-Fi as the rest of the OS sees it: networks in range, joining one (open or WPA2-PSK), and a network interface (nic_t)
 * that carries Ethernet frames over 802.11. The chip driver is iwlwifi.c (Intel 6000 series); this file is the part that
 * talks 802.11 and WPA2: scan results, authentication, association, the four-way handshake, CCMP in software, and the
 * conversion between Ethernet and 802.11 frames. Nothing here blocks: wifi_tick() moves everything along and must be
 * called often (the desktop does, and so do the network waits). */
#include "amdroid/types.h"
#include "amdroid/nic.h"

#define WIFI_MAX_NETS 48
enum { WIFI_SEC_OPEN = 0, WIFI_SEC_WPA2 = 1, WIFI_SEC_OTHER = 2 };    /* OTHER: WEP, WPA1, WPA3, enterprise: not supported */

typedef struct {
    char ssid[33];
    u8   bssid[6];
    u8   chan;
    u8   g5;                  /* 5 GHz */
    int  rssi;                /* dBm */
    int  sec;                 /* WIFI_SEC_* */
    int  saved;               /* a password for it is stored */
    u64  tsf;                 /* the AP's clock when we last heard it */
    u16  beacon_int;
    u8   dtim;
    u32  seen;                /* timer ticks when last heard */
} wifi_net_t;

enum {
    WS_NONE,                  /* no Wi-Fi card */
    WS_OFF,                   /* a card, the radio is off */
    WS_READY,                 /* radio on, not joined */
    WS_SCANNING,
    WS_JOINING,               /* authenticating / associating / the handshake */
    WS_UP,                    /* joined; the link carries traffic */
};

int  wifi_state(void);                          /* WS_* */
const char *wifi_text(void);                    /* one line for the user: what is happening, or why it failed */
int  wifi_start(void);                          /* radio on: loads the firmware (a few seconds, blocks). 0 = running */
void wifi_stop(void);                           /* radio off */
void wifi_scan(void);                           /* look for networks (2.4 GHz then 5 GHz); results arrive over the next seconds */
int  wifi_scanning(void);
int  wifi_nets(wifi_net_t *out, int max);       /* what was heard in the last five minutes: one entry per network name (the strongest), best first */
int  wifi_resolve(const char *typed, char *ssid_out);    /* what the user typed -> a network name: its number in the list (1 = strongest), an exact name, or the unique start of one (any case). Returns 1 if it matched, else copies the text unchanged. ssid_out: 33 bytes */
int  wifi_connect(const char *ssid, const char *pass);   /* start joining. pass = 0: open network, or a saved password. 0 = started, -2 = it needs a password, -1 = not in range / unsupported */
void wifi_disconnect(void);
void wifi_tick(void);                           /* drives everything: call often (every desktop frame) */
const char *wifi_ssid(void);                    /* the network being joined or joined ("" when none) */
int  wifi_rssi(void);                           /* dBm of the joined access point (0 when not joined) */
int  wifi_rate(void);                           /* Mbit/s of the link */
nic_t *wifi_nic(void);                          /* the interface, once joined */
int  wifi_present(void);                        /* a supported card is in this computer */

/* saved networks: the key derived from the password (not the password itself) is kept in WIFI.CFG */
int  wifi_saved_count(void);
const char *wifi_saved_name(int i);
void wifi_forget(const char *ssid);
void wifi_autostart(void);                      /* the desktop calls this every frame: starts the radio and joins a saved network after boot */
int  wifi_boot_wanted(void);                    /* a network is saved and the user did not switch Wi-Fi off: start the radio at boot */
void wifi_auto(int on);                         /* 0: the user switched Wi-Fi off, so autostart stays quiet */
#endif
