# syscall_entry.asm — entry point for the `syscall` instruction (Linux ABI).
#
# `syscall` loads RIP from LSTAR and RFLAGS from SFMASK, and stores the
# return RIP in RCX (user RSP is NOT saved by hardware). We stash the user
# RSP in linux_user_rsp, switch to the current process's kernel stack, and
# build a frame identical to the interrupt path's (see isr_stubs.asm):
# push order rax,rbx,rcx,rdx,rsi,rdi,rbp,r8..r15 gives, from rsp upward:
#   [0]=r15 [1]=r14 [2]=r13 [3]=r12 [4]=r11 [5]=r10 [6]=r9 [7]=r8
#   [8]=rbp [9]=rdi [10]=rsi [11]=rdx [12]=rcx [13]=rbx [14]=rax
#   [15]=vector [16]=error [17]=rip [18]=cs [19]=rflags [20]=rsp [21]=ss
# Resume pops in reverse, then sysretq with rip->rcx, rflags->r11, rsp last.

.section .text
.code64
.global linux_syscall_entry
.global linux_user_rsp
.global linux_kstack_top

.section .data
linux_user_rsp: .quad 0
linux_kstack_top: .quad 0

.section .text
linux_syscall_entry:
    cld                           /* kernel string ops assume DF=0; user rflags are restored from the frame */
    movq %rsp, linux_user_rsp(%rip)
    movq linux_kstack_top(%rip), %rsp
    pushq $0x33                   /* ss = SEL_UDATA64 (frame[21]) */
    pushq linux_user_rsp(%rip)    /* rsp (frame[20]) */
    pushq %r11                    /* rflags (frame[19]) */
    pushq $0x3b                   /* cs = SEL_UCODE64 (frame[18]) */
    pushq %rcx                    /* rip (frame[17]) */
    pushq $0                      /* error (frame[16]) */
    pushq $128                    /* vector (frame[15]) */
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %rdi               /* frame ptr */
    /* Save the caller's SSE/x87 state before kernel code runs (the kernel
     * may use XMM for copies). On exit we fxrstor the *resumed* process's
     * state: a futex/yield/exit switch inside dispatch changes cur_fx_ptr
     * without going through isr_common, so without this the next thread
     * would inherit this thread's XMM registers. */
    movq cur_fx_ptr(%rip), %r12
    fxsave (%r12)
    andq $-16, %rsp
    call syscall_dispatch
    movq cur_fx_ptr(%rip), %r12
    fxrstor (%r12)
    movq %rax, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp                /* drop vector + error: rip,cs,rflags,rsp,ss */
    /* If the scheduler handed us a kernel-mode frame (cs ring 0), sysretq
     * would be wrong: fall through to a plain iretq with that frame. */
    cmpq $0x3b, 8(%rsp)
    je 1f
    iretq
1:  movq 0(%rsp), %rcx            /* rip    -> rcx */
    movq 16(%rsp), %r11           /* rflags -> r11 */
    movq 24(%rsp), %rsp           /* user rsp */
    sysretq
