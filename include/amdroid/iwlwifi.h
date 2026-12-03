#ifndef AMDROID_IWLWIFI_H
#define AMDROID_IWLWIFI_H
/* Intel iwlwifi (6000-series, e.g. Ultimate-N 6300 / 8086:422b) driver — Milestone 3.
 * This is the foundation: PCI attach, MMIO, PRPH access, HW-rev read and the APM power-up.
 * Firmware upload, DMA rings, host commands, scan/assoc still to do — and this CANNOT be tested
 * in QEMU (no Intel Wi-Fi), so it is iterated on the real Dell. Every hardware wait is timeout-
 * guarded, so a probe can never hang boot. */
#include "amdroid/types.h"
int iwlwifi_probe(void);     /* attach + power up the card if present; 0 if a card was handled */

/* ---- firmware (.ucode) TLV parser ---- */
typedef struct {
    const u8 *inst;      u32 inst_len;        /* runtime instructions */
    const u8 *data;      u32 data_len;        /* runtime data */
    const u8 *init_inst; u32 init_inst_len;   /* init-phase instructions */
    const u8 *init_data; u32 init_data_len;
    const u8 *boot;      u32 boot_len;
    char version[64];                          /* human-readable version string */
} iwl_fw_t;
/* Parse an iwlwifi TLV ucode image (e.g. iwlwifi-6000g2b-6.ucode). Returns 0 and fills the section
 * pointers (into `blob`) when at least the runtime INST+DATA are present; -1 on a bad/short image. */
int iwl_fw_parse(const u8 *blob, u32 len, iwl_fw_t *fw);
#endif
