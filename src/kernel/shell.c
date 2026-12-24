#include "amdroid/version.h"
#include "amdroid/console.h"
#include "amdroid/amd.h"
#include "amdroid/bootguard.h"
#include "amdroid/cpuboost.h"
#include "amdroid/sbb.h"
#include "amdroid/mouse.h"
#include "amdroid/fb.h"
#include "amdroid/ui.h"
#include "amdroid/wifidrv.h"
#include "amdroid/wifi.h"
#include "amdroid/vmm.h"
#include "amdroid/heap.h"
#include "amdroid/vga.h"
#include "amdroid/vfs.h"
#include "amdroid/fat32.h"
#include "amdroid/serial.h"
#include "amdroid/gui.h"
#include "amdroid/types.h"
#include "amdroid/timer.h"
#include "amdroid/pmm.h"
#include "amdroid/smp.h"
#include "amdroid/keyboard.h"
#include "amdroid/fuss.h"

int userdemo_run(void);
#include "amdroid/husser.h"
#include "amdroid/elf.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/auth.h"
#include "amdroid/ext2.h"
#include "amdroid/usb.h"
#include "amdroid/uvc.h"
#include "amdroid/hda.h"
#include "amdroid/pci.h"
#include "amdroid/hda.h"
#include "amdroid/net.h"
#include "amdroid/nic.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/sched.h"
#include "amdroid/fbcon.h"
#include "amdroid/fat32.h"
#include "amdroid/pkg.h"
#include "amdroid/tpm.h"
#include "amdroid/ident.h"
#include "tel/amcrypto.h"
#include "tel/amlink.h"
#include "amdroid/tel.h"
#ifdef PHONE
void lk_reset(void);        /* lockscreen.c */
#endif
#include <string.h>

static char linebuf[256];
static int linelen = 0;        /* characters in linebuf */
static int curpos = 0;         /* cursor position inside linebuf */
static int drawn_len = 0;      /* length currently shown on screen */
static int shown_cur = 0;      /* where the cursor is on screen (curpos is where it should be) */

/* history: the last lines entered, newest last */
#define HIST_N 16
static char hist[HIST_N][256];
static int hist_n = 0;
static int hist_idx = 0;       /* while browsing: index into hist, hist_n = the live line */

static const char *cmd_names[] = {
    "help", "ls", "cat", "echo", "pwd", "free", "uptime", "clear", "uname", "reboot", "shutdown",
    "diskls", "diskcat", "grep", "fcc", "fuss", "apps", "open", "gui", "userdemo", "run", "runlinux", "ps", "kill", "date", "hussertest", "pkg", "tpm", "ident", "amtel", "amd", "lockreset", "hw", "dmesg", "dhcp", "ifconfig", "wifi", "tmp", "update", "cam", "sbb", 0
};

/* Redraws the input line after the cursor's old place. Backspace moves the
   cursor left on the console, so this works on the screen and on serial. */
static void redraw_line(void){
    for(int i = 0; i < shown_cur; i++) console_putc('\b');
    for(int i = 0; i < linelen; i++) console_putc(linebuf[i]);
    int extra = drawn_len - linelen;
    if(extra < 0) extra = 0;
    for(int i = 0; i < extra; i++) console_putc(' ');
    int back = linelen + extra - curpos;
    for(int i = 0; i < back; i++) console_putc('\b');
    drawn_len = linelen;
    shown_cur = curpos;
}

static void set_line(const char *text){
    int n = 0;
    while(text[n] && n < 255){ linebuf[n] = text[n]; n++; }
    linebuf[n] = 0;
    linelen = n;
    curpos = n;
    redraw_line();
}

static void insert_at_cursor(const char *text, int n){
    if(linelen + n > 255) return;
    for(int i = linelen; i >= curpos; i--) linebuf[i + n] = linebuf[i];
    for(int i = 0; i < n; i++) linebuf[curpos + i] = text[i];
    linelen += n;
    curpos += n;
    linebuf[linelen] = 0;
    redraw_line();
}

static void delete_range(int at, int n){
    for(int i = at; i + n <= linelen; i++) linebuf[i] = linebuf[i + n];
    linelen -= n;
    linebuf[linelen] = 0;
    if(curpos > at) curpos = curpos - n < at ? at : curpos - n;
    redraw_line();
}

/* root-directory file names collected for tab completion */
static char fnames[64][16];
static int nfnames;
static void collect_name(const char *name, int is_dir, u32 size){
    (void)size;
    if(is_dir || nfnames >= 64) return;
    int k = 0;
    while(name[k] && k < 15){ fnames[nfnames][k] = name[k]; k++; }
    fnames[nfnames][k] = 0;
    nfnames++;
}

static int upper(int c){ return (c >= 'a' && c <= 'z') ? c - 32 : c; }

/* Does s start with prefix (case-insensitive)? */
static int starts_with(const char *s, const char *prefix, int plen){
    for(int i = 0; i < plen; i++) if(upper((unsigned char)s[i]) != upper((unsigned char)prefix[i])) return 0;
    return 1;
}

/* Tab: completes the word before the cursor. Command names for the first word,
   root file names after it. */
static void complete(void){
    int ws = curpos;
    while(ws > 0 && linebuf[ws - 1] != ' ') ws--;
    int plen = curpos - ws;
    int first = ws == 0;
    const char *cands[64];
    int nc = 0;
    if(first){
        for(int i = 0; cmd_names[i] && nc < 64; i++)
            if(starts_with(cmd_names[i], linebuf + ws, plen)) cands[nc++] = cmd_names[i];
    } else {
        nfnames = 0;
        fat32_list_root(collect_name);
        for(int i = 0; i < nfnames && nc < 64; i++)
            if(starts_with(fnames[i], linebuf + ws, plen)) cands[nc++] = fnames[i];
    }
    if(nc == 0) return;
    /* longest common prefix of the candidates */
    int common = (int)strlen(cands[0]);
    for(int i = 1; i < nc; i++){
        int k = 0;
        while(k < common && cands[0][k] && cands[i][k] && upper((unsigned char)cands[0][k]) == upper((unsigned char)cands[i][k])) k++;
        common = k;
    }
    if(common > plen){
        insert_at_cursor(cands[0] + plen, common - plen);
    }
    if(nc == 1){
        if(first) insert_at_cursor(" ", 1);
        return;
    }
    if(common == plen){
        /* ambiguous: list the choices, then redraw the line */
        console_putc('\n');
        for(int i = 0; i < nc; i++){ console_puts(cands[i]); console_puts("  "); }
        console_putc('\n');
        console_puts("am-droid$ ");
        drawn_len = -1;   /* force a clean redraw */
        shown_cur = 0;
        redraw_line();
    }
}

static void history_add(const char *line){
    if(line[0] == 0) return;
    if(hist_n > 0 && !strcmp(hist[(hist_n - 1) % HIST_N], line)) return;
    strcpy(hist[hist_n % HIST_N], line);
    hist_n++;
}

static void readline(void){
    linelen = 0; curpos = 0; drawn_len = 0; shown_cur = 0;
    linebuf[0] = 0;
    hist_idx = hist_n;
    for(;;){
        /* a VT switch request (Ctrl+Alt+N) abandons the line */
        if(keyboard_peek_requested_vt() != -1) return;
        int c = -1;
        if(serial_has_input()) c = serial_getc();
        else if(keyboard_has_input()) c = keyboard_getchar();
        if(c < 0){
            /* idle: let other processes run (kernel code is not preempted) */
            fbcon_flush(0);
            net_poll();
            tel_tick();                       /* a call goes on while the text shell waits for a key */
            amd_tick(0);                      /* the debug bridge (no popup here, so only computers already allowed) */
            proc_yield();
            continue;
        }
        switch(c){
            case '\n': case '\r':
                console_putc('\n');
                linebuf[linelen] = 0;
                history_add(linebuf);
                fbcon_flush(1);
                return;
            case 3:                          /* Ctrl+C: abandon the line */
                console_puts("^C\n");
                linelen = 0; curpos = 0; shown_cur = 0; linebuf[0] = 0;
                fbcon_flush(1);
                return;
            case '\b': case 127:
                if(curpos > 0) delete_range(curpos - 1, 1);
                break;
            case KEY_DEL:
                if(curpos < linelen) delete_range(curpos, 1);
                break;
            case KEY_LEFT:
                if(curpos > 0){ curpos--; shown_cur--; console_putc('\b'); }
                break;
            case KEY_RIGHT:
                if(curpos < linelen){ console_putc(linebuf[curpos]); curpos++; shown_cur++; }
                break;
            case KEY_HOME: case 1:           /* Ctrl+A */
                while(curpos > 0){ curpos--; shown_cur--; console_putc('\b'); }
                break;
            case KEY_END: case 5:            /* Ctrl+E */
                while(curpos < linelen){ console_putc(linebuf[curpos]); curpos++; shown_cur++; }
                break;
            case 11:                         /* Ctrl+K: delete to end of line */
                delete_range(curpos, linelen - curpos);
                break;
            case 21:                         /* Ctrl+U: delete to start of line */
                delete_range(0, curpos);
                break;
            case KEY_UP:
                if(hist_idx > 0){ hist_idx--; set_line(hist[hist_idx % HIST_N]); }
                break;
            case KEY_DOWN:
                if(hist_idx < hist_n){
                    hist_idx++;
                    if(hist_idx == hist_n) set_line(""); else set_line(hist[hist_idx % HIST_N]);
                }
                break;
            case KEY_PGUP:
                fbcon_scroll_view(10);
                break;
            case KEY_PGDN:
                fbcon_scroll_view(-10);
                break;
            case '\t':
                complete();
                break;
            case 12:                         /* Ctrl+L: clear the screen */
                for(int i = 0; i < 50; i++) console_putc('\n');
                shown_cur = 0;
                drawn_len = -1;
                redraw_line();
                break;
            default:
                if(c >= 32 && c < 127 && linelen < 255){
                    char ch = (char)c;
                    insert_at_cursor(&ch, 1);
                }
                break;
        }
        fbcon_flush(1);
    }
}

/* asks for an account until one logs in */
void shell_login(void){
    for(;;){
        char u[16], p[64];
        console_puts("login: ");
        auth_read_line(u, sizeof u);
        console_puts("password: ");
        auth_read_secret(p, sizeof p);
        if(auth_login(u, p) == 0){
            console_printf("Welcome, %s.\n", auth_name());
            return;
        }
        console_puts("Login incorrect.\n");
    }
}

/* A dotted address or a host name (resolved with DNS). Returns 0 on success. */
static int host_ip(const char *h, u32 *ip){
    if(net_resolve(h, ip, 0, 0) == 0) return 0;
    return -1;
}

/* Copies a token (up to a space) from *p into out. */
static int take_word(const char **p, char *out, int max){
    const char *q = *p;
    while(*q == ' ') q++;
    int n = 0;
    while(*q && *q != ' ' && n < max - 1) out[n++] = *q++;
    out[n] = 0;
    *p = q;
    return n;
}

/* Fetches http://a.b.c.d:port/path into a new buffer (headers removed).
   Returns 0 and the body, or -1. */
#define HTTP_FETCH_MAX (96u << 20)     /* the most `install`/`wget` will pull down */

static int http_fetch(u32 ip, u16 port, const char *path, u8 **body, u32 *blen){
    int sock = tcp_connect(ip, port);
    if(sock < 0) return -1;
    char req[300];
    int n = 0;
    const char *head = "GET ";
    for(const char *s2 = head; *s2; s2++) req[n++] = *s2;
    for(const char *s2 = path; *s2 && n < 250; s2++) req[n++] = *s2;
    const char *tail = " HTTP/1.0\r\n\r\n";
    for(const char *s2 = tail; *s2; s2++) req[n++] = *s2;
    if(tcp_send(sock, req, (u32)n) != 0){ tcp_close(sock); return -1; }
    /* The buffer grows: `install` pulls whole files (a transcoded video is megabytes),
     * so a fixed size would cut them off. */
    u32 cap = 256 * 1024, len = 0, shown = 0;
    u8 *buf = kmalloc(cap);
    if(!buf){ tcp_close(sock); return -1; }
    for(;;){
        if(len + 1024 > cap){
            if(cap >= HTTP_FETCH_MAX){ tcp_close(sock); kfree(buf); return -1; }
            u32 nc = cap * 2;
            u8 *nb = kmalloc(nc);
            if(!nb){ tcp_close(sock); kfree(buf); return -1; }
            memcpy(nb, buf, len);
            kfree(buf);
            buf = nb; cap = nc;
        }
        int got = tcp_recv(sock, buf + len, 1024, 3000);
        if(got <= 0) break;
        len += (u32)got;
        if(len >> 20 != shown){ shown = len >> 20; console_printf("  %u MB\n", shown); }
    }
    tcp_close(sock);
    /* skip the header: body starts after CRLFCRLF */
    u32 start = 0;
    for(u32 i = 0; i + 3 < len; i++)
        if(buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n'){ start = i + 4; break; }
    if(start == 0 || buf[9] != '2'){ kfree(buf); return -1; }     /* not a 2xx response */
    memmove(buf, buf + start, len - start);
    *body = buf;
    *blen = len - start;
    return 0;
}

static void show_ext2(const char *name, int is_dir, u32 size){
    if(is_dir) console_printf("  %s/\n", name);
    else console_printf("  %-20s %u\n", name, size);
}

static void show_proc(int pid, const char *name, const char *state, void *arg){
    (void)arg;
    console_printf("  %3d  %-8s %s\n", pid, state, name);
}

/* Another computer's desktop on this screen, until Esc: the Second Screen. */
extern int netscreen_run(const char *spec);
static void cmd_screen(const char *arg){
    /* no argument: the address DISPLAY.CFG remembers from the last time */
    netscreen_run(arg);
}

/* The security layer's state: was SBB built in, did the code check pass. */
static void cmd_sbb(const char *arg){
    (void)arg;
    char st[256];
    sbb_status(st, sizeof st);
    console_puts(st);
}

static void cmd_help(void){
    console_puts("Commands:\n");
    console_puts("  help        - show this help\n");
    console_puts("  ls [path]   - list directory\n");
    console_puts("  cat <file>  - print file\n");
    console_puts("  echo <text> - print text\n");
    console_puts("  pwd         - print working dir\n");
    console_puts("  hw          - hardware that started, what the boot guard left out (hw retry), speed numbers (hw perf)\n");
    console_puts("  free        - memory info\n");
    console_puts("  memtest     - write and check every free page of RAM\n");
    console_puts("  cpus        - CPU cores, and a quick parallel speed test\n");
    console_puts("  uptime      - ticks\n");
    console_puts("  clear       - clear screen\n");
    console_puts("  reboot      - reboot\n");
    console_puts("  shutdown    - power off (ACPI)\n");
    console_puts("  uname       - OS info\n");
    console_puts("  diskls      - list FAT32 root\n");
    console_puts("  diskcat <f> - read FAT32 file\n");
    console_puts("  grep [-i] <pattern> [file] - print lines containing pattern (all root files without <file>)\n");
    console_puts("  gui         - launch graphical UI\n");
    console_puts("  screen [<ip>[:port]] - another computer's desktop, full screen (Esc to leave)\n");
    console_puts("  fuss <file> - run a Fuss program (.fas) from the disk\n");
    console_puts("  apps        - list installed apps (in /APPS)\n");
    console_puts("  open <id>   - run an installed app by id (same as its desktop icon)\n");
    console_puts("  runlinux <file> [args...] - run a Linux ELF through the Linux ABI\n");
    console_puts("  fcc <file.c> [-o out]   - compile C with the FUSS C Compiler (TinyCC in /FCC, static output)\n");
    console_puts("  userdemo    - run a built-in ring 3 program\n");
    console_puts("  run <file>  - run a static ELF program from the disk\n");
    console_puts("  ps          - list processes\n");
    console_puts("  kill [-N] <pid> - send a signal (default: terminate)\n");
    console_puts("  date [sync] - show the BIOS clock; sync asks a time server for the real time\n");
    console_puts("  tpm         - show the TPM (1.2 or 2.0) and its vendor ID\n");
    console_puts("  sbb         - the security layer: built in or not, and the kernel code check\n");
    console_puts("  ident [sign <text>|recovery|recover <code>|forget] - this device's identity\n");
    console_puts("  amtel selftest - check the AMTEL/2 cryptography against fixed vectors\n");
    console_puts("  lockreset   - forget the phone lock and run the first-boot setup again\n");
    console_puts("  whoami      - show the current user\n");
    console_puts("  record <s> <FILE.WAV> - record from the sound card input (root)\n");
    console_puts("  hda [all|level]      - how the sound card is wired; level: record 2 s and show how loud\n");
    console_puts("  hda out [PIN]        - play a 1 s tone through the speaker (or a pin); hda stop silences it\n");
    console_puts("  hda gain DB          - DAC gain in dB (pin stays 0 dB); hda test runs the full audio check\n");
    console_puts("  usbdisk     - show a USB storage disk and its first sector\n");
    console_puts("  usbmount    - use the FAT32 file system on the USB disk\n");
    console_puts("  fsck        - free clusters that no file uses (after a crash)\n");
    console_puts("  usbumount   - back to the boot disk\n");
    console_puts("  mkdir <path> - make a directory on the disk\n");
    console_puts("  pkg [cmd]   - package manager: list, available, info, install, remove\n");
    console_puts("  install a.b.c.d port /path NAME - download a program to the disk (root)\n");
    console_puts("  ifconfig    - show the network interface\n");
    console_puts("  ping <ip>   - ICMP echo\n");
    console_puts("  wget <host> <port> [/path] - HTTP GET over TCP\n");
    console_puts("  dhcp - ask the network for an address now\n");
    console_puts("  wifi [up|off|scan|list|connect|disconnect|forget|saved|drivers|firmware|log] - Wi-Fi: type wifi for the state and the commands (wifi log: what the last join did)\n");
    console_puts("  dmesg [text] - the boot messages (last 40 lines, or those with the text)\n");
    console_puts("  dig <name> [server [port]] - DNS lookup\n");
    console_puts("  listen <port> - accept one TCP connection and echo it\n");
    console_puts("  lspci       - list PCI devices\n");
    console_puts("  beep        - play a tone (sound card)\n");
    console_puts("  ext2ls [p]  - list a directory on the ext2 disk (read-only)\n");
    console_puts("  ext2cat <p> - show a file on the ext2 disk\n");
    console_puts("  ext2sum <p> - checksum a whole file on the ext2 disk\n");
    console_puts("  login       - log in as another user\n");
    console_puts("  adduser <n> - add an account (root)\n");
    console_puts("  passwd [n]  - change a password\n");
    console_puts("  chmod <m> <f> - change a file mode (octal)\n");
    console_puts("  cam [capture] - USB camera (UVC) status; capture one gray frame to CAM1.PGM\n");
}

/* cam [capture]: UVC camera status, or grab one grayscale frame. */
static void cmd_cam(const char *arg){
    if(!uvc_present()){
        console_puts("cam: no UVC camera found (no USB video device was enumerated)\n");
        return;
    }
    uvc_info_t info;
    uvc_info_copy(&info);
    if(arg && !strcmp(arg, "capture")){
        u8 *gray = NULL;
        u32 w = 0, h = 0;
        int rc = uvc_capture_gray(&gray, &w, &h);
        if(rc != 0 || !gray){
            console_printf("cam: capture failed (%d%s)\n", rc, rc == -2 ? ", no frame streamed" : rc == -3 ? ", decode failed" : "");
            return;
        }
        u32 sum = 0;
        for(u32 i = 0; i < w * h; i++) sum += gray[i];
        /* binary PGM (P5) so the frame is viewable/QR-decodable off-device */
        char hdr[40];
        int hl = 0;
        const char *magic = "P5\n";
        while(magic[hl]){ hdr[hl] = magic[hl]; hl++; }
        u32 dims[2] = { w, h };
        for(int di = 0; di < 2; di++){              /* decimal, no sprintf in kernel */
            char num[12]; int nn = 0;
            u32 v = dims[di];
            if(!v) num[nn++] = '0';
            char rev[12]; int rn = 0;
            while(v){ rev[rn++] = (char)('0' + v % 10); v /= 10; }
            while(rn) num[nn++] = rev[--rn];
            for(int k = 0; k < nn; k++) hdr[hl++] = num[k];
            hdr[hl++] = di ? '\n' : ' ';
        }
        const char *tail = "255\n";
        for(int k = 0; tail[k]; k++) hdr[hl++] = tail[k];
        u8 *pgm = kmalloc((usize)hl + w * h);
        if(pgm){
            memcpy(pgm, hdr, hl);
            memcpy(pgm + hl, gray, w * h);
            int wr = fat32_write_file("CAM1.PGM", pgm, hl + w * h);
            kfree(pgm);
            console_printf("cam: %ux%u gray, checksum %u, saved CAM1.PGM (%s)\n", w, h, sum,
                           wr == 0 ? "ok" : "write failed");
        } else {
            console_printf("cam: %ux%u gray, checksum %u (no memory to save)\n", w, h, sum);
        }
        kfree(gray);
        return;
    }
    console_printf("cam: UVC camera %04x:%04x at xHCI slot %d\n", info.vid, info.pid, uvc_slot());
    for(int i = 0; i < info.n_frames; i++){
        const uvc_frame_desc_t *f = &info.frames[i];
        console_printf("  fmt %u frame %u: %ux%u\n", f->format_index, f->frame_index, f->w, f->h);
    }
    console_puts("cam capture - grab one frame\n");
}

static void cmd_ls(const char *arg){
    const char *p = arg && *arg ? arg : "/";
    vfs_node_t *n = vfs_lookup(p);
    if(!n){ console_puts("not found\n"); return; }
    if(!n->is_dir){ console_puts("not a dir\n"); return; }
    vfs_list(n);
}

static void diskls_cb(const char *name, int is_dir, u32 size){
    console_printf("%s%s  (%u bytes)\n", name, is_dir?"/":"", size);
}
static void cmd_diskls(const char *arg){
    if(!arg || !*arg) fat32_list_root(diskls_cb);
    else if(fat32_list_path(arg, diskls_cb) != 0) console_puts("not a directory\n");
}
static void cmd_diskcat(const char *arg){
    if(!arg||!*arg){ console_puts("usage: diskcat <file>\n"); return; }
    static char buf[65536];
    u32 sz=0;
    char up[16]; int k = 0;
    while(arg[k] && k < 15){ char c = arg[k]; up[k] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; k++; }
    up[k] = 0;
    if(!auth_may(up, 0)){ console_puts("permission denied\n"); return; }
    if(fat32_read_file(up, buf, sizeof(buf)-1, &sz)!=0){ console_puts("not found\n"); return; }
    buf[sz]=0;
    console_puts(buf);
    if(sz>0 && buf[sz-1]!='\n') console_putc('\n');
}

/* grep [-i] <pattern> [file]: print lines containing pattern. With no file,
   search every text file in the FAT32 root (.ADP packages skipped). */
static char grep_pat[64];
static int grep_plen, grep_ci, grep_hits, grep_files;
static int grep_match(const char *line, int len){
    if(grep_plen==0) return 0;
    for(int i=0;i+grep_plen<=len;i++){
        int ok=1;
        for(int j=0;j<grep_plen;j++){
            char a=line[i+j], b=grep_pat[j];
            if(grep_ci){ if(a>='a'&&a<='z') a-=32; if(b>='a'&&b<='z') b-=32; }
            if(a!=b){ ok=0; break; }
        }
        if(ok) return 1;
    }
    return 0;
}
static void grep_buf(const char *name, const char *buf, u32 sz, int show_name){
    static char line[512];
    u32 pos=0; u32 lno=0;
    while(pos<=sz){
        u32 start=pos;
        while(pos<sz && buf[pos]!='\n') pos++;
        u32 len=pos-start;
        if(len>0 && buf[start+len-1]=='\r') len--;
        lno++;
        if(grep_match(buf+start,(int)len)){
            u32 cp=len<510?len:510; int k=0;
            for(;k<(int)cp;k++) line[k]=buf[start+k];
            line[k]=0;
            if(show_name) console_printf("%s:%u:%s\n", name, lno, line);
            else console_printf("%u:%s\n", lno, line);
            grep_hits++;
        }
        if(pos>=sz) break;
        pos++; /* skip \n */
    }
}
static void grep_file_cb(const char *name, int is_dir, u32 size){
    (void)size;
    if(is_dir) return;
    int nl=0; while(name[nl]) nl++;
    if(nl>=4 && name[nl-4]=='.' && upper((unsigned char)name[nl-3])=='A' && upper((unsigned char)name[nl-2])=='D' && upper((unsigned char)name[nl-1])=='P') return;
    static char buf[65536];
    u32 sz=0;
    if(fat32_read_file(name, buf, sizeof(buf)-1, &sz)!=0) return;
    grep_files++;
    grep_buf(name, buf, sz, 1);
}
static void cmd_grep(const char *arg){
    const char *a = arg ? arg : "";
    while(*a==' ') a++;
    grep_ci=0;
    if(a[0]=='-' && a[1]=='i' && (a[2]==' '||a[2]=='\t')){ grep_ci=1; a+=2; while(*a==' ') a++; }
    int plen=0;
    while(a[plen] && a[plen]!=' ' && a[plen]!='\t' && plen<63){ grep_pat[plen]=a[plen]; plen++; }
    grep_pat[plen]=0; grep_plen=plen;
    if(plen==0){ console_puts("usage: grep [-i] <pattern> [file]\n"); return; }
    const char *f=a+plen;
    while(*f==' '||*f=='\t') f++;
    grep_hits=0; grep_files=0;
    if(*f){
        /* one file, like diskcat: FAT names are upper-case 8.3 */
        char fn[16]; int fl=0;
        while(f[fl] && f[fl]!=' ' && f[fl]!='\t' && fl<15){ fn[fl]=f[fl]; fl++; }
        fn[fl]=0;
        char up[16]; int k=0;
        while(fn[k] && k<15){ char c=fn[k]; up[k]=(c>='a'&&c<='z')?(char)(c-32):c; k++; }
        up[k]=0;
        if(!auth_may(up, 0)){ console_puts("permission denied\n"); return; }
        static char buf[65536];
        u32 sz=0;
        if(fat32_read_file(up, buf, sizeof(buf)-1, &sz)!=0){ console_puts("not found\n"); return; }
        grep_files=1;
        grep_buf(up, buf, sz, 0);
    } else {
        if(fat32_list_root(grep_file_cb)!=0){ console_puts("no FAT32 disk mounted\n"); return; }
    }
    console_printf("(%d match(es) in %d file(s))\n", grep_hits, grep_files);
}

static void cmd_cat(const char *arg){
    if(!arg || !*arg){ console_puts("usage: cat <file>\n"); return; }
    vfs_node_t *n = vfs_lookup(arg);
    if(!n){ console_puts("not found\n"); return; }
    if(n->is_dir){ console_puts("is dir\n"); return; }
    char buf[512];
    u64 off=0;
    while(off < n->size){
        int r = vfs_read(n, off, sizeof(buf)-1, buf);
        if(r<=0) break;
        buf[r]=0;
        console_puts(buf);
        off += r;
    }
}

/* hda [all|level]: how the sound card's codec is wired; "level" records 2 seconds and prints how loud it was */
static void cmd_hda(const char *argin){
    char arg[16];                                   /* the word after "hda", without spaces around it, any case */
    const char *a = argin ? argin : "";
    while(*a == ' ') a++;
    int n = 0;
    for(; a[n] && a[n] != ' ' && n < 15; n++) arg[n] = (a[n] >= 'A' && a[n] <= 'Z') ? (char)(a[n] + 32) : a[n];
    arg[n] = 0;
    if(!strcmp(arg, "level")){
        if(!hda_mic_present()){ console_puts("hda: no microphone found (hda shows why)\n"); return; }
        u32 want = 2 * 48000u, got = 0;
        int16_t *st = kmalloc((u64)want * 4);
        if(!st){ console_puts("hda: out of memory\n"); return; }
        console_puts("speak now, listening for 2 seconds...\n");
        if(hda_record(2000, st, &got) != 0){ console_puts("hda: the microphone did not start\n"); kfree(st); return; }
        int peak = 0, pl = 0, pr = 0; u32 loud = 0;
        for(u32 i = 0; i < got * 2; i++){
            int v = st[i] < 0 ? -st[i] : st[i];
            if(v > peak) peak = v;
            if(i & 1){ if(v > pr) pr = v; } else if(v > pl) pl = v;
            if(v > 1000) loud++;
        }
        console_printf("heard %u frames, peak level %d of 32767 (%d%%), left %d, right %d\n", got, peak, peak * 100 / 32767, pl, pr);
        if(!peak) console_puts("exactly zero: the converter delivers nothing (muted or not connected)\n");
        else if(peak < 300) console_puts("very quiet: the microphone may be muted, or the wrong input\n");
        else console_printf("working: %u of %u samples were loud\n", loud, got * 2);
        kfree(st);
    } else if(!strcmp(arg, "test")){
        /* One command for everything: pin map, DAC sweep, frequency sweep, every output pin, mic check.
         * Each tone prints what to listen for before it plays. */
        console_puts("=== hda test: listen for a clean steady tone (no flutter/buzz) ===\n");
        hda_dump(0);
        static const int gains[] = { -33, -24, -18, -12, 0 };
        console_puts("--- DAC level sweep (440 Hz, speaker) ---\n");
        for(unsigned i = 0; i < sizeof gains / sizeof gains[0]; i++){
            hda_out_gain_db(gains[i]);
            console_printf("playing 440 Hz at DAC %d dB - flutter or clean?\n", gains[i]);
            if(hda_out_test(0, 440, 700) != 0) console_puts("  (no output converter)\n");
        }
        hda_out_gain_db(-24);
        console_puts("--- frequency sweep at DAC -24 dB ---\n");
        static const int hzs[] = { 100, 300, 440, 1000 };
        for(unsigned i = 0; i < sizeof hzs / sizeof hzs[0]; i++){
            console_printf("playing %d Hz - flutter at this pitch?\n", hzs[i]);
            if(hda_out_test(0, hzs[i], 600) != 0) console_puts("  (no output converter)\n");
        }
        console_puts("--- every output pin at DAC -24 dB ---\n");
        for(int i = 0, n = hda_output_count(); i < n; i++){
            int pin = hda_output_pin(i);
            console_printf("playing through output %d (pin %x) - clean?\n", i + 1, pin);
            if(hda_out_test(pin, 440, 600) != 0) console_puts("  (that pin has no output converter)\n");
        }
        hda_out_gain_db(-24);
        console_puts("--- microphone (speak now) ---\n");
        cmd_hda("level");
        console_puts("=== hda test done; tell me which tones were clean ===\n");
    }
    else if(!arg[0] || !strcmp(arg, "all")) hda_dump(arg[0] != 0);
    else if(!strcmp(arg, "stop")){
        hda_stream_stop();
        hda_stop_output();
        console_puts("out: stopped\n");
    }
    else if(!strcmp(arg, "gain")){
        const char *r = a + n;
        while(*r == ' ') r++;
        int v = 0, neg = 0, any = 0;
        if(*r == '-'){ neg = 1; r++; }
        for(; *r >= '0' && *r <= '9'; r++){ v = v * 10 + (*r - '0'); any = 1; }
        if(!any) console_puts("usage: hda gain DECIBELS (e.g. hda gain -24), then beep or hda out\n");
        else if(hda_out_gain_db(neg ? -v : v) != 0) console_puts("hda: no sound card\n");
        else console_printf("gain: DAC amplifier set to %d dB (pin stays 0 dB); now try: beep\n", neg ? -v : v);
    }
    else if(!strcmp(arg, "out")){
        /* the pin after the word, in hex (hda out 0b); none: the one the driver chose */
        const char *r = a + n;
        while(*r == ' ') r++;
        int pin = 0;
        for(const char *p = r; *p; p++){
            int d = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : -1;
            if(d < 0) break;
            pin = pin * 16 + d;
        }
        console_printf("out: playing 1 second through pin %x%s\n", pin, pin ? "" : " (the chosen one)");
        if(hda_out_test(pin, 440, 1000) != 0) console_puts("hda: that pin has no output converter (hda lists them)\n");
        else console_puts("out: done - quiet means that pin is not the speaker\n");
    }
    else console_printf("hda: I do not know \"%s\". Use:  hda   |   hda all   |   hda level   |   hda out [pin]   |   hda stop   |   hda gain DB   |   hda test\n", arg);
}

/* ---- wifi: the Wi-Fi card from the shell ---- */
/* splits "word", "two words" and word into up to max pieces, in place */
static int wifi_words(char *s, char **v, int max){
    int n = 0;
    while(*s && n < max){
        while(*s == ' ') s++;
        if(!*s) break;
        if(*s == '"'){ v[n++] = ++s; while(*s && *s != '"') s++; if(*s) *s++ = 0; }
        else { v[n++] = s; while(*s && *s != ' ') s++; if(*s) *s++ = 0; }
    }
    return n;
}
static const char *wifi_sec_name(int sec){ return sec == WIFI_SEC_OPEN ? "open" : sec == WIFI_SEC_WPA2 ? "WPA2" : "other"; }
static void wifi_print_nets(void){
    static wifi_net_t l[WIFI_MAX_NETS];
    int n = wifi_nets(l, WIFI_MAX_NETS);
    if(!n){ console_puts("no networks heard (wifi scan)\n"); return; }
    for(int i = 0; i < n; i++)
        console_printf("%2d  %4d dBm  %s ch %-3u %-5s %s%s\n", i + 1, l[i].rssi, l[i].g5 ? "5G  " : "2.4G", l[i].chan, wifi_sec_name(l[i].sec),
                       l[i].ssid, l[i].saved ? "  [saved]" : l[i].sec == WIFI_SEC_OTHER ? "  [cannot join]" : "");
}
static void wifi_wait_scan(void){
    for(u64 end = timer_ticks() + 1500; wifi_scanning() && timer_ticks() < end; ){ wifi_tick(); timer_sleep(20); }
}
/* wifi log: what happened in the last join, for a photo: only the [wifi] and [iwl] lines since the last "Joining <name>..." (at most 36) */
static int has_text(const char *s, u32 n, const char *t){
    u32 tl = (u32)strlen(t);
    for(u32 k = 0; k + tl <= n; k++) if(!strncmp(s + k, t, tl)) return 1;
    return 0;
}
static void wifi_print_log(void){
    static char h[24577];
    u32 n = console_history(h, 24576);
    h[n] = 0;
    u32 start = n; int found = 0;
    for(u32 i = 0, s = 0; i <= n; i++){
        if(i == n || h[i] == '\n'){
            if(i > s && has_text(h + s, i - s, "[wifi] Joining ") && !has_text(h + s, i - s, "checking the password") && !has_text(h + s, i - s, "once more")){ start = s; found = 1; }
            s = i + 1;
        }
    }
    if(!found){ console_puts("no join yet: type  wifi connect NUMBER password  first\n"); return; }
    int total = 0;
    for(int pass = 0; pass < 2; pass++){
        int skip = total > 36 ? total - 36 : 0, idx = 0;
        for(u32 i = start, s = start; i <= n; i++){
            if(i == n || h[i] == '\n'){
                if(i > s && (!strncmp(h + s, "[wifi]", 6) || !strncmp(h + s, "[iwl]", 5))){
                    if(pass == 0) total++;
                    else if(idx++ >= skip){ h[i] = 0; console_puts(h + s); console_puts("\n"); }
                }
                s = i + 1;
            }
        }
    }
}
static void cmd_wifi(char *arg){
    char *v[3]; int n = wifi_words(arg, v, 3);
    const char *sub = n ? v[0] : "";
    if(strcmp(sub, "up") == 0 || strcmp(sub, "on") == 0){
        console_puts("starting the Wi-Fi radio (loads the firmware; a few seconds)...\n");
        int force = n > 1 && strcmp(v[1], "force") == 0;
        if(force && wifi_drv) wifi_drv->force(1);                   /* the switch reads off - try anyway */
        wifi_start(); console_printf("%s\n", wifi_text());
        if(force && wifi_drv) wifi_drv->force(0);
    } else if(strcmp(sub, "off") == 0){
        wifi_stop(); console_printf("%s\n", wifi_text());
    } else if(strcmp(sub, "scan") == 0 || strcmp(sub, "list") == 0){
        if(wifi_state() == WS_OFF){ console_puts("starting the Wi-Fi radio...\n"); wifi_start(); }
        if(wifi_state() == WS_NONE || wifi_state() == WS_OFF){ console_printf("%s\n", wifi_text()); return; }
        if(sub[0] == 's'){ console_puts("looking for networks...\n"); wifi_scan(); wifi_wait_scan(); }
        wifi_print_nets();
    } else if(strcmp(sub, "connect") == 0){
        if(n < 2){ console_puts("usage: wifi connect NUMBER [password]   (the number from wifi scan)\n   or: wifi connect \"network name\" [password]\n"); return; }
        if(wifi_state() == WS_OFF) wifi_start();
        static char nm[33];
        wifi_resolve(v[1], nm);                                      /* a list number or the start of the name is enough */
        v[1] = nm;
        if(wifi_state() == WS_READY){
            static wifi_net_t l[WIFI_MAX_NETS];
            int c = wifi_nets(l, WIFI_MAX_NETS), seen = 0;
            for(int i = 0; i < c; i++) if(strcmp(l[i].ssid, v[1]) == 0) seen = 1;
            if(!seen){ console_puts("looking for the network...\n"); wifi_scan(); wifi_wait_scan(); }
        }
        int r = wifi_connect(v[1], n > 2 ? v[2] : 0);
        if(r == -2){ console_printf("%s needs a password: wifi connect \"%s\" <password>\n", v[1], v[1]); return; }
        if(r != 0){ console_printf("%s\n", wifi_text()); return; }
        for(u64 end = timer_ticks() + 1800; wifi_state() == WS_JOINING && timer_ticks() < end; ){ wifi_tick(); timer_sleep(20); }
        console_printf("%s\n", wifi_text());
        if(wifi_state() == WS_UP && !net_up()){
            console_puts("asking for an address...\n");
            int d = net_renew();
            console_puts(d == 0 ? "got an address (ifconfig)\n" : "no address from the router (dhcp to try again)\n");
        }
    } else if(strcmp(sub, "firmware") == 0){
        const char *m = wifi_missing();
        if(!wifi_present()){ console_puts("no Wi-Fi chip with a driver here\n"); return; }
        if(!m){ console_puts("the Wi-Fi chip has the firmware it needs\n"); return; }
        console_printf("%s\n", m);
        if(!net_up()){ console_puts("there is no network to download it from: connect a network cable, or copy the file onto the SD card\n"); return; }
        console_puts("downloading it (about 450 KB)...\n");
        const char *e = wifi_get_firmware();
        if(e) console_printf("not done: %s\n", e);
        else console_printf("done: the firmware is on the %s. Next: wifi up\n", wifi_store_name()[0] ? wifi_store_name() : "disk");
    } else if(strcmp(sub, "log") == 0){
        wifi_print_log();
    } else if(strcmp(sub, "disconnect") == 0){
        wifi_disconnect(); console_printf("%s\n", wifi_text());
    } else if(strcmp(sub, "forget") == 0){
        if(n < 2){ console_puts("usage: wifi forget \"network name\"\n"); return; }
        wifi_forget(v[1]); console_printf("%s is no longer saved\n", v[1]);
    } else if(strcmp(sub, "saved") == 0){
        int c = wifi_saved_count();
        if(!c) console_puts("no saved networks\n");
        for(int i = 0; i < c; i++) console_printf("  %s\n", wifi_saved_name(i));
    } else if(strcmp(sub, "drivers") == 0){
        static char dl[400];
        wifidrv_listed(dl, sizeof dl);
        console_puts("Wi-Fi drivers in this OS:\n"); console_puts(dl);
        if(wifidrv_count()) console_printf("found here: %s\n", wifidrv_summary()); else console_puts("found here: no Wi-Fi card\n");
    } else {
        console_printf("%s\n", wifidrv_count() ? wifidrv_summary() : "no Wi-Fi card found");
        if(wifi_drv) wifi_drv->status();
        if(wifi_state() != WS_NONE){
            int sc = wifi_saved_count();
            if(wifi_store_name()[0]) console_printf("  saved networks: %d, kept on the %s\n", sc, wifi_store_name());
            else console_printf("  saved networks: %d, NOT kept across a restart: there is no disk (put a FAT32 SD card in the slot)\n", sc);
        }
        int st = wifi_state();
        if(wifi_missing()) console_printf("  needs a file: %s\n  wifi firmware - download it (with a network cable)\n", wifi_missing());
        else if(st == WS_OFF) console_puts("  wifi up   - switch the radio on (loads the firmware, a few seconds)\n");
        if(st >= WS_READY){
            console_printf("  %s\n", wifi_text());
            if(st == WS_UP){
                u32 ip, gw; u8 mac[6]; net_info(&ip, &gw, mac);
                console_printf("  joined %s  signal %d dBm  link %d Mbit/s  address %u.%u.%u.%u\n", wifi_ssid(), wifi_rssi(), wifi_rate(),
                               ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
            }
            console_puts("  wifi scan | list | connect NUMBER [password] | disconnect | forget \"name\" | saved | drivers | off | log\n");
        }
    }
}

/* Runs the text shell until a VT switch is requested. Returns that VT (1..9). */
/* Runs one command line (the shell's own loop, and the debug bridge, use it). The line is edited in place. */
/* Foreground wait that keeps the shell responsive while a child runs:
 * Ctrl+C signals it (SIGINT, then SIGKILL), and Ctrl+Alt+N detaches it
 * and switches VT (shell_run consumes fg_vt_switch and returns the VT
 * to the main loop; the child keeps running and is reaped on exit).
 * Returns the exit code, or -2 when detached for a VT switch. */
static int fg_vt_switch;
static int wait_fg(int pid){
    int nint = 0;
    for(;;){
        int code = proc_try_wait(pid);
        if(code != -1) return code;          /* >= 0 exit code, -2 gone */
        if(keyboard_peek_requested_vt() != -1){
            proc_detach(pid);
            fg_vt_switch = 1;
            console_printf("\n[fg %d detached, still running]\n", pid);
            return -2;
        }
        if(keyboard_peek_char() == 3){       /* Ctrl+C queued by the driver */
            (void)keyboard_getchar();
            nint++;
            proc_signal(pid, nint > 1 ? SIGKILL : SIGINT);
            console_puts("^C\n");
        }
        proc_yield();
    }
}

void shell_exec(char *line){
    char *cmd = line;
    while(*cmd==' ') cmd++;
    if(*cmd==0) return;
        char *arg = cmd;
        while(*arg && *arg!=' ') arg++;
        if(*arg){ *arg=0; arg++; while(*arg==' ') arg++; }
        else arg = cmd+strlen(cmd); /* empty */

        if(strcmp(cmd,"help")==0) cmd_help();
        else if(strcmp(cmd,"ls")==0) cmd_ls(arg);
        else if(strcmp(cmd,"cat")==0) cmd_cat(arg);
        else if(strcmp(cmd,"hda")==0) cmd_hda(arg);
        else if(strcmp(cmd,"screen")==0) cmd_screen(arg);
        else if(strcmp(cmd,"sbb")==0) cmd_sbb(arg);
        else if(strcmp(cmd,"echo")==0) console_printf("%s\n", arg);
        else if(strcmp(cmd,"pwd")==0) console_puts("/\n");
        else if(strcmp(cmd,"cpus")==0){
            /* how many cores run, and the same sum done on one core and then on all of them */
            extern u64 sched_tsc(void);
            static u64 sums[64];
            struct { u64 n; } job = { 400000000ULL };
            void part(void *arg, int p, int np){
                u64 n = ((u64 *)arg)[0], lo = n * (u64)p / (u64)np, hi = n * (u64)(p + 1) / (u64)np, s = 0;
                for(u64 i = lo; i < hi; i++) s += i * i ^ (i >> 3);
                sums[p] = s;
            }
            u64 t0 = timer_ticks();
            part(&job, 0, 1);
            u64 one = sums[0];
            u64 t1 = timer_ticks();
            smp_parallel(part, &job);
            u64 t2 = timer_ticks();
            u64 all = 0;
            for(int i = 0; i < smp_cpus(); i++) all += sums[i];
            console_printf("%d CPU core(s). One core: %u ms, all cores: %u ms (%s)\n", smp_cpus(),
                           (u32)((t1 - t0) * 10), (u32)((t2 - t1) * 10), all == one ? "same result" : "RESULTS DIFFER");
        }
        else if(strcmp(cmd,"memtest")==0){
            /* takes every free page, writes a pattern into each, reads it back, gives them back */
            /* "memtest 64": every page is taken, every 64th written and checked (quicker) */
            static void *pages[1 << 22];              /* up to 16 GB of pages */
            u64 n = 0, bad = 0, top = 0, tested = 0, step = 1;
            if(arg && *arg >= '1' && *arg <= '9'){ step = 0; for(const char *c = arg; *c >= '0' && *c <= '9'; c++) step = step * 10 + (u64)(*c - '0'); }
            void *p;
            while(n < (1 << 22) && (p = pmm_alloc_page())){
                u64 a = (u64)(unsigned long)p;
                if(a > top) top = a;
                if(n % step == 0){ u64 *w = p; for(int i = 0; i < 512; i++) w[i] = a ^ ((u64)i * 0x9E3779B97F4A7C15ULL); }
                pages[n++] = p;
            }
            for(u64 k = 0; k < n; k++){
                if(k % step == 0){
                    u64 *w = pages[k], a = (u64)(unsigned long)pages[k];
                    tested++;
                    for(int i = 0; i < 512; i++) if(w[i] != (a ^ ((u64)i * 0x9E3779B97F4A7C15ULL))){ bad++; break; }
                }
                pmm_free_page(pages[k]);
            }
            console_printf("memtest: %llu MB free taken, %llu MB written and checked, highest page at %llu MB, %llu bad pages\n",
                           (unsigned long long)(n * 4096 / (1024 * 1024)), (unsigned long long)(tested * 4096 / (1024 * 1024)),
                           (unsigned long long)(top / (1024 * 1024)), (unsigned long long)bad);
        }
        else if(strcmp(cmd,"free")==0) console_printf("total pages: %llu free: %llu\n",
            (unsigned long long)pmm_total_pages(), (unsigned long long)pmm_free_pages());
        else if(strcmp(cmd,"tmp")==0){ u64 q=0,u=0; vfs_tmp_stats(&q,&u);
            console_printf("/tmp: %llu MB used of %llu MB (a quarter of the detected RAM, in memory only)\n",
                (unsigned long long)(u/1048576), (unsigned long long)(q/1048576)); }
        else if(strcmp(cmd,"update")==0){ extern int update_cmd(const char *a); update_cmd(arg); }
        else if(strcmp(cmd,"cam")==0) cmd_cam(arg);
        else if(strcmp(cmd,"hw")==0){
            /* the boot guard: which hardware started, which was left out, and why */
            if(strcmp(arg,"retry")==0){
                bg_retry_all();
                console_puts("Forgot what was left out. Restart (reboot) to try everything again.\n");
            } else if(strcmp(arg,"perf")==0){
                u32 irq, pkt, drop;
                mouse_stats(&irq, &pkt, &drop);
                long raw, acc; mouse_sums(&raw, &acc);
                console_printf("mouse: %u interrupts, %u packets, %u bytes dropped; sideways %ld counts moved %ld pixels\n", irq, pkt, drop, raw, acc);
                { ui_perf_t pf; ui_perf(&pf);
                  console_printf("desktop, in the last second it ran: %u turns, %u redraws of %u us on average (slowest %u us), %u.%u screens repainted\n",
                                 pf.loops, pf.redraws, pf.avg_us, pf.max_us, pf.screen_tenths / 10, pf.screen_tenths % 10); }
                console_printf("screen: %u full-screen redraws a second (%s video memory)\n", fb_bench(), vmm_pat_ok() ? "write-combining" : "plain");
                console_printf("memory: %llu MB free of %llu MB; %llu MB of that only for programs\n",
                    (unsigned long long)(pmm_free_pages() * 4096 / 1048576), (unsigned long long)(pmm_total_pages() * 4096 / 1048576),
                    (unsigned long long)(pmm_user_pool_free() * 4096 / 1048576));
            } else {
                static char rep[512];
                bg_report(rep, sizeof rep);
                console_puts(rep);
                cpuboost_report(rep, sizeof rep);
                console_puts(rep);
                console_puts("hw retry   try all hardware again at the next start\nhw perf    mouse, screen speed and memory numbers\n");
            }
        }
        else if(strcmp(cmd,"uptime")==0) console_printf("ticks: %llu\n", (unsigned long long)timer_ticks());
        else if(strcmp(cmd,"clear")==0) vga_clear();
        else if(strcmp(cmd,"uname")==0) console_puts("am-droid " AMDROID_VERSION " x86_64\n");
        else if(strcmp(cmd,"diskls")==0) cmd_diskls(arg);
        else if(strcmp(cmd,"diskcat")==0) cmd_diskcat(arg);
        else if(strcmp(cmd,"grep")==0) cmd_grep(arg);
        else if(strcmp(cmd,"ext2ls")==0){
            if(!ext2_mounted()) console_puts("no ext2 disk (attach one as the secondary IDE drive)\n");
            else if(ext2_list(arg && *arg ? arg : "/", show_ext2) != 0) console_puts("not a directory\n");
        }
        else if(strcmp(cmd,"ext2sum")==0){
            /* checksum of a whole ext2 file (exercises every block, including indirect ones) */
            static u8 sbuf[1024 * 1024];
            u32 sz = 0;
            if(!ext2_mounted()) console_puts("no ext2 disk\n");
            else if(!arg || !*arg) console_puts("usage: ext2sum <path>\n");
            else if(ext2_read(arg, sbuf, sizeof sbuf, &sz) != 0) console_puts("cannot read (or larger than 1 MB)\n");
            else {
                u32 sum = 0;
                for(u32 i = 0; i < sz; i++) sum = sum * 31 + sbuf[i];
                console_printf("%u bytes  sum %u\n", sz, sum);
            }
        }
        else if(strcmp(cmd,"ext2cat")==0){
            if(!ext2_mounted()) console_puts("no ext2 disk (attach one as the secondary IDE drive)\n");
            else if(!arg || !*arg) console_puts("usage: ext2cat <path>\n");
            else {
                static char ebuf[65536];
                u32 sz = 0;
                if(ext2_read(arg, ebuf, sizeof ebuf - 1, &sz) != 0) console_puts("not found\n");
                else { ebuf[sz < sizeof ebuf - 1 ? sz : sizeof ebuf - 1] = 0; console_puts(ebuf); if(sz && ebuf[sz - 1] != '\n') console_putc('\n'); }
            }
        }
        else if(strcmp(cmd,"lspci")==0){
            int n = pci_count();
            for(int i = 0; i < n; i++){
                pci_dev_t *d = pci_get(i);
                console_printf("%02x:%02x.%d %04x:%04x class %02x.%02x\n", d->bus, d->dev, d->fn,
                               d->vendor, d->device, d->class_code, d->subclass);
            }
        }
        else if(strcmp(cmd,"beep")==0){
            if(hda_play_tone(440, 1000) != 0) console_puts("beep: no sound device\n");
            else console_puts("beep\n");
        }
        else if(strcmp(cmd,"ifconfig")==0){
            extern const char *wireless_wifi(void); extern const char *wireless_bt(void);
            if(wireless_wifi()[0]) console_printf("wifi: %s\n", wifidrv_summary());
            if(wireless_bt()[0]) console_printf("bluetooth: %s (no driver yet)\n", wireless_bt());
            if(!net_up()){
                nic_t *n = nic_get();
                if(!n) console_puts("no network card\n");
                else console_printf("%s  link %s  - no address yet%s\n", n->name, !n->link ? "?" : n->link() ? "up" : "down",
                                    n->link && !n->link() ? " (plug in the network cable)" : " (try: dhcp)");
            }
            else {
                u32 ip, gw; u8 mac[6];
                net_info(&ip, &gw, mac);
                nic_t *n = net_nic() ? net_nic() : nic_get();
                console_printf("%s  mac %02x:%02x:%02x:%02x:%02x:%02x  link %s\n", n->name,
                               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                               !n->link ? "?" : n->link() ? "up" : "down");
                u32 dns = net_dns();
                console_printf("  inet %u.%u.%u.%u  gateway %u.%u.%u.%u  dns %u.%u.%u.%u\n",
                               ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                               gw >> 24, (gw >> 16) & 255, (gw >> 8) & 255, gw & 255,
                               dns >> 24, (dns >> 16) & 255, (dns >> 8) & 255, dns & 255);
            }
        }
        else if(strcmp(cmd,"dmesg")==0){
            /* dmesg [text] : the boot messages (the last 40 lines, or the last 40 lines that contain the text) */
            static char hist[24577];
            u32 n = console_history(hist, 24576);
            hist[n] = 0;
            const char *want = (arg && *arg) ? arg : 0;
            u32 wl = want ? (u32)strlen(want) : 0;
            int total = 0;
            for(u32 i = 0, s = 0; i <= n; i++){
                if(i == n || hist[i] == '\n'){
                    int hit = !want;
                    if(want) for(u32 k = s; k + wl <= i; k++) if(!strncmp(hist + k, want, wl)){ hit = 1; break; }
                    if(hit && i > s) total++;
                    s = i + 1;
                }
            }
            int skip = total > 40 ? total - 40 : 0, idx = 0;
            for(u32 i = 0, s = 0; i <= n; i++){
                if(i == n || hist[i] == '\n'){
                    int hit = !want;
                    if(want) for(u32 k = s; k + wl <= i; k++) if(!strncmp(hist + k, want, wl)){ hit = 1; break; }
                    if(hit && i > s){
                        if(idx++ >= skip){ hist[i] = 0; console_puts(hist + s); console_puts("\n"); }
                    }
                    s = i + 1;
                }
            }
            if(!total) console_puts("(nothing)\n");
        }
        else if(strcmp(cmd,"wifi")==0) cmd_wifi(arg);
        else if(strcmp(cmd,"dhcp")==0){
            int r = net_renew();
            if(r == 0) console_puts("dhcp: got an address (see ifconfig)\n");
            else if(r == -2) console_puts("dhcp: no cable (the network port shows no link)\n");
            else if(r == -3) console_puts("dhcp: no network card\n");
            else console_puts("dhcp: connected, but nothing handed out an address\n");
        }
        else if(strcmp(cmd,"ping")==0){
            u32 ip = 0;
            char h[64];
            const char *q = arg ? arg : "";
            take_word(&q, h, sizeof h);
            if(!net_up() || !h[0]) console_puts("usage: ping <host>  (needs a network card)\n");
            else if(host_ip(h, &ip) != 0) console_puts("ping: unknown host\n");
            else {
                u32 rtt = 0;
                if(net_ping(ip, 2000, &rtt) == 0) console_printf("reply from %u.%u.%u.%u: time=%u ms\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, rtt);
                else console_puts("no reply\n");
            }
        }
        else if(strcmp(cmd,"dig")==0){
            /* dig NAME [server [port]] */
            char h[64], srv[64], prt[16];
            const char *q = arg ? arg : "";
            take_word(&q, h, sizeof h);
            take_word(&q, srv, sizeof srv);
            take_word(&q, prt, sizeof prt);
            u32 server = 0, ip = 0;
            unsigned port = 0;
            for(const char *c = prt; *c >= '0' && *c <= '9'; c++) port = port * 10 + (unsigned)(*c - '0');
            if(srv[0] && host_ip(srv, &server) != 0){ console_puts("dig: bad server\n"); }
            else if(!h[0]) console_puts("usage: dig <name> [server [port]]\n");
            else if(!net_up()) console_puts("no network\n");
            else if(net_resolve(h, &ip, server, (u16)port) != 0) console_puts("dig: no answer\n");
            else console_printf("%s has address %u.%u.%u.%u\n", h, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
        }
        else if(strcmp(cmd,"listen")==0){
            /* listen PORT : accepts one TCP connection, echoes what it sends, then closes */
            unsigned port = 0;
            for(const char *c = arg ? arg : ""; *c >= '0' && *c <= '9'; c++) port = port * 10 + (unsigned)(*c - '0');
            if(!net_up() || !port) console_puts("usage: listen <port>\n");
            else {
                int ls = tcp_listen((u16)port);
                if(ls < 0) console_puts("listen: no free socket\n");
                else {
                    console_printf("listening on port %u...\n", port);
                    int c = tcp_accept(ls, 60000);
                    if(c < 0) console_puts("listen: no connection\n");
                    else {
                        console_puts("connected\n");
                        char eb[256];
                        int got;
                        while((got = tcp_recv(c, eb, sizeof eb, 3000)) > 0){
                            if(tcp_send(c, eb, (u32)got) != 0) console_puts("[echo failed]\n");
                            eb[got] = 0;
                            console_puts(eb);
                        }
                        tcp_close(c);
                        console_puts("connection closed\n");
                    }
                    tcp_close(ls);
                }
            }
        }
        else if(strcmp(cmd,"wget")==0){
            /* wget HOST PORT [/path] : a plain HTTP/1.0 GET */
            char h[64], pt[16], path[120];
            const char *q = arg ? arg : "";
            take_word(&q, h, sizeof h);
            take_word(&q, pt, sizeof pt);
            if(!take_word(&q, path, sizeof path)) { path[0] = '/'; path[1] = 0; }
            unsigned port = 0;
            for(const char *c = pt; *c >= '0' && *c <= '9'; c++) port = port * 10 + (unsigned)(*c - '0');
            u32 ip = 0;
            if(!net_up() || !h[0] || !port) console_puts("usage: wget <host> <port> [/path]\n");
            else if(host_ip(h, &ip) != 0) console_puts("wget: unknown host\n");
            else {
                u8 *body = 0; u32 blen = 0;
                if(http_fetch(ip, (u16)port, path, &body, &blen) != 0) console_puts("wget: failed\n");
                else {
                    for(u32 i = 0; i < blen; i++) console_putc((char)body[i]);
                    if(blen && body[blen - 1] != '\n') console_putc('\n');
                    kfree(body);
                }
            }
        }
        else if(strcmp(cmd,"mkdir")==0){
            char p[120];
            const char *q = arg ? arg : "";
            if(!take_word(&q, p, sizeof p)) console_puts("usage: mkdir <path>\n");
            else {
                for(int i = 0; p[i]; i++) if(p[i] >= 'a' && p[i] <= 'z') p[i] = (char)(p[i] - 32);
                if(!auth_may(p, 1)) console_puts("mkdir: permission denied\n");
                else if(fat32_mkdir(p) != 0) console_puts("mkdir: cannot create (exists, bad name or disk full)\n");
                else { auth_claim(p); console_puts("ok\n"); }
            }
        }
        else if(strcmp(cmd,"pkg")==0){
            /* pkg [list|available|install <file>|remove <id>|info <id>] */
            char sub[16], p1[64];
            const char *q = arg ? arg : "";
            take_word(&q, sub, sizeof sub);
            take_word(&q, p1, sizeof p1);
            if(!sub[0] || strcmp(sub, "help") == 0){
                console_puts("usage: pkg <command> [args]\n");
                console_puts("  pkg list               - list installed packages\n");
                console_puts("  pkg available          - list .adp packages on disk root\n");
                console_puts("  pkg info <ID>          - show package details\n");
                console_puts("  pkg install <FILE.ADP> - install package from disk\n");
                console_puts("  pkg remove <ID>        - remove an installed package\n");
            }
            else if(strcmp(sub, "list") == 0){
                static pkg_meta_t list[PKG_MAX_APPS];
                int n = pkg_list(list, PKG_MAX_APPS);
                if(n == 0) console_puts("no packages installed\n");
                else {
                    console_printf("%-10s %-16s %-8s %s\n", "ID", "NAME", "VERSION", "AUTHOR");
                    for(int i = 0; i < n; i++)
                        console_printf("%-10s %-16s %-8s %s\n", list[i].id, list[i].name, list[i].version, list[i].author);
                }
            }
            else if(strcmp(sub, "available") == 0){
                char names[PKG_MAX_APPS][16];
                int n = pkg_available(names, PKG_MAX_APPS);
                if(n == 0) console_puts("no .adp files found on disk root\n");
                else {
                    console_puts("available packages on disk:\n");
                    for(int i = 0; i < n; i++) console_printf("  %s\n", names[i]);
                }
            }
            else if(strcmp(sub, "info") == 0){
                if(!p1[0]) console_puts("usage: pkg info <ID>\n");
                else {
                    for(int i = 0; p1[i]; i++) if(p1[i] >= 'a' && p1[i] <= 'z') p1[i] = (char)(p1[i] - 32);
                    static pkg_meta_t list[PKG_MAX_APPS];
                    int n = pkg_list(list, PKG_MAX_APPS);
                    int found = -1;
                    for(int i = 0; i < n; i++) if(strcmp(list[i].id, p1) == 0){ found = i; break; }
                    if(found < 0) console_printf("pkg: '%s' is not installed\n", p1);
                    else {
                        console_printf("ID:          %s\n", list[found].id);
                        console_printf("Name:        %s\n", list[found].name);
                        console_printf("Version:     %s\n", list[found].version);
                        console_printf("Author:      %s\n", list[found].author);
                        console_printf("Entry:       %s\n", list[found].entry);
                        console_printf("Requires:    %s\n", list[found].requires);
                        console_printf("Permissions: %s\n", list[found].perms[0] ? list[found].perms : "(none)");
                        console_printf("Description: %s\n", list[found].desc);
                    }
                }
            }
            else if(strcmp(sub, "install") == 0){
                if(!p1[0]) console_puts("usage: pkg install <FILE.ADP>\n");
                else {
                    for(int i = 0; p1[i]; i++) if(p1[i] >= 'a' && p1[i] <= 'z') p1[i] = (char)(p1[i] - 32);
                    pkg_meta_t out;
                    char err[104] = "";
                    console_printf("installing %s...\n", p1);
                    if(pkg_install_file(p1, &out, err, sizeof err) != 0){
                        console_printf("pkg: install failed: %s\n", err[0] ? err : "unknown error");
                    } else {
                        console_printf("installed %s (%s v%s) successfully\n", out.id, out.name, out.version);
                    }
                }
            }
            else if(strcmp(sub, "remove") == 0){
                if(!p1[0]) console_puts("usage: pkg remove <ID>\n");
                else {
                    for(int i = 0; p1[i]; i++) if(p1[i] >= 'a' && p1[i] <= 'z') p1[i] = (char)(p1[i] - 32);
                    if(!pkg_installed(p1)) console_printf("pkg: '%s' is not installed\n", p1);
                    else if(pkg_remove(p1) != 0) console_printf("pkg: could not remove %s\n", p1);
                    else console_printf("removed package %s\n", p1);
                }
            }
            else {
                console_printf("pkg: unknown subcommand '%s' (try 'pkg help')\n", sub);
            }
        }
        else if(strcmp(cmd,"install")==0){
            /* install HOST PORT /path NAME.EXT : download a program onto the disk (root) */
            char h[64], pt[16], path[120], dest[16];
            const char *q = arg ? arg : "";
            take_word(&q, h, sizeof h);
            take_word(&q, pt, sizeof pt);
            take_word(&q, path, sizeof path);
            take_word(&q, dest, sizeof dest);
            for(int i = 0; dest[i]; i++) if(dest[i] >= 'a' && dest[i] <= 'z') dest[i] = (char)(dest[i] - 32);
            unsigned port = 0;
            for(const char *c = pt; *c >= '0' && *c <= '9'; c++) port = port * 10 + (unsigned)(*c - '0');
            u32 ip = 0;
            if(!net_up() || !h[0] || !port || !path[0] || !dest[0]) console_puts("usage: install <host> <port> /path NAME.EXT\n");
            else if(auth_uid() != 0) console_puts("install: only root can install programs\n");
            else if(host_ip(h, &ip) != 0) console_puts("install: unknown host\n");
            else {
                u8 *body = 0; u32 blen = 0;
                if(http_fetch(ip, (u16)port, path, &body, &blen) != 0)
                    console_puts("install: download failed\n");
                else if(fat32_write_file(dest, body, blen) != 0)
                    console_puts("install: cannot write to the disk\n");
                else {
                    auth_claim(dest);
                    console_printf("installed %s (%u bytes)\n", dest, blen);
                }
                if(body) kfree(body);
            }
        }
        else if(strcmp(cmd,"fsck")==0){
            int n = fat32_recover();
            if(n < 0) console_puts("fsck: the disk could not be read\n");
            else console_printf("fsck: freed %d lost cluster(s)\n", n);
        }
        else if(strcmp(cmd,"usbmount")==0){
            if(fat32_on_usb()) console_puts("already on the USB disk\n");
            else if(fat32_mount_usb() != 0) console_puts("usbmount: no FAT32 file system on the USB disk\n");
            else console_puts("USB disk mounted: files now come from it (accounts stay as loaded)\n");
        }
        else if(strcmp(cmd,"usbumount")==0){
            if(!fat32_on_usb()) console_puts("the boot disk is in use\n");
            else if(fat32_mount_boot() != 0) console_puts("usbumount: boot disk error\n");
            else console_puts("boot disk mounted again\n");
        }
        else if(strcmp(cmd,"record")==0){
            /* record SECONDS FILE.WAV : captures from the sound card's input to a WAV file */
            char sec[8], fname[64];
            const char *q = arg ? arg : "";
            take_word(&q, sec, sizeof sec);
            take_word(&q, fname, sizeof fname);
            int secs = 0;
            for(const char *c = sec; *c >= '0' && *c <= '9'; c++) secs = secs * 10 + (*c - '0');
            if(secs < 1 || secs > 30 || !fname[0]) console_puts("usage: record <1-30 seconds> <FILE.WAV>\n");
            else if(auth_uid() != 0) console_puts("record: only root can write files here\n");
            else {
                for(int i = 0; fname[i]; i++) if(fname[i] >= 'a' && fname[i] <= 'z') fname[i] = (char)(fname[i] - 32);
                u32 nbytes = (u32)secs * 48000u * 4u;             /* stereo 16-bit 48 kHz */
                u8 *wav = kmalloc(44 + nbytes);
                if(!wav) console_puts("record: out of memory\n");
                else {
                    u32 frames = 0;
                    if(hda_record(secs * 1000, (int16_t*)(wav + 44), &frames) != 0){
                        console_puts("record: no audio input\n");
                    } else {
                        int peak = 0;
                        int16_t *pcm = (int16_t*)(wav + 44);
                        for(u32 i = 0; i < frames * 2; i++){ int v = pcm[i] < 0 ? -pcm[i] : pcm[i]; if(v > peak) peak = v; }
                        u32 dbytes = frames * 4;
                        memcpy(wav, "RIFF", 4);
                        u32 riff = 36 + dbytes; wav[4]=(u8)riff; wav[5]=(u8)(riff>>8); wav[6]=(u8)(riff>>16); wav[7]=(u8)(riff>>24);
                        memcpy(wav + 8, "WAVEfmt ", 8);
                        u32 fmtlen = 16; memcpy(wav + 16, &fmtlen, 4);
                        u16 fmt = 1, ch = 2; u32 rate = 48000, brate = 48000 * 4; u16 align = 4, bits = 16;
                        memcpy(wav + 20, &fmt, 2); memcpy(wav + 22, &ch, 2); memcpy(wav + 24, &rate, 4);
                        memcpy(wav + 28, &brate, 4); memcpy(wav + 32, &align, 2); memcpy(wav + 34, &bits, 2);
                        memcpy(wav + 36, "data", 4);
                        memcpy(wav + 40, &dbytes, 4);
                        if(fat32_write_path(fname, wav, 44 + dbytes) != 0) console_puts("record: cannot save the file\n");
                        else {
                            auth_claim(fname);
                            console_printf("recorded %u frames to %s, peak level %d of 32767\n", frames, fname, peak);
                        }
                    }
                    kfree(wav);
                }
            }
        }
        else if(strcmp(cmd,"usbdisk")==0){
            if(!usb_disk_present()) console_puts("no USB disk (attach a usb-storage device)\n");
            else {
                u32 blocks = 0, bsz = 0;
                char vend[9], prod[17];
                usb_disk_info(&blocks, &bsz, vend, prod);
                console_printf("%s %s: %u blocks x %u bytes = %u MB\n", vend, prod, blocks, bsz,
                               (u32)(((u64)blocks * bsz) >> 20));
                static u8 sec[512];
                if(usb_disk_read(0, 1, sec) != 0) console_puts("read failed\n");
                else {
                    console_printf("sector 0: signature %02x%02x%s\n", sec[510], sec[511],
                                   (sec[510] == 0x55 && sec[511] == 0xAA) ? " (boot sector)" : "");
                }
            }
        }
        else if(strcmp(cmd,"whoami")==0){
            if(auth_uid() < 0) console_puts("nobody (not logged in)\n");
            else console_printf("%s (uid %d)\n", auth_name(), auth_uid());
        }
        else if(strcmp(cmd,"login")==0){
            auth_logout();
            shell_login();
        }
        else if(strcmp(cmd,"logout")==0){
            auth_logout();
            shell_login();
        }
        else if(strcmp(cmd,"adduser")==0){
            if(!arg || !*arg) console_puts("usage: adduser <name>\n");
            else if(auth_uid() != 0) console_puts("adduser: only root can add accounts\n");
            else {
                char p1[64], p2[64];
                console_puts("password: "); auth_read_secret(p1, sizeof p1);
                console_puts("repeat:   "); auth_read_secret(p2, sizeof p2);
                if(strcmp(p1, p2) != 0 || !p1[0]) console_puts("passwords do not match\n");
                else if(auth_adduser(arg, p1) != 0) console_puts("adduser: failed (name taken or database full)\n");
                else console_printf("added %s\n", arg);
            }
        }
        else if(strcmp(cmd,"passwd")==0){
            const char *who = arg && *arg ? arg : auth_name();
            char p1[64], p2[64];
            console_puts("new password: "); auth_read_secret(p1, sizeof p1);
            console_puts("repeat:       "); auth_read_secret(p2, sizeof p2);
            if(strcmp(p1, p2) != 0 || !p1[0]) console_puts("passwords do not match\n");
            else if(auth_setpass(who, p1) != 0) console_puts("passwd: not allowed\n");
            else console_puts("password changed\n");
        }
        else if(strcmp(cmd,"chmod")==0){
            int mode = 0; const char *q = arg ? arg : "";
            while(*q >= '0' && *q <= '7'){ mode = mode * 8 + (*q - '0'); q++; }
            while(*q == ' ') q++;
            if(!*q || !*arg) console_puts("usage: chmod <octal mode> <file>\n");
            else if(auth_chmod(q, mode) != 0) console_puts("chmod: not allowed\n");
            else console_puts("ok\n");
        }
        else if(strcmp(cmd,"lockreset")==0){
#ifdef PHONE
            lk_reset();
            console_puts("lock removed: the setup runs the next time the phone screen is shown\n");
#else
            console_puts("lockreset: only the touch build has a lock screen\n");
#endif
        }
        else if(strcmp(cmd,"amd")==0){
            /* amd on | off | status | revoke : the debug bridge (see amdroid/amd.h) */
            if(!strcmp(arg, "on")){ amd_set_enabled(1); console_puts("amd: on (TCP 5555)\n"); }
            else if(!strcmp(arg, "off")){ amd_set_enabled(0); console_puts("amd: off\n"); }
            else if(!strcmp(arg, "revoke")){ amd_revoke_all(); console_puts("amd: every computer has to ask again\n"); }
            else console_printf("amd: %s, %s, %d computer(s) allowed for good\n", amd_enabled() ? "on" : "off", amd_state(), amd_keys());
        }
        else if(strcmp(cmd,"amtel")==0){
            if(strcmp(arg,"selftest")==0){
                char why[64]; why[0] = 0;
                console_puts(am_selftest(why, sizeof why)==0 ? "amtel selftest: all checks passed\n" : "amtel selftest FAILED: ");
                if(why[0]) console_printf("%s\n", why);
            }
            else if(strncmp(arg,"server",6)==0){
                /* amtel server <host[:port]> [plain] [cand=a.b.c.d:port]   ("amtel server" alone clears it) */
                char host[64] = "", cand[24] = ""; int secure = 1; u16 port = 0;
                const char *p = arg + 6;
                while(*p == ' ') p++;
                u32 n = 0;
                while(*p && *p != ' ' && n < 63) host[n++] = *p++;
                host[n] = 0;
                for(char *c = host; *c; c++) if(*c == ':'){ *c = 0; for(char *d = c + 1; *d >= '0' && *d <= '9'; d++) port = (u16)(port * 10 + (*d - '0')); break; }
                while(*p){
                    while(*p == ' ') p++;
                    if(strncmp(p,"plain",5)==0){ secure = 0; p += 5; }
                    else if(strncmp(p,"cand=",5)==0){ p += 5; u32 k = 0; while(*p && *p != ' ' && k < 23) cand[k++] = *p++; cand[k] = 0; }
                    else break;
                }
                console_puts(amlink_configure(host, port, secure, cand) == 0 ? "saved\n" : "could not save (no disk?)\n");
            }
            else if(strcmp(arg,"status")==0){
                char num[16]; ident_number_text(num);
                console_printf("service  %s\nnumber   %s\nidentity %s\n", amlink_text(), num, ident_id());
            }
            else if(strncmp(arg,"call ",5)==0){ int r = tel_dial(arg+5); console_printf("dial: %d\n", r); }
            else if(strcmp(arg,"answer")==0) console_printf("answer: %d\n", tel_answer());
            else if(strcmp(arg,"reject")==0) console_printf("reject: %d\n", tel_reject());
            else if(strcmp(arg,"hangup")==0) console_printf("hangup: %d\n", tel_hangup());
            else if(strncmp(arg,"block ",6)==0) console_printf("block: %d\n", tel_block(arg+6));
            else if(strncmp(arg,"dtmf ",5)==0) console_printf("dtmf: %d\n", tel_dtmf(arg[5]));
            else if(strcmp(arg,"hold")==0){ tel_set_hold(1); console_puts("hold on\n"); }
            else if(strcmp(arg,"call-status")==0){
                const tel_call_t *c = tel_call();
                console_printf("state=%d out=%d number=%s unknown=%d keychg=%d media=%d tx=%u rx=%u hold=%d end=%d\nsafety=%s\njit drops=%u plc=%u min=%u max=%u\n",
                    c->state, c->outgoing, c->number, c->unknown, c->key_changed, c->media, c->tx_packets, c->rx_packets, c->hold, c->end_reason, c->safety,
                    c->jit_drops, c->jit_plc_frames, c->jit_min, c->jit_max);
            }
            else console_puts("amtel selftest | server <host[:port]> [plain] [cand=ip:port] | status\n");
        }
        else if(strcmp(cmd,"ident")==0){
            static const char hx[] = "0123456789abcdef";
            char num[16], hexb[140];
            if(strncmp(arg,"sign ",5)==0){
                u8 pub[65], sig[64];
                ident_pub(pub);
                if(ident_sign("shell-test", arg+5, (u32)strlen(arg+5), sig) != 0){ console_puts("sign failed\n"); }
                else {
                    for(int i=0;i<65;i++){ hexb[i*2]=hx[pub[i]>>4]; hexb[i*2+1]=hx[pub[i]&15]; } hexb[130]=0;
                    console_printf("pub=%s\n", hexb);
                    for(int i=0;i<64;i++){ hexb[i*2]=hx[sig[i]>>4]; hexb[i*2+1]=hx[sig[i]&15]; } hexb[128]=0;
                    console_printf("sig=%s\n", hexb);
                    console_printf("verify=%s\n", ident_verify(pub,"shell-test",arg+5,(u32)strlen(arg+5),sig)==0?"ok":"BAD");
                }
            }
            else if(strcmp(arg,"recovery")==0){ char c[48]; ident_recovery_code(c); console_printf("%s\n", c); }
            else if(strncmp(arg,"recover ",8)==0){
                console_puts(ident_recover(arg+8)==0 ? "identity restored\n" : "not a valid recovery code\n");
                console_printf("id %s\n", ident_id());
            }
            else if(strcmp(arg,"forget")==0){ ident_forget(); console_printf("new identity %s\n", ident_id()); }
            else {
                ident_number_text(num);
                u8 fp[32]; ident_fingerprint(fp);
                for(int i=0;i<32;i++){ hexb[i*2]=hx[fp[i]>>4]; hexb[i*2+1]=hx[fp[i]&15]; } hexb[64]=0;
                console_printf("id      %s\nnumber  %s\nstored  %s\nprint   %s\n", ident_id(), num,
                               ident_persistent() ? "on disk" : "no (guest, RAM only)", hexb);
            }
        }
        else if(strcmp(cmd,"tpm")==0){
            if(tpm_present()) console_printf("TPM %u.%u TIS present, vendor 0x%x\n",tpm_version()/10,tpm_version()%10,tpm_vendor_id());
            else console_puts("no usable TPM 1.2/2.0 TIS device detected\n");
        }
        else if(strcmp(cmd,"date")==0){
            /* date [sync] : the BIOS clock; "sync" asks a time server what time it really is */
            char sub[12];
            const char *q = arg ? arg : "";
            take_word(&q, sub, sizeof sub);
            if(strcmp(sub, "sync") == 0){
                if(!net_up()) console_puts("date: no network, so no time server to ask\n");
                else {
                    console_puts("asking a time server...\n");
                    if(clock_sync() != 0) console_printf("date: no answer: %s\n", clock_why());
                }
            }
            if(strcmp(sub, "tz") == 0){
                char w[12]; take_word(&q, w, sizeof w);
                int sign = 1; const char *p = w;
                if(*p == '-'){ sign = -1; p++; } else if(*p == '+') p++;
                int h = 0, m = 0;
                while(*p >= '0' && *p <= '9'){ h = h * 10 + (*p++ - '0'); }
                if(*p == ':'){ p++; while(*p >= '0' && *p <= '9'){ m = m * 10 + (*p++ - '0'); } }
                if(h <= 14 && m <= 59){ clock_set_tz(sign * (h * 3600 + m * 60)); console_printf("time zone set to UTC%+d:%02d\n", sign * h, m); }
                else console_puts("usage: date tz +2 (or -5:30)\n");
            }
            rtc_time_t t; rtc_read(&t);
            console_printf("%u-%02u-%02u %02u:%02u:%02u UTC (the BIOS clock)\n", t.year, t.month, t.day, t.hour, t.min, t.sec);
            if(clock_synced()){
                int y, mo, d, h, mi, sc;
                clock_civil_of(clock_now_unix(), &y, &mo, &d, &h, &mi, &sc);
                char off[48];
                clock_off_text(off, sizeof off);
                console_printf("%04d-%02d-%02d %02d:%02d:%02d UTC the real time (%s)\n", y, mo, d, h, mi, sc, clock_server());
                { rtc_time_t dt; clock_display_time(&dt);
                  int tz = clock_tz_seconds(); int atz = tz < 0 ? -tz : tz;
                  console_printf("%04d-%02d-%02d %02d:%02d:%02d shown on the desktop clock (UTC%c%d:%02d, TZ.CFG)\n",
                      dt.year, dt.month, dt.day, dt.hour, dt.min, dt.sec, tz < 0 ? '-' : '+', atz / 3600, (atz % 3600) / 60); }
                console_printf("the BIOS clock is %s\n", off);
            }
            else if(strcmp(sub, "sync") != 0) console_puts("(date sync asks a time server for the real time)\n");
        }
        else if(strcmp(cmd,"ps")==0){
            console_puts("  PID  STATE    NAME\n");
            proc_visit(show_proc, NULL);
        }
        else if(strcmp(cmd,"kill")==0){
            /* kill [-SIG] PID : default signal is TERM */
            int sig = SIGTERM;
            const char *q = arg ? arg : "";
            if(*q == '-'){ q++; sig = 0; while(*q >= '0' && *q <= '9'){ sig = sig * 10 + (*q - '0'); q++; } while(*q == ' ') q++; }
            int pid = 0;
            for(const char *c = q; *c >= '0' && *c <= '9'; c++) pid = pid * 10 + (*c - '0');
            if(pid <= 0 || proc_signal(pid, sig) != 0) console_puts("kill: no such process\n");
        }
        else if(strcmp(cmd,"run")==0){
            /* run NAME [args...] [&] : arguments are split on spaces */
            static char rbuf[256];
            static char *rargv[9];
            int rargc = 0;
            int background = 0;
            if(!arg || !*arg){ console_puts("usage: run <program> [args...] [&]\n"); }
            else {
                int n = 0;
                while(arg[n] && n < 255){ rbuf[n] = arg[n]; n++; }
                rbuf[n] = 0;
                char *q = rbuf;
                while(*q){
                    while(*q == ' ') *q++ = 0;
                    if(!*q) break;
                    if(*q == '&' && q[1] == 0){ background = 1; *q = 0; break; }
                    if(rargc < 8) rargv[rargc++] = q;
                    while(*q && *q != ' ') q++;
                }
                if(rargc == 0) console_puts("usage: run <program> [args...] [&]\n");
                else {
                    rargv[rargc] = 0;
                    if(background){
                        int pid = elf_spawn_args(rargv[0], rargc, rargv);
                        if(pid >= 0){ proc_detach(pid); console_printf("[%d] started %s\n", pid, rargv[0]); }
                    } else {
                        elf_run_args(rargv[0], rargc, rargv);
                    }
                }
            }
        }
        else if(strcmp(cmd,"runlinux")==0){
            /* runlinux FILE [args...] : run a static Linux x86-64 ELF through
             * the Linux syscall ABI (src/kernel/linux_abi.c) */
            static char lbuf[256];
            static char *largv[9];
            int largc = 0, background = 0;
            if(!arg || !*arg){ console_puts("usage: runlinux <file> [args...] [&]\n"); }
            else {
                int n = 0;
                while(arg[n] && n < 255){ lbuf[n] = arg[n]; n++; }
                lbuf[n] = 0;
                char *q = lbuf;
                while(*q){
                    while(*q == ' ') *q++ = 0;
                    if(!*q) break;
                    if(*q == '&' && q[1] == 0){ background = 1; *q = 0; break; }
                    if(largc < 8) largv[largc++] = q;
                    while(*q && *q != ' ') q++;
                }
                if(largc == 0) console_puts("usage: runlinux <file> [args...] [&]\n");
                else {
                    largv[largc] = 0;
                    /* multicall binaries (busybox): runlinux F.ELF <applet>...
                     * dispatches argv[0]=<applet> */
                    int pid;
                    if(largc >= 2 && strstr(largv[0], "BUSYBOX")){
                        static char applet[32];
                        int an = 0;
                        while(largv[1][an] && an < 31){ applet[an] = largv[1][an]; an++; }
                        applet[an] = 0;
                        char *a2[16];
                        int na = 0;
                        a2[na++] = applet;
                        for(int i = 2; i < largc && na < 15; i++) a2[na++] = largv[i];
                        pid = elf_spawn_linux(largv[0], na, a2);
                    } else {
                        pid = elf_spawn_linux(largv[0], largc, largv);
                    }
                    if(pid < 0) console_puts("runlinux: could not start\n");
                    else if(background){ proc_detach(pid); console_printf("[%d] started %s (linux)\n", pid, largv[0]); }
                    else {
                        int code = wait_fg(pid);
                        if(code == -2) console_printf("[elf] %s detached\n", largv[0]);
                        else console_printf("[elf] %s exited with %d\n", largv[0], code);
                    }
                }
            }
        }
        else if(strcmp(cmd,"fcc")==0){
            /* fcc [args...]: the FUSS C Compiler — TinyCC (/FCC/TCC) against the
             * on-disk sysroot in /FCC. -x c is forced because FAT names are
             * upper-case (TCC would read .C as C++); -static because there is
             * no dynamic loader. Paths have no leading slash (FAT 8.3 rules). */
            static char lbuf[512];
            static char *largv[28];
            int largc = 0;
            largv[largc++] = "FCC/TCC";
            largv[largc++] = "-IFCC/INC";
            largv[largc++] = "-BFCC/LIB";
            largv[largc++] = "-LFCC/LIB";
            largv[largc++] = "-static";
            largv[largc++] = "-x";
            largv[largc++] = "c";
            if(!arg || !*arg){ console_puts("usage: fcc <file.c> [-o out] [flags...]\n"); }
            else {
                int n = 0;
                while(arg[n] && n < 511){ lbuf[n] = arg[n]; n++; }
                lbuf[n] = 0;
                char *q = lbuf;
                while(*q){
                    while(*q == ' ') *q++ = 0;
                    if(!*q) break;
                    if(largc < 27) largv[largc++] = q;
                    while(*q && *q != ' ') q++;
                }
                largv[largc] = 0;
                int pid = elf_spawn_linux("FCC/TCC", largc, largv);
                if(pid < 0) console_puts("fcc: could not start FCC/TCC (sysroot installed in /FCC?)\n");
                else {
                    int code = wait_fg(pid);
                    if(code == -2) console_puts("[fcc] detached (still running)\n");
                    else console_printf("[fcc] exited with %d\n", code);
                    if(code == 0){
                        /* -o OUT rule: OUT (no extension) is the main binary;
                           an OUT.ELF copy sits next to it. Existing ".ELF"
                           suffix needs no copy; any other extension is
                           replaced by .ELF for the copy. */
                        const char *outname = 0;
                        for(int i = 1; i < largc; i++){
                            if(strcmp(largv[i], "-o") == 0 && i + 1 < largc) outname = largv[i + 1];
                            else if(largv[i][0] == '-' && largv[i][1] == 'o' && largv[i][2]) outname = largv[i] + 2;
                        }
                        if(outname && *outname){
                            char up[96]; char elf[96];
                            u32 m = 0;
                            while(outname[m] && m < sizeof up - 1){
                                char c = outname[m];
                                up[m] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
                                m++;
                            }
                            up[m] = 0;
                            const char *base = strrchr(up, '/');
                            base = base ? base + 1 : up;
                            const char *dot = strrchr(base, '.');
                            u32 bl = dot ? (u32)(dot - up) : m;
                            if(bl + 5 < sizeof elf){
                                memcpy(elf, up, bl);
                                strcpy(elf + bl, ".ELF");
                                if(strcmp(elf, up) != 0){
                                    u32 sz = 0;
                                    if(fat32_read_path(up, NULL, 0, &sz) == 0 && sz > 0 && sz <= 64u * 1024 * 1024){
                                        u8 *buf = kmalloc(sz);
                                        if(buf && fat32_read_path(up, buf, sz, &sz) == 0 && fat32_write_path(elf, buf, sz) == 0)
                                            console_printf("[fcc] wrote %s and %s\n", up, elf);
                                        else
                                            console_printf("[fcc] wrote %s (could not copy %s)\n", up, elf);
                                        if(buf) kfree(buf);
                                    } else {
                                        console_printf("[fcc] wrote %s (could not copy %s)\n", up, elf);
                                    }
                                } else {
                                    console_printf("[fcc] wrote %s\n", up);
                                }
                            } else {
                                console_printf("[fcc] wrote %s\n", up);
                            }
                        }
                    }
                }
            }
        }
        else if(strcmp(cmd,"userdemo")==0){
            userdemo_run();
        }
        else if(strcmp(cmd,"hussertest")==0){
            /* spawn the Husser renderer, hand it a trivial page, and report */
            static const char test_html[] = "<h1>Husser smoke test</h1><p>The renderer is alive.</p>";
            int pid = husser_open(640, 400);
            if(pid < 0){ console_puts("hussertest: could not spawn husser\n"); return; }
            console_printf("hussertest: husser pid %d\n", pid);
            husser_load(test_html, (u32)sizeof(test_html) - 1, 0);
            for(int i = 0; i < 100; i++){
                husser_pump();
                proc_sleep_ticks(5);
                const volatile husser_shm_t *h = husser_header();
                if(h && h->frame_seq > 0) break;
            }
            const volatile husser_shm_t *h = husser_header();
            if(!h){ console_puts("hussertest: header gone\n"); return; }
            console_printf("hussertest: state=%u frames=%u size=%ux%u page_h=%u alive=%d\n",
                           h->state, h->frame_seq, h->frame_w, h->frame_h, h->page_h, husser_alive());
            husser_close();
            console_puts("hussertest: done\n");
        }
        else if(strcmp(cmd,"fuss")==0){
            if(!arg || !*arg) console_puts("usage: fuss <file.fas>\n");
            else fuss_run_file(arg);
        }
        else if(strcmp(cmd,"apps")==0){
            /* installed Fuss apps live in /APPS/<ID>/MAIN.FAS; binaries too */
            console_puts("installed apps in /APPS (launch one with: open <id>):\n");
            if(fat32_list_path("APPS", diskls_cb) != 0) console_puts("(none / no /APPS directory)\n");
        }
        else if(strcmp(cmd,"open")==0){
            /* same launch path as the desktop icon: APPS/<ID>/MAIN.FAS via fuss */
            static char opath[80];
            if(!arg || !*arg){ console_puts("usage: open <app-id>   (see: apps)\n"); }
            else {
                const char *pre = "APPS/";
                const char *suf = "/MAIN.FAS";
                size_t n = 0;
                for(const char *p = pre; *p && n < sizeof opath - 1; p++) opath[n++] = *p;
                for(const char *p = arg; *p && *p != ' ' && n < sizeof opath - 1; p++)
                    opath[n++] = (*p >= 'a' && *p <= 'z') ? (char)(*p - 32) : *p;
                for(const char *p = suf; *p && n < sizeof opath - 1; p++) opath[n++] = *p;
                opath[n] = 0;
                u32 sz = 0;
                if(fat32_read_path(opath, NULL, 0, &sz) != 0)
                    console_printf("open: no such app '%s' (try: apps)\n", arg);
                else fuss_run_file(opath);
            }
        }
        else if(strcmp(cmd,"gui")==0){
            int vt = gui_run();
            if(vt != 2) keyboard_request_vt(vt);   /* hand the switch back to the VT loop */
        }
        else if(strcmp(cmd,"shutdown")==0 || strcmp(cmd,"poweroff")==0){
            extern void acpi_poweroff(void);
            console_puts("powering off...\n");
            acpi_poweroff();
            console_puts("ACPI power off is not available on this machine\n");
        }
        else if(strcmp(cmd,"reboot")==0){ /* ACPI reset register, then the fallbacks */
            extern void acpi_reboot(void);
            acpi_reboot();
            __asm__ volatile("cli");
            /* pulse reset */
            unsigned char good=0x02;
            while(good & 0x02) { __asm__ volatile("inb $0x64,%0":"=a"(good)); }
            __asm__ volatile("outb %0,$0x64"::"a"((unsigned char)0xFE));
            for(;;) __asm__ volatile("hlt");
        }
        else console_printf("unknown command: %s\n", cmd);
}

int shell_run(void){
    for(;;){
        console_puts("am-droid$ ");
        readline();
        int rv = keyboard_get_requested_vt();
        if(rv != -1) return rv;
        shell_exec(linebuf);
        if(fg_vt_switch){                    /* fg child detached for a VT switch */
            fg_vt_switch = 0;
            int rv2 = keyboard_get_requested_vt();
            if(rv2 != -1) return rv2;
        }
    }
}
