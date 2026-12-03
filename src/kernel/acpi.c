/* acpi.c — reading the ACPI tables, power off, reset, the power button and the CPU list.
 *
 * The tables are found from the RSDP (given by GRUB in a multiboot2 tag, or searched for in
 * the BIOS areas), then the RSDT/XSDT lists the rest. Only the values needed later are kept,
 * so nothing is read from the tables after boot. Power off writes the \_S5 sleep type found
 * in the DSDT's AML (the usual "_S5_ package" pattern, without an AML interpreter). */
#include "amdroid/acpi.h"
#include "amdroid/vmm.h"
#include "amdroid/console.h"
#include "amdroid/timer.h"
#include <string.h>

static inline void outb(u16 p, u8 v){ __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void outw(u16 p, u16 v){ __asm__ volatile("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline u16  inw(u16 p){ u16 v; __asm__ volatile("inw %1,%0":"=a"(v):"Nd"(p)); return v; }

static int ready;
static acpi_cpus_t cpus;
static u32 pm1a_cnt, pm1b_cnt, pm1a_evt, pm1b_evt, smi_cmd;
static u8  pm1_evt_len, acpi_enable_val;
static u16 slp_typa, slp_typb;
static int have_s5;
static int pwrbtn_fixed;               /* the power button is a fixed feature (polled here) */
static u8  reset_space, reset_val;
static u64 reset_addr;
static int have_reset;
static char summary[120];

/* ACPI tables live in reserved memory, which is mapped only where it is needed */
static void map(u64 phys, u64 len){
    u64 a = phys & ~0xFFFULL, e = (phys + len + 0xFFF) & ~0xFFFULL;
    if(a < (1ULL << 30)) return;            /* the first 1 GB is mapped already */
    vmm_map_region(a, a, e - a);
}
static const u8 *table(u64 phys){
    map(phys, 36);
    const u8 *t = (const u8 *)(unsigned long)phys;
    u32 len; memcpy(&len, t + 4, 4);
    map(phys, len);
    return t;
}
static int sum_ok(const u8 *p, u32 n){ u8 s = 0; for(u32 i = 0; i < n; i++) s += p[i]; return s == 0; }
static u32 r32(const u8 *p){ u32 v; memcpy(&v, p, 4); return v; }
static u64 r64(const u8 *p){ u64 v; memcpy(&v, p, 8); return v; }

static const u8 *find_rsdp(void){
    /* the EBDA's first 1 KB, then the BIOS ROM area */
    u16 seg;
    __asm__ volatile("movw 0x40E, %0" : "=r"(seg));    /* the BIOS data area: EBDA segment */
    u64 ebda = (u64)seg << 4;
    if(ebda >= 0x80000 && ebda < 0xA0000)
        for(u64 a = ebda; a < ebda + 1024; a += 16)
            if(!memcmp((const void *)(unsigned long)a, "RSD PTR ", 8) && sum_ok((const u8 *)(unsigned long)a, 20)) return (const u8 *)(unsigned long)a;
    for(u64 a = 0xE0000; a < 0x100000; a += 16)
        if(!memcmp((const void *)(unsigned long)a, "RSD PTR ", 8) && sum_ok((const u8 *)(unsigned long)a, 20)) return (const u8 *)(unsigned long)a;
    return 0;
}

/* \_S5: "_S5_" then PackageOp (0x12), PkgLength, NumElements, then the two sleep types */
/* A battery is an ACPI device with _HID "PNP0C0A" (a Control Method Battery). In AML a _HID is
 * the 32-bit EISA id, written as DWordPrefix 0x0C + 41 D0 0C 0A. Without an AML interpreter this
 * only says one exists; its charge level lives behind _BST in the embedded controller. */
static int battery_found;
static void scan_battery(const u8 *t){
    u32 len = r32(t + 4);
    for(u32 i = 36; i + 5 <= len; i++)
        if(t[i] == 0x0C && t[i+1] == 0x41 && t[i+2] == 0xD0 && t[i+3] == 0x0C && t[i+4] == 0x0A){ battery_found = 1; return; }
}
int acpi_battery_present(void){ return battery_found; }

static void parse_s5(const u8 *dsdt){
    u32 len = r32(dsdt + 4);
    for(u32 i = 36; i + 8 < len; i++){
        if(memcmp(dsdt + i, "_S5_", 4)) continue;
        if(!(dsdt[i - 1] == 0x08 || (dsdt[i - 2] == 0x08 && dsdt[i - 1] == '\\'))) continue;   /* NameOp */
        const u8 *p = dsdt + i + 4;
        if(*p != 0x12) continue;
        p++;
        p += ((*p & 0xC0) >> 6) + 1;          /* PkgLength */
        p++;                                  /* NumElements */
        u16 v[2];
        for(int k = 0; k < 2; k++){
            if(*p == 0x0A){ p++; v[k] = *p++; }           /* BytePrefix */
            else if(*p == 0x00 || *p == 0x01){ v[k] = *p++; }   /* ZeroOp / OneOp */
            else if(*p == 0xFF){ v[k] = 0; p++; }
            else { v[k] = *p++; }
        }
        slp_typa = (u16)(v[0] << 10);
        slp_typb = (u16)(v[1] << 10);
        have_s5 = 1;
        return;
    }
}

static void parse_fadt(const u8 *f){
    u32 len = r32(f + 4);
    smi_cmd = r32(f + 48);
    acpi_enable_val = f[52];
    pm1a_evt = r32(f + 56); pm1b_evt = r32(f + 60);
    pm1a_cnt = r32(f + 64); pm1b_cnt = r32(f + 68);
    pm1_evt_len = f[88];
    u32 flags = len >= 116 ? r32(f + 112) : 0;
    pwrbtn_fixed = !(flags & (1u << 4));
    if(len >= 129 && (flags & (1u << 10))){
        reset_space = f[116];
        reset_addr = r64(f + 120);
        reset_val = f[128];
        have_reset = reset_addr != 0;
    }
    u64 dsdt = r32(f + 40);
    if(len >= 148 && r64(f + 140)) dsdt = r64(f + 140);
    if(dsdt){
        const u8 *d = table(dsdt);
        if(!memcmp(d, "DSDT", 4)){ parse_s5(d); scan_battery(d); }
    }
}

static void parse_madt(const u8 *m){
    u32 len = r32(m + 4);
    cpus.lapic_base = r32(m + 36);
    for(u32 o = 44; o + 2 <= len; ){
        u8 type = m[o], l = m[o + 1];
        if(l < 2) break;
        if(type == 0 && l >= 8){                                   /* a processor's local APIC */
            u32 fl = r32(m + o + 4);
            if((fl & 1) && cpus.ncpus < ACPI_MAX_CPUS) cpus.apic_id[cpus.ncpus++] = m[o + 3];
        } else if(type == 1 && l >= 12 && !cpus.ioapic_base){       /* an I/O APIC */
            cpus.ioapic_base = r32(m + o + 4);
        } else if(type == 5 && l >= 12){                            /* 64-bit local APIC address */
            cpus.lapic_base = r64(m + o + 4);
        }
        o += l;
    }
}

void acpi_init(const void *mb2_rsdp){
    const u8 *rsdp = mb2_rsdp ? (const u8 *)mb2_rsdp : find_rsdp();
    if(!rsdp || memcmp(rsdp, "RSD PTR ", 8)){ console_puts("[acpi] no tables found\n"); return; }
    u8 rev = rsdp[15];
    u64 xsdt = rev >= 2 ? r64(rsdp + 24) : 0;
    u64 rsdt = r32(rsdp + 16);
    const u8 *root = table(xsdt ? xsdt : rsdt);
    int wide = xsdt != 0;
    u32 n = (r32(root + 4) - 36) / (wide ? 8 : 4);
    for(u32 i = 0; i < n; i++){
        u64 a = wide ? r64(root + 36 + 8 * i) : r32(root + 36 + 4 * i);
        if(!a) continue;
        const u8 *t = table(a);
        if(!memcmp(t, "FACP", 4)) parse_fadt(t);
        else if(!memcmp(t, "APIC", 4)) parse_madt(t);
        else if(!memcmp(t, "SSDT", 4)) scan_battery(t);
    }
    /* switch the chipset to ACPI mode, so the OS gets the power button */
    if(pm1a_cnt && smi_cmd && acpi_enable_val && !(inw((u16)pm1a_cnt) & 1)){
        outb((u16)smi_cmd, acpi_enable_val);
        for(int t = 0; t < 300 && !(inw((u16)pm1a_cnt) & 1); t++) timer_sleep(10);
    }
    /* clear a stale power-button press, and keep its interrupt off: it is polled */
    if(pm1a_evt){
        outw((u16)pm1a_evt, 1u << 8);
        /* enable the button's event: some chipsets (and QEMU) only record presses when it is
         * on. Its SCI stays masked at the PIC (IRQ 9), so it is still only polled. */
        if(pm1_evt_len >= 4){
            u16 en = (u16)(pm1a_evt + pm1_evt_len / 2);
            outw(en, (u16)(inw(en) | (1u << 8)));
        }
    }
    ready = 1;
    char *s = summary;
    const char *parts[] = { "ACPI: ", have_s5 ? "power off, " : "no power off, ", have_reset ? "reset register, " : "",
                            pwrbtn_fixed ? "power button" : "power button via AML (not handled)" };
    s[0] = 0;
    for(u32 i = 0; i < sizeof parts / sizeof parts[0]; i++){ u32 k = (u32)strlen(s); strcpy(s + k, parts[i]); }
    console_printf("[acpi] %s; %d CPU%s\n", summary + 6, cpus.ncpus, cpus.ncpus == 1 ? "" : "s");
    console_printf("[acpi] PM1a_EVT %x len %u, PM1a_CNT %x, SMI %x/%x, S5 %x/%x, SCI_EN %u\n", pm1a_evt, pm1_evt_len,
                   pm1a_cnt, smi_cmd, acpi_enable_val, slp_typa >> 10, slp_typb >> 10, pm1a_cnt ? (inw((u16)pm1a_cnt) & 1) : 0);
}

int acpi_ready(void){ return ready; }
const acpi_cpus_t *acpi_cpus(void){ return &cpus; }
const char *acpi_summary(void){ return summary; }

int acpi_power_button(void){
    if(!ready || !pm1a_evt || !pwrbtn_fixed) return 0;
    u16 st = inw((u16)pm1a_evt);
    if(pm1b_evt) st |= inw((u16)pm1b_evt);
    if(!(st & (1u << 8))) return 0;
    outw((u16)pm1a_evt, 1u << 8);                 /* write 1 to clear */
    if(pm1b_evt) outw((u16)pm1b_evt, 1u << 8);
    return 1;
}

void acpi_poweroff(void){
    if(!ready || !have_s5 || !pm1a_cnt) return;
    __asm__ volatile("cli");
    outw((u16)pm1a_cnt, (u16)(slp_typa | (1u << 13)));
    if(pm1b_cnt) outw((u16)pm1b_cnt, (u16)(slp_typb | (1u << 13)));
    for(volatile int i = 0; i < 10000000; i++) ;   /* it takes a moment */
    __asm__ volatile("sti");
}

void acpi_reboot(void){
    __asm__ volatile("cli");
    if(have_reset){
        if(reset_space == 1) outb((u16)reset_addr, reset_val);                  /* I/O port */
        else if(reset_space == 0){ map(reset_addr, 1); *(volatile u8 *)(unsigned long)reset_addr = reset_val; }
        for(volatile int i = 0; i < 1000000; i++) ;
    }
    outb(0xCF9, 0x02); outb(0xCF9, 0x06);                                        /* PCI reset control */
    for(volatile int i = 0; i < 1000000; i++) ;
    outb(0x64, 0xFE);                                                            /* keyboard controller */
    for(volatile int i = 0; i < 1000000; i++) ;
    /* last resort: a triple fault */
    struct { u16 limit; u64 base; } __attribute__((packed)) idt0 = { 0, 0 };
    __asm__ volatile("lidt %0; int $3" :: "m"(idt0));
}
