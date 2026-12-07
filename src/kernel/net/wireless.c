/* wireless.c — notices Wi-Fi cards (PCI, through the driver table in wifidrv.c) and Bluetooth adapters (USB), so the
 * Network app and ifconfig can say what is there. Wi-Fi drivers: see wifidrv.h (Intel 6000 series so far). There is no
 * Bluetooth driver yet: that needs an HCI driver and its protocol stack. */
#include "amdroid/wireless.h"
#include "amdroid/wifidrv.h"
#include "amdroid/pci.h"
#include "amdroid/console.h"
#include <string.h>

static char wifi[64], bt[64];

const char *wireless_vendor(u16 v);
static const char *vendor(u16 v){
    switch(v){
        case 0x8086: case 0x8087: return "Intel";
        case 0x168C: case 0x17CB: return "Qualcomm Atheros";
        case 0x10EC: case 0x0BDA: return "Realtek";
        case 0x14E4: case 0x0A5C: return "Broadcom";
        case 0x14C3: case 0x0E8D: return "MediaTek";
        case 0x1814: return "Ralink";
        case 0x0CF3: return "Atheros";
    }
    return 0;
}

const char *wireless_vendor(u16 v){ return vendor(v); }

static void hex4(char *o, u16 v){ const char *h = "0123456789abcdef"; for(int i = 0; i < 4; i++) o[i] = h[(v >> (12 - 4 * i)) & 15]; o[4] = 0; }

static void describe(char *out, u32 cap, u16 v, u16 d){
    const char *n = vendor(v);
    char id[12]; hex4(id, v); id[4] = ':'; hex4(id + 5, d);
    out[0] = 0;
    if(n){ u32 i = 0; while(n[i] && i < cap - 1){ out[i] = n[i]; i++; } out[i] = 0; }
    u32 k = (u32)strlen(out);
    if(k && k + 2 < cap){ out[k++] = ' '; out[k] = 0; }
    if(k + 12 < cap){ out[k++] = '('; strcpy(out + k, id); k += (u32)strlen(id); out[k++] = ')'; out[k] = 0; }
}

void wireless_scan_pci(void){
    wifidrv_detect();                                  /* every Wi-Fi chip, with the driver that claims it (wifidrv.c) */
    const wifi_hw_t *h = wifidrv_hw(0);
    if(h){ u32 i = 0; while(h->name[i] && i < sizeof wifi - 1){ wifi[i] = h->name[i]; i++; } wifi[i] = 0; }
}

void wireless_note_usb(u16 vid, u16 pid){
    if(bt[0]) return;
    describe(bt, sizeof bt, vid, pid);
    console_printf("[bluetooth] found %s: no driver yet\n", bt);
}

const char *wireless_wifi(void){ return wifi; }
const char *wireless_bt(void){ return bt; }
