/* pkg.c - the Am-Droid package manager. See include/amdroid/pkg.h.
 *
 * A .adp package is a text container:
 *
 *   ADP1\n
 *   key=value\n            (header; keys: id,name,version,author,icon,desc,perms,entry)
 *   ...
 *   %%FILE <NAME> <LEN>\n   (one section per bundled file)
 *   <LEN raw bytes>\n
 *   ...
 *   %%END\n
 *
 * Installing writes each file to /APPS/<ID>/<NAME> and the header to
 * /APPS/<ID>/META so the app can be listed later. */
#include "amdroid/pkg.h"
#include "amdroid/version.h"
#include "amdroid/heap.h"
#include "amdroid/fat32.h"
#include "amdroid/net.h"
#include "amdroid/console.h"
#include "amdroid/sha256.h"
#include <string.h>

/* ---- small helpers ---- */

static int starts(const char *p, const char *pre){ return strncmp(p, pre, strlen(pre)) == 0; }

/* Copy src into dst (cap includes the NUL), trimming trailing spaces/CR. */
static void field_copy(char *dst, u32 cap, const char *src, u32 n){
    while(n && (src[n-1] == ' ' || src[n-1] == '\r')) n--;
    if(n > cap - 1) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* Join "a/b" or "a/b/c" (c may be NULL) into out. */
static void path_join(char *out, const char *a, const char *b, const char *c){
    int n = 0;
    while(*a) out[n++] = *a++;
    out[n++] = '/';
    while(*b) out[n++] = *b++;
    if(c){ out[n++] = '/'; while(*c) out[n++] = *c++; }
    out[n] = 0;
}

static void set_field(pkg_meta_t *m, const char *k, const char *v, u32 vn){
    if(!strcmp(k, "id"))            field_copy(m->id, sizeof m->id, v, vn);
    else if(!strcmp(k, "name"))     field_copy(m->name, sizeof m->name, v, vn);
    else if(!strcmp(k, "version"))  field_copy(m->version, sizeof m->version, v, vn);
    else if(!strcmp(k, "author"))   field_copy(m->author, sizeof m->author, v, vn);
    else if(!strcmp(k, "desc"))     field_copy(m->desc, sizeof m->desc, v, vn);
    else if(!strcmp(k, "perms"))    field_copy(m->perms, sizeof m->perms, v, vn);
    else if(!strcmp(k, "requires")) field_copy(m->requires, sizeof m->requires, v, vn);
    else if(!strcmp(k, "devices") || !strcmp(k, "device"))
                                      field_copy(m->devices, sizeof m->devices, v, vn);
    else if(!strcmp(k, "entry"))    field_copy(m->entry, sizeof m->entry, v, vn);
    else if(!strcmp(k, "icon")){
        int val = 0; const char *p = v; u32 i = 0;
        while(i < vn && p[i] >= '0' && p[i] <= '9'){ val = val * 10 + (p[i] - '0'); i++; }
        m->icon = val;
    }
}

/* ---- header parsing ---- */

int pkg_parse_header(const char *data, u32 len, pkg_meta_t *meta){
    memset(meta, 0, sizeof *meta);
    meta->icon = 9;                                   /* a sensible default tile */
    if(len < 5 || strncmp(data, "ADP1", 4) != 0) return -1;
    u32 i = 0;
    while(i < len && data[i] != '\n') i++;            /* skip the ADP1 line */
    i++;
    while(i < len){
        if(starts(data + i, "%%FILE") || starts(data + i, "%%END")) break;
        u32 j = i;
        while(j < len && data[j] != '\n') j++;
        const char *line = data + i;
        u32 n = j - i;
        /* split key=value */
        u32 eq = 0;
        while(eq < n && line[eq] != '=') eq++;
        if(eq < n){
            char key[16];
            u32 kn = eq; if(kn > sizeof key - 1) kn = sizeof key - 1;
            memcpy(key, line, kn); key[kn] = 0;
            set_field(meta, key, line + eq + 1, n - eq - 1);
        }
        i = j + 1;
    }
    if(!meta->id[0] || !meta->entry[0]) return -1;
    return 0;
}

/* Offset of the first "%%FILE" line, or len if there is none. */
static u32 files_offset(const char *data, u32 len){
    u32 i = 0;
    while(i < len){
        if(starts(data + i, "%%FILE") || starts(data + i, "%%END")) return i;
        while(i < len && data[i] != '\n') i++;
        i++;
    }
    return len;
}

/* ---- version compatibility ----
 * "requires" looks like "amdroidX[.Y][+]" or "amdroid.any". Rules:
 *   amdroid.any / any   -> any version
 *   amdroidX.Y+         -> this build must be >= X.Y
 *   amdroidX.Y          -> this build must be exactly X.Y (Y optional: match X.*)
 */
static int ci_eq(char a, char b){
    if(a >= 'A' && a <= 'Z') a = (char)(a + 32);
    if(b >= 'A' && b <= 'Z') b = (char)(b + 32);
    return a == b;
}
static int has_sub(const char *s, const char *sub){
    for(; *s; s++){
        const char *a = s, *b = sub;
        while(*a && *b && ci_eq(*a, *b)){ a++; b++; }
        if(!*b) return 1;
    }
    return 0;
}

/* Returns 1 if this build satisfies req; writes a short reason into why. */
static int version_ok(const char *req, char *why, u32 cap){
    if(!req || !req[0]){
        field_copy(why, cap, "missing 'requires' field", 24);
        return 0;
    }
    if(has_sub(req, "any")){ if(cap) why[0] = 0; return 1; }
    const char *p = req;
    /* skip an optional "amdroid" prefix */
    if(has_sub(req, "amdroid")){
        const char *q = req;
        while(*q && !(*q >= '0' && *q <= '9')) q++;
        p = q;
    }
    int major = 0, minor = 0, have_minor = 0, plus = 0;
    while(*p >= '0' && *p <= '9') major = major * 10 + (*p++ - '0');
    if(*p == '.'){ p++; have_minor = 1; while(*p >= '0' && *p <= '9') minor = minor * 10 + (*p++ - '0'); }
    while(*p){ if(*p == '+') plus = 1; p++; }

    int cur = AMD_VER_MAJOR * 100 + AMD_VER_MINOR;
    int need = major * 100 + minor;
    int ok;
    if(plus) ok = cur >= need;
    else if(have_minor) ok = cur == need;
    else ok = AMD_VER_MAJOR == major;      /* "amdroid2" -> any 2.x */
    if(!ok){
        /* "needs Am-Droid <req> (this is 1.0)" */
        char buf[64]; u32 n = 0;
        const char *a = "needs Am-Droid ";
        while(*a && n < sizeof buf - 1) buf[n++] = *a++;
        for(const char *r = req; *r && n < sizeof buf - 10; r++) buf[n++] = *r;
        const char *b = " (have ";
        while(*b && n < sizeof buf - 6) buf[n++] = *b++;
        buf[n++] = (char)('0' + AMD_VER_MAJOR); buf[n++] = '.';
        { int mi = AMD_VER_MINOR; char tmp[4]; int ti = 0;
          if(mi <= 0) tmp[ti++] = '0';
          while(mi > 0 && ti < 4){ tmp[ti++] = (char)('0' + mi % 10); mi /= 10; }
          while(ti > 0 && n < sizeof buf - 1) buf[n++] = tmp[--ti]; }
        const char *c = ", OS ";
        while(*c && n < sizeof buf - 1) buf[n++] = *c++;
        for(const char *v = AMDROID_VERSION; *v && n < sizeof buf - 1; v++) buf[n++] = *v;
        if(n < sizeof buf - 1) buf[n++] = ')';
        buf[n] = 0;
        field_copy(why, cap, buf, n);
    } else if(cap) why[0] = 0;
    return ok;
}

/* This build's flavour: the machine version, beside the platform version
 * above. Same mapping net/update.c uses for kernel asset names. */
const char *pkg_flavour(void){
#ifdef PHONE
    return "touch";
#elif FB_W == 1366
    return "e6430";
#else
    return "generic";
#endif
}

/* ---- security scan ----
 * Flags dangerous Fuss builtins that the manifest does not declare a matching
 * permission for (hidden capability), and access to sensitive system paths. */
static int word_in(const char *hay, u32 n, const char *word){
    u32 wl = (u32)strlen(word);
    if(!wl || wl > n) return 0;
    /* first-char prefilter: calling strncmp at every byte made the scan of a
     * 238 MB package take tens of minutes in emulation */
    char c0 = word[0];
    for(u32 i = 0; i + wl <= n; i++){
        if(hay[i] != c0) continue;
        if(strncmp(hay + i, word, wl) != 0) continue;
        char before = i ? hay[i-1] : ' ';
        char after  = hay[i+wl];
        int bw = (before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') || (before >= '0' && before <= '9') || before == '_';
        int aw = (after  >= 'a' && after  <= 'z') || (after  >= 'A' && after  <= 'Z') || (after  >= '0' && after  <= '9') || after  == '_';
        if(!bw && !aw) return 1;           /* whole-word match */
    }
    return 0;
}

static void finding_add(pkg_report_t *rep, const char *msg){
    u32 cur = (u32)strlen(rep->findings);
    u32 ml = (u32)strlen(msg);
    if(cur + ml + 2 >= sizeof rep->findings) return;
    if(cur){ rep->findings[cur++] = '\n'; }
    memcpy(rep->findings + cur, msg, ml);
    rep->findings[cur + ml] = 0;
    rep->nfindings++;
}

/* Scans one bundled file's body for dangerous operations. */
static void scan_body(pkg_report_t *rep, const pkg_meta_t *m, const char *body, u32 n){
    int decl_storage = has_sub(m->perms, "storage");
    int decl_network = has_sub(m->perms, "network");
    static const char *wr[] = { "write_file", "delete_file", "mkdir_p", "write_ppm" };
    for(int i = 0; i < 4; i++){
        if(word_in(body, n, wr[i])){
            rep->dangerous = 1;
            if(!decl_storage){
                char msg[80] = "uses ";
                field_copy(msg + 5, sizeof msg - 5, wr[i], (u32)strlen(wr[i]));
                const char *tail = " without the storage permission";
                u32 c = (u32)strlen(msg);
                for(const char *t = tail; *t && c < sizeof msg - 1; t++) msg[c++] = *t;
                msg[c] = 0;
                finding_add(rep, msg);
                rep->blocking = 1;
            }
        }
    }
    /* shell_run executes shell commands: only with the system permission */
    if(word_in(body, n, "shell_run") && !has_sub(m->perms, "system")){
        finding_add(rep, "uses shell_run without the system permission");
        rep->blocking = 1;
        rep->dangerous = 1;
    }
    /* aw_sysdialog raises an OS-drawn system prompt: only with the system permission */
    if(word_in(body, n, "aw_sysdialog") && !has_sub(m->perms, "system")){
        finding_add(rep, "uses aw_sysdialog without the system permission");
        rep->blocking = 1;
        rep->dangerous = 1;
    }
    /* sensitive paths: other apps, the user database, raw devices */
    static const char *bad[] = { "USERS", "PASSWD", "SHADOW", "/APPS/", "BOOT" };
    static const char *badmsg[] = {
        "touches the USERS area", "touches PASSWD", "touches SHADOW",
        "writes into another app's folder", "touches BOOT files" };
    for(int i = 0; i < 5; i++){
        /* whole-word for the names (USERS.DB, BOOT/... still match: '.' and
         * '/' are word boundaries), so prose like "a local shadow" or
         * "reboot" in a comment does not block a safe package. Only the
         * /APPS/ path prefix is matched as a substring. */
        if(word_in(body, n, bad[i]) || (i == 3 && has_sub(body, bad[i]))){
            finding_add(rep, badmsg[i]);
            rep->blocking = 1;
            rep->dangerous = 1;
        }
    }
    if(word_in(body, n, "tcp_connect") || word_in(body, n, "net_")){
        rep->dangerous = 1;
        if(!decl_network){ finding_add(rep, "uses the network without the network permission"); rep->blocking = 1; }
    }
}

/* Walks the %%FILE sections, validating structure and (optionally) scanning
 * each body. Returns 0 if well-formed, -1 with err set otherwise. */
static int walk_files(const char *data, u32 len, const pkg_meta_t *m,
                      pkg_report_t *rep, int *entry_seen, char *err, u32 errcap){
    int saw_end = 0;
    *entry_seen = 0;
    u32 i = files_offset(data, len);
    while(i < len){
        if(starts(data + i, "%%END")){ saw_end = 1; break; }
        if(!starts(data + i, "%%FILE")){
            while(i < len && data[i] != '\n') i++;
            i++;
            continue;
        }
        u32 j = i;
        while(j < len && data[j] != '\n') j++;
        const char *line = data + i + 7;
        const char *lend = data + j;
        char name[16]; int nn = 0;
        while(line < lend && *line == ' ') line++;
        while(line < lend && *line != ' ' && nn < (int)sizeof name - 1) name[nn++] = *line++;
        name[nn] = 0;
        while(line < lend && *line == ' ') line++;
        int have_len = (line < lend && *line >= '0' && *line <= '9');
        u32 flen = 0;
        while(line < lend && *line >= '0' && *line <= '9') flen = flen * 10 + (u32)(*line++ - '0');
        if(!nn || !have_len){ field_copy(err, errcap, "corrupt package (bad file header)", 33); return -1; }

        /* optional SHA-256 checksum */
        while(line < lend && *line == ' ') line++;
        char sha_expected[65]; int sn = 0;
        while(line < lend && *line != ' ' && *line != '\r' && sn < 64) sha_expected[sn++] = *line++;
        sha_expected[sn] = 0;

        u32 body = j + 1;
        if(body + flen > len){ field_copy(err, errcap, "package is truncated", 20); return -1; }

        if(sn == 64){
            u8 digest[32];
            sha256(data + body, flen, digest);
            static const char hex[] = "0123456789abcdef";
            for(int k = 0; k < 32; k++){
                char c1 = sha_expected[2*k], c2 = sha_expected[2*k+1];
                if(c1 >= 'A' && c1 <= 'Z') c1 = (char)(c1 + 32);
                if(c2 >= 'A' && c2 <= 'Z') c2 = (char)(c2 + 32);
                if(c1 != hex[(digest[k] >> 4) & 0xF] || c2 != hex[digest[k] & 0xF]){
                    field_copy(err, errcap, "corrupt package (SHA-256 mismatch)", 35);
                    return -1;
                }
            }
        }

        if(strcmp(name, m->entry) == 0) *entry_seen = 1;
        if(rep) scan_body(rep, m, data + body, flen);
        i = body + flen;
        if(i < len && data[i] == '\n') i++;
    }
    if(!saw_end){ field_copy(err, errcap, "package is incomplete (no end marker)", 37); return -1; }
    return 0;
}

int pkg_check(const char *data, u32 len, pkg_meta_t *meta, pkg_report_t *rep){
    memset(rep, 0, sizeof *rep);
    if(pkg_parse_header(data, len, meta) != 0){
        field_copy(rep->error, sizeof rep->error, "not a valid .adp package (bad header)", 37);
        rep->blocking = 1;
        return -1;
    }
    /* structural walk + security scan */
    int entry_seen = 0;
    if(walk_files(data, len, meta, rep, &entry_seen, rep->error, sizeof rep->error) != 0){
        rep->blocking = 1;
        return -1;
    }
    if(!entry_seen){
        field_copy(rep->error, sizeof rep->error, "entry program is missing from the package", 41);
        rep->blocking = 1;
        return -1;
    }
    /* version compatibility */
    char why[64];
    rep->version_ok = version_ok(meta->requires, why, sizeof why);
    if(!rep->version_ok){
        field_copy(rep->error, sizeof rep->error, why, (u32)strlen(why));
        rep->blocking = 1;
        return -1;
    }
    if(has_sub(meta->perms, "storage") || has_sub(meta->perms, "network") || has_sub(meta->perms, "system"))
        rep->dangerous = 1;
    rep->ok = !rep->blocking;
    return rep->blocking ? -1 : 0;
}

/* ---- install ---- */

static u32 g_changes = 1;                     /* installs and removals, so lists can follow */
u32 pkg_generation(void){ return g_changes; }

int pkg_install(const char *data, u32 len, pkg_meta_t *out, char *err, u32 errcap){
    if(err && errcap) err[0] = 0;
    pkg_meta_t m;
    pkg_report_t rep;
    if(pkg_check(data, len, &m, &rep) != 0){
        if(err) field_copy(err, errcap, rep.error[0] ? rep.error : "package blocked by security scan",
                           (u32)strlen(rep.error[0] ? rep.error : "package blocked by security scan"));
        return -1;
    }

#define PKG_FAIL(msg) do { if(err) field_copy(err, errcap, msg, (u32)strlen(msg)); return -1; } while(0)
    if(!fat32_ready()) PKG_FAIL("no disk to install to");

    char dir[8 + PKG_ID_MAX];                          /* "APPS/<ID>" */
    path_join(dir, "APPS", m.id, 0);
    fat32_mkdir("APPS");                               /* ok if it exists already */
    fat32_mkdir(dir);

    /* write each %%FILE section */
    u32 i = files_offset(data, len);
    while(i < len){
        if(starts(data + i, "%%END")) break;
        if(!starts(data + i, "%%FILE")){
            while(i < len && data[i] != '\n') i++;
            i++;
            continue;
        }
        /* parse "%%FILE <NAME> <LEN>" */
        u32 j = i;
        while(j < len && data[j] != '\n') j++;
        const char *line = data + i + 7;               /* past "%%FILE " */
        const char *lend = data + j;
        char name[16]; int nn = 0;
        while(line < lend && *line == ' ') line++;
        while(line < lend && *line != ' ' && nn < (int)sizeof name - 1) name[nn++] = *line++;
        name[nn] = 0;
        while(line < lend && *line == ' ') line++;
        u32 flen = 0;
        while(line < lend && *line >= '0' && *line <= '9') flen = flen * 10 + (u32)(*line++ - '0');

        u32 body = j + 1;
        if(body + flen > len) PKG_FAIL("package is truncated");

        char fpath[8 + PKG_ID_MAX + 16];
        path_join(fpath, "APPS", m.id, name);
        if(fat32_write_path(fpath, data + body, flen) != 0) PKG_FAIL("could not write to the disk");

        i = body + flen;
        if(i < len && data[i] == '\n') i++;            /* trailing newline */
    }

    /* write the header block as META for later listing */
    char meta_path[8 + PKG_ID_MAX + 8];
    path_join(meta_path, "APPS", m.id, "META");
    u32 hlen = files_offset(data, len);
    if(fat32_write_path(meta_path, data, hlen) != 0) PKG_FAIL("could not write to the disk");

    if(out) *out = m;
    g_changes++;
    return 0;
#undef PKG_FAIL
}

/* ---- streaming install from a FAT file (packages bigger than the kernel
 * heap: the whole-package kmalloc in pkg_install_file could never hold a
 * 238 MB .adp (the heap pool is 96 MB). Pass A validates + security-scans +
 * SHA-verifies section by section with one file buffered at a time; pass B
 * writes the files. Single bundled files over the cap are refused with a
 * clear error instead of an opaque out-of-memory. ---- */
#define PKG_STREAM_MAXFILE (32u * 1024 * 1024)

/* Reads one line (incl. the '\n' when present) at pos into line[]. */
static int stream_read_line(fat32_file_t *f, u32 pos, char *line, u32 cap, u32 *linelen){
    u32 want = cap - 1;
    if(pos + want > f->size) want = f->size - pos;
    int got = fat32_read_at(f, pos, line, want);
    if(got <= 0) return -1;
    for(u32 i = 0; i < (u32)got; i++){
        if(line[i] == '\n'){ *linelen = i + 1; line[i + 1] = 0; return 0; }
    }
    if((u32)got < want){ line[got] = 0; *linelen = (u32)got; return 0; }  /* EOF */
    return -1;
}

/* Parses a "%%FILE <NAME> <LEN> [<sha256>]" line (same rules as walk_files). */
static int stream_parse_file_line(const char *line, u32 linelen,
                                  char *name, u32 namesz, u32 *flen_out,
                                  char *sha_out, int *sn_out){
    u32 lend = linelen;
    while(lend > 0 && (line[lend - 1] == '\n' || line[lend - 1] == '\r')) lend--;
    const char *p = line + 7;                 /* past "%%FILE " */
    const char *e = line + lend;
    while(p < e && *p == ' ') p++;
    u32 nn = 0;
    while(p < e && *p != ' ' && nn < namesz - 1) name[nn++] = *p++;
    name[nn] = 0;
    while(p < e && *p == ' ') p++;
    int have_len = (p < e && *p >= '0' && *p <= '9');
    u32 flen = 0;
    while(p < e && *p >= '0' && *p <= '9') flen = flen * 10 + (u32)(*p++ - '0');
    if(!nn || !have_len) return -1;
    while(p < e && *p == ' ') p++;
    int sn = 0;
    while(p < e && *p != ' ' && *p != '\r' && sn < 64) sha_out[sn++] = *p++;
    sha_out[sn] = 0;
    *flen_out = flen;
    *sn_out = sn;
    return 0;
}

static int pkg_install_stream(fat32_file_t *f, pkg_meta_t *out, char *err, u32 errcap){
    u32 size = f->size;
    char *hbuf = NULL;
    pkg_meta_t m;
    pkg_report_t rep;
    memset(&rep, 0, sizeof rep);
#define SFAIL(msg) do { if(err) field_copy(err, errcap, msg, (u32)strlen(msg)); kfree(hbuf); return -1; } while(0)

    hbuf = kmalloc(256 * 1024);
    if(!hbuf) SFAIL("out of memory");
    u32 hn = size < 256 * 1024 ? size : 256 * 1024;
    if(fat32_read_at(f, 0, hbuf, hn) != (int)hn) SFAIL("cannot read the package file");
    if(pkg_parse_header(hbuf, hn, &m) != 0) SFAIL("not a valid .adp package (bad header)");
    u32 hlen = files_offset(hbuf, hn);
    if(hlen >= hn && size > hn) SFAIL("package header too large");

    console_printf("[pkg] stream: header %u of %u bytes\n", hlen, size);
    char why[64];
    rep.version_ok = version_ok(m.requires, why, sizeof why);
    if(!rep.version_ok) SFAIL(why);
    if(has_sub(m.perms, "storage") || has_sub(m.perms, "network") || has_sub(m.perms, "system"))
        rep.dangerous = 1;

    char line[256];
    char name[16];
    char sha_expected[65];
    /* pass A: validate structure, SHA-256, and the security scan */
    int entry_seen = 0, saw_end = 0;
    u32 nfiles = 0;
    u32 pos = hlen;
    while(pos < size){
        u32 ll;
        if(stream_read_line(f, pos, line, sizeof line, &ll) != 0)
            SFAIL("corrupt package (bad file header)");
        if(starts(line, "%%END")){ saw_end = 1; break; }
        if(!starts(line, "%%FILE")){ pos += ll; continue; }
        u32 flen; int sn;
        if(stream_parse_file_line(line, ll, name, sizeof name, &flen, sha_expected, &sn) != 0)
            SFAIL("corrupt package (bad file header)");
        u32 body = pos + ll;
        if(body > size || flen > size - body) SFAIL("package is truncated");
        if(flen > PKG_STREAM_MAXFILE) SFAIL("a file in the package is too large to install");
        if((nfiles & 127) == 0 && nfiles > 0)
            console_printf("[pkg] passA file %u %s len %u at %u\n", nfiles, name, flen, body);
        char *buf = kmalloc(flen + 1);
        if(!buf) SFAIL("out of memory");
        if(flen && fat32_read_at(f, body, buf, flen) != (int)flen){ kfree(buf); SFAIL("cannot read the package file"); }
        buf[flen] = 0;
        if(sn == 64){
            u8 digest[32];
            sha256(buf, flen, digest);
            static const char hex[] = "0123456789abcdef";
            int bad = 0;
            for(int k = 0; k < 32; k++){
                char c1 = sha_expected[2 * k], c2 = sha_expected[2 * k + 1];
                if(c1 >= 'A' && c1 <= 'Z') c1 = (char)(c1 + 32);
                if(c2 >= 'A' && c2 <= 'Z') c2 = (char)(c2 + 32);
                if(c1 != hex[(digest[k] >> 4) & 0xF] || c2 != hex[digest[k] & 0xF]) bad = 1;
            }
            if(bad){ kfree(buf); SFAIL("corrupt package (SHA-256 mismatch)"); }
        }
        if(strcmp(name, m.entry) == 0) entry_seen = 1;
        scan_body(&rep, &m, buf, flen);
        kfree(buf);
        nfiles++;
        if((nfiles & 127) == 0) console_printf("[pkg] scan %u files, at %u/%u bytes\n", nfiles, pos, size);
        pos = body + flen;
        if(pos < size){
            char c;
            if(fat32_read_at(f, pos, &c, 1) == 1 && c == '\n') pos++;
        }
    }
    if(!saw_end) SFAIL("package is incomplete (no end marker)");
    if(!entry_seen) SFAIL("entry program is missing from the package");
    if(rep.blocking) SFAIL(rep.error[0] ? rep.error : "package blocked by security scan");

    console_printf("[pkg] stream: scan done (%u files), writing\n", nfiles);
    if(!fat32_ready()) SFAIL("no disk to install to");
    char dir[8 + PKG_ID_MAX];
    path_join(dir, "APPS", m.id, 0);
    fat32_mkdir("APPS");
    fat32_mkdir(dir);

    /* pass B: write each file out */
    u32 nwritten = 0;
    pos = hlen;
    while(pos < size){
        u32 ll;
        if(stream_read_line(f, pos, line, sizeof line, &ll) != 0)
            SFAIL("corrupt package (bad file header)");
        if(starts(line, "%%END")) break;
        if(!starts(line, "%%FILE")){ pos += ll; continue; }
        u32 flen; int sn;
        if(stream_parse_file_line(line, ll, name, sizeof name, &flen, sha_expected, &sn) != 0)
            SFAIL("corrupt package (bad file header)");
        u32 body = pos + ll;
        if(body > size || flen > size - body) SFAIL("package is truncated");
        char *buf = kmalloc(flen + 1);
        if(!buf) SFAIL("out of memory");
        if(flen && fat32_read_at(f, body, buf, flen) != (int)flen){ kfree(buf); SFAIL("cannot read the package file"); }
        char fpath[8 + PKG_ID_MAX + 16];
        path_join(fpath, "APPS", m.id, name);
        int wrc = fat32_write_path(fpath, buf, flen);
        kfree(buf);
        if(wrc != 0) SFAIL("could not write to the disk");
        nwritten++;
        if((nwritten & 255) == 0) console_printf("[pkg] write %u files, at %u/%u bytes\n", nwritten, pos, size);
        pos = body + flen;
        if(pos < size){
            char c;
            if(fat32_read_at(f, pos, &c, 1) == 1 && c == '\n') pos++;
        }
    }

    char meta_path[8 + PKG_ID_MAX + 8];
    path_join(meta_path, "APPS", m.id, "META");
    if(fat32_write_path(meta_path, hbuf, hlen) != 0) SFAIL("could not write to the disk");

    kfree(hbuf);
    if(out) *out = m;
    g_changes++;
    return 0;
#undef SFAIL
}

int pkg_install_file(const char *fat_path, pkg_meta_t *out, char *err, u32 errcap){
    if(err && errcap) err[0] = 0;
    fat32_file_t f;
    if(fat32_open(fat_path, &f) != 0){
        if(err) field_copy(err, errcap, "cannot read the package file", 28);
        return -1;
    }
    int rc = pkg_install_stream(&f, out, err, errcap);
    fat32_close(&f);
    return rc;
}

/* ---- HTTP download (a small GET, headers stripped) ---- */

static int http_get(u32 ip, u16 port, const char *path, u8 **body, u32 *blen){
    int sock = tcp_connect(ip, port);
    if(sock < 0) return -1;
    char req[300];
    int n = 0;
    const char *h = "GET ";
    for(const char *s = h; *s; s++) req[n++] = *s;
    for(const char *s = path; *s && n < 250; s++) req[n++] = *s;
    const char *tail = " HTTP/1.0\r\n\r\n";
    for(const char *s = tail; *s; s++) req[n++] = *s;
    if(tcp_send(sock, req, (u32)n) != 0){ tcp_close(sock); return -1; }
    u32 cap = 512 * 1024, len = 0;
    u8 *buf = kmalloc(cap);
    if(!buf){ tcp_close(sock); return -1; }
    for(;;){
        if(len + 1024 > cap){ tcp_close(sock); kfree(buf); return -1; }
        int got = tcp_recv(sock, buf + len, 1024, 3000);
        if(got <= 0) break;
        len += (u32)got;
    }
    tcp_close(sock);
    u32 start = 0;
    for(u32 i = 0; i + 3 < len; i++)
        if(buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n'){ start = i + 4; break; }
    if(start == 0 || buf[9] != '2'){ kfree(buf); return -1; }
    memmove(buf, buf + start, len - start);
    *body = buf;
    *blen = len - start;
    return 0;
}

int pkg_install_url(const char *host, u16 port, const char *path, pkg_meta_t *out, char *err, u32 errcap){
    if(err && errcap) err[0] = 0;
    if(!net_up()){ if(err) field_copy(err, errcap, "no network connection", 21); return -1; }
    u32 ip = 0;
    if(net_resolve(host, &ip, 0, 0) != 0){ if(err) field_copy(err, errcap, "could not resolve host", 22); return -1; }
    u8 *body = 0; u32 blen = 0;
    if(http_get(ip, port ? port : 80, path, &body, &blen) != 0){ if(err) field_copy(err, errcap, "download failed", 15); return -1; }
    int rc = pkg_install((const char *)body, blen, out, err, errcap);
    kfree(body);
    return rc;
}

/* ---- listing ---- */

static pkg_meta_t *g_list;
static int g_list_n, g_list_max;

static void list_cb(const char *name, int is_dir, u32 size){
    (void)size;
    if(!is_dir || g_list_n >= g_list_max) return;
    char meta_path[8 + PKG_ID_MAX + 8];
    path_join(meta_path, "APPS", name, "META");
    u32 sz = 0;
    if(fat32_read_path(meta_path, 0, 0, &sz) != 0) return;
    char *buf = kmalloc(sz + 1);
    if(!buf) return;
    u32 got = 0;
    if(fat32_read_path(meta_path, buf, sz, &got) == 0){
        buf[got] = 0;
        pkg_meta_t m;
        if(pkg_parse_header(buf, got, &m) == 0){
            u8 rgb[3];
            u32 n = 0;
            path_join(meta_path, "APPS", m.id, "COLOR");
            if(fat32_read_path(meta_path, rgb, sizeof rgb, &n) == 0 && n == 3)
                m.color = (u32)rgb[0] << 16 | (u32)rgb[1] << 8 | rgb[2];
            u32 an = 0, asz = 0;
            path_join(meta_path, "APPS", m.id, "ICON");
            if(fat32_read_path(meta_path, 0, 0, &asz) == 0 && asz && asz < PKG_ART_MAX &&
               fat32_read_path(meta_path, m.art, asz, &an) == 0 && an <= asz)
                m.art[an] = 0;
            else m.art[0] = 0;
            g_list[g_list_n++] = m;
        }
    }
    kfree(buf);
}

u32 pkg_color(const pkg_meta_t *m){
    if(m->color) return m->color;
    static const u32 colours[8] = { 0x2FA37A, 0x3B7DD8, 0x8A5CF0, 0xD9772F, 0xCF4C75, 0x2A93AD, 0xA98032, 0x5666CC };
    u32 h = 0;
    for(const char *p = m->id; *p; p++) h = h * 31u + (u8)*p;
    return colours[h % 8];
}

void pkg_set_color(const char *id, u32 rgb){
    char path[8 + PKG_ID_MAX + 8];
    u8 b[3] = { (u8)(rgb >> 16), (u8)(rgb >> 8), (u8)rgb };
    path_join(path, "APPS", id, "COLOR");
    if(fat32_write_path(path, b, sizeof b) == 0) g_changes++;
}

int pkg_list(pkg_meta_t *out, int max){
    g_list = out; g_list_n = 0; g_list_max = max;
    fat32_list_path("APPS", list_cb);                 /* missing dir -> 0 apps */
    return g_list_n;
}

static char (*g_av)[16];
static int g_av_n, g_av_max;

static void avail_cb(const char *name, int is_dir, u32 size){
    (void)size;
    if(is_dir || g_av_n >= g_av_max) return;
    int L = (int)strlen(name);
    if(L > 4 && strcmp(name + L - 4, ".ADP") == 0){
        u32 c = L < 15 ? (u32)L : 15;
        memcpy(g_av[g_av_n], name, c);
        g_av[g_av_n][c] = 0;
        g_av_n++;
    }
}

int pkg_available(char names[][16], int max){
    g_av = names; g_av_n = 0; g_av_max = max;
    fat32_list_path("", avail_cb);
    return g_av_n;
}

/* ---- entry path / installed / remove ---- */

int pkg_entry_path(const char *id, char *out, u32 n){
    char meta_path[8 + PKG_ID_MAX + 8];
    path_join(meta_path, "APPS", id, "META");
    u32 sz = 0;
    if(fat32_read_path(meta_path, 0, 0, &sz) != 0) return -1;
    char *buf = kmalloc(sz + 1);
    if(!buf) return -1;
    u32 got = 0;
    pkg_meta_t m;
    int rc = -1;
    if(fat32_read_path(meta_path, buf, sz, &got) == 0){
        buf[got] = 0;
        if(pkg_parse_header(buf, got, &m) == 0){
            char p[8 + PKG_ID_MAX + 16];
            path_join(p, "APPS", id, m.entry);
            u32 pl = (u32)strlen(p);
            if(pl < n){ memcpy(out, p, pl + 1); rc = 0; }
        }
    }
    kfree(buf);
    return rc;
}

int pkg_installed(const char *id){
    char meta_path[8 + PKG_ID_MAX + 8];
    path_join(meta_path, "APPS", id, "META");
    u32 sz = 0;
    return fat32_read_path(meta_path, 0, 0, &sz) == 0;
}

/* Collect the files inside /APPS/<ID> first, then delete them (deleting during
 * a directory scan would disturb it). */
static char g_rm_files[16][16];
static int g_rm_n;
static void rm_cb(const char *name, int is_dir, u32 size){
    (void)is_dir; (void)size;
    if(g_rm_n >= 16) return;
    u32 c = (u32)strlen(name); if(c > 15) c = 15;
    memcpy(g_rm_files[g_rm_n], name, c);
    g_rm_files[g_rm_n][c] = 0;
    g_rm_n++;
}

int pkg_remove(const char *id){
    char base[8 + PKG_ID_MAX];
    path_join(base, "APPS", id, 0);
    g_rm_n = 0;
    fat32_list_path(base, rm_cb);
    for(int i = 0; i < g_rm_n; i++){
        char fpath[8 + PKG_ID_MAX + 16];
        path_join(fpath, "APPS", id, g_rm_files[i]);
        fat32_delete_path(fpath);
    }
    fat32_delete_path(base);
    g_changes++;
    return 0;
}
