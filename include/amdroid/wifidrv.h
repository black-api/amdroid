#ifndef AMDROID_WIFIDRV_H
#define AMDROID_WIFIDRV_H
/* Wi-Fi chip drivers, the way an installer's hardware detection sees them.
 *
 * Every Wi-Fi driver describes itself with one wifi_drv_t and is listed in the table in wifidrv.c. At boot
 * wifidrv_detect() looks at every PCI device, notes each Wi-Fi chip it finds (by PCI class, or because a driver
 * claims its ID) and says which driver handles it. wifidrv_attach() then lets that driver set the chip up (inside the
 * boot guard). Everything above the chip - the list of networks, joining, WPA2, the network interface - is wifi.c and
 * talks to the chip only through the functions below, so a new chip is one new file plus one line in the table.
 *
 * Intel's 6000 series (Ultimate-N 6300, Advanced-N 6200) is the first entry (iwlwifi.c). */
#include "amdroid/types.h"

/* what a driver reports about its chip: 0 none, 1 found, 2 ready (the chip was read; the radio is off), 3 the radio runs */
#define WD_NONE   0
#define WD_FOUND  1
#define WD_READY  2
#define WD_RUNNING 3

typedef void (*wd_rx_fn)(const u8 *frame, u32 len, int rssi, u8 chan);   /* one received 802.11 frame, checksum already checked */
typedef struct { u8 num; u8 flags; u8 g5; } wd_chan_t;                    /* flags: 1 valid, 8 active scanning allowed, 16 radar (passive only) */

typedef struct wifi_drv {
    const char *name;                                  /* "Intel Wi-Fi, 6000 series" */
    const char *chips;                                 /* "Centrino Ultimate-N 6300, Advanced-N 6200" */
    int  (*match)(u16 vendor, u16 device);             /* 1: this driver handles that chip */
    const char *(*chip_name)(u16 vendor, u16 device);  /* the marketing name of one chip it handles, or 0 */
    int  (*probe)(void);                               /* boot: attach and read the card. 0 = found and read */
    int  (*state)(void);                               /* WD_* */
    int  (*up)(void);                                  /* start the radio (loads the firmware). 0 = running, -2 = the radio switch is off */
    void (*down)(void);                                /* stop the radio (back to WD_READY) */
    int  (*switch_on)(void);                           /* the radio switch right now: 1 = the radio may run */
    void (*force)(int on);                             /* 1: start even when the switch reads off */
    const u8 *(*mac)(void);
    void (*status)(void);                              /* print a summary for the shell */
    const char *(*missing)(void);                      /* what the driver lacks to start (firmware ...): a sentence, or 0. It may look on the data disk again, so not every frame */
    const char *(*get_firmware)(void);                 /* fetch the missing firmware over the network onto the data disk: NULL when done, else why not (0: this chip never needs a file) */
    /* the radio, once running */
    int  (*radio_ready)(void);                         /* 1 once the firmware runs and the radio is set up */
    int  (*channels)(wd_chan_t *out, int max);
    void (*set_rx)(wd_rx_fn fn);                       /* where received frames go; the handler must only queue them */
    void (*poll)(void);                                /* read what the card has sent */
    int  (*scan_start)(int g5);                        /* scan the 2.4 GHz (0) or 5 GHz (1) channels; 0 = started */
    int  (*scan_busy)(void);
    int  (*tune)(u8 chan, const u8 *bssid);            /* unassociated, on this channel, with the AP's station added */
    int  (*associate)(u16 aid, u16 beacon_int, u64 tsf, u8 dtim);
    int  (*unassociate)(void);
    int  (*tx)(const u8 *frame, u32 len, int data, int robust);   /* a complete 802.11 frame; data=0 management; robust: lowest rate */
    void (*set_rate_from_rssi)(int rssi);
    int  (*tx_rate_mbps)(void);
    void (*rx_counts)(u32 *good, u32 *bad);
    void (*post_mortem)(const char *why);              /* log a snapshot of the card (for a failed join) */
} wifi_drv_t;

/* ---- what was found ---- */
#define WD_MAX_HW 4
typedef struct {
    u16 vendor, device;
    char name[72];                        /* "Intel Centrino Ultimate-N 6300 (8086:422b)" */
    const wifi_drv_t *drv;                /* the driver that claims it, or 0: found, no driver yet */
} wifi_hw_t;

void wifidrv_detect(void);                /* after pci_init: list every Wi-Fi chip and its driver (reads PCI only, touches no chip) */
int  wifidrv_attach(void);                /* boot (guarded): the first claimed chip is set up by its driver. 0 = a chip is ready */
int  wifidrv_count(void);                 /* Wi-Fi chips found */
const wifi_hw_t *wifidrv_hw(int i);
const wifi_drv_t *wifidrv_active(void);   /* the driver that runs the chip, or 0 */
/* one line about it for the user: "Intel Centrino Ultimate-N 6300 (8086:422b): driver ready" ("" when no Wi-Fi chip is here) */
const char *wifidrv_summary(void);
int  wifidrv_listed(char *out, u32 cap);  /* the drivers this OS has, one per line, for `wifi drivers` and Settings */

/* shortcuts for the active driver (0 / harmless values when there is none) */
int  wifidrv_state(void);                 /* WD_* */
const u8 *wifidrv_mac(void);

extern const wifi_drv_t *wifi_drv;        /* the active driver (wifi.c calls it directly) */
#endif
