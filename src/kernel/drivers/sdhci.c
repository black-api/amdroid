/* sdhci.c — SD cards through an SD Host Controller: PCI class 08.05 with programming
 * interface 01 (SDHCI). That is the reader in most laptops, including the O2 Micro
 * OZ600FJ0 in a Dell Latitude E6430, and QEMU's "-device sdhci-pci".
 *
 * Polled, programmed I/O: every transfer goes through the 32-bit buffer data port one
 * 512-byte block at a time, so no DMA setup and no interrupts. The card is brought up the
 * standard way (CMD0, CMD8, ACMD41, CMD2, CMD3, CMD9, CMD7, ACMD6, CMD16) and then
 * registered as a block device, which is all the FAT32 driver needs to mount it. */
#include "amdroid/blk.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include <string.h>

/* ---- SDHCI registers ---- */
#define R_DMA      0x00
#define R_BLKSIZE  0x04
#define R_BLKCNT   0x06
#define R_ARG      0x08
#define R_XFER     0x0C
#define R_CMD      0x0E
#define R_RESP     0x10
#define R_BUF      0x20
#define R_PRESENT  0x24
#define R_HOSTCTL  0x28
#define R_POWER    0x29                        /* bus power on + 3.3 V (bits 3:1) */
#define R_CLKCTL   0x2C
#define R_TIMEOUT  0x2E
#define R_SWRST    0x2F
#define R_NIS      0x30
#define R_EIS      0x32
#define R_NISEN    0x34
#define R_EISEN    0x36

/* Present state */
#define ST_CMD_INHIBIT  0x00000001
#define ST_DAT_INHIBIT  0x00000002
#define ST_WRITE_SPACE  0x00000400      /* buffer write enable: room for a block */
#define ST_READ_AVAIL   0x00000800      /* buffer read enable: a block arrived */
#define ST_CARD_PRESENT 0x00010000

/* Normal interrupt status */
#define NI_CC  0x00000001               /* command complete */
#define NI_TC  0x00000002               /* transfer complete */

/* Transfer mode */
#define XF_BCEN  0x0002
#define XF_AC12  0x0004
#define XF_READ  0x0010
#define XF_MULTI 0x0020

/* Response types */
#define RESP_NONE 0
#define RESP_136  1                     /* R2: CRC check, no index check */
#define RESP_48   2                     /* R1, R6, R7: CRC check + index check */
#define RESP_R3   (2 | 0x100)           /* R3 (the OCR): 48 bits but NO CRC and NO index in it - the checks must be off */

#define MAXCTL 4

typedef struct {
    volatile u8 *base;
    u64 sectors;
    int lba_blocks;                     /* 1: the card takes block addresses (SDHC/SDXC) */
    char model[41];
    u32 base_hz;                        /* the controller's base clock (capabilities) */
    u32 spec;                           /* SDHCI spec version: 0 = 1.00, 1 = 2.00, 2 = 3.00 */
} sdcard_t;

static sdcard_t cards[MAXCTL];
static int ncards;

/* the controller the register helpers below work on */
static volatile u8 *reg;
static void use(sdcard_t *c){ reg = c->base; }

static inline u8  rd8 (u32 o){ return *(volatile u8  *)(reg + o); }
static inline u16 rd16(u32 o){ return *(volatile u16 *)(reg + o); }
static inline u32 rd32(u32 o){ return *(volatile u32 *)(reg + o); }
static inline void wr8 (u32 o, u8  v){ *(volatile u8  *)(reg + o) = v; }
static inline void wr16(u32 o, u16 v){ *(volatile u16 *)(reg + o) = v; }
static inline void wr32(u32 o, u32 v){ *(volatile u32 *)(reg + o) = v; }

static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80"::"a"(0)); }

static u32 caps_base_clock(u32 caps){
    u32 mhz = (caps >> 8) & 0xFF;                 /* bits 15:8, in MHz */
    if(!mhz) mhz = 50;
    return mhz * 1000000u;
}

/* The divider field for a clock of at most 'hz': SDCLK = base / (2 * d), or the base clock itself for d = 0.
 * Spec 3.00 controllers take any d up to 1023; older ones only a power of two up to 128. A real controller's base
 * clock is often 100-200 MHz, so a fixed "divide by 2" would run the card far above the 25 MHz it is rated for. */
static u32 pick_div(sdcard_t *c, u32 hz){
    u32 base = c->base_hz;
    if(hz >= base) return 0;
    if(c->spec >= 2){
        u32 d = (base + 2 * hz - 1) / (2 * hz);
        return d > 1023 ? 1023 : d;
    }
    u32 d = 1;
    while(d < 128 && base / (2 * d) > hz) d <<= 1;
    return d;
}

/* Turns the SD clock on. div: 0 = the base clock, otherwise SDCLK = base / (2 * div). */
static void clock_on(sdcard_t *c, u32 div){
    use(c);
    wr16(R_CLKCTL, 0);
    udelay(1000);
    u16 v = (u16)(((div & 0xFF) << 8) | (((div >> 8) & 0x3) << 6) | 0x0001);   /* internal clock on */
    wr16(R_CLKCTL, v);
    for(u32 t = 0; t < 100000; t++){ if(rd16(R_CLKCTL) & 0x0002) break; udelay(10); }
    wr16(R_CLKCTL, (u16)(rd16(R_CLKCTL) | 0x0004));                            /* SD clock on */
    udelay(2000);
}

/* What the last failed command was and why (error-status bits; 0x8000 = nothing happened at all within the wait).
 * After any command error the spec wants the CMD and DAT lines reset, or the next command may never start. */
static u32 last_idx, last_err, nerr;
static void cmd_fail(u32 idx, u32 err){
    if(!nerr++){ last_idx = idx; last_err = err; }           /* keep the FIRST failure: it is the cause, the rest is fallout */
    wr32(R_EIS, 0xFFFFFFFF);
    wr32(R_NIS, 0xFFFFFFFF);
    wr8(R_SWRST, 0x06);                                      /* reset the CMD and DAT lines */
    for(u32 t = 0; t < 10000 && (rd8(R_SWRST) & 6); t++) udelay(10);
}

/* one command; out[0] is the low response word (R6/R7 keep their payload there) */
static int sd_cmd(sdcard_t *c, u32 idx, u32 arg, u32 resp, int data, u32 *out){
    use(c);
    u32 t;
    for(t = 0; t < 200000; t++){
        if(!(rd32(R_PRESENT) & (ST_CMD_INHIBIT | ST_DAT_INHIBIT))) break;
        udelay(10);
    }
    if(t == 200000){ cmd_fail(idx, 0x4000); return -1; }          /* the lines never became free */
    wr32(R_NIS, 0xFFFFFFFF);
    wr32(R_EIS, 0xFFFFFFFF);
    wr32(R_ARG, arg);
    /* Command Index 13:8, Command Type 7:6, Data Present 5, Index Check 4, CRC Check 3,
     * response type 1:0 (none / 136 / 48 / 48-with-busy). */
    u32 chk = resp == RESP_R3 ? 0 : resp == RESP_136 ? 0x08 : (resp ? 0x18 : 0);
    u16 cmd = (u16)(((idx & 0x3F) << 8) | (resp & 3) | (data ? 0x0020 : 0) | chk);
    wr16(R_CMD, cmd);
    for(t = 0; t < 400000; t++){
        u32 e = rd32(R_EIS) & 0xFFFF;          /* the upper half is reserved and reads as 1 */
        if(e){ cmd_fail(idx, e); return -1; }
        if(rd32(R_NIS) & NI_CC) break;
        udelay(10);
    }
    if(t == 400000){ cmd_fail(idx, 0x8000); return -1; }
    wr32(R_NIS, NI_CC);
    if(out){
        out[0] = rd32(R_RESP);
        if(resp == RESP_136){
            out[1] = rd32(R_RESP + 4);
            out[2] = rd32(R_RESP + 8);
            out[3] = rd32(R_RESP + 12);
        }
    }
    return 0;
}

/* n blocks of 512 bytes at 'lba', through the buffer port */
static int sd_xfer(sdcard_t *c, u64 lba, u32 n, void *buf, int write){
    use(c);
    u8 *p = buf;
    u32 t;
    for(t = 0; t < 200000; t++){
        if(!(rd32(R_PRESENT) & (ST_CMD_INHIBIT | ST_DAT_INHIBIT))) break;
        udelay(10);
    }
    if(t == 200000) return -1;
    wr32(R_NIS, 0xFFFFFFFF);
    wr32(R_EIS, 0xFFFFFFFF);

    u32 xfer = write ? 0 : XF_READ;
    if(n > 1) xfer |= XF_MULTI | XF_BCEN | XF_AC12;
    wr16(R_BLKSIZE, 512);
    wr16(R_BLKCNT, (u16)n);
    wr16(R_XFER, (u16)xfer);
    wr32(R_ARG, c->lba_blocks ? (u32)lba : (u32)(lba * 512));

    u32 idx = write ? (n > 1 ? 25 : 24) : (n > 1 ? 18 : 17);
    wr16(R_CMD, (u16)(((idx & 0x3F) << 8) | RESP_48 | 0x0020 | 0x0018));

    for(u32 b = 0; b < n; b++){
        u32 want = write ? ST_WRITE_SPACE : ST_READ_AVAIL;
        for(t = 0; t < 400000; t++){
            u32 e = rd32(R_EIS) & 0xFFFF;
            if(e){ cmd_fail(idx, e); return -1; }
            if(rd32(R_PRESENT) & want) break;
            udelay(10);
        }
        if(t == 400000) return -1;
        for(int i = 0; i < 128; i++){
            if(write){
                u32 w = (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
                wr32(R_BUF, w);
                p += 4;
            } else {
                u32 w = rd32(R_BUF);
                p[0] = (u8)w; p[1] = (u8)(w >> 8); p[2] = (u8)(w >> 16); p[3] = (u8)(w >> 24);
                p += 4;
            }
        }
    }
    for(t = 0; t < 400000; t++){
        u32 e = rd32(R_EIS) & 0xFFFF;
        if(e){ cmd_fail(idx, e); return -1; }
        if(rd32(R_NIS) & NI_TC) break;
        udelay(10);
    }
    wr32(R_NIS, 0xFFFFFFFF);
    return t == 400000 ? -1 : 0;
}

static int sd_read(void *ctx, u64 lba, u32 n, void *buf){
    return sd_xfer(ctx, lba, n, buf, 0);
}
static int sd_write(void *ctx, u64 lba, u32 n, const void *buf){
    return sd_xfer(ctx, lba, n, (void *)buf, 1);
}
static int sd_flush(void *ctx){ (void)ctx; return 0; }

/* brings one card up; returns 0 and fills c. On failure the step is left in *why, so the
 * boot log says where it stopped (essential on a machine we cannot attach a debugger to). */
static int card_init(sdcard_t *c, u32 *why){
    u32 r[4] = { 0, 0, 0, 0 };
    int step = 0, cmd8 = 0;
    use(c);
    nerr = 0; last_idx = 0; last_err = 0;
    u32 caps = rd32(0x40);
    c->base_hz = caps_base_clock(caps);
    c->spec = rd16(0xFE) & 0xFF;

    wr8(R_SWRST, 0x01);                                    /* reset the whole host */
    for(u32 t = 0; t < 10000 && rd8(R_SWRST) & 1; t++) udelay(100);
    wr8(R_TIMEOUT, 0x0E);                                  /* the longest timeout */
    /* Polled, so no interrupt SIGNALS (0x38/0x3A stay 0) - but the status ENABLE registers (0x34/0x36) must be on:
     * the spec latches a status bit only when its enable bit is set, so with them at 0 a real controller never
     * reports Command Complete and the very first command (CMD0) looks like a timeout. */
    wr16(0x38, 0); wr16(0x3A, 0);
    wr16(R_NISEN, 0x00FF); wr16(R_EISEN, 0x01FF);
    wr32(R_NIS, 0xFFFFFFFF); wr32(R_EIS, 0xFFFFFFFF);
    wr8(R_HOSTCTL, 0);                                     /* 1-bit bus, default speed */
    /* power: off, then the voltage the controller says it has (3.3, else 3.0, else 1.8 V), then on - in steps,
     * as the spec asks and some controllers insist */
    u8 volt = (caps & (1u << 24)) ? 0x0E : (caps & (1u << 25)) ? 0x0C : (caps & (1u << 26)) ? 0x0A : 0x0E;
    wr8(R_POWER, 0);
    udelay(5000);
    wr8(R_POWER, volt);
    wr8(R_POWER, (u8)(volt | 1));
    udelay(20000);

    /* 400 kHz for the identification phase */
    clock_on(c, pick_div(c, 400000));

    /* Some controllers do not report card-detect (or report it late): note it, then try the card anyway. */
    if(!(rd32(R_PRESENT) & ST_CARD_PRESENT)){
        udelay(50000);
        if(!(rd32(R_PRESENT) & ST_CARD_PRESENT))
            console_printf("[sdhci] the controller says no card is in the slot (present state 0x%x); trying anyway\n", (u32)rd32(R_PRESENT));
    }

    if(sd_cmd(c, 0, 0, RESP_NONE, 0, 0) != 0){ step = 2; goto fail; }     /* GO_IDLE_STATE */
    udelay(2000);

    int v2 = 0;
    if(sd_cmd(c, 8, 0x1AA, RESP_48, 0, r) == 0 && (r[0] & 0xFFF) == 0x1AA) v2 = 1;
    cmd8 = v2 ? 1 : nerr ? 2 : 3;                           /* 1 answered, 2 no answer (an old card), 3 wrong echo */
    nerr = 0; last_idx = 0; last_err = 0;                   /* an old card not answering CMD8 is normal: count failures from here on */

    /* ACMD41 until the card is out of its power-up busy state */
    int ready = 0;
    u32 ocr = 0;
    for(int i = 0; i < 200; i++){
        if(sd_cmd(c, 55, 0, RESP_48, 0, r) != 0){ step = 3; goto fail; }
        u32 arg = 0x40FF8000u;                              /* HCS + 3.2-3.4 V */
        if(sd_cmd(c, 41, arg, RESP_R3, 0, r) == 0 && (r[0] & 0x80000000u)){ ready = 1; ocr = r[0]; break; }
        udelay(20000);
    }
    if(!ready){ step = 4; goto fail; }

    if(sd_cmd(c, 2, 0, RESP_136, 0, r) != 0){ step = 5; goto fail; }      /* ALL_SEND_CID */
    if(sd_cmd(c, 3, 0, RESP_48, 0, r) != 0){ step = 6; goto fail; }       /* SEND_RELATIVE_ADDR */
    u32 rca = r[0] & 0xFFFF0000u;
    if(!rca) rca = 1 << 16;

        u32 cw[4];
    if(sd_cmd(c, 9, rca, RESP_136, 0, cw) != 0){ step = 7; goto fail; }  /* SEND_CSD */
    if(sd_cmd(c, 7, rca, RESP_48, 0, r) != 0){ step = 8; goto fail; }     /* SELECT_CARD (R1b: the card holds DAT0 low while busy) */
    for(u32 t = 0; t < 100000 && !(rd32(R_PRESENT) & 0x00100000); t++) udelay(10);

    /* The 136-bit response puts the CSD's most significant byte in the last response
     * register: RESP3 holds bytes 0-2, RESP2 bytes 3-6, RESP1 bytes 7-10, RESP0 11-14. */
    u8 cb[16];
    cb[0] = (u8)(cw[3] >> 16); cb[1] = (u8)(cw[3] >> 8); cb[2] = (u8)cw[3];
    for(int i = 0; i < 4; i++){
        cb[3 + i] = (u8)(cw[2] >> (24 - 8 * i));
        cb[7 + i] = (u8)(cw[1] >> (24 - 8 * i));
        cb[11 + i] = (u8)(cw[0] >> (24 - 8 * i));
    }
    cb[15] = 0;

    /* capacity out of the CSD */
    u32 structure = (cb[0] >> 6) & 3;
    u64 sectors;
    if(structure == 1){
        u32 csize = ((u32)(cb[7] & 0x3F) << 16) | ((u32)cb[8] << 8) | cb[9];
        sectors = ((u64)csize + 1) << 10;                    /* 512 KB a unit, in 512-byte sectors */
        c->lba_blocks = 1;
    } else {
        u32 read_bl_len = cb[5] & 0x0F;
        u32 csize = ((u32)(cb[6] & 0x03) << 10) | ((u32)cb[7] << 2) | ((u32)cb[8] >> 6);
        u32 mult = ((u32)(cb[9] & 0x03) << 1) | ((u32)cb[10] >> 7);
        u64 bytes = ((u64)csize + 1) << (read_bl_len + 2 + mult);
        sectors = bytes / 512;
        c->lba_blocks = 0;
    }
    if(!sectors){ step = 9; goto fail; }

    /* the OCR from ACMD41: bit 30 says the card takes block addresses (CMD58 is SPI-mode only, not used) */
    if(structure == 1 || (ocr & 0x40000000u)) c->lba_blocks = 1;

    /* 4-bit bus, then a real clock */
    if(sd_cmd(c, 55, rca, RESP_48, 0, r) == 0) sd_cmd(c, 6, 2, RESP_48, 0, r);   /* ACMD6 */
    if(!c->lba_blocks) sd_cmd(c, 16, 512, RESP_48, 0, r);                          /* SET_BLOCKLEN */

    wr8(R_HOSTCTL, (u8)(rd8(R_HOSTCTL) | 0x02));              /* 4-bit bus, default speed (no high-speed mode) */
    clock_on(c, pick_div(c, 25000000));                      /* the card's default speed: 25 MHz at most */

    c->sectors = sectors;
    memset(c->model, 0, sizeof c->model);
    strcpy(c->model, structure == 1 || v2 ? "SDHC/SDXC card" : "SD card");
    return 0;

fail:
    *why = (u32)step;
    console_printf("[sdhci] card bring-up stopped at step %d (present 0x%x, clk 0x%x, power 0x%x, CMD8 %s, first failure: CMD%u error 0x%x%s, %u failed, last response %x)\n",
                   step, (u32)rd32(R_PRESENT), (u32)rd16(R_CLKCTL), (u32)rd8(R_POWER), cmd8 == 1 ? "ok" : cmd8 == 2 ? "no answer" : cmd8 == 3 ? "wrong echo" : "not reached", last_idx, last_err,
                   last_err == 0x8000 ? " (no sign of the command at all)" : last_err & 1 ? " (card did not answer)" : last_err & 2 ? " (bad CRC)" : last_err & 8 ? " (wrong index)" : "",
                   nerr, r[0]);
    return -1;
}

/* one byte of PCI config space (read-modify-write of its dword) */
static u8 cfg_rd8(pci_dev_t *d, u8 off){ return (u8)(pci_cfg_read32(d->bus, d->dev, d->fn, off & 0xFC) >> ((off & 3) * 8)); }
static void cfg_wr8(pci_dev_t *d, u8 off, u8 v){
    u32 sh = (u32)(off & 3) * 8;
    u32 w = pci_cfg_read32(d->bus, d->dev, d->fn, off & 0xFC);
    w = (w & ~(0xFFu << sh)) | ((u32)v << sh);
    pci_cfg_write32(d->bus, d->dev, d->fn, off & 0xFC, w);
}

/* The parts of Linux's sdhci_pci_o2_probe() that matter for polled PIO: unlock the vendor registers, point the
 * multi-function pin 3 at the card's 3.3 V supply (VCC3V#), stop CLKREQ# from gating the clock after card detect,
 * turn off the "infinite transfer" mode, lock again. (The capability / ADMA writes are left out: this driver
 * does neither.) */
static void o2_setup(pci_dev_t *d){
    if(d->device != 0x8220 && d->device != 0x8221 && d->device != 0x8320 && d->device != 0x8321) return;
    cfg_wr8(d, 0xD3, (u8)(cfg_rd8(d, 0xD3) & 0x7F));      /* unlock */
    cfg_wr8(d, 0xEE, 0x08);                               /* multi 3 -> VCC3V# */
    cfg_wr8(d, 0xEC, (u8)(cfg_rd8(d, 0xEC) | 0x20));      /* no CLKREQ# gating */
    cfg_wr8(d, 0xF1, (u8)(cfg_rd8(d, 0xF1) | 0x08));      /* no infinite transfer mode */
    cfg_wr8(d, 0xD3, (u8)(cfg_rd8(d, 0xD3) | 0x80));      /* lock */
}

int sdhci_init(void){
    for(int i = 0; i < pci_count() && ncards < MAXCTL; i++){
        pci_dev_t *pd = pci_get(i);
        /* an SD host controller (class 08.05); O2 Micro's reader (1217:xxxx, in the Dell Latitudes) is accepted whatever class it reports */
        int sd_class = pd->class_code == 0x08 && pd->subclass == 0x05;
        int o2 = pd->vendor == 0x1217 && pd->class_code == 0x08;
        if(!sd_class && !o2) continue;
        pci_enable(pd);
        u64 bar = pci_bar_base(pd, 0);
        if(!bar){
            console_printf("[sdhci] %04x:%04x has no memory BAR\n", pd->vendor, pd->device);
            continue;
        }
        vmm_map_region(bar, bar, 0x1000);
        sdcard_t *c = &cards[ncards];
        memset(c, 0, sizeof *c);
        c->base = (volatile u8 *)(unsigned long)bar;
        use(c);
        u32 why = 0;
        console_printf("[sdhci] %04x:%04x at %x, class %02x.%02x.%02x, caps %x, spec %u, present %x\n", pd->vendor, pd->device, (u32)bar,
                       pd->class_code, pd->subclass, pd->prog_if, (u32)rd32(0x40), (u32)(rd16(0xFE) & 0xFF), (u32)rd32(R_PRESENT));
        int okcard = -1;
        for(int attempt = 0; attempt < 3 && okcard != 0; attempt++){
            if(attempt) timer_sleep(200);                            /* the card may need a moment after power-up */
            okcard = card_init(c, &why);
        }
        if(okcard != 0 && pd->vendor == 0x1217 && why <= 4){
            /* O2 Micro readers have vendor registers in PCI config space (Linux sets them in sdhci-pci-o2micro.c) -
             * the card-power pin is one of them. Only done when the plain bring-up failed, then tried once more. */
            console_printf("[sdhci] no answer from the card: applying the O2 Micro setup and trying again\n");
            o2_setup(pd);
            timer_sleep(100);
            okcard = card_init(c, &why);
        }
        if(okcard != 0){
            console_printf("[sdhci] %04x:%04x: no usable SD card\n", pd->vendor, pd->device);
            continue;
        }
        console_printf("[sdhci] base clock %u MHz, card clock set to at most 25 MHz (divider %u)\n", c->base_hz / 1000000, pick_div(c, 25000000));
        blkdev_t bd;
        memset(&bd, 0, sizeof bd);
        bd.name[0] = 's'; bd.name[1] = 'd'; bd.name[2] = (char)('0' + ncards);
        bd.ctx = c;
        bd.read = sd_read; bd.write = sd_write; bd.flush = sd_flush;
        bd.sectors = c->sectors;
        strcpy(bd.model, c->model);
        console_printf("[sdhci] card: %s, %u MB%s\n", c->model, (u32)(c->sectors / 2048),
                       c->lba_blocks ? ", block addressed" : ", byte addressed");
        ncards++;
        blk_register(&bd);
    }
    if(!ncards){
        int seen = 0;
        for(int i = 0; i < pci_count(); i++){
            pci_dev_t *pd = pci_get(i);
            if(pd->class_code == 0x08){ seen++; console_printf("[sdhci] system peripheral %04x:%04x class %02x.%02x.%02x\n", pd->vendor, pd->device, pd->class_code, pd->subclass, pd->prog_if); }
        }
        console_printf("[sdhci] no SD card is usable (%d system peripheral(s) on the PCI bus)\n", seen);
    }
    return ncards ? 0 : -1;
}
