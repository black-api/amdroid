/* sbb.c - SBB (Shimba Bominater), the Am-Droid security layer.
 *
 * What is built in comes from config/sbb.conf through sbb_gen.h
 * (tools/sbb-gen.sh). With SBB_ENABLE 0 this file compiles to the no-op
 * versions and the kernel is the plain build.
 *
 * The first check: at boot the kernel hashes its own code, the range
 * [__sbb_code_start, __sbb_code_end), and compares it with sbb_stamp[32],
 * written into the ELF after linking by tools/sbb-stamp.py. The range holds
 * only code (linker.ld puts the end marker at the start of .rodata) and is
 * never written at runtime, so the bytes at boot are the bytes in the file.
 */
#include "amdroid/sbb.h"
#include "amdroid/console.h"
#include "amdroid/sha256.h"
#include "amdroid/types.h"
#include <string.h>

#if SBB_ENABLE

extern const u8 __sbb_code_start[];
extern const u8 __sbb_code_end[];

/* Stamped by tools/sbb-stamp.py after the link. linker.ld keeps
 * .sbb_digest outside the hashed range. */
__attribute__((section(".sbb_digest"), used, aligned(8)))
const u8 sbb_stamp[32] = {0};

static int code_state = -1;         /* 1 verified, 0 does not match, -1 not checked */

static int all_zero(const u8 *p, u32 n){
    for(u32 i = 0; i < n; i++) if(p[i]) return 0;
    return 1;
}

static void put_hex(char *d, const u8 *s, u32 n){
    static const char H[] = "0123456789abcdef";
    for(u32 i = 0; i < n; i++){ d[2*i] = H[s[i] >> 4]; d[2*i+1] = H[s[i] & 15]; }
    d[2*n] = 0;
}

#if SBB_STRICT
static void sbb_halt(void){
    for(;;) __asm__ volatile("cli; hlt");
}
#endif

static void check_kernel(void){
    u64 len = (u64)(__sbb_code_end - __sbb_code_start);
    if(len == 0 || len > 64ull * 1024 * 1024){
        console_printf("[sbb] bad code range (%u bytes): not checked\n", (u32)len);
        return;
    }
    if(all_zero(sbb_stamp, 32)){
        console_printf("[sbb] kernel not stamped (built without tools/sbb-stamp.py?): not checked\n");
        return;
    }
    u8 h[32];
    char stamp[65];
    sha256(__sbb_code_start, (u32)len, h);
    code_state = memcmp(h, sbb_stamp, 32) == 0 ? 1 : 0;
    put_hex(stamp, sbb_stamp, 32);
    if(code_state){
        console_printf("[sbb] kernel code verified (%u bytes, stamp %s)\n", (u32)len, stamp);
        return;
    }
    console_printf("\n[sbb] KERNEL CODE DOES NOT MATCH ITS STAMP\n");
    console_printf("[sbb] expected %s\n", stamp);
    put_hex(stamp, h, 32);
    console_printf("[sbb] found    %s\n", stamp);
#if SBB_STRICT
    console_printf("[sbb] strict build: stopping.\n");
    sbb_halt();
#else
    console_printf("[sbb] warn-only build (SBB_STRICT = 0): going on.\n");
#endif
}

#else

static int code_state = -1;

#endif

int sbb_enabled(void){ return SBB_ENABLE; }
int sbb_code_ok(void){ return code_state; }

void sbb_init(void){
#if SBB_ENABLE
    console_printf("[sbb] on%s%s\n", SBB_TAG[0] ? " - " : "", SBB_TAG);
    check_kernel();
#endif
}

static void app(char *out, u32 cap, u32 *l, const char *s){
    while(*s && *l + 1 < cap) out[(*l)++] = *s++;
    out[*l] = 0;
}

void sbb_status(char *out, u32 cap){
    u32 l = 0;
    out[0] = 0;
#if SBB_ENABLE
    app(out, cap, &l, "SBB: on");
    if(SBB_TAG[0]){ app(out, cap, &l, " - "); app(out, cap, &l, SBB_TAG); }
    app(out, cap, &l, "\n");
#if SBB_STRICT
    app(out, cap, &l, "mode: strict (a failed check stops the boot)\n");
#else
    app(out, cap, &l, "mode: warn only\n");
#endif
    app(out, cap, &l, "kernel code: ");
    app(out, cap, &l, code_state == 1 ? "verified\n" :
                        code_state == 0 ? "DOES NOT MATCH ITS STAMP\n" : "not checked\n");
#else
    app(out, cap, &l, "SBB: off (this build has no SBB)\n");
#endif
}
