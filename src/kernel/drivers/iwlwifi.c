/* iwlwifi.c — Intel Wi-Fi, 6000 series (Centrino Ultimate-N 6300 = 8086:422b, Advanced-N 6200). See include/amdroid/iwlwifi.h.
 *
 * This card runs a firmware ("ucode") that the host loads and then talks to through host commands in a DMA ring (the
 * "DVM" API). The order of things, as the hardware wants it:
 *   1. prepare the card (NIC_READY), reset it, power its clocks (APM);
 *   2. read the card's OTP/EEPROM: MAC address and radio configuration;
 *   3. for each of the two firmware images, INIT (calibrates the radio) then RUNTIME (the one that does Wi-Fi):
 *      power up again, set the radio config bits, set up the RX ring and the TX/command rings, copy the image into the
 *      card's memory through the "service" DMA channel, release the CPU reset, wait for the ALIVE notification;
 *   4. after ALIVE: tell the scheduler where the rings are, switch the queues on, send the calibration results.
 * Everything is polled: no interrupts. Every wait has a timeout, and every step says what it did ("dmesg iwl"), because
 * this runs on a laptop where nothing but the screen can tell us what happened. It could not be tested in QEMU. */
#include "amdroid/iwlwifi.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/pmm.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include "amdroid/fat32.h"
#include <string.h>

#define WLOG(fmt, ...) console_printf("[iwl] " fmt "\n", ##__VA_ARGS__)

/* ---- CSR registers (BAR 0) ---- */
#define CSR_HW_IF_CONFIG   0x000
#define CSR_INT_COALESCING 0x004
#define CSR_INT            0x008
#define CSR_INT_MASK       0x00c
#define CSR_FH_INT_STATUS  0x010
#define CSR_RESET          0x020
#define CSR_GP_CNTRL       0x024
#define CSR_HW_REV         0x028
#define CSR_EEPROM_REG     0x02c
#define CSR_EEPROM_GP      0x030
#define CSR_OTP_GP_REG     0x034
#define CSR_GIO_REG        0x03c
#define CSR_GP_DRIVER      0x050
#define CSR_UCODE_DRV_GP1_CLR 0x05c
#define CSR_MBOX_SET_REG   0x088
#define CSR_GIO_CHICKEN    0x100
#define CSR_DBG_HPET_MEM   0x240
#define CSR_DBG_LINK_PWR   0x250
#define HBUS_MEM_RADDR     0x40c
#define HBUS_MEM_WADDR     0x410
#define HBUS_MEM_WDAT      0x418
#define HBUS_MEM_RDAT      0x41c
#define HBUS_PRPH_WADDR    0x444
#define HBUS_PRPH_RADDR    0x448
#define HBUS_PRPH_WDAT     0x44c
#define HBUS_PRPH_RDAT     0x450
#define HBUS_TARG_WRPTR    0x460

#define HWIF_MAC_SI        0x00000100
#define HWIF_RADIO_SI      0x00000200
#define HWIF_HAP_WAKE_L1A  0x00080000
#define HWIF_EEPROM_SEM    0x00200000
#define HWIF_NIC_READY     0x00400000
#define HWIF_PREPARE       0x08000000

#define GP_CLOCK_READY     0x00000001
#define GP_INIT_DONE       0x00000004
#define GP_MAC_ACCESS_REQ  0x00000008
#define GP_GOING_TO_SLEEP  0x00000010
#define GP_HW_RFKILL_SW    0x08000000      /* set: the radio switch is ON */

#define RESET_SW_RESET     0x00000080
#define RESET_MASTER_DIS   0x00000100
#define RESET_STOP_MASTER  0x00000200
#define LINK_PWR_DISABLED  0x80000000

#define CHICKEN_DIS_L0S_EXIT 0x20000000
#define CHICKEN_L1A_NO_L0S_RX 0x00800000
#define HPET_MEM_VAL       0xFFFF0000
#define GIO_L0S_DISABLED   0x00000002

#define INT_BIT_FH_TX      (1u << 27)
#define INT_BIT_SW_ERR     (1u << 25)
#define INT_BIT_HW_ERR     (1u << 29)
#define FH_INT_TX_MASK     0x00000003

#define OTP_DEVICE_SELECT  0x00010000
#define OTP_ECC_CORR       0x00100000
#define OTP_ECC_UNCORR     0x00200000
#define EEPROM_GP_IF_OWNER 0x00000180

/* ---- peripheral registers (through the PRPH window) ---- */
#define APMG_CLK_EN        0x3004
#define APMG_CLK_DIS       0x3008
#define APMG_PS_CTRL       0x300c
#define APMG_PCIDEV_STT    0x3010
#define APMG_RTC_INT_STT   0x301c
#define APMG_CLK_DMA_RQT   0x00000200
#define APMG_PS_RESET_REQ  0x04000000
#define APMG_PS_MSK_PWR_SRC 0x03000000
#define APMG_STT_L1_ACT_DIS 0x00000800
#define APMG_RTC_RFKILL    0x10000000

#define SCD_BASE           0x2c00
#define SCD_SRAM_BASE_ADDR (SCD_BASE + 0x00)
#define SCD_DRAM_BASE_ADDR (SCD_BASE + 0x08)
#define SCD_TXFACT         (SCD_BASE + 0x10)
#define SCD_QUEUECHAIN_SEL (SCD_BASE + 0xe8)
#define SCD_CHAINEXT_EN    (SCD_BASE + 0x244)
#define SCD_AGGR_SEL       (SCD_BASE + 0x248)
#define SCD_GP_CTRL        (SCD_BASE + 0x1a8)
#define SCD_QUEUE_RDPTR(q) (SCD_BASE + 0x68 + (q) * 4)
#define SCD_QUEUE_STATUS(q) (SCD_BASE + 0x10c + (q) * 4)
#define SCD_CONTEXT_MEM    0x600           /* in the scheduler's SRAM: queue contexts, 8 bytes each */
#define SCD_TRANS_TBL_END  0x808

/* ---- flow-handler (FH) registers ---- */
#define FH_KW_MEM_ADDR       0x197c
#define FH_CBBC_0_15(q)      (0x19d0 + 4 * (q))
#define FH_CBBC_16_19(q)     (0x1bf0 + 4 * ((q) - 16))
#define FH_RSCSR_STTS_WPTR   0x1bc0
#define FH_RSCSR_RBDCB_BASE  0x1bc4
#define FH_RSCSR_WPTR        0x1bc8
#define FH_RSCSR_RDPTR       0x1bcc
#define FH_RCSR_CONFIG       0x1c00
#define FH_RCSR_RBDCB_WPTR   0x1c08
#define FH_RCSR_FLUSH_RB_REQ 0x1c10
#define FH_RSSR_RX_STATUS    0x1c44
#define FH_TFDIB_CTRL0(c)    (0x1900 + 8 * (c))
#define FH_TFDIB_CTRL1(c)    (0x1900 + 8 * (c) + 4)
#define FH_TCSR_CONFIG(c)    (0x1d00 + 0x20 * (c))
#define FH_TCSR_BUF_STS(c)   (0x1d00 + 0x20 * (c) + 8)
#define FH_SRVC_SRAM_ADDR(c) (0x19c8 + ((c) - 9) * 4)
#define FH_TSSR_TX_STATUS    0x1eb0
#define FH_TX_CHICKEN        0x1e98
#define FH_SRVC_CHNL         9

#define RX_RING_SIZE   256
#define RX_FILL        64             /* receive buffers posted to the card (a multiple of 8) */
#define NUM_QUEUES     20
#define CMD_QUEUE      4
#define CMD_FIFO       7
#define CMD_SLOTS      32
#define CMD_SLOT_SIZE  2048                  /* a scan command with its probe request and channel list is about 1.3 KB */
#define TFD_SIZE       128
#define TFD_RING_BYTES (256 * TFD_SIZE)

/* commands and notifications (DVM API) */
#define REPLY_ALIVE            0x01
#define REPLY_ERROR            0x02
#define COEX_PRIORITY_TABLE_CMD 0x5a
#define CALIBRATION_CFG_CMD    0x65
#define CALIBRATION_RES_NTF    0x66
#define CALIBRATION_COMPLETE_NTF 0x67
#define TX_ANT_CONFIGURATION_CMD 0x98
#define REPLY_PHY_CALIBRATION_CMD 0xb0
#define PHY_CALIBRATE_CRYSTAL_FRQ 15
#define REPLY_RXON             0x10
#define REPLY_QOS_PARAM        0x13
#define REPLY_RXON_TIMING      0x14
#define REPLY_ADD_STA          0x18
#define REPLY_TX               0x1c
#define POWER_TABLE_CMD        0x77
#define SENSITIVITY_CMD       0xa8
#define REPLY_SCAN_CMD         0x80
#define SCAN_START_NTF         0x82
#define SCAN_RESULTS_NTF       0x83
#define SCAN_COMPLETE_NTF      0x84
#define REPLY_TX_POWER_DBM_CMD 0x95
#define REPLY_RX_PHY_CMD       0xc0
#define REPLY_RX_MPDU_CMD      0xc1

static const u16 ids_6000[]  = { 0x422b, 0x4238 };          /* Ultimate-N 6300 and the 6000 3x3 AGN */
static const u16 ids_6000i[] = { 0x422c, 0x4239 };          /* Advanced-N 6200 (internal PA) */

extern const u8 iwl_fw_start[] __attribute__((weak));       /* the firmware, linked in when it was available at build time */
extern const u8 iwl_fw_end[] __attribute__((weak));

/* the RXON command: what the card should listen to (50 bytes) */
typedef struct __attribute__((packed)) {
    u8 node[6]; u16 r1; u8 bssid[6]; u16 r2; u8 wlap[6]; u16 r3;
    u8 dev_type, air; u16 rx_chain; u8 ofdm_basic, cck_basic; u16 assoc_id;
    u32 flags, filter; u16 channel; u8 ht1, ht2, ht3, r5; u16 acq, r6;
} rxon_t;

#define TX_SLOTS 32                              /* frames in flight per TX queue */
#define TX_BUF   2048

typedef struct {
    int state;                                  /* iwlwifi_state() */
    int is_6000i;
    pci_dev_t *pci;
    volatile u8 *mm;
    u16 devid;
    u32 hw_rev;
    u8  mac[6];
    u8  radio_type, radio_step, radio_dash, tx_ant, rx_ant;
    u16 sku, nvm_ver;
    u16 xtal[2];
    int rfkill_off;                             /* the radio switch is on */
    int force;                                  /* start the firmware even though the switch reads off */
    iwl_fw_t fw;
    int fw_ok;
    int fw_disk;                                /* the firmware was read from the data disk (it was not built in) */
    const char *fw_bad;                         /* why the file on the disk could not be used (0: there is none, or it is fine) */
    /* RX */
    u32 *rbd;                                   /* the ring of buffer descriptors */
    u8  *stts;                                  /* status written by the card */
    u8  *rb[RX_FILL];
    u16 slot_rb[RX_RING_SIZE];                  /* which buffer sits in which ring slot */
    u32 rx_read, rx_write, rx_hw_write;
    /* TX */
    u8  *bc;                                    /* scheduler byte-count tables */
    u8  *kw;                                    /* "keep warm" page */
    u8  *tfd[NUM_QUEUES];                       /* TFD rings (shared dummy for the queues not used) */
    u8  *cmdbuf;                                /* host command buffers */
    u32 tx_write[NUM_QUEUES];
    u32 scd_base;
    /* what the firmware said */
    volatile int alive, alive_valid; u8 alive_subtype; u32 err_table, log_table;
    volatile int calib_done;
    u8  *calib[32]; u32 calib_len[32];          /* calibration results from INIT, replayed to RUNTIME (by op code) */
    /* the 802.11 side */
    iwl_chan_t chan[64]; int nchan; int sku_5g;
    int radio_on;                               /* radio configured (unassociated RXON sent) */
    u8  cur_chan, cur_g5, associated, have_ap; u8 bssid[6]; u16 aid;
    int in_poll;
    iwl_rx_fn rx_fn;
    volatile int scan_busy; u64 scan_deadline;
    u8  phy[64]; int phy_ok;
    u32 rx_good, rx_bad;                         /* frames handed up / dropped for a bad checksum or a card overflow (cumulative) */
    u32 tx_acked, probe_answers; int probing;    /* the radio test: frames the router acknowledged, its answers to our probe request, and whether a test is running */
    u8  *txbuf; int tx_inflight[2];
    int rate_i, succ_run, fail_run;              /* data rate: index into the rate table */
    /* the answer to the command being waited for */
    volatile int want; u8 want_cmd; u16 want_seq; volatile int got; u8 resp[256]; u32 resp_len;
    /* diagnostics: what the card did that we did not expect (read with `dmesg iwl`) */
    int health_dumps, tx_logged, err_irq_seen; u32 unk_seen[8];
} iwl_t;
static iwl_t W;

/* ---- hardware access ---- */
static inline u32  rd(u32 o){ return *(volatile u32 *)(W.mm + o); }
static inline void wr(u32 o, u32 v){ *(volatile u32 *)(W.mm + o) = v; }
static inline void wr8(u32 o, u8 v){ *(volatile u8 *)(W.mm + o) = v; }
static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80" :: "a"(0) : "memory"); }
static void msleep(u32 ms){ if(ms >= 10) timer_sleep(ms); else udelay(ms * 1000); }
static void setb(u32 o, u32 m){ wr(o, rd(o) | m); }
static void clrb(u32 o, u32 m){ wr(o, rd(o) & ~m); }
static inline void barrier(void){ __asm__ volatile("mfence" ::: "memory"); }

/* wait until (rd(reg) & mask) == want; microseconds */
static int poll(u32 reg, u32 mask, u32 want, u32 timeout_us){
    for(u32 t = 0; t <= timeout_us; t += 10){
        if((rd(reg) & mask) == want) return 0;
        udelay(10);
    }
    return -1;
}

/* The card's peripheral registers and its memory only answer while the MAC is awake: ask for that and keep asking. */
static int hold_mac(void){
    setb(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
    return poll(CSR_GP_CNTRL, GP_CLOCK_READY | GP_GOING_TO_SLEEP, GP_CLOCK_READY, 15000);
}
static u32  prph_rd(u32 a){ wr(HBUS_PRPH_RADDR, (a & 0xFFFFF) | (3u << 24)); return rd(HBUS_PRPH_RDAT); }
static void prph_wr(u32 a, u32 v){ wr(HBUS_PRPH_WADDR, (a & 0xFFFFF) | (3u << 24)); wr(HBUS_PRPH_WDAT, v); }
static void prph_set(u32 a, u32 m){ prph_wr(a, prph_rd(a) | m); }
static void prph_clr(u32 a, u32 m){ prph_wr(a, prph_rd(a) & ~m); }
static void mem_wr32(u32 a, u32 v){ wr(HBUS_MEM_WADDR, a); wr(HBUS_MEM_WDAT, v); }
static u32  mem_rd32(u32 a){ wr(0x40C, a); return rd(0x41C); }      /* HBUS_TARG_MEM_RADDR / RDAT */

static u8 *dma_pages(u32 n){ return pmm_alloc_contig(n, 1); }
static u32 phys(const void *p){ return (u32)(unsigned long)p; }

/* ---- bringing the card up and down ---- */
static int hw_ready(void){
    setb(CSR_HW_IF_CONFIG, HWIF_NIC_READY);
    if(poll(CSR_HW_IF_CONFIG, HWIF_NIC_READY, HWIF_NIC_READY, 50) != 0) return -1;
    setb(CSR_MBOX_SET_REG, 1u << 5);                       /* "the OS is alive" */
    return 0;
}
static int prepare_card(void){
    if(hw_ready() == 0) return 0;
    setb(CSR_DBG_LINK_PWR, LINK_PWR_DISABLED);
    msleep(1);
    for(int iter = 0; iter < 6; iter++){
        setb(CSR_HW_IF_CONFIG, HWIF_PREPARE);
        for(u32 t = 0; t < 150000; t += 500){
            if(hw_ready() == 0) return 0;
            udelay(500);
        }
        msleep(25);
    }
    return -1;
}
static void sw_reset(void){ setb(CSR_RESET, RESET_SW_RESET); msleep(6); }

/* power up the card's basic functions (iwl_pcie_apm_init); does not load or start any firmware */
static int apm_init(void){
    setb(CSR_GIO_CHICKEN, CHICKEN_DIS_L0S_EXIT);
    setb(CSR_GIO_CHICKEN, CHICKEN_L1A_NO_L0S_RX);          /* L0s off without touching L1 */
    setb(CSR_DBG_HPET_MEM, HPET_MEM_VAL);                  /* FH wait threshold to the maximum */
    setb(CSR_HW_IF_CONFIG, HWIF_HAP_WAKE_L1A);
    setb(CSR_GIO_REG, GIO_L0S_DISABLED);                   /* L0s is unstable on these cards */
    setb(CSR_GP_CNTRL, GP_INIT_DONE);                      /* D0U -> D0A */
    if(poll(CSR_GP_CNTRL, GP_CLOCK_READY, GP_CLOCK_READY, 25000) != 0){ WLOG("the MAC clock never became ready"); return -1; }
    if(hold_mac() != 0){ WLOG("the MAC would not wake up"); return -1; }
    prph_wr(APMG_CLK_EN, APMG_CLK_DMA_RQT);                /* the DMA clock */
    udelay(20);
    prph_set(APMG_PCIDEV_STT, APMG_STT_L1_ACT_DIS);
    prph_wr(APMG_RTC_INT_STT, APMG_RTC_RFKILL);
    return 0;
}

static void stop_device(void){
    wr(CSR_INT_MASK, 0); wr(CSR_INT, 0xFFFFFFFF); wr(CSR_FH_INT_STATUS, 0xFFFFFFFF);
    if(W.mm && (rd(CSR_GP_CNTRL) & GP_CLOCK_READY)){
        prph_wr(SCD_TXFACT, 0);                            /* TX FIFOs off */
        for(int c = 0; c < 8; c++) wr(FH_TCSR_CONFIG(c), 0);   /* TX DMA channels paused */
        wr(FH_RCSR_CONFIG, 0);                              /* RX DMA off */
        for(u32 t = 0; t < 1000; t++){ if(rd(FH_RSSR_RX_STATUS) & 0x01000000) break; udelay(10); }
        prph_wr(APMG_CLK_DIS, APMG_CLK_DMA_RQT);
        udelay(5);
    }
    clrb(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
    setb(CSR_RESET, RESET_STOP_MASTER);                    /* stop the card's bus mastering */
    poll(CSR_RESET, RESET_MASTER_DIS, RESET_MASTER_DIS, 100);
    sw_reset();
    clrb(CSR_GP_CNTRL, GP_INIT_DONE);
    wr(CSR_INT, 0xFFFFFFFF);
    prepare_card();                                        /* take the card back so nothing else can */
}

static int hw_start(void){
    if(prepare_card() != 0){ WLOG("the card did not become ready (NIC_READY)"); return -1; }
    sw_reset();
    return apm_init();
}

/* ---- the card's OTP / EEPROM ---- */
static int otp_word(u32 addr, u16 *out){
    wr(CSR_EEPROM_REG, (addr << 1) & 0xFFFC);
    if(poll(CSR_EEPROM_REG, 1, 1, 5000) != 0) return -1;
    u32 r = rd(CSR_EEPROM_REG);
    u32 gp = rd(CSR_OTP_GP_REG);
    if(gp & OTP_ECC_UNCORR){ setb(CSR_OTP_GP_REG, OTP_ECC_UNCORR); return -2; }
    if(gp & OTP_ECC_CORR) setb(CSR_OTP_GP_REG, OTP_ECC_CORR);
    *out = (u16)(r >> 16);
    return 0;
}

#define NVM_BYTES 2048
static u8 nvm[NVM_BYTES];

static int read_nvm(void){
    int is_otp = (rd(CSR_OTP_GP_REG) & OTP_DEVICE_SELECT) ? 1 : 0;
    u32 gp = rd(CSR_EEPROM_GP) & 7;
    WLOG("NVM: %s, signature %u", is_otp ? "OTP" : "EEPROM", gp);
    if(is_otp ? gp != 1 : (gp != 2 && gp != 4)){ WLOG("NVM: the card has no valid %s", is_otp ? "OTP" : "EEPROM"); return -1; }

    int got = -1;
    for(int tries = 0; tries < 1000; tries++){
        setb(CSR_HW_IF_CONFIG, HWIF_EEPROM_SEM);
        if(poll(CSR_HW_IF_CONFIG, HWIF_EEPROM_SEM, HWIF_EEPROM_SEM, 10) == 0){ got = 0; break; }
    }
    if(got != 0){ WLOG("NVM: could not take the EEPROM semaphore"); return -1; }

    int rc = 0;
    if(is_otp){
        /* power the OTP block: INIT_DONE and a reset pulse of the power-management block */
        setb(CSR_GP_CNTRL, GP_INIT_DONE);
        poll(CSR_GP_CNTRL, GP_CLOCK_READY, GP_CLOCK_READY, 25000);
        hold_mac();
        prph_set(APMG_PS_CTRL, APMG_PS_RESET_REQ);
        udelay(5);
        prph_clr(APMG_PS_CTRL, APMG_PS_RESET_REQ);
        setb(CSR_DBG_LINK_PWR, LINK_PWR_DISABLED);
        wr(CSR_EEPROM_GP, rd(CSR_EEPROM_GP) & ~EEPROM_GP_IF_OWNER);
        setb(CSR_OTP_GP_REG, OTP_ECC_CORR | OTP_ECC_UNCORR);
    }
    u32 at = 0;
    for(; at < NVM_BYTES && rc == 0; at += 2){
        u16 w = 0;
        if(is_otp){
            rc = otp_word(at, &w);
        } else {
            wr(CSR_EEPROM_REG, (at << 1) & 0xFFFC);
            rc = poll(CSR_EEPROM_REG, 1, 1, 5000);
            w = (u16)(rd(CSR_EEPROM_REG) >> 16);
        }
        if(rc == 0){ nvm[at] = (u8)w; nvm[at + 1] = (u8)(w >> 8); }
    }
    clrb(CSR_HW_IF_CONFIG, HWIF_EEPROM_SEM);
    if(rc != 0){ WLOG("NVM: read failed (%d) at byte %u", rc, at); return -1; }
    return 0;
}

static u16 nvm16(u32 byte){ return (u16)(nvm[byte] | (nvm[byte + 1] << 8)); }

static void parse_nvm(void){
    for(int i = 0; i < 6; i++) W.mac[i] = nvm[0x2A + i];           /* word 0x15 */
    u16 rc = nvm16(2 * 0x48);                                       /* radio configuration */
    W.radio_type = rc & 3; W.radio_step = (rc >> 2) & 3; W.radio_dash = (rc >> 4) & 3;
    W.tx_ant = (rc >> 8) & 0xF; W.rx_ant = (rc >> 12) & 0xF;
    W.sku = nvm16(2 * 0x45);
    W.nvm_ver = nvm16(2 * 0x44);
    u32 calib = 2u * nvm16(2 * 0x67);                               /* the calibration section is reached through a link */
    if(2 * 0x128 + calib + 4 <= NVM_BYTES){
        W.xtal[0] = nvm16(2 * 0x128 + calib);
        W.xtal[1] = nvm16(2 * 0x128 + calib + 2);
    }
    /* the channels the card may use: the regulatory section holds a flag byte and a power byte per channel, band by band */
    u32 reg = 2u * nvm16(2 * 0x66);
    static const u8 b1[] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14 };
    static const u8 b3[] = { 34,36,38,40,42,44,46,48,52,56,60,64 };
    static const u8 b4[] = { 100,104,108,112,116,120,124,128,132,136,140 };
    static const u8 b5[] = { 145,149,153,157,161,165 };
    static const struct { u32 off; const u8 *ch; int n; int g5; } bands[] = {
        { 0x08, b1, 14, 0 }, { 0x42, b3, 12, 1 }, { 0x5C, b4, 11, 1 }, { 0x74, b5, 6, 1 } };
    W.nchan = 0;
    if(reg && reg + 0x90 <= NVM_BYTES){
        for(u32 b = 0; b < sizeof bands / sizeof bands[0]; b++)
            for(int i = 0; i < bands[b].n && W.nchan < 64; i++){
                u8 fl = nvm[reg + bands[b].off + 2 * i];
                if(!(fl & 1)) continue;                              /* not valid here */
                if(bands[b].g5 == 0 && bands[b].ch[i] == 14) continue;   /* channel 14 is for Japan only */
                W.chan[W.nchan].num = bands[b].ch[i]; W.chan[W.nchan].flags = fl; W.chan[W.nchan].g5 = (u8)bands[b].g5; W.nchan++;
            }
    }
    W.sku_5g = (W.sku & 0x20) ? 1 : 0;
}

/* ---- the RX ring ---- */
static int rx_alloc(void){
    if(W.rbd) return 0;
    W.rbd = (u32 *)dma_pages(1);                                    /* 256 descriptors of 4 bytes, 256-byte aligned */
    W.stts = dma_pages(1);
    if(!W.rbd || !W.stts) return -1;
    for(int i = 0; i < RX_FILL; i++){
        W.rb[i] = dma_pages(1);                                     /* 4 KB receive buffers */
        if(!W.rb[i]) return -1;
    }
    return 0;
}

static void rx_init(void){
    memset(W.rbd, 0, 1024);
    memset(W.stts, 0, 16);
    for(int i = 0; i < RX_FILL; i++){
        memset(W.rb[i], 0, 4096);
        W.slot_rb[i] = (u16)i;
        W.rbd[i] = phys(W.rb[i]) >> 8;
    }
    W.rx_read = 0; W.rx_write = RX_FILL; W.rx_hw_write = 0;
    barrier();
    wr(FH_RCSR_CONFIG, 0);                                          /* stop RX DMA and reset the pointers */
    wr(FH_RCSR_RBDCB_WPTR, 0);
    wr(FH_RCSR_FLUSH_RB_REQ, 0);
    wr(FH_RSCSR_RDPTR, 0);
    wr(FH_RSCSR_WPTR, 0);
    wr(FH_RSCSR_RBDCB_BASE, phys(W.rbd) >> 8);                      /* where the descriptors are */
    wr(FH_RSCSR_STTS_WPTR, phys(W.stts) >> 4);                      /* where the card writes its status */
    wr(FH_RCSR_CONFIG, 0x80000000u | 0x4 | 0x1000 | (0x11u << 4) | (8u << 20));   /* enable, ignore RXF empty, host IRQ, 4K buffers, 256 descriptors */
    wr8(CSR_INT_COALESCING, 0x40);
    W.rx_hw_write = RX_FILL;
    wr(FH_RSCSR_WPTR, W.rx_hw_write);                               /* post the buffers */
}

/* ---- TX queues and the command queue ---- */
static int tx_alloc(void){
    if(W.bc) return 0;
    W.bc = dma_pages(4);                                            /* 20 queues x 320 x 2 bytes, 1 KB aligned */
    W.kw = dma_pages(1);
    W.cmdbuf = dma_pages(CMD_SLOTS * CMD_SLOT_SIZE / 4096);
    u8 *dummy = 0;
    for(int q = 0; q < NUM_QUEUES; q++){
        if(q <= 3 || q == CMD_QUEUE){
            W.tfd[q] = dma_pages(TFD_RING_BYTES / 4096);
        } else {
            if(!dummy) dummy = dma_pages(TFD_RING_BYTES / 4096);
            W.tfd[q] = dummy;                                       /* queues that are not used share one empty ring */
        }
        if(!W.tfd[q]) return -1;
    }
    W.txbuf = dma_pages(2 * TX_SLOTS * TX_BUF / 4096);                /* frames waiting for the card: queue 0 (management) and queue 2 (data) */
    return (W.bc && W.kw && W.cmdbuf && W.txbuf) ? 0 : -1;
}

static void tx_init(void){
    prph_wr(SCD_TXFACT, 0);                                         /* all TX FIFOs off while we set up */
    wr(FH_KW_MEM_ADDR, phys(W.kw) >> 4);
    for(int q = 0; q < NUM_QUEUES; q++){
        W.tx_write[q] = 0;
        wr(q < 16 ? FH_CBBC_0_15(q) : FH_CBBC_16_19(q), phys(W.tfd[q]) >> 8);
    }
    prph_set(SCD_GP_CTRL, 1u << 18);                                /* auto-active mode */
}

static void queue_enable(int q, int fifo){
    prph_wr(SCD_QUEUE_STATUS(q), (0u << 3) | (1u << 19));           /* inactive while it is set up */
    if(q != CMD_QUEUE) prph_set(SCD_QUEUECHAIN_SEL, 1u << q);       /* a chain-building queue unless it is the command queue */
    prph_clr(SCD_AGGR_SEL, 1u << q);                                /* no aggregation */
    W.tx_write[q] = 0;
    wr(HBUS_TARG_WRPTR, 0 | ((u32)q << 8));
    prph_wr(SCD_QUEUE_RDPTR(q), 0);
    mem_wr32(W.scd_base + SCD_CONTEXT_MEM + (u32)q * 8, 0);
    mem_wr32(W.scd_base + SCD_CONTEXT_MEM + (u32)q * 8 + 4, 64u | (64u << 16));   /* window and frame limit */
    prph_wr(SCD_QUEUE_STATUS(q), (1u << 3) | ((u32)fifo << 0) | (1u << 4) | 0x017F0000u);   /* active, on this FIFO */
}

/* after ALIVE: the card's scheduler is running; point it at our rings and switch the command queue on */
static int tx_start(void){
    W.scd_base = prph_rd(SCD_SRAM_BASE_ADDR);
    WLOG("scheduler SRAM at 0x%x", W.scd_base);
    for(u32 a = SCD_CONTEXT_MEM; a < SCD_TRANS_TBL_END; a += 4) mem_wr32(W.scd_base + a, 0);
    prph_wr(SCD_DRAM_BASE_ADDR, phys(W.bc) >> 10);
    prph_wr(SCD_CHAINEXT_EN, 0);                                    /* chain extension does not work well */
    queue_enable(CMD_QUEUE, CMD_FIFO);
    prph_wr(SCD_TXFACT, 0xFF);                                      /* all 8 FIFOs on */
    for(int c = 0; c < 8; c++) wr(FH_TCSR_CONFIG(c), 0x80000000u | 0x8);   /* TX DMA channels: enable, credit on */
    wr(FH_TX_CHICKEN, rd(FH_TX_CHICKEN) | 0x2);
    prph_clr(APMG_PCIDEV_STT, APMG_STT_L1_ACT_DIS);
    return 0;
}

/* ---- receiving: notifications and command responses ---- */
static u32 le32(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u16 le16(const u8 *p){ return (u16)(p[0] | (p[1] << 8)); }
static void put16(u8 *p, u32 v){ p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v){ p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

/* the data rates the driver chooses from, fastest first: OFDM 54 48 36 24 18 12 9 6, then (2.4 GHz only) CCK 11 5.5 2 1 */
static const u8  rate_plcp[12] = { 3, 1, 11, 9, 7, 5, 15, 13, 110, 55, 20, 10 };
static const u8  rate_mbps2[12] = { 108, 96, 72, 48, 36, 24, 18, 12, 22, 11, 4, 2 };   /* in half Mbit/s */
static u32 rate_flags_for(int r){ return (u32)rate_plcp[r] | (r >= 8 ? 0x200u : 0u) | 0x4000u; }   /* CCK bit, antenna A */

/* a frame the card received: its PHY report came just before (REPLY_RX_PHY_CMD) */
static void rx_mpdu(const u8 *d, u32 len){
    if(!W.phy_ok || len < 4 + 10) return;
    u32 bc = le16(d);
    if(bc + 8 > len || bc < 10) return;
    u32 st = le32(d + 4 + bc);
    if(!(st & 1) || !(st & 2)){ W.rx_bad++; return; }                  /* bad CRC or FIFO overflow */
    const u8 *nc = W.phy + 20;                                         /* the DSP's own words: AGC and the three receivers' levels */
    u32 w1 = le32(nc + 4), w2 = le32(nc + 8), w3 = le32(nc + 12);
    int agc = (int)((w1 & 0xfe00) >> 9), a = (int)(w2 & 0xff), b = (int)((w2 & 0xff0000) >> 16), c = (int)(w3 & 0xff);
    int mx = a > b ? a : b; if(c > mx) mx = c;
    int rssi = mx - agc - 44;
    W.rx_good++;
    if(W.probing && bc >= 24 && (d[4] & 0xFC) == 0x50 && memcmp(d + 14, W.bssid, 6) == 0) W.probe_answers++;   /* a probe response from the router */
    if(W.rx_fn) W.rx_fn(d + 4, bc, rssi, (u8)le16(W.phy + 18));
}

void iwl_rx_counts(u32 *good, u32 *bad){ *good = W.rx_good; *bad = W.rx_bad; }

static void on_packet(u8 cmd, u16 seq, const u8 *d, u32 len){
    if(W.want && cmd == W.want_cmd && (seq & 0x7FFF) == W.want_seq){
        W.resp_len = len > sizeof W.resp ? (u32)sizeof W.resp : len;
        memcpy(W.resp, d, W.resp_len);
        W.got = 1;
    }
    switch(cmd){
    case REPLY_ALIVE:
        /* ucode minor, major, 2 reserved, sw_rev[8], type, subtype, 2 reserved, log table, error table, timestamp, is_valid */
        if(len >= 32){
            W.alive_subtype = d[13];
            W.log_table = (u32)d[16] | ((u32)d[17] << 8) | ((u32)d[18] << 16) | ((u32)d[19] << 24);
            W.err_table = (u32)d[20] | ((u32)d[21] << 8) | ((u32)d[22] << 16) | ((u32)d[23] << 24);
            u32 valid = (u32)d[28] | ((u32)d[29] << 8) | ((u32)d[30] << 16) | ((u32)d[31] << 24);
            W.alive_valid = valid == 1;
            WLOG("ALIVE from the firmware: version %u.%u, type %u subtype %u, valid %u, error table 0x%x", d[1], d[0], d[12], d[13], valid, W.err_table);
        } else WLOG("ALIVE was only %u bytes long", len);
        W.alive = 1;
        break;
    case CALIBRATION_RES_NTF:
        if(len >= 4 && len <= 512){
            u8 op = d[0] & 31;
            if(!W.calib[op]) W.calib[op] = dma_pages(1);
            if(W.calib[op]){ memcpy(W.calib[op], d, len); W.calib_len[op] = len; }
        }
        break;
    case CALIBRATION_COMPLETE_NTF:
        W.calib_done = 1;
        break;
    case REPLY_RX_PHY_CMD:
        if(len >= 60){ memcpy(W.phy, d, 60); W.phy_ok = 1; }
        break;
    case REPLY_RX_MPDU_CMD:
        rx_mpdu(d, len);
        break;
    case REPLY_SCAN_CMD:
        if(len >= 4) WLOG("the firmware answered the scan command: status %u (1 = started)", le32(d));
        break;
    case SCAN_COMPLETE_NTF:
        W.scan_busy = 0;
        if(len >= 2) WLOG("scan finished: %u channels, status %u", d[0], d[1]);
        break;
    case REPLY_TX:
        if(len >= 36){
            int q = (seq >> 8) & 0x1F, qi = q == 0 ? 0 : 1;
            if(W.tx_inflight[qi] > 0) W.tx_inflight[qi]--;
            u32 status = le32(d + 32) & 0xFF;
            if(status == 1 || status == 2) W.tx_acked++;
            if(W.tx_logged < 60 && !W.probing){                        /* the first frames of a join: did they leave, and were they acknowledged? */
                W.tx_logged++;
                WLOG("tx done, queue %d: status 0x%x (1 = acknowledged), tries %u, rts tries %u, rate 0x%x", q, (u32)(le32(d + 32) & 0xFFFF), d[3], d[2], le32(d + 4));
            }
            if(q == 2){                                                /* the data queue: simple rate control */
                if(status == 1 || status == 2){
                    W.fail_run = 0;
                    if(++W.succ_run >= 24){ W.succ_run = 0; if(W.rate_i > 0) W.rate_i--; }
                } else {
                    W.succ_run = 0;
                    if(++W.fail_run >= 2){ W.fail_run = 0; if(W.rate_i < (W.cur_g5 ? 7 : 11)) W.rate_i++; }
                }
            }
        }
        break;
    case REPLY_ERROR:
        WLOG("the firmware reported an error (%u bytes)", len);
        break;
    default:
        if(!(W.unk_seen[cmd >> 5] & (1u << (cmd & 31)))){            /* say once what we did not expect (it may explain a stuck command) */
            W.unk_seen[cmd >> 5] |= 1u << (cmd & 31);
            WLOG("firmware message 0x%x (%u bytes), not handled", cmd, len);
        }
        break;
    }
}

static int rx_poll(void){
    if(!W.stts || W.in_poll) return 0;                                /* never re-enter */
    W.in_poll = 1;
    barrier();                                                       /* the card writes the status and the frames by DMA */
    volatile u8 *st = W.stts;
    u32 closed = (u32)(st[0] | (st[1] << 8)) & 0xFF;
    int n = 0;
    while(W.rx_read != closed && n < RX_RING_SIZE){
        volatile u8 *rb = W.rb[W.slot_rb[W.rx_read]];
        u32 off = 0;
        while(off + 8 <= 4096){
            u32 lf = (u32)rb[off] | ((u32)rb[off + 1] << 8) | ((u32)rb[off + 2] << 16) | ((u32)rb[off + 3] << 24);
            u32 len = lf & 0x3FFF;
            if(lf == 0x55550000u || len < 4) break;
            u8 cmd = rb[off + 4];
            u16 seq = (u16)(rb[off + 6] | (rb[off + 7] << 8));
            on_packet(cmd, seq, (const u8 *)rb + off + 8, len - 4);
            off += (len + 4 + 63) & ~63u;
        }
        memset((void *)rb, 0, 4096);                                 /* recycle it: same buffer into the next free slot */
        W.slot_rb[W.rx_write] = W.slot_rb[W.rx_read];
        W.rbd[W.rx_write] = phys((const void *)rb) >> 8;
        W.rx_write = (W.rx_write + 1) & (RX_RING_SIZE - 1);
        W.rx_read = (W.rx_read + 1) & (RX_RING_SIZE - 1);
        if((W.rx_write & ~7u) != W.rx_hw_write){
            barrier();
            W.rx_hw_write = W.rx_write & ~7u;
            wr(FH_RSCSR_WPTR, W.rx_hw_write);
        }
        n++;
    }
    W.in_poll = 0;
    return n;
}

/* wait up to ms for 'flag' to become set while handling what arrives */
static int wait_for(volatile int *flag, u32 ms){
    u64 until = timer_ticks() + ms / 10 + 1;
    while(timer_ticks() <= until){
        rx_poll();
        if(*flag) return 0;
        udelay(200);
    }
    rx_poll();
    return *flag ? 0 : -1;
}

/* ---- host commands ---- */
static void dump_error_log(void);

/* what the card looks like from outside when something does not answer: interrupt causes, queue positions, and the firmware's own error log */
static void fw_health(const char *why, int always){
    if(!always && W.health_dumps >= 3) return;
    W.health_dumps++;
    u32 closed = (u32)(W.stts[0] | (W.stts[1] << 8)) & 0xFF;
    WLOG("%s: CSR_INT 0x%x, GP_CNTRL 0x%x, RX ring closed %u / read %u, command queue write %u", why, (u32)rd(CSR_INT), (u32)rd(CSR_GP_CNTRL), closed, W.rx_read, W.tx_write[CMD_QUEUE]);
    dump_error_log();
    clrb(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);                          /* dump_error_log wakes the card; let it sleep again */
}

/* put one command on the command queue and ring the doorbell; the caller decides whether to wait for the answer */
static int cmd_post(u8 id, const void *data, u32 len, int want){
    if(!W.alive) return -1;
    if(len > CMD_SLOT_SIZE - 8) return -1;
    u32 idx = W.tx_write[CMD_QUEUE];
    u8 *buf = W.cmdbuf + (idx & (CMD_SLOTS - 1)) * CMD_SLOT_SIZE;
    u16 seq = (u16)((CMD_QUEUE << 8) | (idx & 0xFF));
    buf[0] = id; buf[1] = 0; buf[2] = (u8)seq; buf[3] = (u8)(seq >> 8);
    if(len) memcpy(buf + 4, data, len);
    u8 *t = W.tfd[CMD_QUEUE] + idx * TFD_SIZE;
    memset(t, 0, TFD_SIZE);
    u32 pa = phys(buf);
    t[3] = 1;                                                        /* one buffer */
    t[4] = (u8)pa; t[5] = (u8)(pa >> 8); t[6] = (u8)(pa >> 16); t[7] = (u8)(pa >> 24);
    u16 hl = (u16)((len + 4) << 4);
    t[8] = (u8)hl; t[9] = (u8)(hl >> 8);
    W.want = want; W.want_cmd = id; W.want_seq = seq; W.got = 0;
    barrier();
    W.tx_write[CMD_QUEUE] = (idx + 1) & 0xFF;
    wr(HBUS_TARG_WRPTR, W.tx_write[CMD_QUEUE] | (CMD_QUEUE << 8));
    return 0;
}

int iwl_cmd(u8 id, const void *data, u32 len, u8 *resp, u32 cap, u32 *rlen, u32 timeout_ms){
    int rc = cmd_post(id, data, len, 1);
    if(rc != 0) return rc;
    rc = wait_for(&W.got, timeout_ms);
    W.want = 0;
    if(rc != 0){ WLOG("command 0x%x: no answer in %u ms", id, timeout_ms); fw_health("command timed out", 0); return -2; }
    if(resp && cap){ u32 n = W.resp_len < cap ? W.resp_len : cap; memcpy(resp, W.resp, n); if(rlen) *rlen = n; }
    return 0;
}

/* a command whose answer does not matter to the caller (a scan: its real end is the SCAN_COMPLETE notification); never blocks */
int iwl_cmd_nowait(u8 id, const void *data, u32 len){
    return cmd_post(id, data, len, 0);
}

/* ---- loading a firmware image ---- */
static int load_chunk(u32 dst, const void *src, u32 n, u8 *buf){
    memcpy(buf, src, n);
    barrier();
    wr(CSR_INT, 0xFFFFFFFF); wr(CSR_FH_INT_STATUS, 0xFFFFFFFF);
    wr(FH_TCSR_CONFIG(FH_SRVC_CHNL), 0);                            /* pause */
    wr(FH_SRVC_SRAM_ADDR(FH_SRVC_CHNL), dst);                       /* where in the card's memory */
    wr(FH_TFDIB_CTRL0(FH_SRVC_CHNL), phys(buf));
    wr(FH_TFDIB_CTRL1(FH_SRVC_CHNL), n);
    wr(FH_TCSR_BUF_STS(FH_SRVC_CHNL), (1u << 20) | (1u << 12) | 3);
    wr(FH_TCSR_CONFIG(FH_SRVC_CHNL), 0x80000000u | 0x00100000u);    /* go: enable, interrupt at the end of the TFD */
    for(u32 t = 0; t < 500000; t += 10){                            /* up to 0.5 s for 4 KB */
        if((rd(CSR_INT) & INT_BIT_FH_TX) || (rd(CSR_FH_INT_STATUS) & FH_INT_TX_MASK)) return 0;
        udelay(10);
    }
    /* the completion bit never showed: if the channel is idle anyway, the copy is done */
    if(rd(FH_TSSR_TX_STATUS) & ((1u << FH_SRVC_CHNL) << 16)){ WLOG("chunk at 0x%x: no completion bit, but the DMA channel is idle", dst); return 0; }
    return -1;
}

static int load_section(u32 dst, const u8 *data, u32 len, const char *what){
    u8 *buf = dma_pages(1);
    if(!buf) return -1;
    for(u32 off = 0; off < len; off += 4096){
        u32 n = len - off < 4096 ? len - off : 4096;
        if(load_chunk(dst + off, data + off, n, buf) != 0){
            WLOG("loading %s: the card did not take the chunk at offset %u", what, off);
            return -1;
        }
    }
    return 0;
}

/* The firmware keeps an error log in its own memory (the table address comes with ALIVE): read it back, it says why. */
static void dump_error_log(void){
    if(W.err_table < 0x800000 || W.err_table > 0x80FFFF){ WLOG("no usable firmware error table (0x%x)", W.err_table); return; }
    if(hold_mac() != 0){ WLOG("cannot read the firmware error log: the card will not wake up"); return; }
    u32 v[12];
    for(int i = 0; i < 12; i++) v[i] = mem_rd32(W.err_table + (u32)i * 4);
    WLOG("firmware error log: valid %u, error 0x%x, pc 0x%x, blink 0x%x 0x%x, ilink 0x%x 0x%x", v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    WLOG("firmware error log: data 0x%x 0x%x, line %u, bcon 0x%x, tsf 0x%x", v[7], v[8], v[9], v[10], v[11]);
}

/* a snapshot of the card for the log: where the receive ring and the command queue stand, and what the firmware's own error log says.
 * If the ring is idle and the command queue is not moving, the card has stopped; if the error log is valid, it crashed. */
void iwl_post_mortem(const char *why){
    if(!W.stts) return;
    u32 closed = (u32)(W.stts[0] | (W.stts[1] << 8)) & 0xFF;
    WLOG("post-mortem (%s): receive ring: the card closed %u, we read up to %u, we posted up to %u (the card was told %u); card registers RDPTR %u, WPTR %u, status 0x%x",
         why, closed, W.rx_read, W.rx_write, W.rx_hw_write, (u32)rd(FH_RSCSR_RDPTR), (u32)rd(FH_RSCSR_WPTR), (u32)rd(FH_RSSR_RX_STATUS));
    u32 cmd_rd = 0xFFFFFFFFu;
    if(hold_mac() == 0) cmd_rd = prph_rd(SCD_QUEUE_RDPTR(CMD_QUEUE));
    WLOG("post-mortem: CSR_INT 0x%x, GP_CNTRL 0x%x, command queue: we wrote %u, the card's scheduler has read %u", (u32)rd(CSR_INT), (u32)rd(CSR_GP_CNTRL), W.tx_write[CMD_QUEUE], cmd_rd);
    dump_error_log();
    clrb(CSR_GP_CNTRL, GP_MAC_ACCESS_REQ);
}

/* Is the radio working right now? Ask the router a question it has to answer (a probe request addressed to it) and listen for a quarter
 * of a second. The card is known to work before the association, so what this says afterwards can be compared with it.
 * Result: 2 = the router answered, 1 = frames were heard but not the answer, 0 = nothing was heard at all. */
static int probe_rx(const char *step){
    u32 g0 = W.rx_good, b0 = W.rx_bad, a0 = W.tx_acked;
    W.probe_answers = 0; W.probing = 1;
    u8 f[48]; memset(f, 0, sizeof f);
    f[0] = 0x40;                                                     /* management, probe request */
    memcpy(f + 4, W.bssid, 6); memcpy(f + 10, W.mac, 6); memcpy(f + 16, W.bssid, 6);
    u32 n = 24;
    f[n++] = 0; f[n++] = 0;                                          /* SSID: wildcard */
    static const u8 r24[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 }, r5[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
    f[n++] = 1; f[n++] = 8; memcpy(f + n, W.cur_g5 ? r5 : r24, 8); n += 8;
    int sent = iwl_tx(f, n, 0) == 0;
    for(u64 end = timer_ticks() + 25; timer_ticks() < end; ){ rx_poll(); udelay(500); }
    W.probing = 0;
    u32 heard = W.rx_good - g0, bad = W.rx_bad - b0, ack = W.tx_acked - a0;
    WLOG("radio test %s: probe %s, %u frames heard, %u bad, the router's answer %s", step, sent ? (ack ? "acked" : "NOT acked") : "NOT SENT", heard, bad, W.probe_answers ? "CAME" : "did not come");
    return W.probe_answers ? 2 : heard ? 1 : 0;
}

/* nic_init + load an image + release the CPU. 'init' = the INIT (calibration) image, else RUNTIME. */
static int start_image(int init){
    const u8 *inst = init ? W.fw.init_inst : W.fw.inst, *data = init ? W.fw.init_data : W.fw.data;
    u32 il = init ? W.fw.init_inst_len : W.fw.inst_len, dl = init ? W.fw.init_data_len : W.fw.data_len;
    const char *nm = init ? "INIT" : "RUNTIME";
    if(!inst || !data){ WLOG("%s image missing", nm); return -1; }

    if(prepare_card() != 0){ WLOG("card not ready before %s", nm); return -1; }
    wr(CSR_INT, 0xFFFFFFFF);
    wr(CSR_UCODE_DRV_GP1_CLR, 0x2);                                 /* rfkill handshake bits */
    wr(CSR_UCODE_DRV_GP1_CLR, 0x4);
    if(apm_init() != 0) return -1;
    prph_clr(APMG_PS_CTRL, APMG_PS_MSK_PWR_SRC);                    /* main power */

    /* hardware configuration for the firmware: MAC step/dash, radio type/step/dash from the NVM */
    wr(CSR_HW_IF_CONFIG, (rd(CSR_HW_IF_CONFIG) & ~0xFu) | (W.hw_rev & 0xFu));
    if(W.radio_type <= 3){
        u32 v = ((u32)W.radio_type << 10) | ((u32)W.radio_step << 14) | ((u32)W.radio_dash << 12);
        wr(CSR_HW_IF_CONFIG, (rd(CSR_HW_IF_CONFIG) & ~(0xC00u | 0xC000u | 0x3000u)) | v);
    }
    setb(CSR_HW_IF_CONFIG, HWIF_RADIO_SI | HWIF_MAC_SI);
    if(W.is_6000i) wr(CSR_GP_DRIVER, 2);                            /* 2x2 with the internal PA */

    if(rx_alloc() != 0 || tx_alloc() != 0){ WLOG("out of DMA memory"); return -1; }
    rx_init();
    tx_init();
    wr(CSR_INT_MASK, 0);                                            /* polled: no interrupts */

    W.alive = 0; W.alive_valid = 0; W.calib_done = 0;
    WLOG("loading the %s image: %u + %u bytes", nm, il, dl);
    if(load_section(0x00000000, inst, il, "instructions") != 0) return -1;
    if(load_section(0x00800000, data, dl, "data") != 0) return -1;
    wr(CSR_RESET, 0);                                               /* let the firmware's CPU run */
    WLOG("%s image loaded, waiting for it to say ALIVE", nm);
    if(wait_for(&W.alive, 3000) != 0){
        WLOG("the %s firmware never said ALIVE (CSR_INT 0x%x, GP_CNTRL 0x%x, RX closed %u)", nm, (u32)rd(CSR_INT), (u32)rd(CSR_GP_CNTRL), (u32)(W.stts[0] | (W.stts[1] << 8)));
        return -1;
    }
    if(!W.alive_valid){
        WLOG("the %s firmware says its image is not valid (GP_CNTRL 0x%x: the switch reads %s)", nm, (u32)rd(CSR_GP_CNTRL),
             (rd(CSR_GP_CNTRL) & GP_HW_RFKILL_SW) ? "ON" : "OFF");
        dump_error_log();
        return -1;
    }
    return 0;
}

/* what the driver does when the firmware is alive */
static int alive_notify(void){
    tx_start();
    static const u8 fifos[4] = { 3, 2, 1, 0 };                      /* voice, video, best effort, background */
    for(int q = 0; q < 4; q++) queue_enable(q, fifos[q]);
    u8 coex[68]; memset(coex, 0, sizeof coex);
    if(iwl_cmd(COEX_PRIORITY_TABLE_CMD, coex, sizeof coex, 0, 0, 0, 1000) != 0) return -1;
    /* the crystal calibration value from the NVM, then every calibration result INIT produced */
    u8 x[8] = { PHY_CALIBRATE_CRYSTAL_FRQ, 0, 1, 1, (u8)W.xtal[0], (u8)W.xtal[1], 0, 0 };
    if(iwl_cmd(REPLY_PHY_CALIBRATION_CMD, x, sizeof x, 0, 0, 0, 1000) != 0) return -1;
    for(int op = 0; op < 32; op++){
        if(!W.calib[op] || op == PHY_CALIBRATE_CRYSTAL_FRQ) continue;
        if(iwl_cmd(REPLY_PHY_CALIBRATION_CMD, W.calib[op], W.calib_len[op], 0, 0, 0, 1000) != 0){ WLOG("calibration result %d was refused", op); return -1; }
    }
    return 0;
}

static int run_init_image(void){
    if(start_image(1) != 0) return -1;
    if(alive_notify() != 0) return -1;
    /* run all the calibrations once, and tell us when they are done */
    u32 cfg[23]; memset(cfg, 0, sizeof cfg);
    cfg[0] = cfg[1] = cfg[2] = 0x5F;                                /* ucode: is_enable, start, send_res = RX_BB DC LO TX_IQ RX_IQ CRYSTAL */
    cfg[10] = 1;                                                    /* flags: send the "complete" notification */
    if(iwl_cmd(CALIBRATION_CFG_CMD, cfg, sizeof cfg, 0, 0, 0, 1000) != 0) return -1;
    if(wait_for(&W.calib_done, 4000) != 0){ WLOG("the radio calibration did not finish"); return -1; }
    int n = 0; for(int i = 0; i < 32; i++) if(W.calib[i]) n++;
    WLOG("radio calibration done (%d results)", n);
    return 0;
}

/* ================= the radio: configuration, scanning, frames =================
 * Everything below is what the firmware needs after ALIVE before it can scan or exchange frames. The command layouts are the
 * firmware's own (RXON, ADD_STA, SCAN, TX); the order follows what the card expects: RXON first (it clears the station table),
 * then the stations, then the transmit power. */
static const u8 bcast_addr[6] = { 255, 255, 255, 255, 255, 255 };

static int send_rxon(u8 chan, int g5, int assoc, const u8 *bssid, u16 aid){
    rxon_t r; memset(&r, 0, sizeof r);
    memcpy(r.node, W.mac, 6);
    if(bssid) memcpy(r.bssid, bssid, 6);
    r.dev_type = 3;                                                  /* a station (ESS) */
    u32 valid = (W.rx_ant & 7) ? (u32)(W.rx_ant & 7) : 7u;
    r.rx_chain = (u16)((valid << 1) | (2u << 10) | (2u << 12));      /* valid chains; two chains for idle and for active (non-HT) */
    r.ofdm_basic = 0x15; r.cck_basic = 0x0F;                         /* ACK rates: 6 12 24 Mbit/s, 1 2 5.5 11 Mbit/s */
    r.assoc_id = aid;
    u32 fl = (1u << 15) | (1u << 30);                                /* TSF to the host, self-CTS protection */
    fl |= g5 ? (1u << 4) : ((1u << 0) | (1u << 2));                  /* 5 GHz: short slot; 2.4 GHz: the band bit and auto-detected modulation */
    r.flags = fl;
    r.filter = 4 | 8 | 0x10 | (assoc ? 0x20 : 0);                    /* group frames in; the card decrypts nothing (CCMP is done in software) */
    r.channel = chan;
    r.ht1 = r.ht2 = r.ht3 = 0xFF;
    int rc = iwl_cmd(REPLY_RXON, &r, sizeof r, 0, 0, 0, 2000);
    WLOG("RXON channel %u%s%s -> %s", chan, g5 ? " (5 GHz)" : "", assoc ? ", associated" : "", rc == 0 ? "ok" : "FAILED");
    return rc;
}

static int add_station(const u8 *addr, int id){
    u8 c[92]; memset(c, 0, sizeof c);
    memcpy(c + 4, addr, 6);
    c[12] = (u8)id;
    u8 resp[16]; u32 rl = 0;
    if(iwl_cmd(REPLY_ADD_STA, c, sizeof c, resp, sizeof resp, &rl, 1000) != 0){ WLOG("ADD_STA %d: no answer", id); return -1; }
    if(rl < 1 || !(resp[0] & 1)){ WLOG("ADD_STA %d: the card said 0x%x", id, rl ? resp[0] : 0); return -1; }
    return 0;
}

static void send_tx_power(void){
    u8 c[4] = { 30, 0x40, 0x7F, 0 };                                 /* 15 dBm (in half dB), no closed loop, the card picks the per-channel limit */
    iwl_cmd(REPLY_TX_POWER_DBM_CMD, c, sizeof c, 0, 0, 0, 1000);
}

/* the receiver's detection thresholds: the Linux driver sends these after every RXON (iwl_init_sensitivity), the 6000 series' starting values */
static void send_sensitivity(void){
    static const u16 tbl[11] = { 110, 110, 105, 192, 160, 80, 128, 190, 336, 125, 62 };   /* CCK energy, OFDM energy, x1, x1 mrc, cck mrc, x4, x4 mrc, barker, barker mrc, cck, cca */
    u8 c[24]; memset(c, 0, sizeof c);
    put16(c, 1);                                                     /* the work table */
    for(int i = 0; i < 11; i++) put16(c + 2 + 2 * i, tbl[i]);
    iwl_cmd(SENSITIVITY_CMD, c, sizeof c, 0, 0, 0, 1000);
}

/* no power saving: the card stays awake and listens all the time (the Linux driver sends this again after each RXON, which may reset it) */
static void send_power_cam(void){
    u8 pw[36]; memset(pw, 0, sizeof pw);
    iwl_cmd(POWER_TABLE_CMD, pw, sizeof pw, 0, 0, 0, 1000);
}

static void send_qos(void){
    u8 c[36]; memset(c, 0, sizeof c);
    for(int i = 0; i < 4; i++){ put16(c + 4 + 8 * i, 15); put16(c + 6 + 8 * i, 1023); c[8 + 8 * i] = 2; }   /* plain DCF timing for every class */
    iwl_cmd(REPLY_QOS_PARAM, c, sizeof c, 0, 0, 0, 1000);
}

static int send_timing(u16 bi, u64 tsf, u8 dtim){
    u8 c[20]; memset(c, 0, sizeof c);
    if(!bi) bi = 100;
    if(bi > 4096) bi = 4096;
    put32(c, (u32)tsf); put32(c + 4, (u32)(tsf >> 32));
    put16(c + 8, bi);
    u64 interval = (u64)bi * 1024;
    put32(c + 12, (u32)(interval - tsf % interval));                 /* time to the next beacon */
    put16(c + 16, 10);                                               /* listen interval */
    c[18] = dtim ? dtim : 1;
    return iwl_cmd(REPLY_RXON_TIMING, c, sizeof c, 0, 0, 0, 1000);
}

static int radio_init(void){
    u32 cfg[23]; memset(cfg, 0, sizeof cfg);
    cfg[0] = 0x5DF; cfg[1] = 0x2;                                    /* the runtime DC calibration */
    iwl_cmd(CALIBRATION_CFG_CMD, cfg, sizeof cfg, 0, 0, 0, 1000);
    if(send_rxon(1, 0, 0, 0, 0) != 0) return -1;
    W.cur_chan = 1; W.cur_g5 = 0; W.associated = 0; W.have_ap = 0;
    if(add_station(bcast_addr, 15) != 0) return -1;
    send_tx_power();
    send_power_cam();
    W.rate_i = 3;
    W.radio_on = 1;
    WLOG("radio configured on channel 1: %d channels from the NVM%s", W.nchan, W.sku_5g ? " (5 GHz too)" : "");
    return 0;
}

int iwl_radio_ready(void){ return W.state >= 3 && W.radio_on; }
void iwl_set_rx(iwl_rx_fn fn){ W.rx_fn = fn; }
void iwl_poll(void){
    if(W.state < 3) return;
    rx_poll();
    if(W.radio_on && !W.err_irq_seen && (rd(CSR_INT) & (INT_BIT_SW_ERR | INT_BIT_HW_ERR))){   /* the card says it has crashed: say what the firmware logged */
        W.err_irq_seen = 1;
        fw_health("the card reports a firmware or hardware error", 1);
    }
}

int iwl_channels(iwl_chan_t *out, int max){
    int n = 0;
    for(int i = 0; i < W.nchan && n < max; i++) out[n++] = W.chan[i];
    if(n == 0 && max >= 11){ for(int c = 1; c <= 11; c++){ out[n].num = (u8)c; out[n].flags = 1 | 8; out[n].g5 = 0; n++; } }   /* no usable NVM data: the 11 channels every region allows */
    return n;
}

/* ---- scanning ---- */
static u8 scan_buf[2000];

int iwl_scan_start(int g5){
    if(!W.radio_on) return -1;
    if(W.scan_busy && timer_ticks() < W.scan_deadline) return -2;
    iwl_chan_t ch[64];
    int nch = 0, all = iwl_channels(ch, 64);
    for(int i = 0; i < all; i++) if(ch[i].g5 == g5) ch[nch++] = ch[i];
    if(nch == 0) return -3;
    u8 *c = scan_buf;
    memset(c, 0, 764);
    c[2] = 0; c[3] = (u8)nch;
    put16(c + 4, 10);                                                /* quiet time */
    put16(c + 6, 1);                                                 /* quiet PLCP threshold */
    put16(c + 8, 0xFFFF);                                            /* never turn a passive channel into an active one */
    u32 valid = (W.rx_ant & 7) ? (u32)(W.rx_ant & 7) : 7u;
    put16(c + 10, (u16)((valid << 1) | (valid << 4) | (valid << 7) | 1));    /* receive chains for the scan */
    put32(c + 20, g5 ? 0 : ((1u << 0) | (1u << 2)));                 /* band flags */
    put32(c + 24, 4 | 0x40);                                         /* group frames, beacon-aware */
    u8 *tx = c + 28;                                                 /* the tx command for the probe requests */
    put32(tx + 4, 1u << 13);                                         /* sequence number from the card */
    put32(tx + 12, g5 ? (13u | 0x4000u) : (10u | 0x200u | 0x4000u)); /* 6 Mbit/s OFDM, or 1 Mbit/s CCK, on antenna A */
    tx[16] = 15;                                                     /* station 15: the broadcast entry */
    put32(tx + 40, 0xFFFFFFFFu);                                     /* no lifetime limit */
    u8 *pr = c + 764;                                                /* the probe request */
    u32 pl = 0;
    put16(pr, 0x0040);                                               /* management, probe request */
    memset(pr + 4, 0xFF, 6); memcpy(pr + 10, W.mac, 6); memset(pr + 16, 0xFF, 6);
    pl = 24;
    pr[pl++] = 0; pr[pl++] = 0;                                      /* SSID: wildcard */
    if(g5){
        static const u8 r5[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
        pr[pl++] = 1; pr[pl++] = 8; memcpy(pr + pl, r5, 8); pl += 8;
    } else {
        static const u8 r1[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 }, r2[4] = { 0x30, 0x48, 0x60, 0x6c };
        pr[pl++] = 1; pr[pl++] = 8; memcpy(pr + pl, r1, 8); pl += 8;
        pr[pl++] = 50; pr[pl++] = 4; memcpy(pr + pl, r2, 4); pl += 4;
    }
    put16(tx + 0, pl);                                               /* tx command: length of the probe request */
    u8 *cl = pr + pl;                                                /* the channel list follows the probe request */
    u32 act = g5 ? 22 : 33, pas = g5 ? 110 : 120;
    if(W.associated){                                                /* scanning while joined: go back to the AP's channel between channels */
        put32(c + 12, 200 * 1024);                                   /* at most 200 ms away at a time */
        put32(c + 16, 1u << 22);                                     /* then stay 100 ms (one beacon interval) */
        if(act > 88) act = 88;
        if(pas > 88) pas = 88;
    }
    for(int i = 0; i < nch; i++){
        int active = (ch[i].flags & 8) && !(ch[i].flags & 16);
        put32(cl, active ? 1 : 0);
        put16(cl + 4, ch[i].num);
        cl[6] = g5 ? ((1 << 5) | (3 << 3) | 3) : ((1 << 5) | (5 << 3));   /* transmit gain */
        cl[7] = 110;                                                 /* DSP attenuation */
        put16(cl + 8, act); put16(cl + 10, pas);
        cl += 12;
    }
    u32 total = (u32)(cl - c);
    put16(c, total);
    W.scan_busy = 1;
    W.scan_deadline = timer_ticks() + 900;                           /* 9 s at most */
    WLOG("scanning %d channels on %s (%u bytes)", nch, g5 ? "5 GHz" : "2.4 GHz", total);
    /* not waited for: the firmware's answer says "started", the end is SCAN_COMPLETE_NTF (or the 9 s deadline). Waiting here froze the screen for 2 s whenever the answer was late. */
    if(iwl_cmd_nowait(REPLY_SCAN_CMD, c, total) != 0){ W.scan_busy = 0; return -4; }
    return 0;
}

int iwl_scan_busy(void){
    if(W.scan_busy && timer_ticks() >= W.scan_deadline){ W.scan_busy = 0; WLOG("the scan did not finish in 9 seconds"); fw_health("scan did not finish", 0); }
    return W.scan_busy;
}

/* ---- joining ---- */
int iwl_tune(u8 chan, const u8 *bssid){
    if(!W.radio_on){ WLOG("tune to channel %u: the radio is not on", chan); return -1; }
    int g5 = chan > 14;
    if(send_rxon(chan, g5, 0, bssid, 0) != 0){ WLOG("tune to channel %u: the RXON command failed", chan); return -1; }             /* this also empties the card's station table */
    if(bssid) W.tx_logged = 0;                                       /* a new join: log its first frames again */
    W.cur_chan = chan; W.cur_g5 = (u8)g5; W.associated = 0; W.aid = 0;
    if(bssid){ memcpy(W.bssid, bssid, 6); W.have_ap = 1; } else W.have_ap = 0;
    if(add_station(bcast_addr, 15) != 0){ WLOG("tune to channel %u: the broadcast station was refused", chan); return -1; }
    if(bssid && add_station(bssid, 0) != 0){ WLOG("tune to channel %u: the router's station was refused", chan); return -1; }
    send_tx_power();
    send_power_cam();
    W.rate_i = g5 ? 5 : 3;
    W.succ_run = W.fail_run = 0;
    return 0;
}

/* The association setup. After the router's answer the card has to be told it is associated, but on the Dell it went deaf after this step.
 * So the setups are tried in turn and each is tested (probe_rx): the first one after which the radio is as good as it was before is kept.
 *   1 = what Linux does: timing, QoS, the associated RXON, the sensitivity table, TX power, power table
 *   2 = the same without the sensitivity table
 *   3 = as 2, with the stations added again after the RXON
 *   4 = no associated RXON at all: stay on the unassociated one (the radio works that way; the handshake can still run) */
int iwl_associate(u16 aid, u16 beacon_int, u64 tsf, u8 dtim){
    if(!W.radio_on || !W.have_ap) return -1;
    u8 ap[6]; memcpy(ap, W.bssid, 6);
    int base = probe_rx("before");
    if(base < 2){ int again = probe_rx("before (2nd)"); if(again > base) base = again; }
    static const char *const label[4] = { "setup 1", "setup 2", "setup 3", "setup 4" };
    int how, now = 0;
    for(how = 0; how < 4; how++){
        if(how > 0){
            int keep = W.tx_logged;
            int rc = iwl_tune(W.cur_chan, ap);                       /* every setup starts from the same state: the unassociated RXON, the stations */
            W.tx_logged = keep;
            if(rc != 0){ WLOG("could not put the radio back to the unassociated setup"); return -1; }
        }
        if(how < 3){
            if(send_timing(beacon_int, tsf, dtim) != 0) WLOG("RXON timing was refused");
            send_qos();
            if(send_rxon(W.cur_chan, W.cur_g5, 1, ap, (u16)(aid & 0x3FFF)) != 0){ if(how == 0) return -1; continue; }
            if(how == 0) send_sensitivity();
            if(how == 2){ add_station(bcast_addr, 15); add_station(ap, 0); }
            send_tx_power();
            send_power_cam();
        }
        now = probe_rx(label[how]);
        if(now >= base) break;
        if(how == 0) iwl_post_mortem("the radio is worse after the associated setup");
    }
    if(how > 3) how = 3;
    WLOG("radio: %s kept (%s). setup 1 = Linux order, 2 = without sensitivity, 3 = stations again, 4 = unassociated RXON",
         label[how], now >= base ? "as good as before" : "NOT as good as before: no setup brought the router's answer back");
    if(how < 3){ W.associated = 1; W.aid = aid; }
    else { W.associated = 0; W.aid = 0; }
    return 0;
}

int iwl_unassociate(void){
    if(!W.radio_on) return -1;
    return iwl_tune(W.cur_chan, 0);
}

void iwl_set_rate_from_rssi(int rssi){
    int base = rssi > -55 ? 2 : rssi > -65 ? 3 : rssi > -75 ? 5 : 7;
    W.rate_i = base; W.succ_run = W.fail_run = 0;
}
int iwl_tx_rate_mbps(void){ return W.radio_on ? rate_mbps2[W.rate_i] / 2 : 0; }

/* ---- sending a frame ---- */
static void tfd_tb(u8 *tfd, int i, u32 addr, u32 n){
    u8 *t = tfd + 4 + 6 * i;
    put32(t, addr);
    put16(t + 4, n << 4);                                            /* the length sits above the 4 high address bits (zero: we are below 4 GB) */
}

int iwl_tx2(const u8 *fr, u32 len, int data, int robust){
    if(W.state < 3 || !W.txbuf || !W.radio_on || len < 10 || len > 2304) return -1;
    int qi = data ? 1 : 0, q = data ? 2 : 0;
    if(W.tx_inflight[qi] >= TX_SLOTS - 2){
        for(int i = 0; i < 100 && W.tx_inflight[qi] >= TX_SLOTS - 2; i++){ rx_poll(); msleep(1); }
        if(W.tx_inflight[qi] >= TX_SLOTS - 2){ WLOG("TX queue %d: the card stopped answering, starting over", q); W.tx_inflight[qi] = 0; }
    }
    u32 idx = W.tx_write[q];
    u8 *b = W.txbuf + ((u32)qi * TX_SLOTS + (idx & (TX_SLOTS - 1))) * TX_BUF;
    u32 hl = ((fr[0] & 0x0C) == 0x08 && (fr[0] & 0x80)) ? 26 : 24;
    if(len < hl) return -1;
    u16 seq = (u16)((q << 8) | idx);
    b[0] = REPLY_TX; b[1] = 0; put16(b + 2, seq);                    /* command header */
    u8 *t = b + 4;                                                   /* the TX command (56 bytes) */
    memset(t, 0, 56);
    put16(t + 0, len);
    int unicast = !(fr[4] & 1);
    put32(t + 4, (unicast ? 8u : 0u) | (1u << 13) | (hl == 26 ? (1u << 20) : 0u));   /* wait for an ACK; sequence number from the card; padding after a QoS header */
    u32 rate;
    if(data && !robust){
        int r = W.rate_i; if(W.cur_g5 && r > 7) r = 7;
        rate = rate_flags_for(r);
    } else rate = W.cur_g5 ? (13u | 0x4000u) : (10u | 0x200u | 0x4000u);   /* management, and the key handshake: the lowest rate (what mac80211 does for EAPOL too) */
    put32(t + 12, rate);
    t[16] = data ? 0 : 15;                                           /* station 0 is the AP, 15 the broadcast entry */
    t[19] = 0;
    put32(t + 40, 0xFFFFFFFFu);
    u32 pa = phys(b) + 4 + 8;                                        /* where the card may write its attempt count */
    put32(t + 44, pa);
    t[49] = 60;                                                      /* RTS retries */
    t[50] = 15;                                                      /* data retries */
    t[51] = 8;                                                       /* TID: not QoS */
    put16(t + 52, data ? 0 : 2);                                     /* management frames: power-management timeout */
    memcpy(b + 60, fr, len);
    barrier();
    u8 *tfd = W.tfd[q] + idx * TFD_SIZE;
    memset(tfd, 0, TFD_SIZE);
    u32 head = 60 + hl, tb1 = (head - 20 + 3) & ~3u;
    int ntb = 2;
    tfd_tb(tfd, 0, phys(b), 20);                                     /* the card reads the first 20 bytes, then the rest of the command + header, then the payload */
    tfd_tb(tfd, 1, phys(b) + 20, tb1);
    if(len > hl){ tfd_tb(tfd, 2, phys(b) + head, len - hl); ntb = 3; }
    tfd[3] = (u8)ntb;
    u16 *bc = (u16 *)(W.bc + (u32)q * 640);                          /* the scheduler's byte-count table */
    u16 ent = (u16)((len + 8) | ((data ? 0 : 15) << 12));
    bc[idx] = ent;
    if(idx < 64) bc[256 + idx] = ent;
    barrier();
    W.tx_write[q] = (idx + 1) & 0xFF;
    W.tx_inflight[qi]++;
    wr(HBUS_TARG_WRPTR, W.tx_write[q] | ((u32)q << 8));
    return 0;
}

int iwl_tx(const u8 *fr, u32 len, int data){ return iwl_tx2(fr, len, data, 0); }

/* the radio switch (Fn+F2 / the slider) as the card reports it right now: 1 = radio allowed. Readable while the card idles. */
int iwlwifi_switch_on(void){
    if(!W.mm) return 0;
    return (rd(CSR_GP_CNTRL) & GP_HW_RFKILL_SW) ? 1 : 0;
}
void iwlwifi_force(int on){ W.force = on; }

/* The firmware may come from the data disk when none was built in. The disk is mounted after the card is probed, so this looks
 * again whenever something wants the radio (the file may have been put there since), but not more often than once a second: it reads the disk. */
static u64 fw_looked_at; static int fw_looked;
static int fw_ensure(void){
    if(W.fw_ok) return 1;
    if(W.state < 2 || !fat32_ready()) return 0;
    u64 now = timer_ticks();
    if(fw_looked && now - fw_looked_at < 100) return 0;
    fw_looked = 1; fw_looked_at = now;
    const char *why = 0;
    int rc = iwl_fw_from_disk(&W.fw, &why);
    W.fw_bad = rc == -2 ? why : 0;
    if(rc == 0){
        W.fw_ok = 1; W.fw_disk = 1;
        WLOG("firmware %s (API %u) read from the %s: INIT %u+%u bytes, RUNTIME %u+%u bytes", W.fw.version, W.fw.api, fat32_volume_name(),
             W.fw.init_inst_len, W.fw.init_data_len, W.fw.inst_len, W.fw.data_len);
        return 1;
    }
    static int logged = 1;                                          /* what was last said: the screens ask every second, the log should not repeat itself */
    if(rc != logged){
        logged = rc;
        if(rc == -2) WLOG("%s", why);
        else WLOG("no firmware file (%s) on the %s", IWL_FW_FILE, fat32_volume_name());
    }
    return 0;
}

int iwlwifi_up(void){
    if(W.state < 2){ WLOG("no card to start"); return -1; }
    if(W.state >= 3) return 0;
    if(!fw_ensure()){ WLOG("no firmware: it was not built into this OS and there is no %s on the data disk (`wifi firmware` fetches it)", IWL_FW_FILE); return -1; }
    W.rfkill_off = iwlwifi_switch_on();
    if(!W.rfkill_off && !W.force){
        WLOG("the wireless switch is off (GP_CNTRL 0x%x): slide the wireless switch on the right side of the laptop to ON, or `wifi up force` to try anyway", (u32)rd(CSR_GP_CNTRL));
        return -2;
    }
    if(!W.rfkill_off) WLOG("the wireless switch is off, starting anyway (forced)");
    WLOG("starting: firmware %s", W.fw.version);
    stop_device();
    if(hw_start() != 0) return -1;
    if(run_init_image() != 0){ stop_device(); return -1; }
    stop_device();                                                  /* the INIT image is done: reset and start RUNTIME */
    if(hw_start() != 0) return -1;
    if(start_image(0) != 0){ stop_device(); return -1; }
    if(alive_notify() != 0){ stop_device(); return -1; }
    u32 ant = W.tx_ant;
    iwl_cmd(TX_ANT_CONFIGURATION_CMD, &ant, 4, 0, 0, 0, 1000);
    W.state = 3;
    if(radio_init() != 0) WLOG("the firmware runs but the radio could not be configured");
    WLOG("firmware running; MAC %02x:%02x:%02x:%02x:%02x:%02x", W.mac[0], W.mac[1], W.mac[2], W.mac[3], W.mac[4], W.mac[5]);
    return 0;
}

/* ---- finding the card ---- */
int iwlwifi_probe(void){
    pci_dev_t *d = 0;
    for(u32 i = 0; i < sizeof ids_6000 / sizeof ids_6000[0] && !d; i++) d = pci_find(0x8086, ids_6000[i]);
    for(u32 i = 0; i < sizeof ids_6000i / sizeof ids_6000i[0] && !d; i++){ d = pci_find(0x8086, ids_6000i[i]); if(d) W.is_6000i = 1; }
    if(!d){
        /* another Wi-Fi card: say so once, so the log tells what is in the laptop */
        for(int i = 0; i < pci_count(); i++){
            pci_dev_t *p = pci_get(i);
            int wifi = (p->class_code == 0x02 && p->subclass == 0x80) || (p->class_code == 0x0D && p->subclass == 0x80);
            if(wifi) WLOG("a wireless card is here (%04x:%04x) but this driver only knows the 6000 series", p->vendor, p->device);
        }
        return -1;
    }
    W.pci = d; W.devid = d->device;
    W.state = 1;
    pci_enable(d);
    u32 c40 = pci_cfg_read32(d->bus, d->dev, d->fn, 0x40);
    pci_cfg_write32(d->bus, d->dev, d->fn, 0x40, c40 & ~0x0000FF00u);   /* RETRY_TIMEOUT = 0: PCI retries must not disturb C-states */
    /* the BIOS may have left PCIe power saving (ASPM) on; a card in L0s/L1 can miss register accesses while we poll it */
    {
        u32 st = pci_cfg_read32(d->bus, d->dev, d->fn, 0x04);
        u8 cap = (st & (1u << 20)) ? (u8)(pci_cfg_read32(d->bus, d->dev, d->fn, 0x34) & 0xFC) : 0;
        for(int hops = 0; cap && hops < 48; hops++){
            u32 h = pci_cfg_read32(d->bus, d->dev, d->fn, cap);
            if((h & 0xFF) == 0x10){
                u32 lc = pci_cfg_read32(d->bus, d->dev, d->fn, (u8)(cap + 0x10));
                WLOG("PCIe link control 0x%x (ASPM bits %u): switching ASPM off", lc & 0xFFFF, lc & 3);
                pci_cfg_write32(d->bus, d->dev, d->fn, (u8)(cap + 0x10), lc & ~3u);
                break;
            }
            cap = (u8)((h >> 8) & 0xFC);
        }
    }
    u64 base = pci_bar_base(d, 0);
    if(!base){ WLOG("no MMIO BAR"); return -1; }
    vmm_map_region(base, base, 0x2000);
    W.mm = (volatile u8 *)(unsigned long)base;
    W.hw_rev = rd(CSR_HW_REV);
    WLOG("found %04x:%04x at 0x%x, HW_REV 0x%x, %s", d->vendor, d->device, (u32)base, W.hw_rev, W.is_6000i ? "Advanced-N 6200" : "Ultimate-N 6300");

    if((unsigned long)iwl_fw_start && (unsigned long)iwl_fw_end > (unsigned long)iwl_fw_start){
        if(iwl_fw_parse(iwl_fw_start, (u32)(iwl_fw_end - iwl_fw_start), &W.fw) == 0){
            W.fw_ok = 1;
            WLOG("firmware %s (API %u): INIT %u+%u bytes, RUNTIME %u+%u bytes", W.fw.version, W.fw.api, W.fw.init_inst_len, W.fw.init_data_len, W.fw.inst_len, W.fw.data_len);
        } else WLOG("the firmware that was built in is not a valid image");
    } else WLOG("no firmware was built into this OS: it is looked for on the data disk (%s) once that is mounted. (To build it in: copy iwlwifi-6000-4.ucode to firmware/ and rebuild)", IWL_FW_FILE);

    if(hw_start() != 0){ stop_device(); return -1; }
    W.rfkill_off = (rd(CSR_GP_CNTRL) & GP_HW_RFKILL_SW) ? 1 : 0;
    WLOG("the wireless switch is %s", W.rfkill_off ? "ON" : "OFF (the radio is blocked: slide the wireless switch on the right side of the laptop to ON)");
    int rc = read_nvm();
    if(rc == 0){
        parse_nvm();
        W.state = 2;
        WLOG("MAC %02x:%02x:%02x:%02x:%02x:%02x, radio %u/%u/%u, antennas tx 0x%x rx 0x%x, sku 0x%x, nvm 0x%x, xtal %u %u",
             W.mac[0], W.mac[1], W.mac[2], W.mac[3], W.mac[4], W.mac[5], W.radio_type, W.radio_step, W.radio_dash, W.tx_ant, W.rx_ant, W.sku, W.nvm_ver, W.xtal[0], W.xtal[1]);
    }
    stop_device();                                                  /* idle until the radio is wanted */
    return rc == 0 ? 0 : -1;
}

int iwlwifi_state(void){ return W.state; }

/* switch the radio off again (the firmware is stopped; `up` starts it from scratch) */
void iwlwifi_down(void){
    if(W.state < 3) return;
    stop_device();
    W.state = 2; W.radio_on = 0; W.associated = 0; W.have_ap = 0; W.alive = 0; W.scan_busy = 0; W.err_irq_seen = 0; W.health_dumps = 0;
    W.tx_inflight[0] = W.tx_inflight[1] = 0; W.phy_ok = 0;
    WLOG("radio switched off");
}
const u8 *iwlwifi_mac(void){ return W.mac; }

void iwlwifi_status(void){
    static const char *names[] = { "no Wi-Fi card", "card found, not readable", "card ready, radio off", "radio running" };
    console_printf("wifi: %s (%04x:%04x)\n", names[W.state], 0x8086, (u32)W.devid);
    if(W.state >= 2) console_printf("  MAC %02x:%02x:%02x:%02x:%02x:%02x   wireless switch %s   firmware %s\n", W.mac[0], W.mac[1], W.mac[2], W.mac[3], W.mac[4], W.mac[5],
                                    W.rfkill_off ? "ON" : "OFF", W.fw_ok ? W.fw.version : "not loaded");
    if(W.state >= 2 && W.fw_ok) console_printf("  firmware from %s\n", W.fw_disk ? "the data disk" : "the OS itself (built in)");
    if(W.state >= 1) console_puts("  dmesg iwl - what the driver did, step by step\n");
}

/* ---- this driver's entry in the table of Wi-Fi drivers (wifidrv.c): everything above the chip reaches it through here ---- */
static int drv_match(u16 vendor, u16 device){
    if(vendor != 0x8086) return 0;
    for(u32 i = 0; i < sizeof ids_6000 / sizeof ids_6000[0]; i++) if(device == ids_6000[i]) return 1;
    for(u32 i = 0; i < sizeof ids_6000i / sizeof ids_6000i[0]; i++) if(device == ids_6000i[i]) return 1;
    return 0;
}
static const char *drv_chip_name(u16 vendor, u16 device){
    (void)vendor;
    if(device == 0x422b || device == 0x4238) return "Intel Centrino Ultimate-N 6300";
    if(device == 0x422c || device == 0x4239) return "Intel Centrino Advanced-N 6200";
    return 0;
}
/* what is lacking, as the end of a sentence ("driver ready, but ..." / "Wi-Fi cannot start: ..."). Looks on the data disk, so the answer
 * changes when the file is put there. */
static const char *drv_missing(void){
    if(W.state < 2 || fw_ensure()) return 0;
    if(!fat32_ready()) return "Intel's firmware is not built into this OS, and there is no disk to read it from";
    return W.fw_bad ? W.fw_bad : "Intel's firmware file is missing (" IWL_FW_FILE ")";
}
static const char *drv_get_firmware(void){
    const char *e = iwl_fw_download();
    fw_looked = 0;                                  /* look at the disk again at once */
    return e;
}

const wifi_drv_t iwl_wifi_drv = {
    .name = "Intel Wi-Fi, 6000 series",
    .chips = "Centrino Ultimate-N 6300, Advanced-N 6200",
    .match = drv_match,
    .chip_name = drv_chip_name,
    .probe = iwlwifi_probe,
    .state = iwlwifi_state,
    .up = iwlwifi_up,
    .down = iwlwifi_down,
    .switch_on = iwlwifi_switch_on,
    .force = iwlwifi_force,
    .mac = iwlwifi_mac,
    .status = iwlwifi_status,
    .missing = drv_missing,
    .get_firmware = drv_get_firmware,
    .radio_ready = iwl_radio_ready,
    .channels = iwl_channels,
    .set_rx = iwl_set_rx,
    .poll = iwl_poll,
    .scan_start = iwl_scan_start,
    .scan_busy = iwl_scan_busy,
    .tune = iwl_tune,
    .associate = iwl_associate,
    .unassociate = iwl_unassociate,
    .tx = iwl_tx2,
    .set_rate_from_rssi = iwl_set_rate_from_rssi,
    .tx_rate_mbps = iwl_tx_rate_mbps,
    .rx_counts = iwl_rx_counts,
    .post_mortem = iwl_post_mortem,
};
