/* netscreen.c — the Second Screen: am-droid shows another computer's desktop, full screen.
 *
 * The other computer runs tools/deskscreen.py, which grabs a region of its X display,
 * encodes it as JPEG frames (ffmpeg, x11grab) and serves them over TCP. This side connects,
 * decodes each frame with the kernel's JPEG decoder and puts it on the framebuffer. Every
 * pointer and key it receives is sent back, so the remote desktop can be clicked and typed
 * into: it is a monitor with input, not a video stream.
 *
 * Protocol (little-endian, one type byte first):
 *   server -> client   0x82 info:  u16 width, u16 height          (the remote screen)
 *                      0x81 frame: u32 length, then a JPEG
 *   client -> server   0x01 pointer move: i16 dx, i16 dy          (relative)
 *                      0x02 pointer absolute: u16 x, u16 y        (0..65535 of the screen)
 *                      0x03 buttons: u8 mask (1 left, 2 right, 4 middle)
 *                      0x04 key: u8 ascii (plus 0x08 backspace, 0x09 tab, 0x0D enter, 0x1B esc)
 *                      0x05 wheel: i16 steps
 *
 * Run it from the text shell:  screen 192.168.1.20        (port 8643 by default)
 *                              screen 192.168.1.20:9000
 * Esc (or Ctrl+Alt+1) comes back to the shell. */
#include "amdroid/net.h"
#include "amdroid/fat32.h"
#include "amdroid/fb.h"
#include "amdroid/fbcon.h"
#include "amdroid/keyboard.h"
#include "amdroid/mouse.h"
#include "amdroid/timer.h"
#include "amdroid/heap.h"
#include "amdroid/console.h"
#include <string.h>

/* from web/image.c (the browser's and MVP's decoder) */
void *jpeg_job_start(const u8 *data, u32 len, int scale);
void  jpeg_job_size(void *job, u32 *w, u32 *h);
int   jpeg_job_step(void *job, int work);
u32  *jpeg_job_take(void *job, u32 *w, u32 *h);
void  jpeg_job_abort(void *job);

#define MSG_INFO   0x82
#define MSG_FRAME  0x81
#define IN_MOVE    0x01
#define IN_ABS     0x02
#define IN_BUTTONS 0x03
#define IN_KEY     0x04
#define IN_WHEEL   0x05

#define DEFAULT_PORT 8643
#define CFG_FILE     "DISPLAY.CFG"      /* the address last used, in the disk root */
#define MAX_FRAME    (4 * 1024 * 1024)
#define RX_INIT      65536

/* The address the last session used, so `screen` on its own reconnects. */
static int cfg_load(char *out, u32 cap){
    if(!fat32_ready() || cap < 2) return -1;
    u32 n = 0;
    if(fat32_read_file(CFG_FILE, out, cap - 1, &n) != 0) return -1;
    if(n >= cap) n = cap - 1;
    out[n] = 0;
    while(n && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) out[--n] = 0;
    return n ? 0 : -1;
}
static void cfg_save(const char *s){
    if(fat32_ready()) fat32_write_file(CFG_FILE, s, (u32)strlen(s));
}

static u8 *rbuf;
static u32 rlen, rcap;

static u32 rd32le(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u32 rd16le(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8); }
static void wr16le(u8 *p, u32 v){ p[0] = (u8)v; p[1] = (u8)(v >> 8); }

static int grow(u32 need){
    if(rcap >= need) return 0;
    u32 nc = rcap ? rcap : RX_INIT;
    while(nc < need) nc *= 2;
    u8 *nb = kmalloc(nc);
    if(!nb) return -1;
    if(rbuf) memcpy(nb, rbuf, rlen);
    if(rbuf) kfree(rbuf);
    rbuf = nb; rcap = nc;
    return 0;
}

/* drops the first n bytes of what is buffered */
static void consume(u32 n){
    if(n >= rlen){ rlen = 0; return; }
    memmove(rbuf, rbuf + n, rlen - n);
    rlen -= n;
}

static void send_all(int sock, const u8 *d, u32 n){
    if(n) tcp_send(sock, d, n);
}

static void say(const char *s){
    u32 W = fb_width(), H = fb_height();
    fb_clear_clip();
    fb_set_base_clip(0, 0, W, H);
    fb_clear(0x00000000);
    u32 w = (u32)strlen(s) * 16;
    fb_draw_text((W - w) / 2, H / 2 - 16, s, 0x00F2F5F7, 0x00000000);
    fb_swap();
}

/* puts a decoded picture on the screen, keeping its shape */
static void show(const u32 *px, u32 w, u32 h){
    u32 W = fb_width(), H = fb_height();
    fb_clear_clip();
    fb_set_base_clip(0, 0, W, H);
    u32 dw = W, dh = (u32)((u64)W * h / w);
    if(dh > H){ dh = H; dw = (u32)((u64)H * w / h); }
    if(dw == w && dh == h){
        if(dw != W || dh != H) fb_fill_rect(0, 0, W, H, 0x00000000);   /* the bars */
        fb_blit_over((i32)((W - dw) / 2), (i32)((H - dh) / 2), w, h, px);
    } else {
        fb_fill_rect(0, 0, W, H, 0x00000000);
        fb_blit_over_scaled((i32)((W - dw) / 2), (i32)((H - dh) / 2), dw, dh, w, h, px);
    }
    fb_swap();
}

/* "a.b.c.d" or "a.b.c.d:port"; returns 0 and fills both */
static int parse_addr(const char *s, u32 *ip, u16 *port){
    u32 parts[4] = { 0, 0, 0, 0 };
    int np = 0;
    const char *p = s;
    for(; *p && *p != ':' && *p != ' '; ){
        if(*p == '.'){
            if(++np > 3) return -1;
            p++;
            continue;
        }
        if(*p < '0' || *p > '9') return -1;
        parts[np] = parts[np] * 10 + (u32)(*p - '0');
        if(parts[np] > 255) return -1;
        p++;
    }
    if(np != 3) return -1;
    *ip = IP(parts[0], parts[1], parts[2], parts[3]);
    *port = DEFAULT_PORT;
    if(*p == ':'){
        p++;
        u32 v = 0;
        if(!*p) return -1;
        for(; *p; p++){
            if(*p < '0' || *p > '9') return -1;
            v = v * 10 + (u32)(*p - '0');
            if(v > 65535) return -1;
        }
        if(!v) return -1;
        *port = (u16)v;
    }
    return 0;
}

/* Decodes one JPEG and shows it. 1 if the screen changed. */
static int put_frame(const u8 *jpg, u32 len){
    /* Decode at the smallest power-of-two reduction that still fills the screen: less work
     * than full size, never softer than the screen can show. */
    int scale = 0;
    void *job = jpeg_job_start(jpg, len, 0);
    if(!job) return 0;
    {
        u32 jw = 0, jh = 0;
        jpeg_job_size(job, &jw, &jh);
        while(scale < 2 && (jw >> (scale + 1)) >= fb_width()) scale++;
        if(scale){ jpeg_job_abort(job); job = jpeg_job_start(jpg, len, scale); if(!job) return 0; }
    }
    int r;
    while((r = jpeg_job_step(job, 1 << 20)) == 0) ;
    if(r != 1){ jpeg_job_abort(job); return 0; }
    u32 w = 0, h = 0;
    u32 *px = jpeg_job_take(job, &w, &h);
    if(!px || !w || !h) return 0;
    show(px, w, h);
    kfree(px);
    return 1;
}

/* Sends what the mouse and keyboard did since the last call. Returns 1 to quit. */
static int pump_input(int sock, int *last_btns, u32 rw, u32 rh){
    u8 msg[8];
    (void)rh;
    if(keyboard_get_requested_vt() != -1) return 1;
    int c;
    while((c = keyboard_getchar()) != -1){
        if(c == 27) return 1;                       /* Esc */
        if(c == 0x89) { msg[0] = IN_WHEEL; wr16le(msg + 1, 3); send_all(sock, msg, 3); continue; }
        if(c == 0x88) { msg[0] = IN_WHEEL; wr16le(msg + 1, (u16)(int)-3); send_all(sock, msg, 3); continue; }
        if(c < 0 || c > 255) continue;              /* arrow keys etc: not forwarded */
        msg[0] = IN_KEY; msg[1] = (u8)c;
        send_all(sock, msg, 2);
    }
    mouse_event_t ev;
    while(mouse_poll(&ev)){
        if(ev.abs && rw){
            msg[0] = IN_ABS;
            wr16le(msg + 1, (u32)ev.ax * 65535u / 32767u);
            wr16le(msg + 3, (u32)ev.ay * 65535u / 32767u);
            send_all(sock, msg, 5);
        } else if(ev.dx || ev.dy){
            msg[0] = IN_MOVE;
            wr16le(msg + 1, (u16)(i32)ev.dx);
            wr16le(msg + 3, (u16)(i32)ev.dy);
            send_all(sock, msg, 5);
        }
        if(ev.wheel){
            msg[0] = IN_WHEEL; wr16le(msg + 1, (u16)(i32)ev.wheel);
            send_all(sock, msg, 3);
        }
        if(ev.btns != *last_btns || ev.pressed){
            *last_btns = ev.btns;
            msg[0] = IN_BUTTONS; msg[1] = (u8)ev.btns;
            send_all(sock, msg, 2);
        }
    }
    return 0;
}

/* The whole thing: connect to 'spec', show it until Esc. 0 on success. */
int netscreen_run(const char *spec){
    u32 ip = 0; u16 port = 0;
    char saved[32];
    if(!spec[0]){
        if(cfg_load(saved, sizeof saved) != 0){
            console_puts("usage: screen <ip>[:port]   e.g. screen 192.168.1.20:8643\n");
            return -1;
        }
        spec = saved;
    }
    if(parse_addr(spec, &ip, &port) != 0){
        console_puts("usage: screen <ip>[:port]   e.g. screen 192.168.1.20:8643\n");
        return -1;
    }
    cfg_save(spec);                       /* next time `screen` alone reconnects */
    if(!net_up()){ console_puts("screen: no network (is the cable in?)\n"); return -1; }
    char line[64] = "Connecting to ";
    {
        char a[16];
        const char *h = "0123456789";
        int k = 0;
        for(int i = 0; i < 4; i++){
            u32 v = (ip >> (24 - 8 * i)) & 255;
            if(v >= 100) a[k++] = (char)h[v / 100];
            if(v >= 10) a[k++] = (char)h[(v / 10) % 10];
            a[k++] = (char)h[v % 10];
            if(i < 3) a[k++] = '.';
        }
        a[k] = 0;
        strcpy(line + strlen(line), a);
    }
    say(line);

    int sock = tcp_connect(ip, port);
    if(sock < 0){ console_puts("screen: could not connect to the other computer\n"); return -1; }
    if(!rbuf && grow(RX_INIT) != 0){ tcp_close(sock); return -1; }

    u32 rw = 0, rh = 0, frames = 0;
    u64 t0 = timer_ticks(), last = t0;
    int last_btns = 0, quit = 0, got = 0;
    say("Connected: waiting for the picture");

    while(!quit){
        net_poll();

        if(pump_input(sock, &last_btns, rw, rh)) { quit = 1; break; }
        if(tcp_closed(sock)){ console_puts("screen: the other computer closed the connection\n"); break; }

        /* read what arrived */
        if(grow(rlen + 8192) == 0){
            int n = tcp_recv(sock, rbuf + rlen, rcap - rlen, 0);
            if(n > 0) rlen += (u32)n;
        }

        /* parse every complete message, showing each picture as it arrives */
        for(;;){
            if(rlen < 1) break;
            if(rbuf[0] == MSG_INFO){
                if(rlen < 5) break;
                rw = rd16le(rbuf + 1); rh = rd16le(rbuf + 3);
                consume(5);
            } else if(rbuf[0] == MSG_FRAME){
                if(rlen < 5) break;                                          /* 1 type byte + u32 length */
                u32 flen = rd32le(rbuf + 1);
                if(flen == 0 || flen > MAX_FRAME){ consume(1); continue; }   /* resync */
                if(rlen < 5 + flen) break;
                if(put_frame(rbuf + 5, flen)){ got = 1; frames++; last = timer_ticks(); }
                consume(5 + flen);
            } else consume(1);
        }

        u64 now = timer_ticks();
        if(got && now - last > 3000){                     /* three seconds of silence */
            console_puts("screen: the other side stopped sending pictures\n");
            break;
        }
        if(!got && now - t0 > 15000){                     /* a big first frame is slow */
            console_puts("screen: connected, but no picture arrived (is deskscreen.py running?)\n");
            break;
        }
        timer_sleep(4);
    }

    tcp_close(sock);
    if(rbuf){ kfree(rbuf); rbuf = 0; rcap = rlen = 0; }
    fb_clear_clip(); fb_clear_base_clip();
    if(frames) console_printf("screen: %u frames shown\n", frames);
    fbcon_redraw();
    return 0;
}
