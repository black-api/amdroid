#ifndef AMDROID_BOOTGUARD_H
#define AMDROID_BOOTGUARD_H
#include "amdroid/types.h"

/* Boot guard: a bad driver or a flaky device must never take the whole machine down.
 *
 * Every risky hardware step at boot runs through bg_run(). While it runs:
 *   - a CPU fault inside it (page fault, invalid opcode, ...) is caught, the step is given up
 *     and the boot goes on without that device;
 *   - a step that takes too long is given up the same way (the timer interrupt notices);
 *   - the step's number is also written to the clock chip's memory (CMOS), so if the machine
 *     stops dead (a bus lock-up, a triple fault) the next boot knows which step did it and
 *     skips it. The skip stays until you pick "retry all hardware" in the boot menu (or
 *     run `hw retry`).
 * A fault anywhere else shows a crash screen (what, where) and restarts instead of freezing.
 *
 * Boot menu options (kernel command line words): safe, retry, nosmp, nowifi, nosd, notpm,
 * noxhci, nonet, noacpi, nodisk (no AHCI/NVMe/IDE). */

enum {
    BG_ACPI, BG_SMP, BG_IDE, BG_AHCI, BG_NVME, BG_SDHCI, BG_TPM, BG_WIFI, BG_XHCI, BG_NIC, BG_CPU,
    BG_COUNT
};
#define BG_SKIPPED  (-1000)       /* not run: it failed or stopped the machine before, or the menu said so */
#define BG_FAILED   (-1001)       /* it faulted or hung just now and was given up */

void bg_cmdline(const char *s);               /* the kernel command line, from the multiboot info (call first) */
void bg_init(void);                           /* read what the last boot left behind; then the steps below */
int  bg_flag(const char *word);               /* is this word on the command line? */
int  bg_run(int step, int (*fn)(void));       /* fn's result, BG_SKIPPED or BG_FAILED */
int  bg_skipped(int step);
const char *bg_name(int step);
/* a few lines about what was skipped or went wrong; "" when all is well */
const char *bg_notice(void);
void bg_report(char *out, u32 cap);           /* every step and its state, for `hw` */
void bg_selftest_late(void);                 /* the 'fault=late:<kind>' test fault, outside any guarded step */
void bg_retry_all(void);                      /* forget all skips (takes effect at once for later steps, and next boot) */

/* the exception handler */
int  bg_recover(u64 *frame, u64 vec);         /* inside a guarded step: redirect the frame to leave it; 1 = done */
void bg_crash(u64 vec, u64 err, u64 rip, u64 cr2);   /* show the crash screen, then restart. Does not return */
int  bg_watchdog(u64 *frame);                 /* from the timer interrupt: gives up a step that runs too long; 1 = redirected */
#endif
