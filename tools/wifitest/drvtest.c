/* drvtest.c — the Wi-Fi driver table and the hardware detection (src/kernel/net/wifidrv.c, wireless.c) on the PC, against a made-up PCI list
 * and a made-up Intel driver entry. Build and run:  tools/wifitest/run.sh */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include "amdroid/types.h"
#include "amdroid/pci.h"
#include "amdroid/wifidrv.h"
#include "amdroid/wireless.h"

void console_printf(const char *fmt, ...){ if(!getenv("QUIET")){ va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); } }
void console_puts(const char *s){ if(!getenv("QUIET")) fputs(s, stdout); }

static pci_dev_t devs[4]; static int ndevs;
int pci_count(void){ return ndevs; }
pci_dev_t *pci_get(int i){ return i >= 0 && i < ndevs ? &devs[i] : 0; }
static void add(u16 v, u16 d, u8 cls, u8 sub){ devs[ndevs].vendor = v; devs[ndevs].device = d; devs[ndevs].class_code = cls; devs[ndevs].subclass = sub; ndevs++; }

/* the Intel driver's entry, made up: it handles 8086:422b */
static int probed, st, no_fw;
static int m(u16 v, u16 d){ return v == 0x8086 && d == 0x422b; }
static const char *cn(u16 v, u16 d){ (void)v; (void)d; return "Intel Centrino Ultimate-N 6300"; }
static int pr(void){ probed++; st = WD_READY; return 0; }
static int gst(void){ return st; }
static const char *miss(void){ return no_fw ? "the firmware file is missing" : 0; }
const wifi_drv_t iwl_wifi_drv = { .name = "Intel Wi-Fi, 6000 series", .chips = "Centrino Ultimate-N 6300, Advanced-N 6200", .match = m, .chip_name = cn, .probe = pr, .state = gst, .missing = miss };

static int fails, checks;
#define CHECK(c, ...) do { checks++; if(!(c)){ fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

int main(void){
    /* a laptop: the cable card (not Wi-Fi), the Intel Wi-Fi card, and a Realtek card the OS has no driver for */
    add(0x8086, 0x1502, 0x02, 0x00);
    add(0x8086, 0x422b, 0x02, 0x80);
    add(0x10ec, 0x8176, 0x02, 0x80);
    wireless_scan_pci();
    CHECK(wifidrv_count() == 2, "two Wi-Fi chips found, the cable card is not one (%d)", wifidrv_count());
    const wifi_hw_t *a = wifidrv_hw(0), *b = wifidrv_hw(1);
    CHECK(a && !strcmp(a->name, "Intel Centrino Ultimate-N 6300 (8086:422b)") && a->drv == &iwl_wifi_drv, "the Intel chip: named, and claimed by its driver (%s)", a ? a->name : "-");
    CHECK(b && !strcmp(b->name, "Realtek wireless card (10ec:8176)") && b->drv == 0, "the Realtek chip: found, no driver (%s)", b ? b->name : "-");
    CHECK(!strcmp(wireless_wifi(), a->name), "the first chip is what the network app shows (%s)", wireless_wifi());
    CHECK(strstr(wifidrv_summary(), "did not start"), "before the driver ran: it did not start (%s)", wifidrv_summary());

    CHECK(wifidrv_attach() == 0 && probed == 1 && wifi_drv == &iwl_wifi_drv, "the driver sets its chip up (%d)", probed);
    CHECK(wifidrv_state() == WD_READY && !strcmp(wifidrv_summary(), "Intel Centrino Ultimate-N 6300 (8086:422b): driver ready"), "ready (%s)", wifidrv_summary());
    CHECK(wifidrv_attach() == -1 && probed == 1, "a second attach does nothing");
    no_fw = 1;
    CHECK(strstr(wifidrv_summary(), "driver ready, but the firmware file is missing"), "a missing firmware is said (%s)", wifidrv_summary());
    no_fw = 0; st = WD_RUNNING;
    CHECK(strstr(wifidrv_summary(), "driver running"), "running (%s)", wifidrv_summary());
    char l[300]; int n = wifidrv_listed(l, sizeof l);
    CHECK(n >= 1 && strstr(l, "Intel Wi-Fi, 6000 series: Centrino Ultimate-N 6300"), "the driver list names the Intel driver (%s)", l);

    /* only a chip nobody has a driver for */
    ndevs = 0; wifi_drv = 0; st = 0;
    add(0x10ec, 0x8176, 0x02, 0x80);
    wireless_scan_pci();
    CHECK(wifidrv_count() == 1 && wifidrv_attach() == -1 && wifi_drv == 0 && wifidrv_state() == WD_NONE, "no driver: nothing attached");
    CHECK(!strcmp(wifidrv_summary(), "Realtek wireless card (10ec:8176): no driver for this chip yet"), "and it says so (%s)", wifidrv_summary());

    /* no Wi-Fi at all */
    ndevs = 0; add(0x8086, 0x1502, 0x02, 0x00);
    wireless_scan_pci();
    CHECK(wifidrv_count() == 0 && wifidrv_summary()[0] == 0, "no Wi-Fi card: nothing to say");

    /* a chip with an odd class that a driver claims by its ID */
    ndevs = 0; wifi_drv = 0; st = 0; add(0x8086, 0x422b, 0x06, 0x80);
    wireless_scan_pci();
    CHECK(wifidrv_count() == 1 && wifidrv_hw(0)->drv == &iwl_wifi_drv, "claimed by ID even when the PCI class is odd");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
