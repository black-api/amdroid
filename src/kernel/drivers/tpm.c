/* TPM 1.2/2.0 TIS FIFO transport at the standard PC MMIO locality. */
#include "amdroid/tpm.h"
#include "amdroid/vmm.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"

#define TPM_BASE 0xFED40000ull
#define TPM_ACCESS 0x000
#define TPM_STS 0x018
#define TPM_FIFO 0x024
#define TPM_DID_VID 0xF00
#define ACCESS_VALID 0x80
#define ACCESS_ACTIVE 0x20
#define ACCESS_REQUEST 0x02
#define STS_VALID 0x80
#define STS_COMMAND_READY 0x40
#define STS_GO 0x20
#define STS_DATA_AVAIL 0x10
#define STS_EXPECT 0x08
#define TIS_TIMEOUT 500u /* PIT ticks: five seconds at 100 Hz */
#define TPM_MAX_MESSAGE 4096
static volatile u8 *tis;
static u32 vendor, version;
static int present;
static int tis_command(const u8 *cmd,u32 cmdlen,u8 *resp,u32 cap,u32 *resp_len);

static u8 rd8(u32 reg){return tis[reg];}
static void wr8(u32 reg,u8 v){tis[reg]=v;}
static u32 rd32(u32 reg){
    return (u32)tis[reg]|((u32)tis[reg+1]<<8)|((u32)tis[reg+2]<<16)|((u32)tis[reg+3]<<24);
}
static int wait_access(u8 mask,u8 value){
    u64 end=timer_ticks()+TIS_TIMEOUT;
    for(u32 n=0;n<50000000u;n++){
        if((rd8(TPM_ACCESS)&mask)==value)return 0;
        if(timer_ticks()>=end)return -1;
    }
    return -1;
}
static int wait_status(u8 mask,u8 value){
    u64 end=timer_ticks()+TIS_TIMEOUT;
    for(u32 n=0;n<50000000u;n++){
        u8 s=rd8(TPM_STS);
        if((s&mask)==value && (s&STS_VALID))return 0;
        if(timer_ticks()>=end)return -1;
    }
    return -1;
}
static u16 burst_count(void){return (u16)(rd32(TPM_STS)>>8);}

int tpm_init(void){
    present=0; vendor=0; version=0;
    tis=(volatile u8 *)(u64)TPM_BASE;
    vmm_map_mmio_region(TPM_BASE,TPM_BASE,0x1000);
    u32 id=rd32(TPM_DID_VID);
    if(id==0xFFFFFFFFu || id==0 || (id&0xFFFFu)==0xFFFFu){tis=0;return -1;}
    vendor=id&0xFFFFu;
    wr8(TPM_ACCESS,ACCESS_REQUEST);
    if(wait_access(ACCESS_VALID|ACCESS_ACTIVE,ACCESS_VALID|ACCESS_ACTIVE)){
        tis=0;return -1;
    }
    /* First try TPM 2.0 Startup. A TPM already started by firmware returns
       TPM_RC_INITIALIZE (0x100); older TPM 1.2 devices reject this ordinal. */
    const u8 startup2[12]={0x80,0x01,0,0,0,12,0,0,1,0x44,0,0};
    u8 startup_resp[32];u32 startup_len=0;
    u32 rc=0xFFFFFFFFu;
    if(!tis_command(startup2,sizeof(startup2),startup_resp,sizeof(startup_resp),&startup_len) && startup_len>=10)
        rc=((u32)startup_resp[6]<<24)|((u32)startup_resp[7]<<16)|((u32)startup_resp[8]<<8)|startup_resp[9];
    if(rc==0 || rc==0x100u){
        version=20;
        u8 b[4];u16 got=0;
        if(tpm_get_random(b,sizeof(b),&got)!=0 || got==0){
            wr8(TPM_ACCESS,ACCESS_ACTIVE);tis=0;version=0;return -1;
        }
    } else {
        /* TPM 1.2 uses the same TIS FIFO transport but a different command
           tag, Startup ordinal, and GetRandom response format. */
        const u8 startup12[12]={0,0xC1,0,0,0,12,0,0,0,0x99,0,1};
        if(tis_command(startup12,sizeof(startup12),startup_resp,sizeof(startup_resp),&startup_len) || startup_len<10){
            wr8(TPM_ACCESS,ACCESS_ACTIVE);tis=0;return -1;
        }
        rc=((u32)startup_resp[6]<<24)|((u32)startup_resp[7]<<16)|((u32)startup_resp[8]<<8)|startup_resp[9];
        if(rc!=0 && rc!=0x26u){wr8(TPM_ACCESS,ACCESS_ACTIVE);tis=0;return -1;}
        version=12;
        u8 b[4];u16 got=0;
        if(tpm_get_random(b,sizeof(b),&got)!=0 || got==0){
            wr8(TPM_ACCESS,ACCESS_ACTIVE);tis=0;version=0;return -1;
        }
    }
    wr8(TPM_ACCESS,ACCESS_ACTIVE);
    present=1;
    console_printf("[tpm] TPM %u.%u TIS present (vendor 0x%x)\n",version/10,version%10,vendor);
    return 0;
}
int tpm_present(void){return present;}
u32 tpm_vendor_id(void){return vendor;}
u32 tpm_version(void){return version;}

static int tis_command(const u8 *cmd,u32 cmdlen,u8 *resp,u32 cap,u32 *resp_len){
    if(!tis || !cmd || !resp || !resp_len || cmdlen<10 || cmdlen>TPM_MAX_MESSAGE)return -1;
    wr8(TPM_STS,STS_COMMAND_READY);
    if(wait_status(STS_COMMAND_READY,STS_COMMAND_READY))return -1;
    u32 sent=0;
    while(sent<cmdlen){
        u16 burst=burst_count();
        if(!burst){ if(wait_status(STS_VALID,STS_VALID))return -1; continue; }
        u32 n=cmdlen-sent; if(n>burst)n=burst;
        for(u32 i=0;i<n;i++)wr8(TPM_FIFO,cmd[sent+i]);
        sent+=n;
    }
    if(wait_status(STS_EXPECT,0))return -1;
    wr8(TPM_STS,STS_GO);
    if(wait_status(STS_DATA_AVAIL,STS_DATA_AVAIL))return -1;
    u32 got=0, needed=10;
    while(got<needed){
        u16 burst=burst_count();
        if(!burst){ if(wait_status(STS_DATA_AVAIL,STS_DATA_AVAIL))return -1; continue; }
        u32 n=needed-got; if(n>burst)n=burst;
        if(n>cap-got)return -1;
        for(u32 i=0;i<n;i++)resp[got++]=rd8(TPM_FIFO);
        if(got==10){
            needed=((u32)resp[2]<<24)|((u32)resp[3]<<16)|((u32)resp[4]<<8)|resp[5];
            if(needed<10 || needed>cap || needed>TPM_MAX_MESSAGE)return -1;
        }
    }
    *resp_len=got;
    wr8(TPM_STS,STS_COMMAND_READY);
    return 0;
}

int tpm_get_random(void *buffer,u16 requested,u16 *received){
    if(!tis || !version || !buffer || !requested || requested>1024 || !received)return -1;
    u8 cmd[14]={0};
    if(version==20){
        cmd[0]=0x80;cmd[1]=0x01;cmd[5]=12;cmd[8]=0x01;cmd[9]=0x7B;
        cmd[10]=(u8)(requested>>8);cmd[11]=(u8)requested;
    } else {
        cmd[1]=0xC1;cmd[5]=14;cmd[9]=0x46;
        cmd[10]=0;cmd[11]=0;cmd[12]=(u8)(requested>>8);cmd[13]=(u8)requested;
    }
    u8 resp[TPM_MAX_MESSAGE];u32 len=0;
    if(tis_command(cmd,version==20?12:14,resp,sizeof(resp),&len))return -1;
    u32 rc=((u32)resp[6]<<24)|((u32)resp[7]<<16)|((u32)resp[8]<<8)|resp[9];
    if(rc)return -1;
    u32 n, data_off;
    if(version==20){
        if(len<12)return -1;
        n=((u32)resp[10]<<8)|resp[11]; data_off=12;
    } else {
        if(len<14)return -1;
        n=((u32)resp[10]<<24)|((u32)resp[11]<<16)|((u32)resp[12]<<8)|resp[13]; data_off=14;
    }
    if(n>requested || data_off+n>len)return -1;
    for(u32 i=0;i<n;i++)((u8 *)buffer)[i]=resp[data_off+i];
    *received=(u16)n;
    return 0;
}
