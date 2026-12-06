/* smp.c — starting the other CPU cores and handing them parallel work.
 *
 * Start-up (Intel SDM "MP initialization"): the ACPI MADT lists the cores' local APIC IDs.
 * The startup code (boot/ap.asm) is copied to 0x8000; each core gets INIT, then two startup
 * IPIs pointing there, and comes up in 64-bit mode on its own stack in ap_main(). One core
 * is started at a time, because they share the startup code's variables.
 *
 * Work: a core waits halted with interrupts on. smp_parallel() publishes a job, wakes the
 * cores with an IPI (vector 0xF0) and runs part 0 itself; each core runs its part and
 * counts itself done. The local APICs only carry these IPIs: the timer and devices still
 * reach the boot core through the 8259 PIC (virtual wire), as before. */
#include "amdroid/smp.h"
#include "amdroid/acpi.h"
#include "amdroid/vmm.h"
#include "amdroid/heap.h"
#include "amdroid/gdt.h"
#include "amdroid/idt.h"
#include "amdroid/timer.h"
#include "amdroid/console.h"
#include <string.h>

#define LAPIC_ID    0x020
#define LAPIC_EOI   0x0B0
#define LAPIC_SVR   0x0F0
#define LAPIC_ICRLO 0x300
#define LAPIC_ICRHI 0x310
#define WAKE_VEC    0xF0
#define SPUR_VEC    0xFF
#define AP_STACK    (64 * 1024)
#define TRAMP       0x8000

extern char ap_tramp_start[], ap_tramp_end[], ap_tramp_cr3[], ap_tramp_stack[], ap_tramp_entry[];

static volatile u8 *lapic;
u64 smp_lapic_eoi;                         /* address of the EOI register, for the stub below */
static int ncpus = 1;
static volatile int started;               /* the core being started has arrived */
static volatile int booting_index;

/* the job */
static volatile smp_fn job_fn;
static void *volatile job_arg;
static volatile int job_parts;
static volatile u32 job_gen;
static volatile int job_done;

static inline u32 lr(u32 off){ return *(volatile u32 *)(lapic + off); }
static inline void lw(u32 off, u32 v){ *(volatile u32 *)(lapic + off) = v; }
static void udelay(u32 us){ while(us--) __asm__ volatile("outb %%al,$0x80"::"a"(0)); }

/* the wake-up IPI only ends the core's hlt: acknowledge it and return */
__asm__(
".text\n"
".globl smp_wake_isr\n"
"smp_wake_isr:\n"
"\tpushq %rax\n"
"\tmovq smp_lapic_eoi(%rip), %rax\n"
"\tmovl $0, (%rax)\n"
"\tpopq %rax\n"
"\tiretq\n"
".globl smp_spurious_isr\n"
"smp_spurious_isr:\n"
"\tiretq\n"
".previous\n");
void smp_wake_isr(void);
void smp_spurious_isr(void);

static void ipi(u8 apic_id, u32 low){
    lw(LAPIC_ICRHI, (u32)apic_id << 24);
    lw(LAPIC_ICRLO, low);
    for(int t = 0; t < 100000 && (lr(LAPIC_ICRLO) & (1u << 12)); t++) __asm__ volatile("pause");
}

static void ap_main(void) __attribute__((noreturn));
static void ap_main(void){
    int me = booting_index;
    gdt_load_ap();
    idt_load();
    vmm_pat_init();                        /* the same memory types as the first core */
    lw(LAPIC_SVR, 0x100 | SPUR_VEC);       /* this core's APIC on */
    started = 1;
    u32 seen = job_gen;
    for(;;){
        __asm__ volatile("cli");
        if(job_gen != seen){
            seen = job_gen;
            __asm__ volatile("sti");
            if(me < job_parts) job_fn(job_arg, me, job_parts);
            __atomic_add_fetch(&job_done, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        __asm__ volatile("sti; hlt");      /* sti's one-instruction delay: no wake-up is missed */
    }
}

void smp_init(void){
    const acpi_cpus_t *c = acpi_cpus();
    if(!acpi_ready() || c->ncpus < 2 || !c->lapic_base){ console_puts("[smp] 1 CPU core\n"); return; }
    vmm_map_region(c->lapic_base, c->lapic_base, 0x1000);
    lapic = (volatile u8 *)(unsigned long)c->lapic_base;
    smp_lapic_eoi = c->lapic_base + LAPIC_EOI;
    idt_set_gate(WAKE_VEC, (u64)smp_wake_isr, 0x08, 0x8E);
    idt_set_gate(SPUR_VEC, (u64)smp_spurious_isr, 0x08, 0x8E);
    lw(LAPIC_SVR, lr(LAPIC_SVR) | 0x100 | SPUR_VEC);   /* the boot core's APIC on (its LINT0 stays as the BIOS set it) */
    u8 me = (u8)(lr(LAPIC_ID) >> 24);

    /* the startup code, and where it continues */
    u32 len = (u32)(ap_tramp_end - ap_tramp_start);
    memcpy((void *)TRAMP, ap_tramp_start, len);
    u64 cr3; __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    u64 entry = (u64)(unsigned long)ap_main;
    memcpy((u8 *)TRAMP + (ap_tramp_cr3 - ap_tramp_start), &cr3, 8);
    memcpy((u8 *)TRAMP + (ap_tramp_entry - ap_tramp_start), &entry, 8);

    for(int i = 0; i < c->ncpus; i++){
        u8 id = c->apic_id[i];
        if(id == me) continue;
        u8 *stack = kmalloc(AP_STACK);
        if(!stack) break;
        u64 top = (((u64)(unsigned long)(stack + AP_STACK)) & ~15ULL) - 8;   /* as if called */
        memcpy((u8 *)TRAMP + (ap_tramp_stack - ap_tramp_start), &top, 8);
        booting_index = ncpus;
        started = 0;
        __asm__ volatile("mfence" ::: "memory");
        ipi(id, 0x4500);                                   /* INIT */
        timer_sleep(10);
        ipi(id, 0x4600 | (TRAMP >> 12));                   /* STARTUP */
        udelay(200);
        if(!started) ipi(id, 0x4600 | (TRAMP >> 12));      /* and once more, as the SDM says */
        for(int t = 0; t < 100 && !started; t++) timer_sleep(1);
        if(started) ncpus++;
        else { console_printf("[smp] core with APIC id %u did not start\n", id); kfree(stack); }
    }
    console_printf("[smp] %d CPU cores running\n", ncpus);
}

int smp_cpus(void){ return ncpus; }

void smp_parallel(smp_fn fn, void *arg){
    if(ncpus < 2){ fn(arg, 0, 1); return; }
    job_fn = fn;
    job_arg = arg;
    job_parts = ncpus;
    job_done = 0;
    __asm__ volatile("mfence" ::: "memory");
    __atomic_add_fetch(&job_gen, 1, __ATOMIC_SEQ_CST);
    lw(LAPIC_ICRHI, 0);
    lw(LAPIC_ICRLO, (3u << 18) | WAKE_VEC);                /* to all the other cores */
    fn(arg, 0, ncpus);
    while(__atomic_load_n(&job_done, __ATOMIC_SEQ_CST) < ncpus - 1) __asm__ volatile("pause");
}
