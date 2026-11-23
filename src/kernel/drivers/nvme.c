/* nvme.c — NVMe SSDs (PCI class 01.08.02): M.2 drives in most PCs since ~2016, and QEMU's
 * "-device nvme". Polled: one admin queue pair and one I/O queue pair, interrupts off.
 * Data moves through 16 bounce pages (64 KB a command) described by PRP entries, the third
 * and later through a PRP list page. Namespace 1, 512-byte sectors. */
#include "amdroid/blk.h"
#include "amdroid/pci.h"
#include "amdroid/pmm.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include <string.h>

#define R_CAP  0x00
#define R_CC   0x14
#define R_CSTS 0x1C
#define R_AQA  0x24
#define R_ASQ  0x28
#define R_ACQ  0x30

#define QSZ 64
#define NBOUNCE 16

typedef struct { u32 *sq; u32 *cq; u16 tail, head; u8 phase; u16 id; } queue_t;

typedef struct {
    volatile u8 *regs;
    u32 stride;
    queue_t aq, ioq;
    u8 *bounce[NBOUNCE];
    u64 *prplist;
    u32 nsid;
    u16 cid;
} nvme_t;

static nvme_t ctl;
static int ready;

static inline u32 r32(u32 off){ return *(volatile u32 *)(ctl.regs + off); }
static inline void w32(u32 off, u32 v){ *(volatile u32 *)(ctl.regs + off) = v; }
static inline u64 r64(u32 off){ return (u64)r32(off) | ((u64)r32(off + 4) << 32); }
static inline void w64(u32 off, u64 v){ w32(off, (u32)v); w32(off + 4, (u32)(v >> 32)); }
static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80"::"a"(0)); }
static void *page(void){ void *p = pmm_alloc_page(); if(p) memset(p, 0, 4096); return p; }

/* submits one command and waits for its completion; returns the status (0 ok, -1 timeout) */
static int submit(queue_t *q, u32 *cmd){
    cmd[0] = (cmd[0] & 0xFFFF) | ((u32)ctl.cid << 16);
    u16 cid = ctl.cid++;
    memcpy(q->sq + q->tail * 16, cmd, 64);
    q->tail = (u16)((q->tail + 1) % QSZ);
    __asm__ volatile("mfence" ::: "memory");
    w32(0x1000 + (2 * q->id) * ctl.stride, q->tail);
    for(u32 t = 0; t < 50000; t++){                                 /* 5 s */
        volatile u32 *e = q->cq + q->head * 4;
        u32 st = e[3];
        if(((st >> 16) & 1) == q->phase){
            q->head = (u16)((q->head + 1) % QSZ);
            if(!q->head) q->phase ^= 1;
            w32(0x1000 + (2 * q->id + 1) * ctl.stride, q->head);
            if((st & 0xFFFF) != cid) continue;                      /* not ours (should not happen) */
            return (int)((st >> 17) & 0x7FFF);
        }
        udelay(100);
    }
    return -1;
}

static void set_prps(u32 *cmd, u32 bytes){
    u64 p1 = (u64)(unsigned long)ctl.bounce[0];
    cmd[6] = (u32)p1; cmd[7] = (u32)(p1 >> 32);
    u32 pages = (bytes + 4095) / 4096;
    u64 p2 = 0;
    if(pages == 2) p2 = (u64)(unsigned long)ctl.bounce[1];
    else if(pages > 2){
        for(u32 i = 1; i < pages; i++) ctl.prplist[i - 1] = (u64)(unsigned long)ctl.bounce[i];
        p2 = (u64)(unsigned long)ctl.prplist;
    }
    cmd[8] = (u32)p2; cmd[9] = (u32)(p2 >> 32);
}

static int io(u8 opc, u64 lba, u32 n){
    u32 cmd[16];
    memset(cmd, 0, sizeof cmd);
    cmd[0] = opc; cmd[1] = ctl.nsid;
    set_prps(cmd, n * 512);
    cmd[10] = (u32)lba; cmd[11] = (u32)(lba >> 32);
    cmd[12] = n - 1;
    int st = submit(&ctl.ioq, cmd);
    if(st){ console_printf("[nvme] %s at %u failed (status %x)\n", opc == 2 ? "read" : "write", (u32)lba, (u32)st); return -1; }
    return 0;
}

#define CHUNK (NBOUNCE * 8)

static int n_read(void *c, u64 lba, u32 n, void *buf){
    (void)c;
    u8 *out = buf;
    while(n){
        u32 k = n > CHUNK ? CHUNK : n;
        if(io(0x02, lba, k) != 0) return -1;
        for(u32 b = 0; b < k * 512; b += 4096){
            u32 m = k * 512 - b < 4096 ? k * 512 - b : 4096;
            memcpy(out + b, ctl.bounce[b / 4096], m);
        }
        lba += k; n -= k; out += k * 512;
    }
    return 0;
}
static int n_write(void *c, u64 lba, u32 n, const void *buf){
    (void)c;
    const u8 *in = buf;
    while(n){
        u32 k = n > CHUNK ? CHUNK : n;
        for(u32 b = 0; b < k * 512; b += 4096){
            u32 m = k * 512 - b < 4096 ? k * 512 - b : 4096;
            memcpy(ctl.bounce[b / 4096], in + b, m);
        }
        if(io(0x01, lba, k) != 0) return -1;
        lba += k; n -= k; in += k * 512;
    }
    return 0;
}
static int n_flush(void *c){
    (void)c;
    u32 cmd[16];
    memset(cmd, 0, sizeof cmd);
    cmd[0] = 0x00; cmd[1] = ctl.nsid;
    return submit(&ctl.ioq, cmd) ? -1 : 0;
}

int nvme_init(void){
    pci_dev_t *pd = 0;
    for(int i = 0; i < pci_count(); i++){
        pci_dev_t *c = pci_get(i);
        if(c->class_code == 0x01 && c->subclass == 0x08 && c->prog_if == 0x02){ pd = c; break; }
    }
    if(!pd) return -1;
    pci_enable(pd);
    u64 base = pci_bar_base(pd, 0);
    if(!base) return -1;
    vmm_map_region(base, base, 0x4000);
    ctl.regs = (volatile u8 *)(unsigned long)base;
    u64 cap = r64(R_CAP);
    ctl.stride = 4u << ((cap >> 32) & 0xF);
    u32 to = (u32)((cap >> 24) & 0xFF) * 500;                       /* ms the controller may take */
    if(!to) to = 2000;

    /* disable, set up the admin queues, enable */
    w32(R_CC, r32(R_CC) & ~1u);
    for(u32 t = 0; t < to * 10 && (r32(R_CSTS) & 1); t++) udelay(100);
    ctl.aq.sq = page(); ctl.aq.cq = page();
    ctl.ioq.sq = page(); ctl.ioq.cq = page();
    ctl.prplist = page();
    if(!ctl.aq.sq || !ctl.aq.cq || !ctl.ioq.sq || !ctl.ioq.cq || !ctl.prplist) return -1;
    for(int i = 0; i < NBOUNCE; i++){ ctl.bounce[i] = page(); if(!ctl.bounce[i]) return -1; }
    ctl.aq.id = 0; ctl.aq.phase = 1;
    ctl.ioq.id = 1; ctl.ioq.phase = 1;
    w32(R_AQA, ((QSZ - 1) << 16) | (QSZ - 1));
    w64(R_ASQ, (u64)(unsigned long)ctl.aq.sq);
    w64(R_ACQ, (u64)(unsigned long)ctl.aq.cq);
    w32(R_CC, (4u << 20) | (6u << 16) | 1u);                        /* CQ 16 B, SQ 64 B, 4 KB pages, enable */
    u32 t;
    for(t = 0; t < to * 10 && !(r32(R_CSTS) & 1); t++){ if(r32(R_CSTS) & 2) break; udelay(100); }
    if(!(r32(R_CSTS) & 1) || (r32(R_CSTS) & 2)){ console_puts("[nvme] controller did not start\n"); return -1; }

    u32 cmd[16];
    /* identify the controller: its model */
    memset(cmd, 0, sizeof cmd);
    cmd[0] = 0x06; set_prps(cmd, 4096); cmd[10] = 1;
    if(submit(&ctl.aq, cmd)) return -1;
    blkdev_t bd;
    memset(&bd, 0, sizeof bd);
    memcpy(bd.model, ctl.bounce[0] + 24, 40);
    for(int i = 39; i >= 0 && (bd.model[i] == ' ' || !bd.model[i]); i--) bd.model[i] = 0;
    /* identify namespace 1: its size and sector size */
    ctl.nsid = 1;
    memset(cmd, 0, sizeof cmd);
    cmd[0] = 0x06; cmd[1] = 1; set_prps(cmd, 4096); cmd[10] = 0;
    if(submit(&ctl.aq, cmd)) return -1;
    const u8 *ns = ctl.bounce[0];
    u64 nsze; memcpy(&nsze, ns, 8);
    u8 flbas = ns[26] & 0xF;
    u32 lbaf; memcpy(&lbaf, ns + 128 + 4 * flbas, 4);
    u32 lbads = (lbaf >> 16) & 0xFF;
    if(lbads != 9){ console_printf("[nvme] %u-byte sectors are not supported yet\n", 1u << lbads); return -1; }
    /* the I/O queues: completion first, then submission */
    memset(cmd, 0, sizeof cmd);
    cmd[0] = 0x05; { u64 a = (u64)(unsigned long)ctl.ioq.cq; cmd[6] = (u32)a; cmd[7] = (u32)(a >> 32); }
    cmd[10] = ((QSZ - 1) << 16) | 1; cmd[11] = 1;                  /* physically contiguous, no interrupts */
    if(submit(&ctl.aq, cmd)){ console_puts("[nvme] cannot create the completion queue\n"); return -1; }
    memset(cmd, 0, sizeof cmd);
    cmd[0] = 0x01; { u64 a = (u64)(unsigned long)ctl.ioq.sq; cmd[6] = (u32)a; cmd[7] = (u32)(a >> 32); }
    cmd[10] = ((QSZ - 1) << 16) | 1; cmd[11] = (1u << 16) | 1;
    if(submit(&ctl.aq, cmd)){ console_puts("[nvme] cannot create the submission queue\n"); return -1; }

    ready = 1;
    memcpy(bd.name, "nvme0", 6);
    bd.sectors = nsze;
    bd.read = n_read; bd.write = n_write; bd.flush = n_flush;
    blk_register(&bd);
    return 0;
}
