/* iwl_fw_blob.asm — the Intel Wi-Fi firmware, embedded in the kernel when firmware/iwlwifi-6000-4.ucode exists at build time.
 * The file is Intel's, under their redistribution licence, and is not part of this repository (firmware/ is git-ignored). */
.section .rodata
.global iwl_fw_start
.global iwl_fw_end
.balign 4096
iwl_fw_start:
.incbin "firmware/iwlwifi-6000-4.ucode"
iwl_fw_end:
