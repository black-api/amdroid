#ifndef AMDROID_ACPI_H
#define AMDROID_ACPI_H
/* ACPI: the firmware's tables. Power off and reset (FADT, the DSDT's \_S5 object), the power
 * button (polled), and the list of CPUs and interrupt controllers (MADT) for SMP. */
#include "amdroid/types.h"

#define ACPI_MAX_CPUS 64

typedef struct {
    int ncpus;                    /* enabled processors */
    u8  apic_id[ACPI_MAX_CPUS];
    u64 lapic_base;               /* local APIC registers (physical) */
    u64 ioapic_base;              /* the first I/O APIC, 0 if none */
} acpi_cpus_t;

void  acpi_init(const void *mb2_rsdp);     /* the RSDP from GRUB (multiboot2 tag), or NULL to search */
int   acpi_ready(void);                    /* 1 when the tables were found */
const acpi_cpus_t *acpi_cpus(void);
int   acpi_power_button(void);             /* 1 once for each press (polled) */
void  acpi_poweroff(void);                 /* returns only if it did not work */
void  acpi_reboot(void);                   /* returns only if nothing worked */
int   acpi_battery_present(void);          /* 1 if the firmware describes a battery (level not read) */
const char *acpi_summary(void);            /* one line for the shell / About */
#endif
