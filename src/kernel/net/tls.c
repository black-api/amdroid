/* HTTPS: TLS 1.2 over the kernel's TCP, using BearSSL.
 *
 * Only forward-secret suites with authenticated encryption are offered (ECDHE with
 * AES-GCM or ChaCha20-Poly1305), TLS 1.2 is the oldest version accepted, and every
 * server certificate is verified: signed by one of the authorities in tls_roots.inc,
 * for the name that was asked for, and in date by the machine's clock. There is no way to
 * switch the checking off. */
#include "amdroid/tls.h"
#include "amdroid/rand.h"
#include "amdroid/tpm.h"
#include "amdroid/net.h"
#include "amdroid/heap.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/timer.h"
#include "amdroid/serial.h"
#include "amdroid/sched.h"
#include "string.h"
#include "bearssl.h"
#include "tls_roots.inc"

#define SOCKS      8                        /* the TCP layer's socket count */
#define HANDSHAKE_TICKS 4500                /* 45 s (100 ticks a second): a far server on lossy Wi-Fi
                                             * needs more than 15 s of retransmits for the handshake flights */
#define SESSIONS   8

typedef struct {
    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    u8 iobuf[BR_SSL_BUFSIZE_BIDI];
    char host[128];
    int dead;                               /* the engine closed or the socket failed */
    u64 t0;                                 /* when the handshake began */
} tls_t;

static tls_t *tls_of[SOCKS];
static const char *last_error = "";
static int date_fixed;                      /* the last handshake failed on its dates, and the clock has been put right since */

/* sessions of recent hosts: a second connection skips the expensive part of the handshake */
static struct { char host[128]; br_ssl_session_parameters p; int used; } sessions[SESSIONS];
static int next_session;

const char *tls_error(void){ return last_error; }
static void say(const char *s){ while(*s) serial_putc(*s++); }

/* ---- randomness ----
 * RDRAND when the CPU has it, and always the jitter of the time stamp counter against the
 * timer chip, stirred into a running SHA-256 pool. A machine without RDRAND (QEMU's
 * default CPU) depends on the jitter alone. */
static u8 pool[32];
static u32 draws;

static inline u64 rdtsc(void){
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}
static inline u8 port_in(u16 port){
    u8 v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static int has_rdrand(void){
    u32 a = 1, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : "c"(0));
    return (c >> 30) & 1;
}
static int rdrand64(u64 *v){
    for(int i = 0; i < 16; i++){
        u8 ok;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok));
        if(ok) return 1;
    }
    return 0;
}

static void random_bytes(u8 out[32]){
    br_sha256_context h;
    br_sha256_init(&h);
    br_sha256_update(&h, pool, sizeof pool);
    br_sha256_update(&h, &draws, sizeof draws);
    draws++;
    u64 samples[64];
    for(int round = 0; round < 16; round++){
        for(int i = 0; i < 64; i++){
            u8 v = port_in(0x40);            /* the timer chip: slow, and not in step with the CPU */
            samples[i] = rdtsc() ^ ((u64)v << 56);
        }
        br_sha256_update(&h, samples, sizeof samples);
    }
    if(has_rdrand())
        for(int i = 0; i < 8; i++){ u64 v; if(rdrand64(&v)) br_sha256_update(&h, &v, sizeof v); }
    rtc_time_t t;
    rtc_read(&t);
    br_sha256_update(&h, &t, sizeof t);
    u64 ticks = timer_ticks();
    br_sha256_update(&h, &ticks, sizeof ticks);
    u8 mac[6];
    net_info(0, 0, mac);
    br_sha256_update(&h, mac, sizeof mac);
    br_sha256_out(&h, out);
    /* the pool moves on, so one output tells nothing about the next */
    br_sha256_init(&h);
    br_sha256_update(&h, out, 32);
    br_sha256_update(&h, "pool", 4);
    br_sha256_out(&h, pool);
}

void rand_fill(void *buf, u32 n){
    u8 *o = buf;
    while(n){
        u8 b[32];
        random_bytes(b);
        u16 got = 0;
        u8 t[32];
        if(tpm_present() && tpm_get_random(t, 32, &got) == 0)
            for(u16 i = 0; i < got && i < 32; i++) b[i] ^= t[i];
        u32 k = n < 32 ? n : 32;
        memcpy(o, b, k);
        o += k; n -= k;
    }
}

/* ---- the clock, as BearSSL counts it: days since 1 January of year 0, and seconds ----
 * The real time: the BIOS clock, corrected by a time server when it is plainly wrong
 * (netclock.c). Without that, one dead coin cell on the motherboard means no HTTPS at all. */
static void set_time(br_x509_minimal_context *xc){
    i64 now = clock_now_unix();
    if(now < 0) now = 0;
    br_x509_minimal_set_time(xc, (u32)(now / 86400 + 719528), (u32)(now % 86400));
}

static const char *why(int err){
    switch(err){
        case BR_ERR_X509_EXPIRED:
            if(clock_synced()) return "the site's certificate is out of date";     /* the time came from a time server */
            else {
                static char m[200];
                char c[24];
                clock_rtc_text(c, sizeof c);
                strcpy(m, "the site's certificate is out of date, or this machine's clock is wrong (it says ");
                strcat(m, c);
                strcat(m, ")");
                if(clock_why()[0]){ strcat(m, "; a time server could not be asked: "); strcat(m, clock_why()); }
                return m;
            }
        case BR_ERR_X509_NOT_TRUSTED:     return "the site's certificate is not signed by a trusted authority";
        case BR_ERR_X509_BAD_SERVER_NAME: return "the site's certificate is for another name";
        case BR_ERR_BAD_VERSION:
        case BR_ERR_UNSUPPORTED_VERSION:  return "the site does not offer TLS 1.2";
        default:
            if(err >= BR_ERR_X509_OK && err < BR_ERR_X509_OK + 64) return "the site's certificate could not be verified";
            return "the secure connection could not be set up";
    }
}

/* Moves records between the engine and the socket for as long as it can without waiting.
 * 1 when something moved. */
static int pump(int sock, tls_t *t){
    br_ssl_engine_context *e = &t->sc.eng;
    int moved = 0;
    net_poll();
    for(int round = 0; round < 64; round++){
        unsigned state = br_ssl_engine_current_state(e);
        if(state & BR_SSL_CLOSED){ t->dead = 1; break; }
        if(state & BR_SSL_SENDREC){
            size_t len;
            unsigned char *buf = br_ssl_engine_sendrec_buf(e, &len);
            if(tcp_send(sock, buf, (u32)len) != 0){ t->dead = 1; break; }
            br_ssl_engine_sendrec_ack(e, len);
            moved = 1;
            continue;
        }
        if(state & BR_SSL_RECVREC){
            size_t len;
            unsigned char *buf = br_ssl_engine_recvrec_buf(e, &len);
            int got = tcp_recv(sock, buf, (u32)len, 0);
            if(got > 0){ br_ssl_engine_recvrec_ack(e, (size_t)got); moved = 1; continue; }
            if(got < 0 || tcp_closed(sock)) t->dead = 1;
        }
        break;
    }
    return moved;
}

static void drop(int sock){
    if(tls_of[sock]){ memset(tls_of[sock], 0, sizeof *tls_of[sock]); kfree(tls_of[sock]); tls_of[sock] = 0; }
}

/* The handshake in two halves, so a caller that must not block (the call service, while the
 * GUI runs) can take a step each turn. tls_begin sets the engine up; tls_step moves it along:
 * 1 done, 0 not yet, -1 failed (the socket is closed, tls_error() says why). */
int tls_begin(int sock, const char *host){
    static const u16 suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,       BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,       BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    };
    last_error = "";
    date_fixed = 0;
    if(sock < 0 || sock >= SOCKS){ last_error = "no connection"; return -1; }
    drop(sock);
    u32 hl = (u32)strlen(host);
    tls_t *t = (hl && hl < sizeof t->host) ? kmalloc(sizeof *t) : 0;
    if(!t){ last_error = "out of memory"; tcp_close(sock); return -1; }
    memset(t, 0, sizeof *t);
    memcpy(t->host, host, hl + 1);

    br_ssl_client_init_full(&t->sc, &t->xc, TAs, TAs_NUM);
    br_ssl_engine_set_versions(&t->sc.eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_suites(&t->sc.eng, suites, sizeof suites / sizeof suites[0]);
    br_ssl_engine_set_buffer(&t->sc.eng, t->iobuf, sizeof t->iobuf, 1);
    set_time(&t->xc);
    u8 seed[32];
    random_bytes(seed);
    br_ssl_engine_inject_entropy(&t->sc.eng, seed, sizeof seed);
    memset(seed, 0, sizeof seed);

    int resume = 0;
    for(int i = 0; i < SESSIONS; i++)
        if(sessions[i].used && !strcmp(sessions[i].host, host)){
            br_ssl_engine_set_session_parameters(&t->sc.eng, &sessions[i].p);
            resume = 1;
            break;
        }
    if(!br_ssl_client_reset(&t->sc, t->host, resume)){
        last_error = "the secure connection could not be set up";
        kfree(t); tcp_close(sock);
        return -1;
    }
    t->t0 = timer_ticks();
    tls_of[sock] = t;
    return 0;
}

static int step_moved;
int tls_step(int sock){
    if(sock < 0 || sock >= SOCKS || !tls_of[sock]) return -1;
    tls_t *t = tls_of[sock];
    step_moved = pump(sock, t);
    unsigned state = br_ssl_engine_current_state(&t->sc.eng);
    if(state & BR_SSL_SENDAPP){                                /* the handshake is done */
        const char *host = t->host;
        int slot = -1;
        for(int i = 0; i < SESSIONS; i++)
            if(sessions[i].used && !strcmp(sessions[i].host, host)) slot = i;
        if(slot < 0){ slot = next_session; next_session = (next_session + 1) % SESSIONS; }
        memcpy(sessions[slot].host, t->host, sizeof t->host);
        br_ssl_engine_get_session_parameters(&t->sc.eng, &sessions[slot].p);
        sessions[slot].used = 1;
        return 1;
    }
    if(t->dead || (state & BR_SSL_CLOSED) || timer_ticks() - t->t0 > HANDSHAKE_TICKS){
        int err = br_ssl_engine_last_error(&t->sc.eng);
        /* a certificate whose dates do not fit: if the clock was the culprit, a time server sets it right now */
        date_fixed = err == BR_ERR_X509_EXPIRED && clock_date_failed();
        last_error = date_fixed ? "this machine's clock was wrong and is now set right from a time server: try again"
                   : err ? why(err) : "the server did not finish the secure connection";
        say("tls: "); say(t->host); say(": "); say(last_error); say("\n");
        drop(sock);
        tcp_close(sock);
        return -1;
    }
    return 0;
}

int tls_start(int sock, const char *host){
    if(tls_begin(sock, host) != 0) return -1;
    for(;;){
        int r = tls_step(sock);
        if(r) return r > 0 ? 0 : -1;
        if(!step_moved) proc_yield();
    }
}

int stream_connect(u32 ip, u16 port, const char *host, int secure){
    last_error = "";
    if(secure) clock_now_unix();                               /* the real time first, not while a handshake is waiting */
    for(int attempt = 0; attempt < 2; attempt++){
        int sock = tcp_connect(ip, port);
        if(sock < 0) return -1;
        if(sock < SOCKS) drop(sock);                           /* state left on a reused socket */
        if(!secure) return sock;
        if(tls_start(sock, host) == 0) return sock;
        if(!date_fixed) return -1;                             /* the clock was wrong and is right now: once more */
    }
    return -1;
}

int stream_send(int sock, const void *data, u32 len){
    if(sock < 0 || sock >= SOCKS || !tls_of[sock]) return tcp_send(sock, data, len);
    tls_t *t = tls_of[sock];
    const u8 *p = data;
    u64 start = timer_ticks();
    while(len){
        size_t room;
        unsigned char *buf = (br_ssl_engine_current_state(&t->sc.eng) & BR_SSL_SENDAPP)
                             ? br_ssl_engine_sendapp_buf(&t->sc.eng, &room) : 0;
        if(buf){
            size_t n = len < room ? len : room;
            memcpy(buf, p, n);
            br_ssl_engine_sendapp_ack(&t->sc.eng, n);
            br_ssl_engine_flush(&t->sc.eng, 0);
            p += n; len -= (u32)n;
        }
        if(!pump(sock, t) && !buf) proc_yield();
        if(t->dead || timer_ticks() - start > HANDSHAKE_TICKS) return -1;
    }
    pump(sock, t);
    return t->dead ? -1 : 0;
}

/* decrypted bytes waiting in the engine */
static int take(tls_t *t, void *buf, u32 max){
    if(!(br_ssl_engine_current_state(&t->sc.eng) & BR_SSL_RECVAPP)) return 0;
    size_t len;
    unsigned char *src = br_ssl_engine_recvapp_buf(&t->sc.eng, &len);
    if(len > max) len = max;
    memcpy(buf, src, len);
    br_ssl_engine_recvapp_ack(&t->sc.eng, len);
    return (int)len;
}

int stream_recv(int sock, void *buf, u32 max, u32 timeout_ms){
    if(sock < 0 || sock >= SOCKS || !tls_of[sock]) return tcp_recv(sock, buf, max, timeout_ms);
    tls_t *t = tls_of[sock];
    u64 until = timer_ticks() + timeout_ms / 10;
    u32 got = 0;
    for(;;){
        int n = take(t, (u8 *)buf + got, max - got);
        got += (u32)n;
        if(got >= max) break;
        if(n) { pump(sock, t); continue; }
        if(pump(sock, t)) continue;
        if(got || t->dead || timer_ticks() >= until) break;
        proc_yield();
    }
    return (int)got;
}

int stream_closed(int sock){
    if(sock < 0 || sock >= SOCKS || !tls_of[sock]) return tcp_closed(sock);
    tls_t *t = tls_of[sock];
    if(br_ssl_engine_current_state(&t->sc.eng) & BR_SSL_RECVAPP) return 0;
    pump(sock, t);
    if(br_ssl_engine_current_state(&t->sc.eng) & BR_SSL_RECVAPP) return 0;
    return t->dead || tcp_closed(sock);
}

void stream_close(int sock){
    if(sock >= 0 && sock < SOCKS && tls_of[sock]){
        tls_t *t = tls_of[sock];
        if(!t->dead){ br_ssl_engine_close(&t->sc.eng); pump(sock, t); }
        drop(sock);
    }
    tcp_close(sock);
}
