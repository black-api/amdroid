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
#define RESP_136  1
#define RESP_48   2

#define MAXCTL 4

typedef struct {
    volatile u8 *base;
    u64 sectors;
    int lba_blocks;                     /* 1: the card takes block addresses (SDHC/SDXC) */
    char model[41];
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

/* one command; out[0] is the low response word (R6/R7 keep their payload there) */
static int sd_cmd(sdcard_t *c, u32 idx, u32 arg, u32 resp, int data, u32 *out){
    use(c);
    u32 t;
    for(t = 0; t < 200000; t++){
        if(!(rd32(R_PRESENT) & (ST_CMD_INHIBIT | ST_DAT_INHIBIT))) break;
        udelay(10);
    }
    if(t == 200000) return -1;
    wr32(R_NIS, 0xFFFFFFFF);
    wr32(R_EIS, 0xFFFFFFFF);
    wr32(R_ARG, arg);
    /* Command Index 13:8, Command Type 7:6, Data Present 5, Index Check 4, CRC Check 3,
     * response type 1:0 (none / 136 / 48 / 48-with-busy). */
    u16 cmd = (u16)(((idx & 0x3F) << 8) | (resp & 3) | (data ? 0x0020 : 0) |
                    (resp ? 0x0018 : 0));
    wr16(R_CMD, cmd);
    for(t = 0; t < 400000; t++){
        u32 e = rd32(R_EIS) & 0xFFFF;          /* the upper half is reserved and reads as 1 */
        if(e){ wr32(R_EIS, 0xFFFFFFFF); return -1; }
        if(rd32(R_NIS) & NI_CC) break;
        udelay(10);
    }
    if(t == 400000) return -1;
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
            if(e){ wr32(R_EIS, 0xFFFFFFFF); return -1; }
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
        if(e){ wr32(R_EIS, 0xFFFFFFFF); wr32(R_NIS, 0xFFFFFFFF); return -1; }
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
    u32 r[4];
    int step = 0;
    use(c);
    u32 base_hz = caps_base_clock(rd32(0x40));

    wr8(R_SWRST, 0x01);                                    /* reset the whole host */
    for(u32 t = 0; t < 10000 && rd8(R_SWRST) & 1; t++) udelay(100);
    wr8(R_TIMEOUT, 0x0E);                                  /* the longest timeout */
    wr32(R_NISEN, 0); wr32(R_EISEN, 0);                     /* polled: no interrupts */
    wr32(R_NIS, 0xFFFFFFFF); wr32(R_EIS, 0xFFFFFFFF);
    wr8(R_HOSTCTL, 0);                                     /* 1-bit bus, default speed */
    wr8(R_POWER, 0x0F);                                    /* SD bus power on, 3.3 V */
    udelay(2000);

    /* 400 kHz for the identification phase */
    u32 div = base_hz / (2 * 400000);
    if(div < 1) div = 1;
    if(div > 1023) div = 1023;
    clock_on(c, div);

    if(!(rd32(R_PRESENT) & ST_CARD_PRESENT)){ step = 1; goto fail; }

    if(sd_cmd(c, 0, 0, RESP_NONE, 0, 0) != 0){ step = 2; goto fail; }     /* GO_IDLE_STATE */
    udelay(2000);

    int v2 = 0;
    if(sd_cmd(c, 8, 0x1AA, RESP_48, 0, r) == 0 && (r[0] & 0xFFF) == 0x1AA) v2 = 1;

    /* ACMD41 until the card is out of its power-up busy state */
    int ready = 0;
    for(int i = 0; i < 200; i++){
        if(sd_cmd(c, 55, 0, RESP_48, 0, r) != 0){ step = 3; goto fail; }
        u32 arg = 0x40FF8000u;                              /* HCS + 3.2-3.4 V */
        if(sd_cmd(c, 41, arg, RESP_48, 0, r) == 0 && (r[0] & 0x80000000u)){ ready = 1; break; }
        udelay(20000);
    }
    if(!ready){ step = 4; goto fail; }

    if(sd_cmd(c, 2, 0, RESP_136, 0, r) != 0){ step = 5; goto fail; }      /* ALL_SEND_CID */
    if(sd_cmd(c, 3, 0, RESP_48, 0, r) != 0){ step = 6; goto fail; }       /* SEND_RELATIVE_ADDR */
    u32 rca = r[0] & 0xFFFF0000u;
    if(!rca) rca = 1 << 16;

        u32 cw[4];
    if(sd_cmd(c, 9, rca, RESP_136, 0, cw) != 0){ step = 7; goto fail; }  /* SEND_CSD */
    if(sd_cmd(c, 7, rca, RESP_48, 0, r) != 0){ step = 8; goto fail; }     /* SELECT_CARD */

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

    /* read the OCR back: bit 30 says the card takes block addresses */
    int c58 = sd_cmd(c, 58, 0, RESP_48, 0, r);
    if(structure == 1 || (c58 == 0 && (r[0] & 0x40000000u))) c->lba_blocks = 1;

    /* 4-bit bus, then a real clock */
    if(sd_cmd(c, 55, rca, RESP_48, 0, r) == 0) sd_cmd(c, 6, 2, RESP_48, 0, r);   /* ACMD6 */
    if(!c->lba_blocks) sd_cmd(c, 16, 512, RESP_48, 0, r);                          /* SET_BLOCKLEN */

    wr8(R_HOSTCTL, (u8)(rd8(R_HOSTCTL) | 0x02 | 0x04));      /* 4-bit, high speed */
    clock_on(c, 1);                                          /* base / 2 */

    c->sectors = sectors;
    memset(c->model, 0, sizeof c->model);
    strcpy(c->model, structure == 1 || v2 ? "SDHC/SDXC card" : "SD card");
    return 0;

fail:
    *why = (u32)step;
    console_printf("[sdhci] card bring-up stopped at step %d (present 0x%x, clk 0x%x, nis 0x%x, eis 0x%x, csd %x %x %x %x)\n",
                   step, (u32)rd32(R_PRESENT), (u32)rd16(R_CLKCTL), (u32)rd32(R_NIS), (u32)rd32(R_EIS),
                   r[0], r[1], r[2], r[3]);
    return -1;
}

int sdhci_init(void){
    for(int i = 0; i < pci_count() && ncards < MAXCTL; i++){
        pci_dev_t *pd = pci_get(i);
        if(!(pd->class_code == 0x08 && pd->subclass == 0x05)) continue;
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
        if(card_init(c, &why) != 0){
            console_printf("[sdhci] %04x:%04x: no usable SD card\n", pd->vendor, pd->device);
            continue;
        }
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
    return ncards ? 0 : -1;
}
