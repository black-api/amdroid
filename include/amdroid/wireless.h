#ifndef AMDROID_WIRELESS_H
#define AMDROID_WIRELESS_H
/* Wi-Fi and Bluetooth hardware that was found (a Wi-Fi driver exists for the Intel 6000 series only; no Bluetooth driver yet). */
#include "amdroid/types.h"
void        wireless_scan_pci(void);               /* after pci_init */
void        wireless_note_usb(u16 vid, u16 pid);   /* xhci: a USB Bluetooth adapter */
const char *wireless_wifi(void);                   /* "Intel (8086:9df0)" or "" */
const char *wireless_bt(void);
#endif
