#include "amdroid/idt.h"
#include "amdroid/console.h"
#include "amdroid/types.h"
#include "amdroid/timer.h"
#include "amdroid/keyboard.h"
#include "amdroid/mouse.h"
#include "amdroid/gdt.h"
#include "amdroid/sched.h"
#include "amdroid/syscall.h"
#include "amdroid/vm.h"
#include "amdroid/serial.h"
#include "amdroid/bootguard.h"

struct idt_entry {
    u16 offset_low;
    u16 selector;
    u8  ist;
    u8  type_attr;
    u16 offset_mid;
    u32 offset_high;
    u32 reserved;
} __attribute__((packed));

struct idt_ptr {
    u16 limit;
    u64 base;
} __attribute__((packed));

static struct idt_entry idt[256];
static struct idt_ptr idtp;

/* extern stubs (isr_stubs.asm) */
#define DECL(n) extern void isr_##n(void);
DECL(0) DECL(1) DECL(2) DECL(3) DECL(4) DECL(5) DECL(6) DECL(7)
DECL(8) DECL(9) DECL(10) DECL(11) DECL(12) DECL(13) DECL(14) DECL(15)
DECL(16) DECL(17) DECL(18) DECL(19) DECL(20) DECL(21) DECL(22) DECL(23)
DECL(24) DECL(25) DECL(26) DECL(27) DECL(28) DECL(29) DECL(30) DECL(31)
DECL(32) DECL(33) DECL(34) DECL(35) DECL(36) DECL(37) DECL(38) DECL(39)
DECL(40) DECL(41) DECL(42) DECL(43) DECL(44) DECL(45) DECL(46) DECL(47)
DECL(128) DECL(129)

static void *isr_table[48] = {
    isr_0,isr_1,isr_2,isr_3,isr_4,isr_5,isr_6,isr_7,
    isr_8,isr_9,isr_10,isr_11,isr_12,isr_13,isr_14,isr_15,
    isr_16,isr_17,isr_18,isr_19,isr_20,isr_21,isr_22,isr_23,
    isr_24,isr_25,isr_26,isr_27,isr_28,isr_29,isr_30,isr_31,
    isr_32,isr_33,isr_34,isr_35,isr_36,isr_37,isr_38,isr_39,
    isr_40,isr_41,isr_42,isr_43,isr_44,isr_45,isr_46,isr_47,
};

void idt_load(void){ __asm__ volatile("lidt %0"::"m"(idtp)); }   /* another CPU core */

void idt_set_gate(u8 n, u64 handler, u16 sel, u8 flags){
    idt[n].offset_low = handler & 0xFFFF;
    idt[n].selector = sel;
    idt[n].ist = 0;
    idt[n].type_attr = flags;
    idt[n].offset_mid = (handler>>16)&0xFFFF;
    idt[n].offset_high = (handler>>32)&0xFFFFFFFF;
    idt[n].reserved = 0;
}

extern void linux_syscall_entry(void);   /* src/boot/syscall_entry.asm */

void idt_init(void){
    idtp.limit = sizeof(idt)-1;
    idtp.base = (u64)idt;
    for(int i=0;i<256;i++) idt_set_gate(i,0,0,0);
    for(int i=0;i<48;i++) idt_set_gate(i, (u64)isr_table[i], SEL_KCODE, 0x8E);
    idt_set_gate(128, (u64)isr_128, SEL_KCODE, 0xEE);   /* int 0x80: callable from user mode */
    idt_set_gate(129, (u64)isr_129, SEL_KCODE, 0x8E);   /* int 0x81: kernel yield */
    __asm__ volatile("lidt %0"::"m"(idtp));
    /* Linux ABI entry: `syscall` instruction (used by Linux static ELFs).
     * EFER.SCE=1; LSTAR=entry; SFMASK clears IF|TF|DF on entry.
     * STAR: kernel CS selector (bits 47:32) = SEL_KCODE (syscall loads
     * CS=that, SS=that+8=KDATA). User field (bits 63:48) = 0x28: sysretq
     * loads CS = field+16 (idx7, SEL_UCODE64) and SS = field+8 (idx6,
     * SEL_UDATA64) — verified on QEMU (field 0x08 yielded SS idx2). */
    u64 star = ((u64)0x28 << 48) | ((u64)SEL_KCODE << 32);
    u64 lstar = (u64)(unsigned long)linux_syscall_entry;
    u64 sfmask = 0x200 | 0x100 | 0x400;   /* IF | TF | DF */
    __asm__ volatile("wrmsr"::"a"((u32)star),"d"((u32)(star >> 32)),"c"(0xC0000081u):"memory");
    __asm__ volatile("wrmsr"::"a"((u32)lstar),"d"((u32)(lstar >> 32)),"c"(0xC0000082u):"memory");
    __asm__ volatile("wrmsr"::"a"((u32)sfmask),"d"((u32)(sfmask >> 32)),"c"(0xC0000084u):"memory");
    u64 efer = 0;
    __asm__ volatile("rdmsr":"=a"(*(u32*)&efer),"=d"(*(u32*)((char*)&efer + 4)):"c"(0xC0000080u));
    efer |= 1;   /* SCE */
    __asm__ volatile("wrmsr"::"a"((u32)efer),"d"((u32)(efer >> 32)),"c"(0xC0000080u):"memory");
}

static inline void outb8(u16 p, u8 v){ __asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p)); }

/* Kernel-mode fault reporting must not touch anything that can fault again.
 * console_printf -> console -> framebuffer -> memcpy can re-enter this handler
 * on the same address before the halt, looping forever reprinting the line.
 * Print over COM1 serial only (no framebuffer, no memcpy, no libc), and never
 * recurse. */
static volatile int in_kfault;

static void kserial_str(const char *s){ while(*s) serial_putc(*s++); }

static void kserial_hex(u64 v){
    const char *d = "0123456789abcdef";
    int started = 0;
    kserial_str("0x");
    for(int shift = 60; shift >= 0; shift -= 4){
        int nib = (int)((v >> shift) & 0xF);
        if(nib) started = 1;
        if(started || shift == 0) serial_putc(d[nib]);
    }
}

static void kfault_report(u64 vec, u64 rip, u64 addr){
    if(in_kfault) return;                 /* nested fault while reporting: stay silent */
    in_kfault = 1;
    kserial_str("\nKERNEL ");
    kserial_str(vec == 14 ? "PAGE FAULT" : "GP FAULT");
    kserial_str(" at rip=");
    kserial_hex(rip);
    kserial_str(" addr=");
    kserial_hex(addr);
    kserial_str("\n");
}

/* Called from isr_common with the saved frame (see isr_stubs.asm). Returns the
 * frame to resume: normally the same one, but a switch may pick another
 * process's frame. Frame layout: 0..14 GPRs (r15 first), 15 vector,
 * 16 error code, 17 rip, 18 cs, 19 rflags, 20 rsp, 21 ss. */
u64 *isr_handler(u64 *frame){
    u64 vec = frame[15];
    int from_user = (frame[18] & 3) == 3;
    u64 *next = frame;

    if(vec >= 32 && vec <= 47){
        if(vec >= 40) outb8(0xA0, 0x20);
        outb8(0x20, 0x20);          /* EOI first: a switch may not return soon */
    }

    switch(vec){
        case 32:
            timer_tick();
            if(bg_watchdog(frame)) break;           /* a guarded start-up step ran too long: leave it */
            next = sched_preempt(frame);
            break;
        case 33:
            keyboard_irq();
            break;
        case 44:
            mouse_irq();                            /* the PS/2 mouse or touchpad: read at once, not once a frame */
            break;
        case 128:
            next = syscall_dispatch(frame);
            break;
        case 129:
            next = sched_switch(frame);
            break;
        case 13:
        case 14: {
            u64 cr2 = 0;
            if(vec == 14) __asm__ volatile("mov %%cr2,%0":"=r"(cr2));
            if(from_user && vec == 14 && vm_demand(vm_read_cr3(), cr2)) break;     /* a heap or stack page touched for the first time */
            if(from_user){
                console_printf("[proc %d] killed: %s at rip=%p addr=%p\n", proc_current(),
                               vec == 14 ? "page fault" : "general protection fault",
                               (void*)frame[17], (void*)cr2);
                for(int k = 0; k < 22; k++) console_printf("  frame[%d] = %llx\n", k, (unsigned long long)frame[k]);
                {
                    u64 rip = frame[17];
                    const u8 *pb = (const u8 *)(unsigned long)rip;
                    console_printf("  rip bytes: %02x %02x %02x %02x %02x %02x\n", pb[0], pb[1], pb[2], pb[3], pb[4], pb[5]);
                    u64 cr3 = vm_read_cr3();
                    u64 va = rip & ~0xFFFULL;
                    u64 *pml4 = (u64 *)(unsigned long)cr3;
                    u64 *pdpt = (u64 *)(unsigned long)(pml4[(va >> 39) & 511] & ~0xFFFULL);
                    u64 *pd = pdpt ? (u64 *)(unsigned long)(pdpt[(va >> 30) & 511] & ~0xFFFULL) : 0;
                    u64 *pt = pd ? (u64 *)(unsigned long)(pd[(va >> 21) & 511] & ~0xFFFULL) : 0;
                    u64 pte = pt ? pt[(va >> 12) & 511] : 0;
                    console_printf("  walk: pml4 %llx pdpt %llx pd %llx pt %llx pte %llx\n",
                                   (unsigned long long)(u64)pml4, (unsigned long long)(u64)pdpt,
                                   (unsigned long long)(u64)pd, (unsigned long long)(u64)pt,
                                   (unsigned long long)pte);
                    console_printf("  cr3 %llx rip page phys %llx\n", (unsigned long long)cr3,
                                   (unsigned long long)vm_lookup(cr3, va));
                }
                next = proc_exit(frame, -1);
                break;
            }
            if(vec == 14 && vm_demand(vm_read_cr3(), cr2)) break;     /* the kernel touched a user heap page first (a system call) */
            if(bg_recover(frame, vec)) break;                          /* inside a guarded step: give the step up */
            kfault_report(vec, frame[17], cr2);                        /* serial-only, re-entrant-safe */
            bg_crash(vec, frame[16], frame[17], cr2);                  /* the crash screen, then a restart */
        }
        default:
            /* the other CPU exceptions (divide error, invalid opcode, double fault, ...) used to fall through and
             * re-run the same instruction for ever: a frozen screen. Now they end the process or stop with a screen. */
            if(vec < 32 && vec != 1 && vec != 2 && vec != 3){
                if(from_user){
                    console_printf("[proc %d] killed: exception %d at rip=%p\n", proc_current(), (int)vec, (void *)frame[17]);
                    next = proc_exit(frame, -1);
                    break;
                }
                if(bg_recover(frame, vec)) break;
                kfault_report(vec, frame[17], 0);
                bg_crash(vec, frame[16], frame[17], 0);
            }
            break;
    }
    return next;
}
