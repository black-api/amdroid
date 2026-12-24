/* PC test of src/kernel/net/netclock.c: the calendar, the SNTP packet, and the whole "ask a time
 * server" flow against a made-up network and BIOS clock. Run it with tools/clocktest/run.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "amdroid/netclock.h"
#include "amdroid/net.h"
#include "amdroid/rtc.h"

static int checks, failed;
#define CHECK(c, ...) do { checks++; if(!(c)){ failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while(0)

#define BUILD_YEAR ((__DATE__[7] - '0') * 1000 + (__DATE__[8] - '0') * 100 + (__DATE__[9] - '0') * 10 + (__DATE__[10] - '0'))

/* ---- the made-up machine ---- */
static rtc_time_t fake_rtc;
static u64 g_ticks = 100000;
static int net_is_up = 1;
static int dns_ok = 1;
static int resolves, sends, binds, unbinds;
static void (*handler)(u32, u16, const u8 *, u32);
static u16 bound_port;
enum { R_GOOD, R_NONE, R_WRONG_NONCE, R_KOD, R_UNSYNC, R_WRONG_SRC, R_ERA1 } reply_kind;
static i64 server_unix;                        /* what the pretend time server says it is */
static u32 server_ip = 0x01020304;
static char last_name[64];

void rtc_read(rtc_time_t *t){ *t = fake_rtc; }
u64 timer_ticks(void){ return g_ticks += 1; }
void proc_yield(void){}
void net_poll(void){}
int net_up(void){ return net_is_up; }
int net_resolve(const char *name, u32 *ip, u32 server, u16 port){
    (void)server; (void)port; resolves++;
    snprintf(last_name, sizeof last_name, "%s", name);
    if(!dns_ok) return -1;
    *ip = server_ip; return 0;
}
int udp_bind(u16 port, void (*fn)(u32, u16, const u8 *, u32)){ binds++; bound_port = port; handler = fn; return 0; }
void udp_unbind(u16 port){ (void)port; unbinds++; handler = 0; }
void rand_fill(void *b, u32 n){ for(u32 i = 0; i < n; i++) ((u8 *)b)[i] = (u8)(0x40 + i * 7 + sends); }
void serial_putc(char c){ (void)c; }
/* no disk in the test: the time zone stays at its default unless a scenario sets it in memory */
int fat32_ready(void){ return 0; }
int fat32_read_path(const char *p, void *b, u32 m, u32 *o){ (void)p; (void)b; (void)m; (void)o; return -1; }
int fat32_write_path(const char *p, const void *d, u32 n){ (void)p; (void)d; (void)n; return -1; }

static void put32(u8 *p, u32 v){ p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

/* the pretend server answers the request that was just sent */
int udp_send(u32 ip, u16 dport, u16 sport, const void *data, u32 len){
    sends++;
    CHECK(dport == 123, "SNTP goes to port 123, not %u", dport);
    CHECK(len == 48, "the request is 48 bytes, not %u", len);
    CHECK(sport == bound_port, "the request leaves from the port that is bound");
    (void)ip;
    if(reply_kind == R_NONE || !handler) return 0;
    const u8 *req = data;
    u8 rep[48];
    memset(rep, 0, sizeof rep);
    rep[0] = 0x24;                                   /* version 4, mode 4 */
    rep[1] = 2;                                      /* stratum 2 */
    memcpy(rep + 24, req + 40, 8);                   /* origin = our transmit */
    if(reply_kind == R_WRONG_NONCE) rep[27] ^= 0x55;
    if(reply_kind == R_KOD) rep[1] = 0;
    if(reply_kind == R_UNSYNC) rep[0] |= 0xC0;
    i64 ntp = server_unix + 2208988800LL;
    put32(rep + 40, (u32)(ntp & 0xFFFFFFFFu));       /* wraps after 2036: the era-1 case */
    handler(reply_kind == R_WRONG_SRC ? 0x09090909u : server_ip, 123, rep, sizeof rep);
    return 0;
}

/* a clean start: the module keeps its state in statics, so run each scenario in the same process but in order */
static void set_rtc(int y, int mo, int d, int h, int mi, int s){
    fake_rtc.year = (u16)y; fake_rtc.month = (u8)mo; fake_rtc.day = (u8)d; fake_rtc.hour = (u8)h; fake_rtc.min = (u8)mi; fake_rtc.sec = (u8)s;
}

static void t_pure(void){
    /* ---- the calendar ---- */
    CHECK(clock_unix_of(1970, 1, 1, 0, 0, 0) == 0, "the epoch");
    CHECK(clock_unix_of(2000, 3, 1, 0, 0, 0) == 951868800LL, "2000-03-01 is %ld", clock_unix_of(2000, 3, 1, 0, 0, 0));
    CHECK(clock_unix_of(2026, 12, 6, 22, 8, 3) == 1796594883LL, "today is %ld", clock_unix_of(2026, 12, 6, 22, 8, 3));
    CHECK(clock_unix_of(2024, 2, 29, 12, 0, 0) - clock_unix_of(2024, 2, 28, 12, 0, 0) == 86400, "leap day");
    CHECK(clock_unix_of(2100, 3, 1, 0, 0, 0) - clock_unix_of(2100, 2, 28, 0, 0, 0) == 86400, "2100 is not a leap year");
    CHECK(clock_unix_of(1969, 12, 31, 23, 59, 59) == -1, "one second before the epoch is %ld", clock_unix_of(1969, 12, 31, 23, 59, 59));
    clock_unix_of(2013, 0, 0, 0, 0, 0);                      /* a BIOS with junk in its registers must not crash anything */
    clock_unix_of(2013, 99, 99, 99, 99, 99);
    i64 walk[] = { 0, 1, 86399, 86400, 951868800LL, 1796594883LL, 2085978495LL, 2085978496LL, 4102444800LL, -1, -86400, -2208988800LL, 253402300799LL };
    for(unsigned i = 0; i < sizeof walk / sizeof walk[0]; i++){
        int y, mo, d, h, mi, s;
        clock_civil_of(walk[i], &y, &mo, &d, &h, &mi, &s);
        CHECK(clock_unix_of(y, mo, d, h, mi, s) == walk[i], "round trip of %ld gives %04d-%02d-%02d %02d:%02d:%02d", walk[i], y, mo, d, h, mi, s);
    }
    { int y, mo, d, h, mi, s; clock_civil_of(1796594883LL, &y, &mo, &d, &h, &mi, &s);
      CHECK(y == 2026 && mo == 12 && d == 6 && h == 22 && mi == 8 && s == 3, "civil of today is %d-%d-%d %d:%d:%d", y, mo, d, h, mi, s); }
    /* the day number BearSSL wants (days since 1 January of year 0), the way tls.c computes it */
    CHECK(clock_unix_of(1970, 1, 1, 0, 0, 0) / 86400 + 719528 == 719528, "BearSSL day of 1970-01-01");
    CHECK(clock_unix_of(2026, 12, 6, 0, 0, 0) / 86400 + 719528 == 740321, "BearSSL day of 2026-12-06 (Python: toordinal + 365)");

    /* ---- the SNTP packet ---- */
    u8 nonce[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, req[48], rep[48];
    clock_make_request(req, nonce);
    CHECK(req[0] == 0x23, "version 4, client mode: %02x", req[0]);
    CHECK(memcmp(req + 40, nonce, 8) == 0, "the nonce is the transmit time");
    CHECK(req[1] == 0 && req[47] == 8, "the rest is zero except the nonce");
    memset(rep, 0, sizeof rep);
    rep[0] = 0x24; rep[1] = 3; memcpy(rep + 24, nonce, 8); put32(rep + 40, 3990000000u);
    i64 got = 0;
    CHECK(clock_parse_reply(rep, 48, nonce, &got) == 0 && got == 3990000000LL - 2208988800LL, "a good answer: %ld", got);
    CHECK(clock_parse_reply(rep, 47, nonce, &got) != 0, "too short");
    { u8 b[48]; memcpy(b, rep, 48); b[0] = 0x23; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "mode 3 is a client, not a server"); }
    { u8 b[48]; memcpy(b, rep, 48); b[0] = 0x2C; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "version 5, mode 4 is refused"); }
    { u8 b[48]; memcpy(b, rep, 48); b[0] = 0x1C; CHECK(clock_parse_reply(b, 48, nonce, &got) == 0, "version 3 answers are fine"); }
    { u8 b[48]; memcpy(b, rep, 48); b[0] |= 0xC0; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "leap indicator 3: the server has no time"); }
    { u8 b[48]; memcpy(b, rep, 48); b[1] = 0; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "stratum 0 is a kiss of death"); }
    { u8 b[48]; memcpy(b, rep, 48); b[1] = 16; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "stratum 16 is unsynchronised"); }
    { u8 b[48]; memcpy(b, rep, 48); b[30] ^= 1; CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "another request's answer"); }
    { u8 b[48]; memcpy(b, rep, 48); put32(b + 40, 0); CHECK(clock_parse_reply(b, 48, nonce, &got) != 0, "no transmit time"); }
    { u8 b[48]; memcpy(b, rep, 48); put32(b + 40, 100u);
      CHECK(clock_parse_reply(b, 48, nonce, &got) == 0 && got == 100LL + 4294967296LL - 2208988800LL && got > 2085978496LL, "after 2036 the count wraps: %ld", got); }
    { u8 b[48]; memcpy(b, rep, 48); put32(b + 40, 2208988800u);
      CHECK(clock_parse_reply(b, 48, nonce, &got) == 0 && got == 0, "1 January 1970 exactly"); }
}

static void t_happy(void){
    server_unix = clock_unix_of(2026, 12, 6, 22, 8, 3);

    /* a BIOS clock that is right: nobody asks */
    set_rtc(BUILD_YEAR, 12, 6, 22, 8, 0);
    CHECK(clock_now_unix() == clock_rtc_unix(), "a plausible clock is used as it is");
    CHECK(sends == 0 && resolves == 0 && !clock_synced(), "no time server is asked when the BIOS clock looks fine (%d sends)", sends);

    /* a BIOS clock stuck in 2013: asked once, the offset is kept */
    set_rtc(2013, 1, 1, 10, 20, 30);
    reply_kind = R_GOOD;
    i64 now = clock_now_unix();
    CHECK(clock_synced(), "the time server was asked and answered (%s)", clock_why());
    CHECK(now == server_unix, "the real time is %ld, not %ld", server_unix, now);
    CHECK(sends == 1 && resolves == 1 && binds == 1 && unbinds == 1, "one question: sends=%d resolves=%d binds=%d unbinds=%d", sends, resolves, binds, unbinds);
    CHECK(strcmp(last_name, "time.cloudflare.com") == 0, "the first server is Cloudflare's, not %s", last_name);
    CHECK(strcmp(clock_server(), "time.cloudflare.com") == 0, "the server that answered is named");
    CHECK(clock_offset() == server_unix - clock_unix_of(2013, 1, 1, 10, 20, 30), "the offset is real minus BIOS");
    char text[96];
    clock_rtc_text(text, sizeof text);
    CHECK(strcmp(text, "2013-01-01 10:20") == 0, "the BIOS clock as text is '%s'", text);
    clock_off_text(text, sizeof text);
    CHECK(strstr(text, "days behind") != 0 && strstr(text, "time zone") == 0, "the offset as text is '%s'", text);
    /* the BIOS clock keeps running: a minute later the real time is a minute later, with no new question */
    set_rtc(2013, 1, 1, 10, 21, 30);
    CHECK(clock_now_unix() == server_unix + 60, "the offset carries on with the BIOS clock");
    CHECK(sends == 1, "and nobody is asked again");
    CHECK(clock_date_failed() == 0, "a certificate failing after the clock is right is the site's fault: no retry");
    CHECK(clock_sync() == 0 && sends == 2, "date sync asks again on request");
    /* the BIOS clock is a whole number of hours off: it keeps local time */
    server_unix = clock_unix_of(2026, 12, 6, 22, 8, 3);
    set_rtc(2026, 12, 6, 19, 8, 3);
    CHECK(clock_sync() == 0, "sync with a clock that is 3 hours behind");
    clock_off_text(text, sizeof text);
    CHECK(strcmp(text, "3 h behind, looks like a time zone") == 0, "three hours is '%s'", text);
    set_rtc(2026, 12, 7, 1, 8, 3);
    CHECK(clock_sync() == 0, "sync with a clock that is 3 hours ahead");
    clock_off_text(text, sizeof text);
    CHECK(strcmp(text, "3 h ahead, looks like a time zone") == 0, "three hours ahead is '%s'", text);
    set_rtc(2026, 12, 6, 22, 7, 20);
    CHECK(clock_sync() == 0, "sync with a clock that is 43 seconds behind");
    clock_off_text(text, sizeof text);
    CHECK(strcmp(text, "right to the minute") == 0, "43 s is '%s'", text);
    set_rtc(2026, 12, 6, 21, 38, 3);
    CHECK(clock_sync() == 0, "sync with a clock that is 30 minutes behind");
    clock_off_text(text, sizeof text);
    CHECK(strcmp(text, "30 min behind, looks like a time zone") == 0, "half an hour is '%s'", text);
    set_rtc(2026, 12, 6, 21, 3, 3);
    CHECK(clock_sync() == 0, "sync with a clock that is 65 minutes behind");
    clock_off_text(text, sizeof text);
    CHECK(strcmp(text, "1 h 5 min behind") == 0, "65 minutes is '%s'", text);
}

static void t_no_answer(void){
    server_unix = clock_unix_of(2026, 12, 6, 22, 8, 3);
    set_rtc(2013, 1, 1, 10, 20, 30);
    reply_kind = R_NONE;
    i64 rtc = clock_rtc_unix();
    CHECK(clock_now_unix() == rtc, "with no answer the BIOS clock is all there is");
    CHECK(!clock_synced() && clock_why()[0], "not synced, and it says why: '%s'", clock_why());
    int s1 = sends;
    CHECK(s1 >= 6, "every server is tried twice (%d sends)", s1);
    CHECK(resolves == 3, "three servers were looked up (%d)", resolves);
    CHECK(binds == unbinds, "every port that was bound was released (%d/%d)", binds, unbinds);
    clock_now_unix(); clock_now_unix();
    CHECK(sends == s1, "within two minutes nobody asks again (%d new sends)", sends - s1);
    CHECK(clock_date_failed() == 0, "and a failed certificate does not ask either");
    g_ticks += 12100;
    reply_kind = R_GOOD;
    CHECK(clock_now_unix() == server_unix && clock_synced(), "after two minutes it asks again, and this time gets an answer");
    CHECK(clock_why()[0] == 0, "and the old complaint is gone");
}

static void t_bad_answers(void){
    server_unix = clock_unix_of(2026, 12, 6, 22, 8, 3);
    set_rtc(2013, 1, 1, 10, 20, 30);
    int kinds[] = { R_WRONG_NONCE, R_KOD, R_UNSYNC, R_WRONG_SRC };
    const char *names[] = { "an answer to another question", "a kiss of death", "a server with no time", "an answer from somebody else" };
    for(int i = 0; i < 4; i++){
        reply_kind = kinds[i];
        g_ticks += 12100;
        clock_now_unix();
        CHECK(!clock_synced(), "%s is not believed", names[i]);
    }
    CHECK(binds == unbinds, "every port that was bound was released (%d/%d)", binds, unbinds);
    reply_kind = R_ERA1;
    server_unix = clock_unix_of(2040, 5, 5, 5, 5, 5);
    set_rtc(2013, 1, 1, 10, 20, 30);
    g_ticks += 12100;
    CHECK(clock_now_unix() == server_unix && clock_synced(), "a time server in the next NTP era (2040) is read right: %ld", clock_now_unix());
}

static void t_dns_dead(void){
    set_rtc(2013, 1, 1, 10, 20, 30);
    dns_ok = 0;
    reply_kind = R_GOOD;
    clock_now_unix();
    CHECK(!clock_synced() && resolves == 2, "a dead name server stops the search after two names (%d)", resolves);
    CHECK(sends == 0, "and nothing is sent");
    CHECK(strstr(clock_why(), "name") != 0, "why: '%s'", clock_why());
}

static void t_net_down(void){
    set_rtc(2013, 1, 1, 10, 20, 30);
    net_is_up = 0;
    CHECK(clock_now_unix() == clock_rtc_unix() && sends == 0 && resolves == 0, "no network: the BIOS clock, nothing sent");
    CHECK(clock_sync() == -1 && strstr(clock_why(), "no network") != 0, "date sync with no network says so: '%s'", clock_why());
    CHECK(clock_date_failed() == 0 && sends == 0, "a failed certificate cannot ask without a network either");
}

static void t_late(void){
    /* the BIOS clock looks fine but is a year ahead: the first certificate failure fixes it */
    server_unix = clock_unix_of(BUILD_YEAR, 12, 6, 22, 8, 3);
    set_rtc(BUILD_YEAR + 1, 12, 6, 22, 8, 3);
    reply_kind = R_GOOD;
    CHECK(clock_now_unix() == clock_rtc_unix() && sends == 0, "a clock that looks possible is believed at first");
    CHECK(clock_date_failed() == 1, "a certificate failing its dates asks a time server, and it helped");
    CHECK(clock_now_unix() == server_unix, "now the real time is used");
    CHECK(clock_date_failed() == 0, "a second failure is the site's");
    CHECK(sends == 1, "one question in all");
}

static void t_real(void){
    /* the BIOS clock keeps local time (2 hours ahead of UTC) and looks perfectly possible: the call service still needs the real time */
    server_unix = clock_unix_of(BUILD_YEAR, 12, 6, 9, 53, 0);
    set_rtc(BUILD_YEAR, 12, 6, 11, 53, 0);
    reply_kind = R_GOOD;
    CHECK(clock_now_unix() == clock_rtc_unix() && sends == 0, "the certificate check leaves a possible clock alone");
    CHECK(clock_real_unix() == server_unix, "the call service gets the real time, %ld not %ld", (long)clock_real_unix(), (long)server_unix);
    CHECK(sends == 1, "one question");
    set_rtc(BUILD_YEAR, 12, 6, 11, 54, 0);
    CHECK(clock_real_unix() == server_unix + 60 && sends == 1, "and it keeps counting with the BIOS clock without asking again");
}

static void t_real_offline(void){
    server_unix = clock_unix_of(BUILD_YEAR, 12, 6, 9, 53, 0);
    set_rtc(BUILD_YEAR, 12, 6, 11, 53, 0);
    net_is_up = 0;
    CHECK(clock_real_unix() == clock_rtc_unix() && sends == 0, "no network: the BIOS clock");
    net_is_up = 1; reply_kind = R_NONE;
    clock_real_unix();
    int s1 = sends;
    CHECK(s1 > 0 && clock_real_unix() == clock_rtc_unix(), "no answer: the BIOS clock");
    clock_real_unix();
    CHECK(sends == s1, "and not asked again for two minutes");
}

static void t_display(void){
    /* the Dell in December: BIOS date years wrong, time-of-day kept local. Once synced the
     * displayed clock must show the corrected local time (real UTC + the +2 zone). */
    server_unix = clock_unix_of(BUILD_YEAR, 12, 9, 13, 30, 0);
    set_rtc(2013, 1, 1, 15, 30, 0);
    reply_kind = R_GOOD;
    CHECK(clock_tz_seconds() == 7200, "the default zone is UTC+2 (%d)", clock_tz_seconds());
    rtc_time_t t;
    clock_display_time(&t);
    CHECK(t.year == BUILD_YEAR && t.month == 12 && t.day == 9 && t.hour == 15 && t.min == 30,
          "display shows the corrected local time (%d-%02d-%02d %02d:%02d)", t.year, t.month, t.day, t.hour, t.min);
    clock_set_tz(-5 * 3600);
    clock_display_time(&t);
    CHECK(t.hour == 8 && t.min == 30, "after UTC-5 the display moves with the zone (%02d:%02d)", t.hour, t.min);
    clock_set_tz(7200);
}

int main(int argc, char **argv){
    int sc = argc > 1 ? atoi(argv[1]) : 0;
    switch(sc){
        case 0: t_pure(); break;
        case 1: t_happy(); break;
        case 2: t_no_answer(); break;
        case 3: t_bad_answers(); break;
        case 4: t_dns_dead(); break;
        case 5: t_net_down(); break;
        case 6: t_late(); break;
        case 7: t_real(); break;
        case 8: t_real_offline(); break;
        case 9: t_display(); break;
    }
    printf("scenario %d: %d checks, %d failed\n", sc, checks, failed);
    return failed ? 1 : 0;
}
