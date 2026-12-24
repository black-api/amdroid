/* netclock.c — the real time, asked of a time server (SNTP, RFC 4330). See netclock.h.
 *
 * Only the difference between the real time and the BIOS clock is kept, in memory, so it does not
 * matter whether the BIOS clock holds UTC or local time, or the wrong day: the sum is right. */
#include "amdroid/netclock.h"
#include "amdroid/net.h"
#include "amdroid/rtc.h"
#include "amdroid/rand.h"
#include "amdroid/timer.h"
#include "amdroid/sched.h"
#include "amdroid/serial.h"
#include "amdroid/fat32.h"
#include "string.h"

/* the year this file was compiled: the BIOS clock cannot honestly say an earlier one */
#define BUILD_YEAR ((__DATE__[7] - '0') * 1000 + (__DATE__[8] - '0') * 100 + (__DATE__[9] - '0') * 10 + (__DATE__[10] - '0'))

#define RETRY_TICKS 12000                    /* after a failure, nobody asks again for two minutes (100 ticks a second) */
#define NTP_UNIX_GAP 2208988800u             /* seconds from 1 Jan 1900 to 1 Jan 1970 */

static int synced;
static i64 offset;                           /* the real time minus the BIOS clock */
static const char *server_used = "";
static const char *why_not = "";
static u64 retry_after;                      /* ticks: not before this */
static volatile int busy;

/* ---- the calendar (days from civil / civil from days, proleptic Gregorian) ---- */
i64 clock_unix_of(int y, int m, int d, int h, int mi, int s){
    y -= m <= 2;
    i64 era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - (int)era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    i64 days = era * 146097 + doe - 719468;
    return days * 86400 + h * 3600 + mi * 60 + s;
}

void clock_civil_of(i64 t, int *y, int *mo, int *d, int *h, int *mi, int *s){
    i64 days = t / 86400;
    int rem = (int)(t % 86400);
    if(rem < 0){ rem += 86400; days--; }
    days += 719468;
    i64 era = (days >= 0 ? days : days - 146096) / 146097;
    int doe = (int)(days - era * 146097);
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int mp = (5 * doy + 2) / 153;
    int dd = doy - (153 * mp + 2) / 5 + 1;
    int mm = mp < 10 ? mp + 3 : mp - 9;
    *y = yoe + (int)era * 400 + (mm <= 2);
    *mo = mm; *d = dd;
    *h = rem / 3600; *mi = rem % 3600 / 60; *s = rem % 60;
}

i64 clock_rtc_unix(void){
    rtc_time_t t;
    rtc_read(&t);
    return clock_unix_of(t.year, t.month, t.day, t.hour, t.min, t.sec);
}

/* ---- the SNTP packet ---- */
void clock_make_request(u8 pkt[48], const u8 nonce[8]){
    memset(pkt, 0, 48);
    pkt[0] = 0x23;                           /* no leap warning, version 4, mode 3 (client) */
    memcpy(pkt + 40, nonce, 8);              /* our transmit time: the server copies it into its answer, which proves it is one */
}

static u32 be32(const u8 *p){ return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

int clock_parse_reply(const u8 *p, u32 n, const u8 nonce[8], i64 *out){
    if(n < 48) return -1;
    unsigned li = p[0] >> 6, vn = (p[0] >> 3) & 7, mode = p[0] & 7;
    if(mode != 4 || vn < 3 || vn > 4) return -1;      /* not a server's answer */
    if(li == 3) return -1;                            /* the server's own clock is not set */
    if(p[1] == 0 || p[1] > 15) return -1;             /* stratum 0 is "go away", above 15 is "not synchronised" */
    if(memcmp(p + 24, nonce, 8) != 0) return -1;      /* an answer to somebody else's question, or forged */
    u32 secs = be32(p + 40);                          /* the server's transmit time, seconds since 1900 */
    if(secs == 0) return -1;
    /* the 32-bit count wraps in 2036: a small number is the next era */
    *out = secs >= NTP_UNIX_GAP ? (i64)secs - NTP_UNIX_GAP : (i64)secs + 4294967296LL - NTP_UNIX_GAP;
    return 0;
}

/* ---- asking ---- */
static u8 rx[96];
static u32 rx_n;
static volatile int rx_got;
static u32 want_ip;

static void on_reply(u32 src, u16 sport, u16 dport, const u8 *d, u32 n){ (void)dport;
    if(rx_got || sport != 123 || src != want_ip || n < 48 || n > sizeof rx) return;
    memcpy(rx, d, n);
    rx_n = n;
    rx_got = 1;
}

/* One server: 0 and the real time, or -1. Two tries of a second or so each. */
static int ask(u32 ip, i64 *real){
    static u16 local = 41230;
    local = (u16)(41230 + ((local - 41230 + 1) & 63));
    u8 nonce[8], req[48];
    rand_fill(nonce, sizeof nonce);
    clock_make_request(req, nonce);
    want_ip = ip;
    rx_got = 0;
    if(udp_bind(local, on_reply) != 0){ why_not = "no free network port"; return -1; }
    int ok = -1;
    for(int tries = 0; tries < 2 && ok < 0; tries++){
        udp_send(ip, 123, local, req, sizeof req);
        u64 until = timer_ticks() + (tries ? 90 : 60);
        while(timer_ticks() < until && !rx_got){ net_poll(); proc_yield(); }
        if(rx_got){
            if(clock_parse_reply(rx, rx_n, nonce, real) == 0) ok = 0;
            else why_not = "the time server did not give a usable answer";
            break;
        }
    }
    udp_unbind(local);
    if(ok < 0 && !rx_got) why_not = "the time server did not answer";
    return ok;
}

static void say(const char *s){ while(*s) serial_putc(*s++); }

int clock_sync(void){
    if(busy){                                        /* somebody else is asking: wait for that answer */
        u64 until = timer_ticks() + 1000;
        while(busy && timer_ticks() < until) proc_yield();
        return synced ? 0 : -1;
    }
    if(!net_up()){ why_not = "there is no network connection"; return -1; }
    busy = 1;
    why_not = "";
    static const char *const names[] = { "time.cloudflare.com", "time.google.com", "pool.ntp.org" };
    int ok = -1, dns_failed = 0;
    u64 give_up = timer_ticks() + 1000;              /* 10 s for the lot */
    for(int i = 0; i < 3 && ok < 0 && timer_ticks() < give_up && dns_failed < 2; i++){
        u32 ip = 0;
        if(net_resolve(names[i], &ip, 0, 0) != 0){ why_not = "the time server's name was not found"; dns_failed++; continue; }
        i64 real = 0;
        if(ask(ip, &real) != 0) continue;
        i64 rtc = clock_rtc_unix();
        offset = real - rtc;
        server_used = names[i];
        synced = 1;
        why_not = "";
        ok = 0;
        char a[24], b[24];
        clock_rtc_text(a, sizeof a);
        clock_off_text(b, sizeof b);
        say("clock: "); say(names[i]); say(" gave the real time; this machine's clock says "); say(a);
        say(" ("); say(b); say(")\n");
    }
    if(ok < 0){
        retry_after = timer_ticks() + RETRY_TICKS;
        say("clock: no time server answered: "); say(why_not); say("\n");
    }
    busy = 0;
    return ok;
}

int clock_synced(void){ return synced; }
i64 clock_offset(void){ return synced ? offset : 0; }
const char *clock_server(void){ return synced ? server_used : ""; }
const char *clock_why(void){ return why_not; }

/* The BIOS clock is plainly wrong when it names a year before this OS was built, or long after. */
static int rtc_plausible(i64 rtc){
    int y, mo, d, h, mi, s;
    clock_civil_of(rtc, &y, &mo, &d, &h, &mi, &s);
    return y >= BUILD_YEAR && y <= BUILD_YEAR + 10;
}

i64 clock_now_unix(void){
    i64 rtc = clock_rtc_unix();
    if(!synced && !rtc_plausible(rtc) && timer_ticks() >= retry_after && net_up()) clock_sync();
    return synced ? rtc + offset : rtc;
}

i64 clock_real_unix(void){
    i64 rtc = clock_rtc_unix();
    if(!synced && timer_ticks() >= retry_after && net_up()) clock_sync();
    return synced ? rtc + offset : rtc;
}

/* ---- the time zone and the time the user sees ---- */
static int tz_loaded, tz_secs = 2 * 3600;            /* default UTC+2 (this machine's home zone) */

static int tz_parse(const char *s){
    while(*s == ' ') s++;
    int sign = 1;
    if(*s == '-'){ sign = -1; s++; } else if(*s == '+') s++;
    if(*s < '0' || *s > '9') return 2 * 3600;
    int h = 0;
    while(*s >= '0' && *s <= '9'){ h = h * 10 + (*s++ - '0'); if(h > 14) return 2 * 3600; }
    int m = 0;
    if(*s == ':'){ s++; while(*s >= '0' && *s <= '9'){ m = m * 10 + (*s++ - '0'); if(m > 59) m = 59; } }
    return sign * (h * 3600 + m * 60);
}

int clock_tz_seconds(void){
    if(!tz_loaded){
        tz_loaded = 1;
        char buf[16]; u32 n = 0;
        if(fat32_ready() && fat32_read_path("TZ.CFG", buf, sizeof buf - 1, &n) == 0){
            buf[n < sizeof buf ? n : sizeof buf - 1] = 0;
            tz_secs = tz_parse(buf);
        }
    }
    return tz_secs;
}

void clock_set_tz(int seconds){
    tz_secs = seconds; tz_loaded = 1;
    static const char hx[] = "0123456789";
    char buf[16]; int n = 0, a = seconds < 0 ? -seconds : seconds;
    buf[n++] = seconds < 0 ? '-' : '+';
    int h = a / 3600, m = (a % 3600) / 60;
    if(h >= 10) buf[n++] = hx[h / 10];
    buf[n++] = hx[h % 10];
    if(m){ buf[n++] = ':'; buf[n++] = hx[m / 10]; buf[n++] = hx[m % 10]; }
    buf[n++] = '\n';
    if(fat32_ready()) fat32_write_path("TZ.CFG", buf, (u32)n);
}

i64 clock_display_unix(void){
    i64 rtc = clock_rtc_unix();
    if(!synced && !rtc_plausible(rtc) && timer_ticks() >= retry_after && net_up()) clock_sync();
    return synced ? rtc + offset + clock_tz_seconds() : rtc;
}

void clock_display_time(rtc_time_t *t){
    int y, mo, d, h, mi, s;
    clock_civil_of(clock_display_unix(), &y, &mo, &d, &h, &mi, &s);
    t->year = (u16)(y < 0 ? 0 : y > 65535 ? 65535 : y);
    t->month = (u8)(mo < 1 ? 1 : mo > 12 ? 12 : mo);
    t->day = (u8)(d < 1 ? 1 : d > 31 ? 31 : d);
    t->hour = (u8)h; t->min = (u8)mi; t->sec = (u8)s;
}

int clock_date_failed(void){
    if(synced) return 0;                             /* the time was right, so the certificate really is out of date */
    if(timer_ticks() < retry_after) return 0;
    return clock_sync() == 0;
}

/* ---- text ---- */
static u32 put_str(char *out, u32 cap, u32 n, const char *s){
    while(*s && n + 1 < cap) out[n++] = *s++;
    out[n] = 0;
    return n;
}
static u32 put_num(char *out, u32 cap, u32 n, i64 v, int width){
    char t[24];
    int k = 0;
    u64 u = v < 0 ? (u64)(-v) : (u64)v;
    do { t[k++] = (char)('0' + u % 10); u /= 10; } while(u && k < 20);
    while(k < width && k < 20) t[k++] = '0';
    while(k && n + 1 < cap) out[n++] = t[--k];
    out[n] = 0;
    return n;
}

void clock_rtc_text(char *out, u32 cap){
    if(!cap) return;
    int y, mo, d, h, mi, s;
    clock_civil_of(clock_rtc_unix(), &y, &mo, &d, &h, &mi, &s);
    u32 n = 0;
    out[0] = 0;
    n = put_num(out, cap, n, y, 4); n = put_str(out, cap, n, "-");
    n = put_num(out, cap, n, mo, 2); n = put_str(out, cap, n, "-");
    n = put_num(out, cap, n, d, 2); n = put_str(out, cap, n, " ");
    n = put_num(out, cap, n, h, 2); n = put_str(out, cap, n, ":");
    put_num(out, cap, n, mi, 2);
}

void clock_off_text(char *out, u32 cap){
    if(!cap) return;
    out[0] = 0;
    if(!synced) return;
    u64 a = offset < 0 ? (u64)(-offset) : (u64)offset;
    u32 n = 0;
    if(a < 60){ put_str(out, cap, 0, "right to the minute"); return; }
    if(a >= 2 * 86400){ n = put_num(out, cap, n, (i64)(a / 86400), 0); n = put_str(out, cap, n, " days"); }
    else if(a >= 3600){
        n = put_num(out, cap, n, (i64)(a / 3600), 0); n = put_str(out, cap, n, " h");
        if(a % 3600 >= 60){ n = put_str(out, cap, n, " "); n = put_num(out, cap, n, (i64)(a % 3600 / 60), 0); n = put_str(out, cap, n, " min"); }
    }
    else { n = put_num(out, cap, n, (i64)(a / 60), 0); n = put_str(out, cap, n, " min"); }
    n = put_str(out, cap, n, offset > 0 ? " behind" : " ahead");
    /* a whole number of quarter hours, less than a day: most likely the BIOS clock keeps local time */
    if(a <= 14 * 3600 && (a % 900 < 120 || a % 900 > 780)) put_str(out, cap, n, ", looks like a time zone");
}
