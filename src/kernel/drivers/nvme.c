/* Minimal synchronous NVMe NVM driver. One namespace, 512-byte logical blocks,
 * polling queues, and a page-sized DMA bounce buffer; no MSI or interrupts. */
#include "amdroid/nvme.h"
#include "amdroid/pci.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include "amdroid/timer.h"
#include <string.h>

#define REG_CAP 0x00
#define REG_VS 0x08
#define REG_INTMS 0x0C
#define REG_CC 0x14
#define REG_CSTS 0x1C
#define REG_AQA 0x24
#define REG_ASQ 0x28
#define REG_ACQ 0x30
#define NVME_TIMEOUT_TICKS 1000u /* ten seconds with the kernel's 100 Hz PIT */
#define QSIZE 64
#define CMD_FLUSH 0x00
#define CMD_WRITE 0x01
#define CMD_READ 0x02
#define ADM_CREATE_SQ 0x01
#define ADM_CREATE_CQ 0x05
#define ADM_IDENTIFY 0x06

typedef struct __attribute__((packed)) {
    u8 opcode, flags; u16 cid; u32 nsid; u64 rsvd, mptr, prp1, prp2;
    u32 cdw10,cdw11,cdw12,cdw13,cdw14,cdw15;
} nvme_cmd_t;
typedef struct __attribute__((packed)) {
    u32 result, rsvd; u16 sq_head,sq_id,cid,status;
} nvme_cpl_t;
static volatile u32 *regs;
static u32 db_stride, admin_sq_tail, admin_cq_head, io_sq_tail, io_cq_head;
static u16 admin_cid, io_cid;
static u8 admin_phase=1, io_phase=1;
static u32 namespace_id, lba_count;
static int online;
static nvme_cmd_t admin_sq[QSIZE] __attribute__((aligned(4096)));
static nvme_cpl_t admin_cq[QSIZE] __attribute__((aligned(4096)));
static nvme_cmd_t io_sq[QSIZE] __attribute__((aligned(4096)));
static nvme_cpl_t io_cq[QSIZE] __attribute__((aligned(4096)));
static u8 page[4096] __attribute__((aligned(4096)));
static u8 identify_data[4096] __attribute__((aligned(4096)));

static u32 r32(u32 off){ return regs[off/4]; }
static void w32(u32 off,u32 v){ regs[off/4]=v; }
static u64 r64(u32 off){ return (u64)r32(off)|((u64)r32(off+4)<<32); }
static volatile u32 *doorbell(u32 qid,int completion){
    u32 index=2*qid+(completion?1:0);
    return (volatile u32 *)((volatile u8 *)regs+0x1000+((u64)index<<db_stride));
}
static int wait_ready(int ready){
    u64 end=timer_ticks()+NVME_TIMEOUT_TICKS;
    for(u32 spins=0;spins<100000000u;spins++){
        if(!!(r32(REG_CSTS)&1)==ready)return 0;
        if(timer_ticks()>=end)return -1;
    }
    return -1;
}
static int submit_admin(nvme_cmd_t *cmd,u32 *result){
    u32 tail=admin_sq_tail;
    cmd->cid=++admin_cid;
    admin_sq[tail]=*cmd;
    __asm__ volatile("mfence" ::: "memory");
    admin_sq_tail=(tail+1)%QSIZE;
    *doorbell(0,0)=admin_sq_tail;
    u64 end=timer_ticks()+NVME_TIMEOUT_TICKS;
    for(u32 spins=0;spins<100000000u;spins++){
        __asm__ volatile("lfence" ::: "memory");
        nvme_cpl_t c=admin_cq[admin_cq_head];
        if((c.status&1)==admin_phase){
            admin_cq_head=(admin_cq_head+1)%QSIZE;
            if(!admin_cq_head) admin_phase^=1;
            *doorbell(0,1)=admin_cq_head;
            if(result)*result=c.result;
            return (c.status>>1)?-1:0;
        }
        if(timer_ticks()>=end)return -1;
    }
    return -1;
}
static int submit_io(nvme_cmd_t *cmd){
    u32 tail=io_sq_tail;
    cmd->cid=++io_cid;
    io_sq[tail]=*cmd;
    __asm__ volatile("mfence" ::: "memory");
    io_sq_tail=(tail+1)%QSIZE;
    *doorbell(1,0)=io_sq_tail;
    u64 end=timer_ticks()+NVME_TIMEOUT_TICKS;
    for(u32 spins=0;spins<100000000u;spins++){
        __asm__ volatile("lfence" ::: "memory");
        nvme_cpl_t c=io_cq[io_cq_head];
        if((c.status&1)==io_phase){
            io_cq_head=(io_cq_head+1)%QSIZE;
            if(!io_cq_head) io_phase^=1;
            *doorbell(1,1)=io_cq_head;
            return (c.status>>1)?-1:0;
        }
        if(timer_ticks()>=end)return -1;
    }
    return -1;
}
static int identify(u32 nsid,u32 cns,u32 *result){
    memset(identify_data,0,sizeof(identify_data));
    nvme_cmd_t c={0}; c.opcode=ADM_IDENTIFY; c.nsid=nsid;
    c.prp1=(u64)identify_data; c.cdw10=cns;
    return submit_admin(&c,result);
}
static int create_io_queues(void){
    nvme_cmd_t c={0};
    c.opcode=ADM_CREATE_CQ; c.prp1=(u64)io_cq;
    c.cdw10=1|((QSIZE-1)<<16); c.cdw11=1; /* physically contiguous, no IRQ */
    if(submit_admin(&c,0))return -1;
    memset(&c,0,sizeof(c)); c.opcode=ADM_CREATE_SQ; c.prp1=(u64)io_sq;
    c.cdw10=1|((QSIZE-1)<<16); c.cdw11=1|(1<<16); /* CQ id 1 */
    return submit_admin(&c,0);
}

int nvme_init(void){
    online=0; regs=0; namespace_id=0; lba_count=0;
    pci_dev_t *d=pci_find_class(0x01,0x08); /* NVM Express */
    if(!d)return -1;
    u64 bar=pci_bar_base(d,0);
    if(!bar || bar>=0x0000800000000000ull)return -1;
    pci_enable(d);
    u64 cap;
    /* Map registers first, including standard doorbells (extended below if needed). */
    regs=(volatile u32 *)(u64)bar;
    vmm_map_mmio_region(bar,bar,0x2000);
    cap=r64(REG_CAP);
    u32 dstrd=(u32)((cap>>32)&15);
    u64 mapbytes=0x1000+((u64)12<<dstrd)+4;
    mapbytes=(mapbytes+0xFFF)&~0xFFFull;
    if(mapbytes>0x100000){ regs=0; return -1; }
    if(mapbytes>0x2000)vmm_map_mmio_region(bar,bar,mapbytes);
    db_stride=dstrd;
    if(((cap>>48)&15)!=0){ regs=0; return -1; } /* 4 KiB pages must be supported (MPSMIN=0) */
    u32 maxq=(u32)(cap&0xFFFF)+1;
    if(maxq<QSIZE){ regs=0; return -1; }
    if(((cap>>37)&1)==0){ regs=0; return -1; } /* NVM command set */
    (void)r32(REG_VS);
    w32(REG_INTMS,0xFFFFFFFF); /* mask all controller interrupts */
    u32 cc=r32(REG_CC);
    if(cc&1){ w32(REG_CC,cc&~1u); if(wait_ready(0)){regs=0;return -1;} }
    memset(admin_sq,0,sizeof(admin_sq)); memset(admin_cq,0,sizeof(admin_cq));
    memset(io_sq,0,sizeof(io_sq)); memset(io_cq,0,sizeof(io_cq));
    admin_sq_tail=admin_cq_head=io_sq_tail=io_cq_head=0;
    admin_phase=io_phase=1; admin_cid=io_cid=0;
    w32(REG_AQA,(QSIZE-1)|((QSIZE-1)<<16));
    w32(REG_ASQ,(u32)(u64)admin_sq); w32(REG_ASQ+4,(u32)((u64)admin_sq>>32));
    w32(REG_ACQ,(u32)(u64)admin_cq); w32(REG_ACQ+4,(u32)((u64)admin_cq>>32));
    /* 4 KiB pages, 64-byte submissions, 16-byte completions, enable. */
    w32(REG_CC,(6u<<16)|(4u<<20)|1u);
    if(wait_ready(1)){regs=0;return -1;}
    if(identify(0,1,0)){regs=0;return -1;}
    u32 nn=*(u32 *)(identify_data+516);
    if(!nn) { regs=0; return -1; }
    for(u32 ns=1;ns<=nn;ns++){
        if(identify(ns,0,0))continue;
        u32 nlb=*(u32 *)identify_data;
        u8 flbas=identify_data[26]&15;
        if(!nlb || flbas>=16)continue;
        u16 metadata_size=*(u16 *)(identify_data+128+flbas*4);
        u8 lbads=identify_data[128+flbas*4+2];
        if(lbads!=9 || metadata_size)continue; /* plain 512-byte filesystem sectors only */
        namespace_id=ns; lba_count=nlb; break;
    }
    if(!namespace_id || create_io_queues()){regs=0;return -1;}
    online=1;
    console_printf("[nvme] namespace %u, %u 512-byte blocks\n",namespace_id,lba_count);
    return 0;
}
int nvme_disk_present(void){return online;}
static int transfer(u32 lba,u8 count,void *buf,int write){
    if(!online || !buf || !count || lba>=lba_count || (u32)count>lba_count-lba)return -1;
    u32 done=0;
    while(done<count){
        u32 n=count-done; if(n>8)n=8;
        if(write)memcpy(page,(u8 *)buf+done*512,n*512);
        nvme_cmd_t c={0}; c.opcode=write?CMD_WRITE:CMD_READ; c.nsid=namespace_id;
        c.prp1=(u64)page; c.cdw10=lba+done; c.cdw11=0; c.cdw12=n-1;
        if(submit_io(&c))return -1;
        if(!write)memcpy((u8 *)buf+done*512,page,n*512);
        done+=n;
    }
    return 0;
}
int nvme_read_sectors(u32 lba,u8 n,void *buf){return transfer(lba,n,buf,0);}
int nvme_write_sectors(u32 lba,u8 n,const void *buf){return transfer(lba,n,(void *)buf,1);}
int nvme_flush(void){
    if(!online)return -1;
    nvme_cmd_t c={0}; c.opcode=CMD_FLUSH; c.nsid=namespace_id;
    return submit_io(&c);
}
