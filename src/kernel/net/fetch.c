/* One-shot downloads over HTTP and HTTPS (include/amdroid/fetch.h). */
#include "amdroid/fetch.h"
#include "amdroid/net.h"
#include "amdroid/tls.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "amdroid/sched.h"
#include "string.h"

#define URL_MAX     512
#define HEAD_MAX    8192
#define REDIRECTS   5
#define IDLE_TICKS  1000          /* 10 s of silence */
#define ALL_TICKS   6000          /* 60 s for everything */

static int low(int c){ return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int prefix(const char *s, const char *p){ while(*p) if(low(*s++) != *p++) return 0; return 1; }
static void add(char *d, const char *s, u32 max){
    u32 n = (u32)strlen(d);
    while(*s && n + 1 < max) d[n++] = *s++;
    d[n] = 0;
}

/* "name:" in the head (lower case), copied to out. */
static int header(const char *head, u32 hlen, const char *name, char *out, u32 max){
    u32 nl = (u32)strlen(name);
    for(u32 i = 0; i + nl < hlen; i++){
        if(head[i] != '\n' || !prefix(head + i + 1, name)) continue;
        u32 p = i + 1 + nl, n = 0;
        while(p < hlen && head[p] == ' ') p++;
        while(p < hlen && head[p] != '\r' && head[p] != '\n' && n + 1 < max) out[n++] = head[p++];
        out[n] = 0;
        return 1;
    }
    return 0;
}

const char *net_fetch(const char *address, u8 **data, u32 *len, u32 max){
    static char url[URL_MAX], host[128], path[URL_MAX], req[URL_MAX + 256], why[96];
    *data = 0; *len = 0;
    if(!net_up()) return "there is no network";
    url[0] = 0;
    while(*address == ' ') address++;
    if(!prefix(address, "http://") && !prefix(address, "https://")) add(url, "https://", sizeof url);
    add(url, address, sizeof url);
    u64 started = timer_ticks();

    for(int hop = 0; hop <= REDIRECTS; hop++){
        int secure = prefix(url, "https://");
        const char *p = url + (secure ? 8 : 7);
        u32 n = 0, port = secure ? 443 : 80;
        while(*p && *p != '/' && *p != ':' && *p != '?' && *p != '#' && n + 1 < sizeof host) host[n++] = (char)low(*p++);
        host[n] = 0;
        if(!n) return "that is not a web address";
        if(*p == ':'){
            p++;
            port = 0;
            while(*p >= '0' && *p <= '9' && port <= 65535) port = port * 10 + (u32)(*p++ - '0');
            if(!port || port > 65535) return "that is not a web address";
        }
        path[0] = 0;
        if(*p != '/') add(path, "/", sizeof path);
        for(n = (u32)strlen(path); *p && *p != '#' && n + 4 < sizeof path; p++){
            if(*p == ' '){ path[n++] = '%'; path[n++] = '2'; path[n++] = '0'; }
            else if((u8)*p > ' ') path[n++] = *p;
        }
        path[n] = 0;

        u32 ip = 0;
        if(net_resolve(host, &ip, 0, 0) != 0) return "the server's name was not found";
        int sock = stream_connect(ip, (u16)port, host, secure);
        if(sock < 0){
            if(secure && tls_error()[0]) return tls_error();
            return "the server did not accept the connection";
        }
        req[0] = 0;
        add(req, "GET ", sizeof req); add(req, path, sizeof req);
        add(req, " HTTP/1.0\r\nHost: ", sizeof req); add(req, host, sizeof req);
        add(req, "\r\nUser-Agent: Am-Droid\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n", sizeof req);
        if(stream_send(sock, req, (u32)strlen(req)) != 0){ stream_close(sock); return "sending the request failed"; }

        u32 cap = 65536, got = 0, body = 0, want = 0;
        int have_want = 0;
        u8 *buf = kmalloc(cap);
        if(!buf){ stream_close(sock); return "not enough memory"; }
        const char *bad = 0;
        u64 last = timer_ticks();
        for(;;){
            if(got + 4096 > cap){
                if(cap >= max + HEAD_MAX){ bad = "the file is too large"; break; }
                u32 nc = cap * 2 > max + HEAD_MAX ? max + HEAD_MAX : cap * 2;
                u8 *g = kmalloc(nc);
                if(!g){ bad = "not enough memory"; break; }
                memcpy(g, buf, got);
                kfree(buf);
                buf = g; cap = nc;
            }
            int r = stream_recv(sock, buf + got, cap - got, 0);
            if(r > 0){
                got += (u32)r;
                last = timer_ticks();
                if(!body)
                    for(u32 i = 0; i + 3 < got; i++)
                        if(!memcmp(buf + i, "\r\n\r\n", 4)){
                            char v[32];
                            body = i + 4;
                            if(header((char *)buf, body, "content-length:", v, sizeof v)){
                                have_want = 1;
                                for(char *q = v; *q >= '0' && *q <= '9' && want <= max; q++) want = want * 10 + (u32)(*q - '0');
                            }
                            break;
                        }
                if(have_want && want > max){ bad = "the file is too large"; break; }
                if(have_want && got - body >= want) break;
                continue;
            }
            if(stream_closed(sock)) break;
            u64 now = timer_ticks();
            u64 all_limit = max > (8u << 20) ? 60000 : ALL_TICKS;   /* a whole-kernel download gets 10 minutes, not 60 s */
            if(now - last > IDLE_TICKS || now - started > all_limit){ bad = "the server stopped answering"; break; }
            proc_yield();
        }
        stream_close(sock);
        if(!bad && (!body || got < 12 || memcmp(buf, "HTTP/", 5))) bad = "the server's answer was not understood";
        if(bad){ kfree(buf); return bad; }

        int code = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
        if(code >= 300 && code < 400){
            static char to[URL_MAX];
            int found = header((char *)buf, body, "location:", to, sizeof to);
            kfree(buf);
            if(!found) return "the address has moved and does not say where";
            if(prefix(to, "http://") || prefix(to, "https://")){
                if(secure && !prefix(to, "https://")) return "the site tried to move to an unsecured address";
                url[0] = 0; add(url, to, sizeof url);
            } else {
                static char next[URL_MAX];
                next[0] = 0;
                add(next, secure ? "https://" : "http://", sizeof next);
                if(to[0] == '/' && to[1] == '/') add(next, to + 2, sizeof next);
                else {
                    add(next, host, sizeof next);
                    if(port != (secure ? 443u : 80u)){
                        char num[8]; int k = 7; u32 v = port; num[7] = 0;
                        while(v){ num[--k] = (char)('0' + v % 10); v /= 10; }
                        add(next, ":", sizeof next); add(next, num + k, sizeof next);
                    }
                    if(to[0] != '/') add(next, "/", sizeof next);
                    add(next, to, sizeof next);
                }
                url[0] = 0; add(url, next, sizeof url);
            }
            continue;
        }
        if(code != 200){
            kfree(buf);
            why[0] = 0;
            add(why, code == 404 ? "there is nothing at that address (404)" : "the server refused to send it", sizeof why);
            return why;
        }
        u32 blen = got - body;
        if(have_want && blen < want){ kfree(buf); return "the download was cut off"; }
        if(have_want) blen = want;
        if(!blen){ kfree(buf); return "the file is empty"; }
        if(blen > max){ kfree(buf); return "the file is too large"; }
        memmove(buf, buf + body, blen);
        *data = buf; *len = blen;
        return 0;
    }
    return "the address redirects too many times";
}
