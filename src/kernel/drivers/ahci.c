/* ahci.c — SATA disks through an AHCI controller (PCI class 01.06), the way nearly every
 * PC since ~2008 (and QEMU's q35 machine) attaches its disks. Polled, one command slot per
 * port. Transfers go through a bounce buffer of 16 pages (64 KB, 128 sectors) described by
 * a 16-entry PRD table, so callers' buffers need not be physically contiguous. */
#include "amdroid/blk.h"
#include "amdroid/pci.h"
#include "amdroid/pmm.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include "amdroid/timer.h"
#include <string.h>

#define HBA_CAP   0x00
#define HBA_GHC   0x04
#define HBA_PI    0x0C
#define P_CLB     0x00
#define P_CLBU    0x04
#define P_FB      0x08
#define P_FBU     0x0C
#define P_IS      0x10
#define P_IE      0x14
#define P_CMD     0x18
#define P_TFD     0x20
#define P_SIG     0x24
#define P_SSTS    0x28
#define P_SERR    0x30
#define P_CI      0x38

#define CMD_ST  (1u << 0)
#define CMD_FRE (1u << 4)
#define CMD_FR  (1u << 14)
#define CMD_CR  (1u << 15)

#define NBOUNCE 16                    /* pages: 64 KB a command */
#define MAXDISK 4

typedef struct {
    volatile u8 *port;
    u8 *clb;                          /* command list (slot 0 used) + received FIS */
    u8 *tbl;                          /* command table for slot 0 */
    u8 *bounce[NBOUNCE];
    int s64;                          /* 64-bit addresses */
} adisk_t;

static volatile u8 *abar;
static adisk_t disks[MAXDISK];
static int ndisks;

static inline u32 prd(volatile u8 *p, u32 off){ return *(volatile u32 *)(p + off); }
static inline void pwr(volatile u8 *p, u32 off, u32 v){ *(volatile u32 *)(p + off) = v; }
static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80"::"a"(0)); }

static int wait_clear(volatile u8 *p, u32 off, u32 bits, u32 ms){
    for(u32 t = 0; t < ms * 10; t++){ if(!(prd(p, off) & bits)) return 0; udelay(100); }
    return -1;
}

/* builds and runs one command on slot 0; 'bytes' moved through the bounce pages */
static int run(adisk_t *d, u8 cmd, u64 lba, u32 count, u32 bytes, int write){
    volatile u8 *p = d->port;
    if(wait_clear(p, P_TFD, 0x88, 1000) != 0) return -1;          /* BSY | DRQ */
    /* command header 0 */
    u32 nprd = (bytes + 4095) / 4096;
    u32 *h = (u32 *)d->clb;
    h[0] = 5 | (write ? (1u << 6) : 0) | (nprd << 16);            /* 5-dword FIS */
    h[1] = 0;
    u64 t = (u64)(unsigned long)d->tbl;
    h[2] = (u32)t; h[3] = (u32)(t >> 32);
    /* the FIS: register host to device */
    memset(d->tbl, 0, 0x80 + 16 * NBOUNCE);
    u8 *f = d->tbl;
    f[0] = 0x27; f[1] = 0x80; f[2] = cmd;
    f[4] = (u8)lba; f[5] = (u8)(lba >> 8); f[6] = (u8)(lba >> 16); f[7] = 0x40;   /* LBA mode */
    f[8] = (u8)(lba >> 24); f[9] = (u8)(lba >> 32); f[10] = (u8)(lba >> 40);
    f[12] = (u8)count; f[13] = (u8)(count >> 8);
    /* PRD table */
    u32 left = bytes;
    for(u32 i = 0; i < nprd; i++){
        u32 *e = (u32 *)(d->tbl + 0x80 + 16 * i);
        u64 a = (u64)(unsigned long)d->bounce[i];
        e[0] = (u32)a; e[1] = (u32)(a >> 32); e[2] = 0;
        u32 n = left > 4096 ? 4096 : left;
        e[3] = n - 1;
        left -= n;
    }
    __asm__ volatile("mfence" ::: "memory");
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_CI, 1);
    for(u32 t2 = 0; t2 < 50000; t2++){                              /* 5 s */
        if(!(prd(p, P_CI) & 1)) break;
        if(prd(p, P_IS) & (1u << 30)) break;                         /* task file error */
        udelay(100);
    }
    if((prd(p, P_CI) & 1) || (prd(p, P_TFD) & 1) || (prd(p, P_IS) & (1u << 30))){
        console_printf("[ahci] command %x at %u failed (tfd %x)\n", cmd, (u32)lba, prd(p, P_TFD));
        pwr(p, P_IS, 0xFFFFFFFF);
        return -1;
    }
    return 0;
}

#define CHUNK (NBOUNCE * 8)           /* sectors a command */

static int a_read(void *c, u64 lba, u32 n, void *buf){
    adisk_t *d = c;
    u8 *out = buf;
    while(n){
        u32 k = n > CHUNK ? CHUNK : n;
        if(run(d, 0x25, lba, k, k * 512, 0) != 0) return -1;      /* READ DMA EXT */
        for(u32 b = 0; b < k * 512; b += 4096){
            u32 m = k * 512 - b < 4096 ? k * 512 - b : 4096;
            memcpy(out + b, d->bounce[b / 4096], m);
        }
        lba += k; n -= k; out += k * 512;
    }
    return 0;
}
static int a_write(void *c, u64 lba, u32 n, const void *buf){
    adisk_t *d = c;
    const u8 *in = buf;
    while(n){
        u32 k = n > CHUNK ? CHUNK : n;
        for(u32 b = 0; b < k * 512; b += 4096){
            u32 m = k * 512 - b < 4096 ? k * 512 - b : 4096;
            memcpy(d->bounce[b / 4096], in + b, m);
        }
        if(run(d, 0x35, lba, k, k * 512, 1) != 0) return -1;      /* WRITE DMA EXT */
        lba += k; n -= k; in += k * 512;
    }
    return 0;
}
static int a_flush(void *c){ return run(c, 0xEA, 0, 0, 0, 0); }   /* FLUSH CACHE EXT */

static void *page(void){ void *p = pmm_alloc_page(); if(p) memset(p, 0, 4096); return p; }

static void port_start(adisk_t *d){
    volatile u8 *p = d->port;
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_ST);
    wait_clear(p, P_CMD, CMD_CR, 500);
    pwr(p, P_CMD, prd(p, P_CMD) & ~CMD_FRE);
    wait_clear(p, P_CMD, CMD_FR, 500);
    u64 clb = (u64)(unsigned long)d->clb, fb = clb + 1024;
    pwr(p, P_CLB, (u32)clb); pwr(p, P_CLBU, (u32)(clb >> 32));
    pwr(p, P_FB, (u32)fb);   pwr(p, P_FBU, (u32)(fb >> 32));
    pwr(p, P_SERR, 0xFFFFFFFF);
    pwr(p, P_IS, 0xFFFFFFFF);
    pwr(p, P_IE, 0);                                                /* polled */
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_FRE);
    pwr(p, P_CMD, prd(p, P_CMD) | CMD_ST);
}

static void ident_string(const u16 *id, int w0, int words, char *out){
    int n = 0;
    for(int i = 0; i < words; i++){ out[n++] = (char)(id[w0 + i] >> 8); out[n++] = (char)id[w0 + i]; }
    out[n] = 0;
    while(n > 0 && out[n - 1] == ' ') out[--n] = 0;
}

int ahci_init(void){
    pci_dev_t *pd = 0;
    for(int i = 0; i < pci_count(); i++){
        pci_dev_t *c = pci_get(i);
        if(c->class_code == 0x01 && c->subclass == 0x06){ pd = c; break; }
    }
    if(!pd) return -1;
    pci_enable(pd);
    u64 base = pci_bar_base(pd, 5);
    if(!base) return -1;
    vmm_map_region(base, base, 0x2000);
    abar = (volatile u8 *)(unsigned long)base;
    pwr(abar, HBA_GHC, prd(abar, HBA_GHC) | (1u << 31));          /* AHCI mode */
    int s64 = (prd(abar, HBA_CAP) >> 31) & 1;
    u32 pi = prd(abar, HBA_PI);
    for(int pn = 0; pn < 32 && ndisks < MAXDISK; pn++){
        if(!(pi & (1u << pn))) continue;
        volatile u8 *p = abar + 0x100 + 0x80 * pn;
        u32 ssts = prd(p, P_SSTS);
        if((ssts & 0xF) != 3) continue;                             /* no device or no PHY link */
        if(prd(p, P_SIG) != 0x00000101) continue;                   /* a SATA disk (not ATAPI) */
        adisk_t *d = &disks[ndisks];
        d->port = p; d->s64 = s64;
        d->clb = page(); d->tbl = page();
        if(!d->clb || !d->tbl) return -1;
        for(int b = 0; b < NBOUNCE; b++){ d->bounce[b] = page(); if(!d->bounce[b]) return -1; }
        port_start(d);
        if(run(d, 0xEC, 0, 0, 512, 0) != 0) continue;               /* IDENTIFY DEVICE */
        const u16 *id = (const u16 *)d->bounce[0];
        blkdev_t bd;
        memset(&bd, 0, sizeof bd);
        bd.name[0] = 's'; bd.name[1] = 'a'; bd.name[2] = 't'; bd.name[3] = 'a'; bd.name[4] = (char)('0' + ndisks);
        ident_string(id, 27, 20, bd.model);
        u64 n48 = (u64)id[100] | ((u64)id[101] << 16) | ((u64)id[102] << 32) | ((u64)id[103] << 48);
        bd.sectors = n48 ? n48 : ((u32)id[60] | ((u32)id[61] << 16));
        bd.ctx = d; bd.read = a_read; bd.write = a_write; bd.flush = a_flush;
        ndisks++;
        blk_register(&bd);
    }
    return ndisks ? 0 : -1;
}
