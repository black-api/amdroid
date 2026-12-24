#ifndef AMDROID_SYSDLG_H
#define AMDROID_SYSDLG_H
/* sysdlg — a system dialog: an OS-drawn modal popup (the same frozen, dimmed
 * backdrop treatment as the AMD "Allow debugging?" prompt in gui/amd.c), so a
 * windowed app can ask the user about a system-level action and the prompt
 * cannot be faked by the app's own drawing. One at a time.
 *
 * The caller (a Fuss windowed task, via aw_sysdialog) registers a request,
 * then sleeps in short slices while the shell draws and waits; the answer
 * arrives through sysdlg_result(). Enter answers OK, Esc answers Cancel. */
int  sysdlg_request(void *owner, const char *title, const char *body,
                    const char *ok, const char *cancel);   /* 0 = shown, -1 = busy */
int  sysdlg_result(void *owner); /* -1 pending, 0 cancel, 1 ok (does not clear) */
void sysdlg_done(void *owner);   /* release the slot after collecting the result */
int  sysdlg_active(void);        /* the dialog is on screen now */
void sysdlg_draw(void);
void sysdlg_click(int x, int y);
void sysdlg_key(int c);

#endif
