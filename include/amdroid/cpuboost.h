#ifndef AMDROID_CPUBOOST_H
#define AMDROID_CPUBOOST_H
#include "amdroid/types.h"
/* A BIOS may leave an Intel CPU in a slow power state (it expects the operating system to ask for speed).
 * cpuboost() asks for the fastest one (turbo when the CPU has it). Runs under the boot guard: a CPU without
 * these registers raises a fault there and is simply left alone. */
int  cpuboost(void);
void cpuboost_report(char *out, u32 cap);        /* "CPU: ratio 12 (1200 MHz), asked for 33" for `hw` */
#endif
