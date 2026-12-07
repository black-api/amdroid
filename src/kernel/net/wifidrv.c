/* wifidrv.c — the table of Wi-Fi drivers and the hardware detection that picks from it (see wifidrv.h).
 *
 * Boot: wifidrv_detect() reads the PCI list only: every Wi-Fi chip is noted with the driver that claims it, or "no driver
 * yet". Later, inside the boot guard, wifidrv_attach() lets that driver set the chip up. wifi.c then runs the radio
 * through wifi_drv, the driver that took the chip. */
#include "amdroid/wifidrv.h"
#include "amdroid/iwlwifi.h"
#include "amdroid/wireless.h"
#include "amdroid/pci.h"
#include "amdroid/console.h"
#include <string.h>

#ifdef WIFI_MOCK
extern const wifi_drv_t mock_wifi_drv;            /* wifimock.c: a pretend card, for trying the screens in an emulator */
#endif

/* The drivers this OS has, in the order they are tried. A new chip family = one new file with its wifi_drv_t, and a line here. */
static const wifi_drv_t *const drivers[] = {
    &iwl_wifi_drv,                                /* Intel Centrino Ultimate-N 6300, Advanced-N 6200 */
#ifdef WIFI_MOCK
    &mock_wifi_drv,
#endif
};
#define NDRIVERS ((int)(sizeof drivers / sizeof drivers[0]))

const wifi_drv_t *wifi_drv;                       /* the driver that runs the chip */

static wifi_hw_t hw[WD_MAX_HW];
static int nhw;
static char summary[160];

static void hex4(char *o, u16 v){ const char *h = "0123456789abcdef"; for(int i = 0; i < 4; i++) o[i] = h[(v >> (12 - 4 * i)) & 15]; o[4] = 0; }

static void append(char *o, u32 cap, const char *s){
    u32 l = (u32)strlen(o);
    while(*s && l + 1 < cap) o[l++] = *s++;
    o[l] = 0;
}

static const wifi_drv_t *claim(u16 vendor, u16 device){
    for(int i = 0; i < NDRIVERS; i++) if(drivers[i]->match && drivers[i]->match(vendor, device)) return drivers[i];
    return 0;
}

/* "Intel Centrino Ultimate-N 6300 (8086:422b)", or "Realtek wireless card (10ec:8176)" */
static void describe(char *out, u32 cap, const wifi_drv_t *d, u16 vendor, u16 device){
    const char *chip = d && d->chip_name ? d->chip_name(vendor, device) : 0;
    out[0] = 0;
    if(chip) append(out, cap, chip);
    else {
        const char *v = wireless_vendor(vendor);
        if(v){ append(out, cap, v); append(out, cap, " "); }
        append(out, cap, "wireless card");
    }
    char id[16] = " (";
    hex4(id + 2, vendor); id[6] = ':'; hex4(id + 7, device); id[11] = ')'; id[12] = 0;
    append(out, cap, id);
}

void wifidrv_detect(void){
    nhw = 0;
    for(int i = 0; i < pci_count() && nhw < WD_MAX_HW; i++){
        pci_dev_t *p = pci_get(i);
        /* "other network controller" is what Wi-Fi cards report; class 0D is "wireless" */
        int is_wifi = (p->class_code == 0x02 && p->subclass == 0x80) ||
                      (p->class_code == 0x0D && (p->subclass == 0x20 || p->subclass == 0x21 || p->subclass == 0x80));
        const wifi_drv_t *d = claim(p->vendor, p->device);
        if(!is_wifi && !d) continue;
        wifi_hw_t *h = &hw[nhw++];
        h->vendor = p->vendor; h->device = p->device; h->drv = d;
        describe(h->name, sizeof h->name, d, p->vendor, p->device);
        if(d) console_printf("[wifi] found %s: driver \"%s\"\n", h->name, d->name);
        else console_printf("[wifi] found %s: this OS has no driver for it yet\n", h->name);
    }
#ifdef WIFI_MOCK
    if(!nhw){                                                   /* an emulator has no Wi-Fi chip: pretend there is one (make WIFI_MOCK=1) */
        wifi_hw_t *h = &hw[nhw++];
        h->vendor = 0x1234; h->device = 0x7777; h->drv = claim(0x1234, 0x7777);
        describe(h->name, sizeof h->name, h->drv, 0x1234, 0x7777);
        console_printf("[wifi] found %s: driver \"%s\"\n", h->name, h->drv->name);
    }
#endif
    if(!nhw) console_puts("[wifi] no Wi-Fi card found\n");
}

int wifidrv_attach(void){
    for(int i = 0; i < nhw; i++){
        const wifi_drv_t *d = hw[i].drv;
        if(!d || wifi_drv) continue;
        int rc = d->probe();
        if(d->state() >= WD_FOUND) wifi_drv = d;              /* even a chip that could not be read: its state says why */
        if(rc == 0) return 0;
    }
    return -1;
}

int wifidrv_count(void){ return nhw; }
const wifi_hw_t *wifidrv_hw(int i){ return i >= 0 && i < nhw ? &hw[i] : 0; }
const wifi_drv_t *wifidrv_active(void){ return wifi_drv; }
int wifidrv_state(void){ return wifi_drv ? wifi_drv->state() : WD_NONE; }
const u8 *wifidrv_mac(void){ static const u8 z[6]; return wifi_drv ? wifi_drv->mac() : z; }

const char *wifidrv_summary(void){
    summary[0] = 0;
    if(!nhw) return summary;
    const wifi_hw_t *h = &hw[0];
    append(summary, sizeof summary, h->name);
    append(summary, sizeof summary, ": ");
    if(!h->drv){ append(summary, sizeof summary, "no driver for this chip yet"); return summary; }
    int st = wifi_drv ? wifi_drv->state() : WD_NONE;
    const char *miss = wifi_drv && wifi_drv->missing ? wifi_drv->missing() : 0;
    if(st >= WD_RUNNING) append(summary, sizeof summary, "driver running");
    else if(st == WD_READY) append(summary, sizeof summary, miss ? "driver ready, but " : "driver ready");
    else if(st == WD_FOUND) append(summary, sizeof summary, "found, but its driver could not read it (type: dmesg iwl)");
    else append(summary, sizeof summary, "driver did not start (type: hw)");
    if(st == WD_READY && miss) append(summary, sizeof summary, miss);
    return summary;
}

int wifidrv_listed(char *out, u32 cap){
    out[0] = 0;
    for(int i = 0; i < NDRIVERS; i++){
        append(out, cap, drivers[i]->name);
        append(out, cap, ": ");
        append(out, cap, drivers[i]->chips);
        append(out, cap, "\n");
    }
    return NDRIVERS;
}
