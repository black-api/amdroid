/* fnet.c - UDP networking for Fuss programs (games talking to each other on the local network).
 *
 *   net_open(port)            listen on a UDP port (1 = ok); packets sent from this program leave from that port too
 *   net_send(ip, port, text)  send a text datagram (up to ~1000 bytes) to "a.b.c.d"; "255.255.255.255" broadcasts. 1 = sent
 *   net_recv()                the next received datagram as text, or "" when none waiting
 *   net_from_ip() / net_from_port()   who sent the one net_recv() returned last
 *   net_myip()                this device's address as text, "" when the network is down
 *   net_close()               stop listening
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/net.h"
#include <string.h>

#define QN 64
#define QMAX 1100

static struct { u32 ip; u16 port; u16 n; char d[QMAX]; } Q[QN];
static volatile int qh, qt;
static u16 bound;
static void *owner;
static int owned;
static u32 last_ip;
static u16 last_port;

static void rx(u32 src, u16 sport, u16 dport, const u8 *d, u32 n){ (void)dport;
    int nt = (qt + 1) % QN;
    if(nt == qh) return;                                 /* full: drop it */
    if(n > QMAX - 1) n = QMAX - 1;
    memcpy(Q[qt].d, d, n);
    Q[qt].n = (u16)n; Q[qt].ip = src; Q[qt].port = sport;
    qt = nt;
}
static void release_all(void){
    if(bound) udp_unbind(bound);
    bound = 0; qh = qt = 0;
}
void fnet_release(void *o){
    if(owned && owner == o){ release_all(); owned = 0; }
}
static void claim(void){
    void *cur = (void *)fz_task_cur;
    if(owned && owner != cur) release_all();
    owner = cur; owned = 1;
}
static void dotted(u32 ip, char *out){
    int n = 0;
    for(int i = 3; i >= 0; i--){
        u32 b = (ip >> (i * 8)) & 255;
        if(b >= 100) out[n++] = (char)('0' + b / 100);
        if(b >= 10) out[n++] = (char)('0' + (b / 10) % 10);
        out[n++] = (char)('0' + b % 10);
        if(i) out[n++] = '.';
    }
    out[n] = 0;
}

#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n

BI(net_open){
    UNUSED_ARGS;
    claim();
    int port = (int)fz_numof(a[0]);
    if(port < 1 || port > 65535) fz_die("net_open: port must be 1..65535");
    if(bound == (u16)port) return fz_num(1);
    if(bound) udp_unbind(bound);
    bound = 0; qh = qt = 0;
    if(udp_bind((u16)port, rx) != 0) return fz_num(0);
    bound = (u16)port;
    return fz_num(1);
}
BI(net_send){
    UNUSED_ARGS;
    if(!bound) return fz_num(0);
    if(a[0].t != V_STR || a[2].t != V_STR) fz_die("net_send(ip, port, text) expects text for ip and text");
    u32 ip;
    if(net_parse_ip(a[0].s, &ip) != 0) return fz_num(0);
    int port = (int)fz_numof(a[1]);
    if(port < 1 || port > 65535) return fz_num(0);
    u32 len = (u32)strlen(a[2].s);
    if(len > 1000) len = 1000;
    return fz_num(udp_send(ip, (u16)port, bound, a[2].s, len) == 0 ? 1 : 0);
}
BI(net_recv){
    UNUSED_ARGS;
    if(!bound) return fz_strv("");
    net_poll();
    if(qh == qt) return fz_strv("");
    char buf[QMAX];
    u32 len = Q[qh].n;
    memcpy(buf, Q[qh].d, len);
    buf[len] = 0;
    last_ip = Q[qh].ip; last_port = Q[qh].port;
    qh = (qh + 1) % QN;
    return fz_strv(fz_strdup(buf));
}
BI(net_from_ip){
    UNUSED_ARGS;
    char b[20];
    dotted(last_ip, b);
    return fz_strv(fz_strdup(b));
}
BI(net_from_port){ UNUSED_ARGS; return fz_num(last_port); }
BI(net_myip){
    UNUSED_ARGS;
    u32 ip = 0, gw = 0;
    u8 mac[6];
    if(!net_up()) return fz_strv("");
    net_info(&ip, &gw, mac);
    if(!ip) return fz_strv("");
    char b[20];
    dotted(ip, b);
    return fz_strv(fz_strdup(b));
}
BI(net_close){ UNUSED_ARGS; release_all(); return fz_num(0); }

const BDef fnet_defs[] = {
    { "net_open", 1, bi_net_open }, { "net_send", 3, bi_net_send }, { "net_recv", 0, bi_net_recv },
    { "net_from_ip", 0, bi_net_from_ip }, { "net_from_port", 0, bi_net_from_port },
    { "net_myip", 0, bi_net_myip }, { "net_close", 0, bi_net_close },
};
const int fnet_ndefs = (int)(sizeof fnet_defs / sizeof fnet_defs[0]);
