/* Polling AHCI SATA disk driver. Uses a low-memory, statically allocated DMA
 * bounce buffer so arbitrary kernel buffers need not be physically contiguous.
 * Supports 48-bit LBA ATA disks; ATAPI/port multipliers are intentionally not
 * exposed as disks. */
#include "amdroid/ahci.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include <string.h>

#define HBA_CAP 0x00
#define HBA_GHC 0x04
#define HBA_PI  0x0C
#define HBA_CAP2 0x24
#define HBA_BOHC 0x28
#define GHC_HR (1u<<0)
#define GHC_IE (1u<<1)
#define CAP2_BOH (1u<<0)
#define BOHC_BOS (1u<<0)
#define BOHC_OOS (1u<<1)
#define BOHC_BB  (1u<<4)
#define HBA_PORTS 0x100
#define P_CLB 0x00
#define P_FB  0x08
#define P_IS  0x10
#define P_CMD 0x18
#define P_TFD 0x20
#define P_SIG 0x24
#define P_SSTS 0x28
#define P_SCTL 0x2C
#define P_SERR 0x30
#define P_CI  0x38
#define CMD_ST  (1u<<0)
#define CMD_FRE (1u<<4)
#define CMD_FR  (1u<<14)
#define CMD_CR  (1u<<15)
#define ATA_READ_DMA_EXT 0x25
#define ATA_WRITE_DMA_EXT 0x35
#define ATA_FLUSH_EXT 0xEA
#define SECTOR_SIZE 512
#define MAX_SECTORS 128
#define TABLE_BYTES 256

static volatile u32 *abar;
static int disk_port = -1;
static u32 port_count;
static u32 *dma_buf;
static u32 cmd_header[32][8] __attribute__((aligned(1024)));
static u8 received_fis[256] __attribute__((aligned(256)));
static u8 command_table[32][TABLE_BYTES] __attribute__((aligned(128)));
static u8 bounce[MAX_SECTORS * SECTOR_SIZE] __attribute__((aligned(4096)));

static u32 rd(volatile u32 *p, u32 off) { return p[off/4]; }
static void wr(volatile u32 *p, u32 off, u32 v) { p[off/4] = v; }
static volatile u32 *port_regs(int p) { return (volatile u32 *)((volatile u8 *)abar + HBA_PORTS + (u32)p*0x80); }
static int wait_clear(volatile u32 *p, u32 off, u32 mask) {
    for(u32 i=0;i<10000000;i++) if(!(rd(p,off)&mask)) return 0;
    return -1;
}
static int wait_ready(volatile u32 *p) {
    for(u32 i=0;i<10000000;i++) { u32 s=rd(p,P_TFD); if(!(s&0x88)) return 0; if(s&1) return -1; }
    return -1;
}
static void stop_port(volatile u32 *p) {
    u32 c=rd(p,P_CMD); wr(p,P_CMD,c&~CMD_ST);
    (void)wait_clear(p,P_CMD,CMD_CR);
    c=rd(p,P_CMD); wr(p,P_CMD,c&~CMD_FRE);
    (void)wait_clear(p,P_CMD,CMD_FR);
}
static int start_port(volatile u32 *p) {
    if(wait_clear(p,P_CMD,CMD_CR)) return -1;
    wr(p,P_CMD,rd(p,P_CMD)|CMD_FRE);
    wr(p,P_CMD,rd(p,P_CMD)|CMD_ST);
    return 0;
}

static int controller_handoff_reset(void){
    if(rd(abar,HBA_CAP2)&CAP2_BOH){
        u32 b=rd(abar,HBA_BOHC);
        wr(abar,HBA_BOHC,b|BOHC_OOS);
        for(u32 i=0;i<10000000;i++){
            b=rd(abar,HBA_BOHC);
            if(!(b&(BOHC_BOS|BOHC_BB))) break;
            if(i==9999999) return -1;
        }
    }
    wr(abar,HBA_GHC,rd(abar,HBA_GHC)|GHC_HR);
    for(u32 i=0;i<10000000;i++) if(!(rd(abar,HBA_GHC)&GHC_HR)) break;
    if(rd(abar,HBA_GHC)&GHC_HR) return -1;
    wr(abar,HBA_GHC,(rd(abar,HBA_GHC)| (1u<<31))&~GHC_IE);
    return 0;
}

int ahci_init(void) {
    disk_port=-1; abar=0;
    pci_dev_t *d=pci_find_class(0x01,0x06); /* SATA AHCI */
    if(!d) return -1;
    u64 base=pci_bar_base(d,5);
    if(!base || base >= 0x0000800000000000ull) { console_puts("[ahci] invalid BAR address\n"); return -1; }
    pci_enable(d);
    abar=(volatile u32 *)(u64)base;
    vmm_map_mmio_region(base,base,0x4000);
    /* Take ownership from BIOS, reset the HBA, enable AHCI mode, and keep
       controller interrupts disabled (this driver polls command completion). */
    if(controller_handoff_reset()){ console_puts("[ahci] controller handoff/reset timed out\n"); abar=0; return -1; }
    port_count=(rd(abar,HBA_CAP)&31)+1;
    u32 implemented=rd(abar,HBA_PI);
    for(u32 i=0;i<port_count && i<32;i++) {
        if(!(implemented&(1u<<i))) continue;
        volatile u32 *p=port_regs(i);
        u32 s=rd(p,P_SSTS), sig=rd(p,P_SIG);
        if((s&15)!=3 || ((s>>8)&15)!=1 || sig!=0x00000101) continue;
        disk_port=(int)i; break;
    }
    if(disk_port<0) { console_puts("[ahci] controller found, no SATA disk\n"); return -1; }
    volatile u32 *p=port_regs(disk_port);
    stop_port(p);
    dma_buf=(u32 *)bounce;
    /* Clear command list/tables/FIS area before programming DMA addresses. */
    memset(cmd_header,0,sizeof(cmd_header)); memset(received_fis,0,sizeof(received_fis));
    memset(command_table,0,sizeof(command_table));
    u64 clb_addr=(u64)&cmd_header[0][0], fb_addr=(u64)received_fis;
    wr(p,P_CLB,(u32)clb_addr); wr(p,P_CLB+4,(u32)(clb_addr>>32));
    wr(p,P_FB,(u32)fb_addr); wr(p,P_FB+4,(u32)(fb_addr>>32));
    wr(p,P_IS,0xFFFFFFFF); wr(p,P_SERR,0xFFFFFFFF);
    if(start_port(p)) { disk_port=-1; console_puts("[ahci] port failed to start\n"); return -1; }
    console_printf("[ahci] SATA disk on port %d\n",disk_port);
    return 0;
}

int ahci_disk_present(void) { return disk_port>=0; }

static int issue(u8 command, u64 lba, u16 count, int data) {
    if(disk_port<0) return -1;
    volatile u32 *p=port_regs(disk_port);
    if(wait_ready(p)) return -1;
    wr(p,P_IS,0xFFFFFFFF);
    u32 *h=&cmd_header[0][0];
    memset(h,0,32);
    h[0]=5 | (data ? (1u<<6) : 0); /* CFL=5 dwords; write flag for host-to-device */
    h[1]=0;
    h[2]=(u32)(u64)command_table;
    h[3]=(u32)((u64)command_table>>32);
    h[4]=data ? count*SECTOR_SIZE : 0;
    memset(command_table,0,TABLE_BYTES);
    u8 *fis=(u8 *)command_table;
    fis[0]=0x27; fis[1]=0x80; fis[2]=command;
    fis[4]=(u8)lba; fis[5]=(u8)(lba>>8); fis[6]=(u8)(lba>>16); fis[7]=0x40;
    fis[8]=(u8)(lba>>24); fis[9]=(u8)(lba>>32); fis[10]=(u8)(lba>>40);
    fis[12]=(u8)count; fis[13]=(u8)(count>>8);
    if(data) {
        u32 *prdt=(u32 *)((u8 *)command_table+0x80);
        prdt[0]=(u32)(u64)dma_buf; prdt[1]=(u32)((u64)dma_buf>>32);
        prdt[2]=0; prdt[3]=((u32)count*SECTOR_SIZE-1) | (1u<<31);
        h[0] |= 1u<<16; /* one PRDT entry */
    }
    __asm__ volatile("mfence" ::: "memory"); /* publish command and DMA buffers */
    wr(p,P_CI,1);
    for(u32 i=0;i<10000000;i++) {
        u32 is=rd(p,P_IS);
        if(is & ((1u<<30)|(1u<<29)|(1u<<28)|(1u<<27)|(1u<<26)|(1u<<24))) return -1;
        if(!(rd(p,P_CI)&1)) {
            __asm__ volatile("mfence" ::: "memory");
            return (rd(p,P_TFD)&1) ? -1 : 0;
        }
    }
    return -1;
}

static int transfer(u32 lba,u8 count,void *buf,int write) {
    if(disk_port<0 || !buf || !count || count>MAX_SECTORS) return -1;
    u32 done=0;
    while(done<count) {
        u32 n=count-done; if(n>MAX_SECTORS)n=MAX_SECTORS;
        if(write) memcpy(bounce,(const u8 *)buf+done*SECTOR_SIZE,n*SECTOR_SIZE);
        if(issue(write?ATA_WRITE_DMA_EXT:ATA_READ_DMA_EXT,(u64)lba+done,(u16)n,1)) return -1;
        if(!write) memcpy((u8 *)buf+done*SECTOR_SIZE,bounce,n*SECTOR_SIZE);
        done+=n;
    }
    return 0;
}
int ahci_read_sectors(u32 lba,u8 count,void *buf) { return transfer(lba,count,buf,0); }
int ahci_write_sectors(u32 lba,u8 count,const void *buf) { return transfer(lba,count,(void *)buf,1); }
int ahci_flush(void) { return issue(ATA_FLUSH_EXT,0,0,0); }
