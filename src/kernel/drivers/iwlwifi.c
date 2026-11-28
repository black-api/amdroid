/* iwlwifi.c — Intel Wi-Fi (6000-series) driver foundation. See include/amdroid/iwlwifi.h.
 *
 * STATUS: attach + MMIO + HW-rev + APM power-up. NOT YET: firmware upload, DMA rings, host
 * commands, scan/auth/assoc, the 4-way handshake wiring (the crypto for that is done — see
 * wpacrypto.h / ieee80211.h). This touches real hardware and QEMU can't emulate it, so it is
 * developed on the actual Dell. Every wait here has a timeout: a probe can fail but never hang.
 */
#include "amdroid/iwlwifi.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include <string.h>

/* ---- CSR registers (iwl-csr.h) ---- */
#define CSR_HW_IF_CONFIG_REG  0x000
#define CSR_INT               0x008
#define CSR_INT_MASK          0x00c
#define CSR_RESET             0x020
#define CSR_GP_CNTRL          0x024
#define CSR_HW_REV            0x028
#define CSR_GIO_CHICKEN_BITS  0x100

#define CSR_GP_CNTRL_INIT_DONE        0x00000004
#define CSR_GP_CNTRL_MAC_ACCESS_REQ   0x00000008
#define CSR_GP_CNTRL_MAC_CLOCK_READY  0x00000001
#define CSR_GP_CNTRL_GOING_TO_SLEEP   0x00000010

#define CSR_RESET_SW_RESET            0x00000080
#define CSR_RESET_STOP_MASTER         0x00000200
#define CSR_RESET_MASTER_DISABLED     0x00000100

#define CSR_GIO_CHICKEN_L1A_NO_L0S_RX 0x00800000

#define CSR_HW_IF_CONFIG_PREPARE      0x08000000
#define CSR_HW_IF_CONFIG_PREPARE_DONE 0x02000000
#define CSR_HW_IF_CONFIG_NIC_READY    0x00400000

/* PRPH indirect register window */
#define HBUS_TARG_PRPH_WADDR  0x444
#define HBUS_TARG_PRPH_RADDR  0x448
#define HBUS_TARG_PRPH_WDAT   0x44c
#define HBUS_TARG_PRPH_RDAT   0x450

/* APMG (power/clock, via PRPH) */
#define APMG_CLK_EN_REG       0x3000
#define APMG_PS_CTRL_REG      0x300c
#define APMG_PCIDEV_STT_REG   0x3010
#define APMG_CLK_VAL_DMA_CLK_RQT       0x00000200
#define APMG_PS_CTRL_VAL_RESET_REQ     0x04000000
#define APMG_PCIDEV_STT_VAL_L1_ACT_DIS 0x00000800

/* 6000-series PCI device IDs (includes the Ultimate-N 6300, 8086:422b) */
static const u16 iwl6000_ids[] = {
    0x422b, 0x422c, 0x4238, 0x4239,      /* 6000 / 6000g2 */
    0x0082, 0x0085, 0x008a, 0x008b,      /* 6005 */
    0x0083, 0x0084, 0x0086, 0x0087,      /* 6050 / 6150 */
    0x0890, 0x0891, 0x088e, 0x088f,      /* 2000 / 6030 */
};

static volatile u8 *mmio = 0;

static inline void wr(u32 off, u32 v){ *(volatile u32 *)(mmio + off) = v; }
static inline u32  rd(u32 off){ return *(volatile u32 *)(mmio + off); }
static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80" :: "a"(0)); }

static u32  prph_read(u32 a){ wr(HBUS_TARG_PRPH_RADDR, (a & 0x000FFFFF) | (3u << 24)); return rd(HBUS_TARG_PRPH_RDAT); }
static void prph_write(u32 a, u32 v){ wr(HBUS_TARG_PRPH_WADDR, (a & 0x000FFFFF) | (3u << 24)); wr(HBUS_TARG_PRPH_WDAT, v); }
static void prph_set(u32 a, u32 m){ prph_write(a, prph_read(a) | m); }
static void prph_clr(u32 a, u32 m){ prph_write(a, prph_read(a) & ~m); }

static void h8(char *o, u32 v){ const char *h = "0123456789abcdef"; for(int i = 0; i < 8; i++) o[i] = h[(v >> (28 - 4*i)) & 15]; o[8] = 0; }

/* Wait until (rd(reg) & mask) == want, up to ~timeout_us. Returns 0 on success, -1 on timeout. */
static int poll(u32 reg, u32 mask, u32 want, u32 timeout_us){
    for(u32 t = 0; t < timeout_us; t += 10){ if((rd(reg) & mask) == want) return 0; udelay(10); }
    return -1;
}

/* Ask the card to let the host drive it (iwl_pcie_prepare_card_hw). */
static int prepare_card(void){
    if((rd(CSR_HW_IF_CONFIG_REG) & CSR_HW_IF_CONFIG_NIC_READY)) return 0;
    wr(CSR_HW_IF_CONFIG_REG, rd(CSR_HW_IF_CONFIG_REG) | CSR_HW_IF_CONFIG_PREPARE);
    for(int tries = 0; tries < 10; tries++){
        if(poll(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_PREPARE_DONE, CSR_HW_IF_CONFIG_PREPARE_DONE, 2000) == 0){
            wr(CSR_HW_IF_CONFIG_REG, rd(CSR_HW_IF_CONFIG_REG) | CSR_HW_IF_CONFIG_NIC_READY);
            if(poll(CSR_HW_IF_CONFIG_REG, CSR_HW_IF_CONFIG_NIC_READY, CSR_HW_IF_CONFIG_NIC_READY, 15000) == 0) return 0;
        }
        timer_sleep(1);
    }
    return -1;
}

/* Power up the device's clocks/power (iwl_pcie_apm_init), 6000-series flavour. */
static int apm_init(void){
    wr(CSR_GIO_CHICKEN_BITS, rd(CSR_GIO_CHICKEN_BITS) | CSR_GIO_CHICKEN_L1A_NO_L0S_RX);
    wr(CSR_GP_CNTRL, rd(CSR_GP_CNTRL) | CSR_GP_CNTRL_INIT_DONE);
    wr(CSR_GP_CNTRL, rd(CSR_GP_CNTRL) | CSR_GP_CNTRL_MAC_ACCESS_REQ);
    /* wait for the MAC clock (not while the device is going to sleep) */
    if(poll(CSR_GP_CNTRL, CSR_GP_CNTRL_MAC_CLOCK_READY | CSR_GP_CNTRL_GOING_TO_SLEEP,
            CSR_GP_CNTRL_MAC_CLOCK_READY, 15000) != 0) return -1;
    /* enable the DMA/bus clock and disable L1 while active (via the PRPH/APMG window) */
    prph_write(APMG_CLK_EN_REG, APMG_CLK_VAL_DMA_CLK_RQT);
    udelay(20);
    prph_set(APMG_PCIDEV_STT_REG, APMG_PCIDEV_STT_VAL_L1_ACT_DIS);
    prph_clr(APMG_PS_CTRL_REG, APMG_PS_CTRL_VAL_RESET_REQ);
    return 0;
}

int iwlwifi_probe(void){
    pci_dev_t *d = 0;
    for(u32 i = 0; i < sizeof iwl6000_ids / sizeof iwl6000_ids[0] && !d; i++)
        d = pci_find(0x8086, iwl6000_ids[i]);
    if(!d) return -1;                                   /* no supported Intel Wi-Fi card */

    pci_enable(d);                                      /* bus master + memory space */
    u64 base = pci_bar_base(d, 0);
    if(!base){ console_puts("[iwlwifi] no MMIO BAR\n"); return -1; }
    vmm_map_region(base, base, 0x2000);
    mmio = (volatile u8 *)(unsigned long)base;

    char hx[9]; h8(hx, rd(CSR_HW_REV));
    console_puts("[iwlwifi] Intel 6000-series found, HW_REV=0x");
    console_puts(hx); console_puts("\n");

    if(prepare_card() != 0){ console_puts("[iwlwifi] card not ready (RF-kill switch? needs the real NIC)\n"); return -1; }
    if(apm_init() != 0){ console_puts("[iwlwifi] power-up (APM) timed out\n"); return -1; }
    console_puts("[iwlwifi] powered up (APM ok)\n");

    /* Firmware: parse the embedded iwlwifi-6000g2b ucode if one was linked in (weak symbols, so the
     * build works with or without the blob). Uploading it (DMA INIT then RUNTIME, start) is the next
     * on-the-Dell step, as are the RX/TX + command DMA rings, OTP/EEPROM MAC read, and scan/assoc +
     * the WPA2 4-way handshake (which is already done in wpacrypto/ieee80211/wpa_sm/ccmp). */
    extern const u8  iwlwifi_fw[]    __attribute__((weak));
    extern const u32 iwlwifi_fw_size __attribute__((weak));
    if(&iwlwifi_fw_size && iwlwifi_fw_size){
        iwl_fw_t fw;
        if(iwl_fw_parse(iwlwifi_fw, iwlwifi_fw_size, &fw) == 0){
            char a[9], b[9]; h8(a, fw.inst_len); h8(b, fw.data_len);
            console_puts("[iwlwifi] firmware '"); console_puts(fw.version);
            console_puts("': inst=0x"); console_puts(a); console_puts(" data=0x"); console_puts(b); console_puts("\n");
            console_puts("[iwlwifi] firmware parsed OK; DMA upload is the next on-hardware step\n");
        } else {
            console_puts("[iwlwifi] firmware image invalid (not a TLV ucode)\n");
        }
    } else {
        console_puts("[iwlwifi] no firmware blob embedded (add iwlwifi-6000g2b-6.ucode to boot it)\n");
    }
    return 0;
}
