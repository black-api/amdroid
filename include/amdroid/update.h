#ifndef AMDROID_UPDATE_H
#define AMDROID_UPDATE_H
/* System updater: checks github.com/black-api/amdroid releases, downloads the kernel
 * for this build flavour, verifies it (SHA-256 from the release asset, ELF magic)
 * and stages it on the stick's AMDROID-UPD volume, which GRUB boots first — so the
 * update applies itself at the next boot with nothing to click. Auto-check is on by
 * default (UPDATE.CFG holds "auto=0" to turn it off) and runs once the network is up
 * and then daily. The shell command is `update [check|now|on|off|status]`. */
void update_tick(void);                    /* the GUI loop: the automatic check, when due */
int  update_cmd(const char *arg);          /* the shell's `update` */
int  update_auto(void);                    /* 1 while automatic checking is on */
void update_set_auto(int on);
const char *update_status(void);           /* one line for Settings > About */
int  update_available(char *ver, unsigned cap);   /* 1 and the version, when a newer release is known */

#endif
