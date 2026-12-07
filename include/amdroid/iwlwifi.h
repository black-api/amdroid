#ifndef AMDROID_IWLWIFI_H
#define AMDROID_IWLWIFI_H
/* Intel Wi-Fi, 6000 series ("DVM" firmware): the Centrino Ultimate-N 6300 (8086:422b) and Advanced-N 6200.
 * iwlwifi.c is the chip driver (power, NVM, firmware load, DMA rings, host commands); the 802.11 side (scan, join,
 * WPA2) sits on top of iwl_cmd()/the RX handler. It cannot be tested in QEMU (no Intel Wi-Fi there), so it logs every
 * step ("dmesg iwl" shows them) and every hardware wait has a timeout: it can fail, but never hang the boot. */
#include "amdroid/types.h"
#include "amdroid/wifidrv.h"

extern const wifi_drv_t iwl_wifi_drv;   /* this driver's entry in the table (wifidrv.c): wifi.c reaches the chip through it */
int  iwlwifi_probe(void);            /* boot: attach, read the card's NVM (MAC address ...). 0 if a card was found and read */
int  iwlwifi_up(void);               /* load the firmware (INIT, then RUNTIME) and start the radio. 0 on success */
void iwlwifi_down(void);             /* stop the radio (back to state 2) */
int  iwlwifi_switch_on(void);     /* the radio switch (Fn+F2) right now: 1 = the radio may run */
void iwlwifi_force(int on);         /* 1: start the firmware even when the switch reads off (for finding out whether it reads right) */
int  iwlwifi_state(void);            /* 0 no card, 1 found, 2 NVM read, 3 firmware running */
const u8 *iwlwifi_mac(void);
void iwlwifi_status(void);           /* prints a summary for the shell (`wifi`) */
/* Send a host command and wait for its answer (up to timeout_ms). resp/cap/rlen may be 0. 0 = answered. Radio must be up (state 3) or starting. */
int  iwl_cmd(u8 id, const void *data, u32 len, u8 *resp, u32 cap, u32 *rlen, u32 timeout_ms);
int  iwl_cmd_nowait(u8 id, const void *data, u32 len);          /* post a command and return at once (its answer is only logged) */

/* ---- the radio, once the firmware runs: channels, scanning, joining, frames (everything above this is in wifi.c) ---- */
typedef wd_chan_t iwl_chan_t;                                 /* flags: 1 valid, 8 active scanning allowed, 16 radar (passive only) */
typedef wd_rx_fn  iwl_rx_fn;                                  /* one received 802.11 frame, FCS already checked */
int  iwl_radio_ready(void);                                   /* 1 once the firmware is running and the radio is configured */
int  iwl_channels(iwl_chan_t *out, int max);                  /* the channels this card may use, from its NVM */
void iwl_set_rx(iwl_rx_fn fn);                                /* where received frames go; the handler must only queue them */
void iwl_poll(void);                                          /* read what the card has sent (frames, answers, scan results) */
int  iwl_scan_start(int g5);                                  /* begin scanning the 2.4 GHz (0) or 5 GHz (1) channels; 0 = started */
int  iwl_scan_busy(void);                                     /* 1 while a scan runs */
int  iwl_tune(u8 chan, const u8 *bssid);                      /* unassociated configuration on this channel, with the AP's station added */
int  iwl_associate(u16 aid, u16 beacon_int, u64 tsf, u8 dtim);   /* after the AP accepted us: switch the card to "associated" */
void iwl_post_mortem(const char *why);                            /* log a snapshot of the card: receive ring, command queue, the firmware's error log */
void iwl_rx_counts(u32 *good, u32 *bad);                       /* frames the card has handed up, and frames it dropped for a bad checksum (running totals) */
int  iwl_unassociate(void);                                   /* back to unassociated on the same channel */
int  iwl_tx2(const u8 *frame, u32 len, int data, int robust);  /* robust=1: send a data frame at the lowest rate (the key handshake) */
int  iwl_tx(const u8 *frame, u32 len, int data);              /* a complete 802.11 frame; data=0 management (lowest rate), 1 data (adaptive rate) */
void iwl_set_rate_from_rssi(int rssi);                        /* first guess for the data rate when a link starts */
int  iwl_tx_rate_mbps(void);                                  /* the data rate in use now (Mbit/s, 0 if unknown) */

/* ---- firmware (.ucode) parser: the old format (API 1-4, e.g. iwlwifi-6000-4.ucode) and the TLV format ---- */
typedef struct {
    const u8 *inst;      u32 inst_len;        /* runtime instructions */
    const u8 *data;      u32 data_len;        /* runtime data */
    const u8 *init_inst; u32 init_inst_len;   /* init (calibration) instructions */
    const u8 *init_data; u32 init_data_len;
    const u8 *boot;      u32 boot_len;
    u32 ver;                                   /* old format: major<<24 | minor<<16 | api<<8 | serial */
    u32 api;
    char version[64];                          /* human-readable version string */
} iwl_fw_t;
/* Returns 0 and fills the section pointers (into `blob`) when the runtime and init images are present; -1 on a bad image. */
int iwl_fw_parse(const u8 *blob, u32 len, iwl_fw_t *fw);

/* ---- the firmware when it was not built into the OS: from the data disk, or downloaded once (iwl_fwdisk.c) ---- */
#define IWL_FW_FILE "IWL6000.UCO"        /* its name on the data disk (the file system keeps 8.3 names) */
/* Looks for the file on the data disk, reads it and checks it. 0: found and valid (fw is filled; the bytes stay in memory).
 * -1: there is no such file. -2: there is one, but it cannot be used (*why says why). */
int iwl_fw_from_disk(iwl_fw_t *fw, const char **why);
/* Fetches the firmware over the network (https), checks its SHA-256 and keeps it on the data disk. NULL when done, else why not. */
const char *iwl_fw_download(void);
#endif
