#ifndef AMDROID_CONSOLE_H
#define AMDROID_CONSOLE_H
#include "amdroid/types.h"

void console_init(void);
void console_putc(char c);
void console_puts(const char *s);
void console_printf(const char *fmt, ...);
void console_capture_logged(void (*sink)(char));   /* like console_capture, but dmesg and the serial port still get the text */
void console_capture(void (*sink)(char));   /* while set, output goes only to the sink (the debug bridge); 0 = back to normal */
u32  console_history(char *dst, u32 cap);   /* copies the last cap bytes of everything printed since boot */
void boot_log(const char *s);      /* console_puts + forced framebuffer flush */

#endif
