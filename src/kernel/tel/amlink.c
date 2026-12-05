#include "amlink.h"
#include "amcrypto.h"
#include "amdroid/ident.h"
#include "amdroid/net.h"
#include "amdroid/tls.h"
#include "amdroid/fat32.h"
#include "amdroid/timer.h"
#include "amdroid/rand.h"
#include "amdroid/serial.h"
#include "amdroid/ui.h"
#include "amdroid/services.h"
#include "string.h"

#define CFG_FILE "AMTEL.CFG"
#define DEFAULT_SERVER SVC_AMTEL_SERVER   /* from config/services.conf (empty: calling is off); AMTEL.CFG "server=" overrides it */
#define RXMAX    8192
#define FRMAX    4200

enum { L_IDLE, L_WAIT, L_TCP, L_TLS, L_CHAL, L_HELLO, L_UPGRADE, L_ONLINE };

static am_cfg_t cfg;
static int cfg_loaded;
static int st = L_IDLE, sock = -1;
static u64 state_at, next_try, last_rx, last_ping;
static u32 backoff_s = 3;
static u32 srv_ip;
static char status[96] = "";
static char host_hdr[80];
static char ticket[96];
static u8 rx[RXMAX];
static u32 rxn;
static void (*h_msg)(const char *, const char *);
static void (*h_ack)(const char *, int, const char *);

static struct { char num[10]; u8 pub[65]; int have; } kc[16];
static int kc_next;

static int ipre(const char *s, const char *pre){            /* case-insensitive prefix */
    for(; *pre; s++, pre++){ char a = *s, b = *pre; if(a >= 'A' && a <= 'Z') a = (char)(a + 32); if(a != b) return 0; }
    return 1;
}
static void say(const char *s){ while(*s) serial_putc(*s++); }

/* ---- config: AMTEL.CFG, "server=host[:port]", "plain=1", "cand=a.b.c.d:port" ---- */
static void cfg_load(void){
    cfg_loaded = 1;
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 443; cfg.secure = 1;
    strcpy(cfg.host, DEFAULT_SERVER);
    char buf[256]; u32 n = 0;
    if(!fat32_ready() || fat32_read_path(CFG_FILE, buf, sizeof buf - 1, &n) != 0) return;
    buf[n] = 0;
    for(char *l = buf; *l;){
        char *e = l; while(*e && *e != '\n') e++;
        char save = *e; *e = 0;
        if(e > l && e[-1] == '\r') e[-1] = 0;
        if(!strncmp(l, "server=", 7)){
            char *h = l + 7, *colon = 0;
            for(char *p = h; *p; p++) if(*p == ':') colon = p;
            if(colon){ *colon = 0; u32 pt = 0; for(char *p = colon + 1; *p >= '0' && *p <= '9'; p++) pt = pt * 10 + (u32)(*p - '0'); if(pt && pt < 65536) cfg.port = (u16)pt; }
            if(strlen(h) < sizeof cfg.host) strcpy(cfg.host, h);
        }
        else if(!strncmp(l, "plain=1", 7)){ cfg.secure = 0; if(cfg.port == 443) cfg.port = 80; }
        else if(!strncmp(l, "cand=", 5) && strlen(l + 5) < sizeof cfg.cand) strcpy(cfg.cand, l + 5);
        *e = save;
        l = save ? e + 1 : e;
    }
}
const am_cfg_t *amlink_cfg(void){ if(!cfg_loaded) cfg_load(); return &cfg; }
int amlink_configure(const char *host, u16 port, int secure, const char *cand){
    char buf[200]; buf[0] = 0;
    if(host && host[0]){
        ui_cat(buf, "server="); ui_cat(buf, host);
        if(port){ char n[12]; ui_num(port, n); ui_cat(buf, ":"); ui_cat(buf, n); }
        ui_cat(buf, "\n");
    }
    if(!secure) ui_cat(buf, "plain=1\n");
    if(cand && cand[0]){ ui_cat(buf, "cand="); ui_cat(buf, cand); ui_cat(buf, "\n"); }
    int r = fat32_ready() ? fat32_write_path(CFG_FILE, buf, (u32)strlen(buf)) : -1;
    cfg_load();
    if(sock >= 0){ stream_close(sock); sock = -1; }
    st = L_IDLE; srv_ip = 0; backoff_s = 3; next_try = 0;
    return r;
}

/* ---- tiny helpers ---- */
static int js_str(const char *j, const char *key, char *out, u32 cap){       /* "key":"value" */
    char pat[24]; u32 k = 0;
    pat[k++] = '"'; for(const char *p = key; *p && k < 20; p++) pat[k++] = *p; pat[k++] = '"'; pat[k++] = ':'; pat[k++] = '"'; pat[k] = 0;
    const char *f = strstr(j, pat);
    if(!f){ out[0] = 0; return 0; }
    f += k;
    u32 n = 0;
    while(f[n] && f[n] != '"' && n + 1 < cap){ out[n] = f[n]; n++; }
    out[n] = 0;
    return 1;
}
static int js_raw(const char *j, const char *key, char *out, u32 cap){       /* "key":123 or true/null */
    char pat[24]; u32 k = 0;
    pat[k++] = '"'; for(const char *p = key; *p && k < 20; p++) pat[k++] = *p; pat[k++] = '"'; pat[k++] = ':'; pat[k] = 0;
    const char *f = strstr(j, pat);
    if(!f){ out[0] = 0; return 0; }
    f += k;
    u32 n = 0;
    while(f[n] && f[n] != ',' && f[n] != '}' && n + 1 < cap){ out[n] = f[n]; n++; }
    out[n] = 0;
    return 1;
}
static void b64(const u8 *in, u32 n, char *out){
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    u32 o = 0;
    for(u32 i = 0; i < n; i += 3){
        u32 v = (u32)in[i] << 16 | (i + 1 < n ? (u32)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = t[v >> 18 & 63]; out[o++] = t[v >> 12 & 63];
        out[o++] = i + 1 < n ? t[v >> 6 & 63] : '='; out[o++] = i + 2 < n ? t[v & 63] : '=';
    }
    out[o] = 0;
}

static void fail(const char *why){
    say("[amtel] link: "); say(why); say("\n");
    ui_copy(status, why, sizeof status);
    if(sock >= 0){ stream_close(sock); sock = -1; }
    st = L_WAIT;
    next_try = timer_ticks() + (u64)backoff_s * 100;
    if(backoff_s < 60) backoff_s *= 2;
    rxn = 0;
}

/* ---- HTTP over the stream: one response at a time ---- */
static int http_send(const char *method, const char *path, const char *body){
    char req[1024];
    ui_copy(req, method, sizeof req); ui_cat(req, " "); ui_cat(req, path); ui_cat(req, " HTTP/1.1\r\nHost: ");
    ui_cat(req, host_hdr); ui_cat(req, "\r\nAccept: application/json\r\n");
    if(body){
        char n[12]; ui_num((u32)strlen(body), n);
        ui_cat(req, "Content-Type: application/json\r\nContent-Length: "); ui_cat(req, n); ui_cat(req, "\r\n");
    }
    ui_cat(req, "\r\n");
    if(body) ui_cat(req, body);
    rxn = 0;
    return stream_send(sock, req, (u32)strlen(req));
}
/* 1 = a whole response is in rx (body copied to out, status in *code); 0 = not yet; -1 = broken */
static int http_poll(char *out, u32 cap, int *code){
    int n = stream_recv(sock, rx + rxn, RXMAX - 1 - rxn, 0);
    if(n > 0) rxn += (u32)n;
    rx[rxn] = 0;
    char *he = strstr((char *)rx, "\r\n\r\n");
    if(!he){ if(stream_closed(sock) || rxn >= RXMAX - 1) return -1; return 0; }
    *code = 0;
    if(!strncmp((char *)rx, "HTTP/1.1 ", 9) || !strncmp((char *)rx, "HTTP/1.0 ", 9)) *code = (rx[9]-'0')*100 + (rx[10]-'0')*10 + (rx[11]-'0');
    char *body = he + 4;
    u32 have = rxn - (u32)(body - (char *)rx);
    int chunked = 0; u32 clen = 0, has_len = 0;
    for(char *l = (char *)rx; l < he; ){
        char *e = l; while(e < he && *e != '\n') e++;
        if(ipre(l, "content-length:")){ for(char *p = l + 15; p < e; p++) if(*p >= '0' && *p <= '9') clen = clen * 10 + (u32)(*p - '0'); has_len = 1; }
        if(ipre(l, "transfer-encoding:") && strstr(l, "chunked")) chunked = 1;
        l = e + 1;
    }
    if(*code == 101){ out[0] = 0; return 1; }
    if(chunked){
        u32 o = 0, pos = 0;
        for(;;){
            u32 sz = 0, k = pos;
            while(k < have && body[k] != '\r'){ char c = body[k]; sz = sz * 16 + (u32)((c >= '0' && c <= '9') ? c - '0' : (c | 32) - 'a' + 10); k++; }
            if(k + 2 > have) return 0;
            k += 2;
            if(sz == 0) break;
            if(k + sz + 2 > have) return 0;
            for(u32 i = 0; i < sz && o + 1 < cap; i++) out[o++] = body[k + i];
            pos = k + sz + 2;
        }
        out[o] = 0;
        return 1;
    }
    if(!has_len) return stream_closed(sock) ? (have < cap ? (memcpy(out, body, have), out[have] = 0, 1) : -1) : 0;
    if(have < clen) return 0;
    if(clen >= cap) return -1;
    memcpy(out, body, clen); out[clen] = 0;
    return 1;
}

/* ---- websocket frames ---- */
static int ws_send(const char *text){
    u32 n = (u32)strlen(text);
    if(n > 3500 || sock < 0) return -1;
    u8 f[FRMAX]; u32 o = 0;
    f[o++] = 0x81;
    if(n < 126) f[o++] = (u8)(0x80 | n); else { f[o++] = 0x80 | 126; f[o++] = (u8)(n >> 8); f[o++] = (u8)n; }
    u8 mask[4]; rand_fill(mask, 4);
    memcpy(f + o, mask, 4); o += 4;
    for(u32 i = 0; i < n; i++) f[o + i] = (u8)text[i] ^ mask[i & 3];
    return stream_send(sock, f, o + n);
}
static void ws_pong(const u8 *p, u32 n){
    u8 f[160]; u32 o = 0;
    if(n > 100) n = 100;
    f[o++] = 0x8A; f[o++] = (u8)(0x80 | n);
    u8 mask[4]; rand_fill(mask, 4);
    memcpy(f + o, mask, 4); o += 4;
    for(u32 i = 0; i < n; i++) f[o + i] = p[i] ^ mask[i & 3];
    stream_send(sock, f, o + n);
}

static void on_text(char *j){
    char t[12];
    if(!js_str(j, "t", t, sizeof t)) return;
    if(!strcmp(t, "msg")){
        static char from[16], body[3100];
        js_str(j, "from", from, sizeof from);
        js_str(j, "body", body, sizeof body);
        if(h_msg) h_msg(from, body);
    } else if(!strcmp(t, "ack")){
        char id[24], ok[8], why[40];
        js_str(j, "id", id, sizeof id); js_raw(j, "ok", ok, sizeof ok); js_str(j, "why", why, sizeof why);
        if(h_ack) h_ack(id, !strcmp(ok, "true"), why);
    } else if(!strcmp(t, "key")){
        char num[16], pub[140];
        js_str(j, "number", num, sizeof num);
        if(js_str(j, "pub", pub, sizeof pub) && strlen(pub) == 130 && strlen(num) == 9){
            int slot = kc_next; kc_next = (kc_next + 1) % 16;
            for(int i = 0; i < 16; i++) if(kc[i].have && !strcmp(kc[i].num, num)) slot = i;
            strcpy(kc[slot].num, num);
            kc[slot].have = am_unhex(pub, kc[slot].pub, 65) == 0;
        }
    } else if(!strcmp(t, "error")){
        char why[48]; js_str(j, "error", why, sizeof why);
        say("[amtel] service: "); say(why); say("\n");
    }
}
static void ws_poll(void){
    int n = stream_recv(sock, rx + rxn, RXMAX - rxn, 0);
    if(n > 0){ rxn += (u32)n; last_rx = timer_ticks(); }
    for(;;){
        if(rxn < 2) break;
        u32 hl = 2, len = rx[1] & 127;
        if(len == 126){ if(rxn < 4) break; len = (u32)rx[2] << 8 | rx[3]; hl = 4; }
        else if(len == 127){ fail("service sent a frame that is too large"); return; }
        if(rx[1] & 0x80){ fail("service sent a masked frame"); return; }
        if(rxn < hl + len) { if(hl + len > RXMAX) fail("frame too large"); break; }
        u8 op = rx[0] & 15;
        if(op == 1 && len < RXMAX - 1){ char save = (char)rx[hl + len]; rx[hl + len] = 0; on_text((char *)rx + hl); rx[hl + len] = (u8)save; }
        else if(op == 9) ws_pong(rx + hl, len);
        else if(op == 8){ fail("service closed the connection"); return; }
        memmove(rx, rx + hl + len, rxn - hl - len);
        rxn -= hl + len;
    }
    if(n < 0 || stream_closed(sock)){ fail("connection lost"); return; }
    u64 now = timer_ticks();
    if(now - last_ping > 2000){ last_ping = now; ws_send("ping"); }
    if(now - last_rx > 7000) fail("service stopped answering");
}

/* ---- the connection, one step at a time ---- */
int amlink_state(void){ return st == L_ONLINE ? AML_ONLINE : (st == L_IDLE || (st == L_WAIT && !cfg.host[0])) ? AML_OFF : AML_CONNECTING; }
const char *amlink_text(void){
    if(!cfg_loaded) cfg_load();
    if(!cfg.host[0]) return "Calling service not set up";
    if(st == L_ONLINE) return "Online";
    if(!net_up()) return "No network";
    if(status[0]) return status;
    return "Connecting...";
}

void amlink_tick(void){
    if(!cfg_loaded) cfg_load();
    u64 now = timer_ticks();
    if(!cfg.host[0] || !net_up()){ if(st != L_IDLE && st != L_WAIT){ if(sock >= 0){ stream_close(sock); sock = -1; } st = L_IDLE; } return; }
    char body[640], hex[140], num[16];
    int code;
    switch(st){
    case L_IDLE: case L_WAIT:
        if(now < next_try) return;
        (void)ident_id();                                     /* the identity must exist before we speak for it */
        if(!srv_ip){
            ui_copy(status, "Looking up the service...", sizeof status);
            if(net_resolve(cfg.host, &srv_ip, 0, 0) != 0){ srv_ip = 0; backoff_s = backoff_s < 30 ? 30 : backoff_s; fail("could not find the service (DNS)"); return; }
        }
        ui_copy(host_hdr, cfg.host, sizeof host_hdr);
        if((cfg.secure && cfg.port != 443) || (!cfg.secure && cfg.port != 80)){ char n[12]; ui_num(cfg.port, n); ui_cat(host_hdr, ":"); ui_cat(host_hdr, n); }
        sock = tcp_open(srv_ip, cfg.port);
        if(sock < 0){ fail("no free connection"); return; }
        ui_copy(status, "Connecting...", sizeof status);
        st = L_TCP; state_at = now;
        return;
    case L_TCP: {
        int r = tcp_open_poll(sock);
        if(r < 0){ sock = -1; srv_ip = 0; fail("the service did not answer"); return; }
        if(r == 0) return;
        if(cfg.secure){ if(tls_begin(sock, cfg.host) != 0){ sock = -1; fail(tls_error()); return; } st = L_TLS; }
        else { if(http_send("GET", "/v1/challenge", 0) != 0){ fail("send failed"); return; } st = L_CHAL; }
        state_at = now;
        return; }
    case L_TLS: {
        int r = tls_step(sock);
        if(r < 0){ sock = -1; fail(tls_error()[0] ? tls_error() : "secure connection failed"); return; }
        if(r == 0) return;
        if(http_send("GET", "/v1/challenge", 0) != 0){ fail("send failed"); return; }
        st = L_CHAL; state_at = now;
        return; }
    case L_CHAL: {
        static char out[600];
        int r = http_poll(out, sizeof out, &code);
        if(r < 0 || (r > 0 && code != 200)){ fail("challenge refused"); return; }
        if(r == 0){ if(now - state_at > 1500) fail("challenge timed out"); return; }
        char nonce[40], exp[24], tag[80], sigh[140];
        u8 nb[16], m[17], pub[65], sig[64];
        js_str(out, "nonce", nonce, sizeof nonce); js_raw(out, "exp", exp, sizeof exp); js_str(out, "tag", tag, sizeof tag);
        if(am_unhex(nonce, nb, 16) != 0){ fail("bad challenge"); return; }
        int guest = !ident_persistent();
        memcpy(m, nb, 16); m[16] = (u8)guest;
        if(ident_sign("amtel2-hello", m, 17, sig) != 0){ fail("could not sign"); return; }
        ident_pub(pub);
        am_hex(pub, 65, hex); am_hex(sig, 64, sigh);
        ui_copy(body, "{\"pub\":\"", sizeof body); ui_cat(body, hex);
        ui_cat(body, "\",\"nonce\":\""); ui_cat(body, nonce);
        ui_cat(body, "\",\"exp\":"); ui_cat(body, exp);
        ui_cat(body, ",\"tag\":\""); ui_cat(body, tag);
        ui_cat(body, "\",\"sig\":\""); ui_cat(body, sigh);
        ui_cat(body, guest ? "\",\"guest\":true}" : "\",\"guest\":false}");
        if(http_send("POST", "/v1/hello", body) != 0){ fail("send failed"); return; }
        st = L_HELLO; state_at = now;
        return; }
    case L_HELLO: {
        static char out[400];
        int r = http_poll(out, sizeof out, &code);
        if(r < 0){ fail("registration failed"); return; }
        if(r == 0){ if(now - state_at > 1500) fail("registration timed out"); return; }
        if(code != 200){ char why[48]; js_str(out, "error", why, sizeof why); fail(why[0] ? why : "registration refused"); return; }
        js_str(out, "number", num, sizeof num); js_str(out, "ticket", ticket, sizeof ticket);
        u32 nn = 0; for(char *p = num; *p >= '0' && *p <= '9'; p++) nn = nn * 10 + (u32)(*p - '0');
        if(!nn || !ticket[0]){ fail("bad registration answer"); return; }
        ident_set_number(nn);
        u8 k[16]; char kb[32]; rand_fill(k, 16); b64(k, 16, kb);
        ui_copy(body, "/v1/ws?ticket=", sizeof body); ui_cat(body, ticket);
        char req[500];
        ui_copy(req, "GET ", sizeof req); ui_cat(req, body); ui_cat(req, " HTTP/1.1\r\nHost: "); ui_cat(req, host_hdr);
        ui_cat(req, "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "); ui_cat(req, kb);
        ui_cat(req, "\r\nSec-WebSocket-Version: 13\r\n\r\n");
        rxn = 0;
        if(stream_send(sock, req, (u32)strlen(req)) != 0){ fail("send failed"); return; }
        st = L_UPGRADE; state_at = now;
        return; }
    case L_UPGRADE: {
        int n = stream_recv(sock, rx + rxn, RXMAX - 1 - rxn, 0);
        if(n > 0) rxn += (u32)n;
        rx[rxn] = 0;
        char *he = strstr((char *)rx, "\r\n\r\n");
        if(!he){ if(now - state_at > 1500 || stream_closed(sock)) fail("upgrade timed out"); return; }
        if(strncmp((char *)rx, "HTTP/1.1 101", 12)){ fail("the service refused the socket"); return; }
        u32 used = (u32)(he + 4 - (char *)rx);
        memmove(rx, rx + used, rxn - used); rxn -= used;
        st = L_ONLINE; status[0] = 0; backoff_s = 3; last_rx = last_ping = now;
        say("[amtel] online\n");
        return; }
    case L_ONLINE:
        ws_poll();
        return;
    }
}

int amlink_send(const char *to, const char *body, const char *id){
    if(st != L_ONLINE) return -1;
    static char m[3400];
    ui_copy(m, "{\"t\":\"send\",\"to\":\"", sizeof m); ui_cat(m, to);
    ui_cat(m, "\",\"id\":\""); ui_cat(m, id);
    ui_cat(m, "\",\"body\":\""); ui_cat(m, body); ui_cat(m, "\"}");
    return ws_send(m);
}
void amlink_on_msg(void (*fn)(const char *, const char *)){ h_msg = fn; }
void amlink_on_ack(void (*fn)(const char *, int, const char *)){ h_ack = fn; }
int amlink_key(const char *number, u8 pub[65]){
    for(int i = 0; i < 16; i++) if(kc[i].have && !strcmp(kc[i].num, number)){ memcpy(pub, kc[i].pub, 65); return 1; }
    /* Ask the service once, then again only after 150 ticks (1.5 s). Callers poll this every tick while a
     * key is on its way; asking each time flooded the service (the reply takes ~150 ms over the internet),
     * used up the per-socket rate limit and made the call's own replies fail with "slow down". */
    static char asked[16]; static u64 asked_at;
    if(st == L_ONLINE && (strcmp(asked, number) || timer_ticks() - asked_at >= 150)){
        char m[64]; ui_copy(m, "{\"t\":\"key\",\"number\":\"", sizeof m); ui_cat(m, number); ui_cat(m, "\"}");
        if(ws_send(m) >= 0){ ui_copy(asked, number, sizeof asked); asked_at = timer_ticks(); }
    }
    return 0;
}
void amlink_reconnect(void){
    if(sock >= 0){ stream_close(sock); sock = -1; }
    st = L_IDLE; next_try = 0; backoff_s = 3; ticket[0] = 0;
    for(int i = 0; i < 16; i++) kc[i].have = 0;
}
void amlink_block(const char *number, int on){
    char m[64]; ui_copy(m, on ? "{\"t\":\"block\",\"number\":\"" : "{\"t\":\"unblock\",\"number\":\"", sizeof m);
    ui_cat(m, number); ui_cat(m, "\"}");
    ws_send(m);
}
