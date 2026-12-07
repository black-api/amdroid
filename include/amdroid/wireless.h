#ifndef AMDROID_WIRELESS_H
#define AMDROID_WIRELESS_H
/* Wi-Fi and Bluetooth hardware that was found (Wi-Fi drivers are listed in wifidrv.h; no Bluetooth driver yet). */
#include "amdroid/types.h"
void        wireless_scan_pci(void);               /* after pci_init */
void        wireless_note_usb(u16 vid, u16 pid);   /* xhci: a USB Bluetooth adapter */
const char *wireless_wifi(void);                   /* the first Wi-Fi chip: "Intel Centrino Ultimate-N 6300 (8086:422b)" or "" */
const char *wireless_vendor(u16 vendor);           /* "Intel", "Realtek" ... or 0 */
const char *wireless_bt(void);
#endif
