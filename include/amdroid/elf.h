#ifndef AMDROID_ELF_H
#define AMDROID_ELF_H
#include "amdroid/types.h"
int elf_load(const char *path, u64 *entry_out, u64 *cr3_out);
int elf_spawn(const char *path); /* load and start in the background; returns the pid or -1 */
int elf_run_args(const char *path, int argc, char **argv);
int elf_spawn_args(const char *path, int argc, char **argv);
int elf_spawn_linux(const char *path, int argc, char **argv); /* Linux ELF (static or dynamic) via the Linux ABI */
void linux_abi_begin(int pid);   /* reset per-process Linux ABI state (linux_abi.c) */
void linux_abi_clone_state(int parent, int child); /* thread ABI state setup */
#endif
