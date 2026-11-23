# ap.asm — where the other CPU cores (application processors) start.
#
# smp.c copies this blob to physical 0x8000 and sends each core a startup IPI with vector
# 0x08, so the core begins at 0x8000 in 16-bit real mode. The blob goes to protected mode,
# turns on PAE, the kernel's page tables (cr3), long mode, paging and SSE, then jumps to
# ap_entry64 in the kernel with the stack smp.c put in ap_stack. Addresses inside the blob
# are computed relative to 0x8000 because the code runs at a different address than it was
# linked at.

.set AP_BASE, 0x8000

.section .rodata
.global ap_tramp_start
.global ap_tramp_end
.global ap_tramp_cr3
.global ap_tramp_stack
.global ap_tramp_entry

.code16
ap_tramp_start:
    cli
    cld
    xorw %ax, %ax
    movw %ax, %ds
    lgdtl (AP_BASE + (ap_gdt_ptr - ap_tramp_start))
    movl %cr0, %eax
    orl $1, %eax                       # protected mode
    movl %eax, %cr0
    ljmpl $0x08, $(AP_BASE + (ap_pm - ap_tramp_start))

.code32
ap_pm:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    # SSE, as on the boot CPU (the kernel's C code uses it)
    movl %cr0, %eax
    andl $0xFFFFFFFB, %eax
    orl $0x2, %eax
    movl %eax, %cr0
    movl %cr4, %eax
    orl $(0x600 | (1 << 5)), %eax      # OSFXSR | OSXMMEXCPT | PAE
    movl %eax, %cr4
    movl (AP_BASE + (ap_tramp_cr3 - ap_tramp_start)), %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx             # EFER.LME
    rdmsr
    orl $(1 << 8), %eax
    wrmsr
    movl %cr0, %eax
    orl $(1 << 31), %eax               # paging: now in long mode (compatibility)
    movl %eax, %cr0
    ljmpl $0x18, $(AP_BASE + (ap_lm - ap_tramp_start))

.code64
ap_lm:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq (AP_BASE + (ap_tramp_stack - ap_tramp_start)), %rsp
    movq (AP_BASE + (ap_tramp_entry - ap_tramp_start)), %rax
    jmpq *%rax

.align 8
ap_gdt:
    .quad 0
    .quad 0x00CF9A000000FFFF           # 0x08: 32-bit code
    .quad 0x00CF92000000FFFF           # 0x10: data
    .quad 0x00AF9A000000FFFF           # 0x18: 64-bit code
ap_gdt_ptr:
    .word ap_gdt_ptr - ap_gdt - 1
    .long AP_BASE + (ap_gdt - ap_tramp_start)
.align 8
ap_tramp_cr3:   .quad 0
ap_tramp_stack: .quad 0
ap_tramp_entry: .quad 0
ap_tramp_end:
