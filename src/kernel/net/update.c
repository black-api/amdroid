/* update.c — the system updater (see include/amdroid/update.h).
 *
 * One check: GET the latest release from the GitHub API, compare its tag with
 * AMDROID_VERSION, and when it is newer download this build's kernel asset
 * (amdroid-e6430.elf / amdroid-touch.elf / amdroid-desktop.elf — `make release-elfs`
 * publishes them), verify its SHA-256 against the digest GitHub reports for the
 * asset, and stage it with fat32_write_upd_kernel(). The download itself is the
 * blocking net_fetch, like the Intel firmware download: it runs when asked for
 * (shell, Settings) or once a day from the automatic check, and the desktop waits
 * for those seconds rather than juggling a second download state machine badly. */
#include "amdroid/update.h"
#include "amdroid/version.h"
#include "amdroid/console.h"
#include "amdroid/fetch.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/net.h"
#include "amdroid/tls.h"
#include "amdroid/sha256.h"
#include "amdroid/timer.h"
#include "amdroid/ui.h"
#include <string.h>

#define API_URL "https://api.github.com/repos/black-api/amdroid/releases/latest"
#define KERNEL_MAX (160u * 1024 * 1024)
#define DAY_TICKS (8640000ull)             /* 100 ticks a second */
#define CFG_FILE "UPDATE.CFG"

static char status[160] = "not checked yet";
static char newest[32];
static int checked;
static u64 last_check;
static int auto_cached = -1;

static const char *asset_name(void){
#ifdef PHONE
    return "amdroid-touch.elf";
#elif FB_W == 1366
    return "amdroid-e6430.elf";
#else
    return "amdroid-desktop.elf";
#endif
}

int update_auto(void){
    if(auto_cached < 0){
        auto_cached = 1;
        char buf[32]; u32 n = 0;
        if(fat32_ready() && fat32_read_path(CFG_FILE, buf, sizeof buf - 1, &n) == 0){
            buf[n] = 0;
            if(strstr(buf, "auto=0")) auto_cached = 0;
        }
    }
    return auto_cached;
}
void update_set_auto(int on){
    auto_cached = on ? 1 : 0;
    if(fat32_ready()) fat32_write_path(CFG_FILE, on ? "auto=1\n" : "auto=0\n", on ? 7 : 7);
}
const char *update_status(void){ return status; }
int update_available(char *ver, unsigned cap){
    if(!newest[0]) return 0;
    if(ver && cap) ui_copy(ver, newest, cap);
    return 1;
}

/* "1", "2" ... at p; returns the packed x*10000+y*100+z, or -1 when there is no number */
static int ver_num(const char **pp){
    const char *p = *pp;
    if(*p < '0' || *p > '9') return -1;
    int v = 0;
    while(*p >= '0' && *p <= '9'){ v = v * 10 + (*p++ - '0'); if(v > 9999) return -1; }
    *pp = p;
    return v;
}
static int ver_pack(const char *s){
    while(*s == 'v' || *s == 'V' || *s == ' ') s++;
    const char *p = s;
    int a = ver_num(&p); if(a < 0) return -1;
    int b = 0, c = 0;
    if(*p == '.'){ p++; b = ver_num(&p); if(b < 0) b = 0; }
    if(*p == '.'){ p++; c = ver_num(&p); if(c < 0) c = 0; }
    return a * 10000 + b * 100 + c;
}

/* the string value of "key": "..." in JSON text, or 0 */
static int json_str(const char *json, const char *from_end, const char *key, char *out, u32 cap){
    char pat[40]; u32 pn = 0;
    pat[pn++] = '"';
    for(const char *p = key; *p && pn < sizeof pat - 3; p++) pat[pn++] = *p;
    pat[pn++] = '"'; pat[pn++] = ':'; pat[pn] = 0;
    const char *p = strstr(from_end, pat);
    if(!p) return 0;
    p += pn;
    while(*p == ' ' || *p == '\t') p++;
    if(*p != '"') return 0;
    p++;
    u32 n = 0;
    while(*p && *p != '"' && n + 1 < cap) out[n++] = *p++;
    out[n] = 0;
    return n > 0;
}

/* finds this build's asset in the release JSON: copies its download URL and, when the
 * API reports one, its SHA-256 digest (64 hex chars) */
static int find_asset(const char *json, char *url, u32 ucap, char *digest, u32 dcap){
    const char *want = asset_name();
    digest[0] = 0;
    const char *p = json;
    while((p = strstr(p, "\"name\"")) != NULL){
        char nm[64];
        if(json_str(p, p, "name", nm, sizeof nm) && strcmp(nm, want) == 0){
            /* the URL and digest of this asset object come before the next asset's name */
            const char *seg_end = strstr(p + 6, "\"name\"");
            char u[512];
            if(!json_str(p, p, "browser_download_url", u, sizeof u)) return 0;
            if(seg_end && (u32)(seg_end - p) < (u32)strlen(u) + 64) { /* url ran past the object: not ours */ }
            ui_copy(url, u, ucap);
            char dg[80];
            {   /* digest lives in the same object: search only up to the next asset */
                char pat[] = "\"digest\":";
                const char *d = strstr(p, pat);
                if(d && (!seg_end || d < seg_end)){
                    d += sizeof pat - 1;
                    while(*d == ' ' || *d == '\t' || *d == '"') d++;
                    if(d[0] == 's' && d[1] == 'h' && d[2] == 'a' && d[3] == '2' && d[4] == '5' && d[5] == '6') d += 6;
                    if(*d == ':') d++;
                    u32 n = 0;
                    while(*d && *d != '"' && *d != ',' && n + 1 < dcap) dg[n++] = *d++;
                    dg[n] = 0;
                    if(n == 64) ui_copy(digest, dg, dcap);
                }
            }
            return 1;
        }
        p += 6;
    }
    return 0;
}

static int hexv(char c){
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 1 = newer (and known), 0 = up to date, -1 = could not check (status says why) */
static int do_check(int download){
    checked = 1;
    last_check = timer_ticks();
    newest[0] = 0;
    if(!net_up()){ ui_copy(status, "No network to check for updates.", sizeof status); return -1; }
    u8 *json = 0; u32 jlen = 0;
    const char *e = net_fetch(API_URL, &json, &jlen, 512 * 1024);
    if(e || !json){
        char m[160] = "Could not check for updates: ";
        ui_copy(status, m, sizeof status); if(e) ui_cat(status, e);
        return -1;
    }
    char tag[32] = "";
    int have_tag = json_str((const char *)json, (const char *)json, "tag_name", tag, sizeof tag);
    int newer = have_tag && ver_pack(tag) > ver_pack(AMDROID_VERSION);
    if(!newer){
        ui_copy(status, "Up to date (v" AMDROID_VERSION ").", sizeof status);
        kfree(json);
        return 0;
    }
    ui_copy(newest, tag, sizeof newest);
    if(!download){
        ui_copy(status, "Version ", sizeof status); ui_cat(status, tag);
        ui_cat(status, " is available. Run `update now` to get it.");
        kfree(json);
        return 1;
    }
    char url[512] = "", digest[72] = "";
    if(!find_asset((const char *)json, url, sizeof url, digest, sizeof digest)){
        ui_copy(status, "Version ", sizeof status); ui_cat(status, tag);
        ui_cat(status, " has no kernel file for this build yet (see the release page).");
        kfree(json);
        return 1;
    }
    kfree(json);
    ui_copy(status, "Downloading version ", sizeof status); ui_cat(status, tag); ui_cat(status, "...");
    console_printf("[update] downloading %s\n", url);
    u8 *kern = 0; u32 klen = 0;
    e = net_fetch(url, &kern, &klen, KERNEL_MAX);
    if(e || !kern){
        ui_copy(status, "The update download failed", sizeof status); if(e){ ui_cat(status, ": "); ui_cat(status, e); }
        kfree(kern);
        return -1;
    }
    if(klen < 1024 * 1024 || kern[0] != 0x7F || kern[1] != 'E' || kern[2] != 'L' || kern[3] != 'F'){
        ui_copy(status, "What came is not a kernel (bad file). Nothing was staged.", sizeof status);
        kfree(kern);
        return -1;
    }
    if(digest[0]){
        u8 h[32]; char hex[65];
        sha256(kern, klen, h);
        for(int i = 0; i < 32; i++){ hex[2 * i] = "0123456789abcdef"[h[i] >> 4]; hex[2 * i + 1] = "0123456789abcdef"[h[i] & 15]; }
        hex[64] = 0;
        int ok = 1;
        for(int i = 0; i < 64; i++) if(hexv(digest[i]) != hexv(hex[i])) ok = 0;
        if(!ok){
            ui_copy(status, "The download's checksum does not match the release. Nothing was staged.", sizeof status);
            kfree(kern);
            return -1;
        }
    }
    int rc = fat32_write_upd_kernel(kern, klen);
    kfree(kern);
    if(rc == 0){
        ui_copy(status, "Version ", sizeof status); ui_cat(status, tag);
        ui_cat(status, " is staged on the update volume: it boots next restart.");
        console_printf("[update] %s staged on AMDROID-UPD\n", tag);
        ui_notify(-1, "System update ready", "The new kernel boots at the next restart.");
        return 1;
    }
    ui_copy(status, "Downloaded, but no AMDROID-UPD volume was found. Plug in the Am-Droid USB stick and run `update now` again.", sizeof status);
    return 1;
}

int update_cmd(const char *arg){
    while(*arg == ' ') arg++;
    if(arg[0] == 'o' && arg[1] == 'f' && arg[2] == 'f'){ update_set_auto(0); console_puts("update: automatic checks off\n"); return 0; }
    if(arg[0] == 'o' && arg[1] == 'n'){ update_set_auto(1); console_puts("update: automatic checks on\n"); return 0; }
    if(strcmp(arg, "status") == 0 || !arg[0]){
        console_printf("am-droid %s; automatic checks %s\n", AMDROID_VERSION, update_auto() ? "on" : "off");
        console_printf("%s\n", status);
        return 0;
    }
    if(strcmp(arg, "check") == 0){
        int r = do_check(0);
        console_printf("%s\n", status);
        return r < 0 ? -1 : 0;
    }
    /* "now" (and anything else): check and take it */
    { int r = do_check(1);
      console_printf("%s\n", status);
      return r < 0 ? -1 : 0; }
}

/* ---- the automatic check, stepped: one slice per GUI tick so the desktop never freezes
 * (the blocking do_check above is the shell command's path, where blocking is expected).
 * The final stage (SHA-256 + writing the kernel to the stick) is one blocking burst at the
 * end, like the firmware download button; everything network-shaped is chunked. ---- */
enum { U_IDLE, U_CONN, U_TLS, U_RECV };
static int ustate;
static u8 *ubuf;
static u32 ulen, ucap, ubody, utotal;
static int uhave_total, usock = -1, u_dl, u_redirects;
static char uhost[128], upath[512], udigest[72], utag[32];
static u64 u_last;

static void u_cleanup(void){
    if(usock >= 0) stream_close(usock);
    usock = -1;
    if(ubuf){ kfree(ubuf); ubuf = NULL; }
    ulen = ucap = ubody = utotal = 0; uhave_total = 0;
    ustate = U_IDLE;
}
static void u_fail(const char *why){
    char m[160] = "Could not check for updates: ";
    ui_copy(status, m, sizeof status); ui_cat(status, why);
    console_printf("[update] %s\n", status);
    checked = 1;
    last_check = timer_ticks() - DAY_TICKS + 60000;    /* retry in 10 minutes, not a day */
    u_cleanup();
}
static int u_parse_url(const char *url, char *host, u32 hcap, char *path, u32 pcap){
    if(strncmp(url, "https://", 8) != 0) return -1;
    url += 8;
    u32 n = 0;
    while(*url && *url != '/' && *url != ':' && n + 1 < hcap) host[n++] = *url++;
    host[n] = 0;
    if(!n) return -1;
    if(*url == ':') return -1;                          /* a non-default port: not from GitHub, refuse */
    if(*url != '/'){ ui_copy(path, "/", pcap); return 0; }
    ui_copy(path, url, pcap);
    return 0;
}
static void u_start(const char *url, int is_dl){
    /* the one blocking step left: a DNS lookup (cached for 5 minutes after the first) */
    u32 ip = 0;
    char host[128] = "", path[512] = "";
    if(u_parse_url(url, host, sizeof host, path, sizeof path) != 0){ u_fail("bad release address"); return; }
    if(net_resolve(host, &ip, 0, 0) != 0){ u_fail("the server's name was not found"); return; }
    ui_copy(uhost, host, sizeof uhost);
    ui_copy(upath, path, sizeof upath);
    u_dl = is_dl;
    ulen = ubody = utotal = 0; uhave_total = 0;
    ucap = is_dl ? 65536 : 16384;
    if(ubuf) kfree(ubuf);
    ubuf = kmalloc(ucap);
    if(!ubuf){ u_fail("out of memory"); return; }
    usock = tcp_open(ip, 443);
    if(usock < 0){ u_fail("could not connect"); return; }
    u_last = timer_ticks();
    ustate = U_CONN;
}
static void u_headers(void){
    for(u32 i = 0; i + 3 < ulen; i++){
        if(ubuf[i] == '\r' && ubuf[i+1] == '\n' && ubuf[i+2] == '\r' && ubuf[i+3] == '\n'){
            ubody = i + 4;
            static char v[512];
            /* content-length */
            for(u32 k = 0; k + 15 < ubody; k++){
                const char *h = (const char *)ubuf + k, *want = "\ncontent-length:";
                u32 m = 0; while(m < 16 && h[m] == want[m]) m++;
                if(m == 16){
                    u32 p = k + 16; while(p < ubody && ubuf[p] == ' ') p++;
                    utotal = 0; while(p < ubody && ubuf[p] >= '0' && ubuf[p] <= '9') utotal = utotal * 10 + (u32)(ubuf[p++] - '0');
                    uhave_total = 1;
                    break;
                }
            }
            return;
        }
    }
}
static int u_status(void){
    if(ulen < 12 || memcmp(ubuf, "HTTP/", 5) != 0) return 0;
    return (ubuf[9] - '0') * 100 + (ubuf[10] - '0') * 10 + (ubuf[11] - '0');
}
static int u_header_val(const char *name, char *out, u32 cap){
    u32 nl = (u32)strlen(name);
    for(u32 i = ubody > 1 ? 1 : 0; i + nl < (ubody ? ubody : ulen); i++){
        if(ubuf[i - 1] != '\n') continue;
        u32 m = 0;
        while(m < nl && (ubuf[i + m] | 32) == (name[m] | 32)) m++;
        if(m != nl || ubuf[i + m] != ':') continue;
        u32 p = i + m + 1; while(p < ulen && ubuf[p] == ' ') p++;
        u32 n = 0;
        while(p < ulen && ubuf[p] != '\r' && n + 1 < cap) out[n++] = (char)ubuf[p++];
        out[n] = 0;
        return 1;
    }
    return 0;
}
static void u_finish(void){
    int code = u_status();
    if(code >= 300 && code < 400 && u_redirects < 5){
        char loc[512] = "";
        if(u_header_val("location", loc, sizeof loc) && strncmp(loc, "https://", 8) == 0){
            u_redirects++;
            char url[512]; ui_copy(url, loc, sizeof url);
            int dl = u_dl;
            if(ubuf){ kfree(ubuf); ubuf = NULL; }
            ulen = ubody = utotal = 0; uhave_total = 0;
            u_start(url, dl);
            return;
        }
    }
    if(code != 200){ u_fail("the server refused to send it"); return; }
    if(!u_dl){
        char tag[32] = "";
        if(!json_str((const char *)ubuf + ubody, (const char *)ubuf + ubody, "tag_name", tag, sizeof tag) ||
           ver_pack(tag) <= ver_pack(AMDROID_VERSION)){
            ui_copy(status, "Up to date (v" AMDROID_VERSION ").", sizeof status);
            checked = 1; last_check = timer_ticks();
            u_cleanup();
            return;
        }
        ui_copy(utag, tag, sizeof utag);
        char url[512] = "", digest[72] = "";
        if(!find_asset((const char *)ubuf + ubody, url, sizeof url, digest, sizeof digest)){
            ui_copy(status, "Version ", sizeof status); ui_cat(status, tag);
            ui_cat(status, " has no kernel file for this build yet (see the release page).");
            checked = 1; last_check = timer_ticks();
            u_cleanup();
            return;
        }
        ui_copy(udigest, digest, sizeof udigest);
        ui_copy(status, "Downloading version ", sizeof status); ui_cat(status, tag); ui_cat(status, "...");
        console_printf("[update] downloading %s\n", url);
        char u2[512]; ui_copy(u2, url, sizeof u2);
        u_redirects = 0;
        if(ubuf){ kfree(ubuf); ubuf = NULL; }
        ulen = ubody = utotal = 0; uhave_total = 0;
        u_start(u2, 1);
        return;
    }
    /* the kernel is here: one blocking burst to check it and stage it (like the firmware download) */
    u32 klen = ulen - ubody;
    u8 *kern = ubuf + ubody;
    if(klen < 1024 * 1024 || kern[0] != 0x7F || kern[1] != 'E' || kern[2] != 'L' || kern[3] != 'F'){
        checked = 1; last_check = timer_ticks();
        ui_copy(status, "What came is not a kernel (bad file). Nothing was staged.", sizeof status);
        u_cleanup();
        return;
    }
    if(udigest[0]){
        u8 h[32]; char hex[65];
        sha256(kern, klen, h);
        for(int i = 0; i < 32; i++){ hex[2 * i] = "0123456789abcdef"[h[i] >> 4]; hex[2 * i + 1] = "0123456789abcdef"[h[i] & 15]; }
        hex[64] = 0;
        int ok = 1;
        for(int i = 0; i < 64; i++) if(hexv(udigest[i]) != hexv(hex[i])) ok = 0;
        if(!ok){
            checked = 1; last_check = timer_ticks();
            ui_copy(status, "The download's checksum does not match the release. Nothing was staged.", sizeof status);
            u_cleanup();
            return;
        }
    }
    int rc = fat32_write_upd_kernel(kern, klen);
    checked = 1; last_check = timer_ticks();
    if(rc == 0){
        ui_copy(status, "Version ", sizeof status); ui_cat(status, utag);
        ui_cat(status, " is staged on the update volume: it boots next restart.");
        console_printf("[update] %s staged on AMDROID-UPD\n", utag);
        ui_notify(-1, "System update ready", "The new kernel boots at the next restart.");
    } else {
        ui_copy(status, "Downloaded, but no AMDROID-UPD volume was found. Plug in the Am-Droid USB stick and run `update now` again.", sizeof status);
    }
    u_cleanup();
}
static void u_step(void){
    u64 now = timer_ticks();
    switch(ustate){
        case U_CONN: {
            int r = tcp_open_poll(usock);
            if(r < 0){ u_fail("could not connect"); return; }
            if(r == 1){
                if(tls_begin(usock, uhost) != 0){ u_fail(tls_error()[0] ? tls_error() : "the secure connection could not be set up"); return; }
                ustate = U_TLS;
            }
            break; }
        case U_TLS: {
            int r = tls_step(usock);
            if(r < 0){ u_fail(tls_error()[0] ? tls_error() : "the secure connection could not be set up"); return; }
            if(r == 1){
                char req[768] = "GET ";
                ui_cat(req, upath);
                ui_cat(req, " HTTP/1.0\r\nHost: ");
                ui_cat(req, uhost);
                ui_cat(req, "\r\nUser-Agent: Am-Droid\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n");
                if(stream_send(usock, req, (u32)strlen(req)) != 0){ u_fail("sending the request failed"); return; }
                ustate = U_RECV; u_last = now;
            }
            break; }
        case U_RECV: {
            u32 capmax = u_dl ? KERNEL_MAX + 8192 : 512 * 1024 + 8192;
            if(ulen + 65536 > ucap){
                if(ucap >= capmax){ u_fail("the file is too large"); return; }
                u32 nc = ucap * 2 > capmax ? capmax : ucap * 2;
                u8 *nb = kmalloc(nc);
                if(!nb){ u_fail("out of memory"); return; }
                memcpy(nb, ubuf, ulen);
                kfree(ubuf); ubuf = nb; ucap = nc;
            }
            int got = stream_recv(usock, ubuf + ulen, ucap - ulen - 1, 0);
            if(got > 0){
                ulen += (u32)got; u_last = now;
                if(!ubody) u_headers();
            }
            int done = (ubody && uhave_total && ulen - ubody >= utotal) || stream_closed(usock);
            if(done && ulen > 0){
                if(!ubody) u_headers();
                u_finish();
                return;
            }
            if(now - u_last > 3000){ u_fail("the server stopped answering"); return; }
            break; }
        default: break;
    }
}

void update_tick(void){
    if(ustate != U_IDLE){ u_step(); return; }
    if(!update_auto() || !net_up()) return;
    u64 now = timer_ticks();
    if(!checked && now < 600) return;                  /* let the desktop settle first */
    if(checked && last_check && now - last_check < DAY_TICKS) return;
    checked = 1;
    u_redirects = 0;
    u_start(API_URL, 0);
    if(ustate == U_IDLE && !ubuf) last_check = now - DAY_TICKS + 60000;   /* u_start failed outright: retry in 10 minutes */
}
