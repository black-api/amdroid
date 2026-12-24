/* mesh.c - load real mesh files for Fuss programs (Bender's loader).
 *
 * mesh_load(path) reads a standard 3D mesh file from the disk root and
 * keeps it here; mesh_nv()/mesh_nt() say how big it is, mesh_v(i, c) and
 * mesh_t(i, c) read vertex components (0=x 1=y 2=z) and triangle corners
 * (0,1,2 = vertex indices). A program turns those into its own arrays and
 * draws them however it likes (Bender draws with m3d_tri).
 *
 * Formats, the standard ones the world exports:
 *   .obj        Wavefront OBJ (the v/f subset every exporter writes)
 *   .gltf/.glb  glTF 2.0 - JSON accessors over one .bin buffer (external
 *               file or base64 data URI), or a binary .glb container
 *   .fbx        ASCII FBX, and binary FBX (uncompressed arrays and the
 *               usual zlib-compressed ones, via amd_zlib_inflate)
 * Positions and triangle indices are what comes out; materials, skins and
 * animation tracks are not - those live in the editor, not the viewport.
 *
 * File names are Am-Droid 8.3 names on the disk root ("MODEL.OBJ"); a
 * .gltf's external .bin is read from the same place. Meshes are merged:
 * every primitive/geometry in the file becomes one mesh, indices offset.
 */
#include "fuss_int.h"
#include "amdroid/heap.h"
#include "amdroid/fat32.h"
#include "amdroid/kmath.h"
#include <string.h>

extern u32 amd_zlib_inflate(const u8 *src, u32 n, u8 *out, u32 out_cap); /* web/image.c */

static float *verts;
static int *tris;
static u32 nv, nt, vcap, tcap;
static void *owner;
static int owned;
static char errmsg[96] = "";

static void set_err(const char *s){
    u32 i = 0;
    while(s[i] && i < sizeof errmsg - 1){ errmsg[i] = s[i]; i++; }
    errmsg[i] = 0;
}

static void mesh_free(void){
    if(verts) kfree(verts);
    if(tris) kfree(tris);
    verts = 0; tris = 0; nv = nt = vcap = tcap = 0;
}
void mesh_release(void *o){
    if(owned && owner == o){ mesh_free(); owned = 0; }
}
static void claim(void){
    void *cur = (void *)fz_task_cur;
    if(owned && owner != cur){ mesh_free(); owned = 0; }
    owner = cur; owned = 1;
}

static int push_vert(double x, double y, double z){
    if(nv >= vcap){
        u32 nc = vcap ? vcap * 2 : 1024;
        float *nv2 = krealloc(verts, (size_t)nc * 3 * sizeof(float));
        if(!nv2) return 0;
        verts = nv2; vcap = nc;
    }
    verts[nv * 3 + 0] = (float)x;
    verts[nv * 3 + 1] = (float)y;
    verts[nv * 3 + 2] = (float)z;
    nv++;
    return 1;
}
static int push_tri(int a, int b, int c){
    if(a < 0 || b < 0 || c < 0 || (u32)a >= nv || (u32)b >= nv || (u32)c >= nv) return 0;
    if(nt >= tcap){
        u32 nc = tcap ? tcap * 2 : 1024;
        int *nt2 = krealloc(tris, (size_t)nc * 3 * sizeof(int));
        if(!nt2) return 0;
        tris = nt2; tcap = nc;
    }
    tris[nt * 3 + 0] = a; tris[nt * 3 + 1] = b; tris[nt * 3 + 2] = c;
    nt++;
    return 1;
}

/* ---------- reading a whole file ---------- */
static u8 *read_whole(const char *path, u32 *out_len){
    char canon[80];
    const char *p = path;
    if(fz_canon_path(path, canon, sizeof canon)) p = canon;
    u32 size = 0;
    if(fat32_read_path(p, NULL, 0, &size) != 0) return 0;
    u8 *buf = kmalloc((size_t)size + 1);
    if(!buf) return 0;
    u32 got = 0;
    if(size && fat32_read_path(p, buf, size, &got) != 0){ kfree(buf); return 0; }
    buf[got] = 0;
    *out_len = got;
    return buf;
}
static int ends_with(const char *s, const char *suf){
    u32 a = (u32)strlen(s), b = (u32)strlen(suf);
    if(a < b) return 0;
    s += a - b;
    while(*s){
        char c = *s++, d = *suf++;
        if(c >= 'a' && c <= 'z') c = (char)(c - 32);
        if(d >= 'a' && d <= 'z') d = (char)(d - 32);
        if(c != d) return 0;
    }
    return 1;
}
static u16 rd16(const u8 *p){ return (u16)(p[0] | (p[1] << 8)); }
static u32 rd32(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 rd64(const u8 *p){ return (u64)rd32(p) | ((u64)rd32(p + 4) << 32); }

/* ---------- Wavefront OBJ ---------- */
static int parse_obj(const char *text){
    const char *p = text;
    int poly[512];
    while(*p){
        if(p[0] == 'v' && (p[1] == ' ' || p[1] == '\t')){
            double v[3]; const char *q = p + 1;
            for(int i = 0; i < 3; i++){
                while(*q == ' ' || *q == '\t') q++;
                if(!kstrtod(q, &v[i], &q)) v[i] = 0;
            }
            if(!push_vert(v[0], v[1], v[2])){ set_err("out of memory (verts)"); return 0; }
        } else if(p[0] == 'f' && (p[1] == ' ' || p[1] == '\t')){
            const char *q = p + 1;
            int np = 0;
            while(*q && *q != '\n'){
                while(*q == ' ' || *q == '\t' || *q == '\r') q++;
                if(!*q || *q == '\n') break;
                int neg = 0, val = 0, any = 0;
                if(*q == '-'){ neg = 1; q++; }
                while(*q >= '0' && *q <= '9'){ any = 1; val = val * 10 + (*q++ - '0'); }
                while(*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r') q++;
                if(!any) continue;
                int idx = neg ? (int)nv - val : val - 1;
                if(np < 512) poly[np++] = idx;
            }
            for(int i = 1; i + 1 < np; i++) push_tri(poly[0], poly[i], poly[i + 1]);
        }
        while(*p && *p != '\n') p++;
        if(*p == '\n') p++;
    }
    return 1;
}

/* ---------- small JSON helpers (bounded ranges) ---------- */
typedef struct { const char *s, *e; } Range;   /* [s, e) */
static const char *find_in(Range r, const char *needle){
    u32 nl = (u32)strlen(needle);
    if((u32)(r.e - r.s) < nl) return 0;
    for(const char *p = r.s; p + nl <= r.e; p++)
        if(!memcmp(p, needle, nl)) return p;
    return 0;
}
static int jget_int(Range r, const char *key, int dflt){
    const char *p = find_in(r, key);
    if(!p) return dflt;
    p += strlen(key);
    while(*p == ' ' || *p == ':' || *p == '\t') p++;
    int neg = 0, v = 0, any = 0;
    if(*p == '-'){ neg = 1; p++; }
    while(*p >= '0' && *p <= '9'){ any = 1; v = v * 10 + (*p++ - '0'); }
    return any ? (neg ? -v : v) : dflt;
}
static int jget_str(Range r, const char *key, char *out, u32 cap){
    const char *p = find_in(r, key);
    if(!p) return 0;
    p += strlen(key);
    while(*p == ' ' || *p == ':' || *p == '\t') p++;
    if(*p != '"') return 0;
    p++;
    u32 i = 0;
    while(*p && *p != '"' && i + 1 < cap){
        if(*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = 0;
    return 1;
}
/* call cb for each {...} object inside the array that follows "key" [...] */
static void jobjects(Range root, const char *key,
                     void (*cb)(Range obj, void *ctx), void *ctx){
    const char *p = find_in(root, key);
    if(!p) return;
    p += strlen(key);
    while(p < root.e && *p != '[') p++;
    if(p >= root.e) return;
    p++;
    while(p < root.e){
        while(p < root.e && *p != '{' && *p != ']') p++;
        if(p >= root.e || *p == ']') return;
        const char *s = p;
        int depth = 0, instr = 0;
        while(p < root.e){
            char c = *p;
            if(instr){ if(c == '\\') p++; else if(c == '"') instr = 0; }
            else if(c == '"') instr = 1;
            else if(c == '{' || c == '[') depth++;
            else if(c == '}' || c == ']'){ depth--; if(depth == 0){ p++; break; } }
            p++;
        }
        Range obj = { s, p };
        cb(obj, ctx);
    }
}

/* ---------- glTF ---------- */
#define MAXACC 1024
#define MAXBV 1024
#define MAXBUF 8
typedef struct { int bv, off, comp, count; } Acc;
typedef struct { int buf, off, len, stride; } BVw;
typedef struct { char uri[160]; int has; u8 *data; u32 len; int borrowed; } BufSlot;
static Acc accs[MAXACC]; static int nacc;
static BVw bvs[MAXBV]; static int nbv;
static BufSlot bufs[MAXBUF]; static int nbuf;
static const u8 *glb_bin; static u32 glb_bin_len;

static void acc_cb(Range o, void *ctx){
    (void)ctx;
    if(nacc >= MAXACC) return;
    Acc *a = &accs[nacc++];
    a->bv = jget_int(o, "\"bufferView\"", -1);
    a->off = jget_int(o, "\"byteOffset\"", 0);
    a->comp = jget_int(o, "\"componentType\"", 5126);
    a->count = jget_int(o, "\"count\"", 0);
}
static void bv_cb(Range o, void *ctx){
    (void)ctx;
    if(nbv >= MAXBV) return;
    BVw *v = &bvs[nbv++];
    v->buf = jget_int(o, "\"buffer\"", 0);
    v->off = jget_int(o, "\"byteOffset\"", 0);
    v->len = jget_int(o, "\"byteLength\"", 0);
    v->stride = jget_int(o, "\"byteStride\"", 0);
}
static void buf_cb(Range o, void *ctx){
    (void)ctx;
    if(nbuf >= MAXBUF) return;
    BufSlot *b = &bufs[nbuf++];
    memset(b, 0, sizeof *b);
    b->has = jget_str(o, "\"uri\"", b->uri, sizeof b->uri);
}
static int b64v(char c){
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '+') return 62;
    if(c == '/') return 63;
    return -1;
}
static u8 *b64_decode(const char *s, u32 *out_len){
    u32 cap = (u32)strlen(s) * 3 / 4 + 4;
    u8 *out = kmalloc(cap);
    if(!out) return 0;
    int acc = 0, nbits = 0; u32 n = 0;
    for(const char *p = s; *p; p++){
        int v = b64v(*p);
        if(v < 0) continue;
        acc = (acc << 6) | v; nbits += 6;
        if(nbits >= 8){ nbits -= 8; out[n++] = (u8)((acc >> nbits) & 255); }
    }
    *out_len = n;
    return out;
}
static int load_buffer(int idx, const char *dir){
    if(idx < 0 || idx >= nbuf) return 0;
    BufSlot *b = &bufs[idx];
    if(b->data) return 1;
    if(!b->has){                                   /* a .glb's BIN chunk */
        if(glb_bin){ b->data = (u8 *)glb_bin; b->len = glb_bin_len; b->borrowed = 1; return 1; }
        return 0;
    }
    if(!strncmp(b->uri, "data:", 5)){
        const char *comma = strchr(b->uri, ',');
        if(!comma) return 0;
        b->data = b64_decode(comma + 1, &b->len);
        return b->data != 0;
    }
    char path[200];
    u32 i = 0;
    while(dir && dir[i] && i + 1 < sizeof path){ path[i] = dir[i]; i++; }
    u32 j = 0;
    while(b->uri[j] && i + 1 < sizeof path) path[i++] = b->uri[j++];
    path[i] = 0;
    b->data = read_whole(path, &b->len);
    return b->data != 0;
}
static int comp_size(int comp){
    switch(comp){
    case 5121: case 5120: return 1;
    case 5123: case 5122: return 2;
    case 5125: case 5126: return 4;
    default: return 4;
    }
}
static double read_comp(const u8 *p, int comp){
    switch(comp){
    case 5126: { float f; memcpy(&f, p, 4); return f; }
    case 5125: return (double)rd32(p);
    case 5123: return (double)rd16(p);
    case 5122: { i16 v = (i16)rd16(p); return v / 32767.0; }
    case 5121: return p[0] / 255.0;
    case 5120: return (i8)p[0] / 127.0;
    default: return 0;
    }
}
static u32 read_index(const u8 *p, int comp){
    switch(comp){
    case 5125: return rd32(p);
    case 5123: return rd16(p);
    case 5127: return rd32(p);
    default: return p[0];
    }
}
struct primctx { const char *dir; int failed; };
static void prim_cb(Range o, void *ctxv){
    struct primctx *ctx = ctxv;
    int posi = jget_int(o, "\"POSITION\"", -1);
    if(posi < 0 || posi >= nacc) return;
    Acc *pa = &accs[posi];
    if(pa->bv < 0 || pa->bv >= nbv){ ctx->failed = 1; return; }
    BVw *pv = &bvs[pa->bv];
    if(!load_buffer(pv->buf, ctx->dir)){ ctx->failed = 1; return; }
    BufSlot *pb = &bufs[pv->buf];
    int cs = comp_size(pa->comp);
    u32 stride = pv->stride ? (u32)pv->stride : (u32)cs * 3;
    u32 base = nv;
    for(int i = 0; i < pa->count; i++){
        u32 off = (u32)(pv->off + pa->off) + (u32)i * stride;
        if(off + (u32)cs * 3 > pb->len) break;
        if(!push_vert(read_comp(pb->data + off, pa->comp),
                      read_comp(pb->data + off + cs, pa->comp),
                      read_comp(pb->data + off + 2 * cs, pa->comp))){ ctx->failed = 1; return; }
    }
    int idx = jget_int(o, "\"indices\"", -1);
    if(idx >= 0 && idx < nacc){
        Acc *ia = &accs[idx];
        if(ia->bv >= 0 && ia->bv < nbv){
            BVw *iv = &bvs[ia->bv];
            if(load_buffer(iv->buf, ctx->dir)){
                BufSlot *ib = &bufs[iv->buf];
                u32 isz = comp_size(ia->comp);
                u32 istride = iv->stride ? (u32)iv->stride : isz;
                for(int i = 0; i + 2 < ia->count; i += 3){
                    u32 o0 = (u32)(iv->off + ia->off) + (u32)i * istride;
                    u32 o1 = (u32)(iv->off + ia->off) + (u32)(i + 1) * istride;
                    u32 o2 = (u32)(iv->off + ia->off) + (u32)(i + 2) * istride;
                    if(o2 + isz > ib->len) break;
                    push_tri((int)(base + read_index(ib->data + o0, ia->comp)),
                             (int)(base + read_index(ib->data + o1, ia->comp)),
                             (int)(base + read_index(ib->data + o2, ia->comp)));
                }
                return;
            }
        }
        ctx->failed = 1;
        return;
    }
    for(u32 i = 0; i + 2 < nv - base; i += 3)
        push_tri((int)(base + i), (int)(base + i + 1), (int)(base + i + 2));
}
static int parse_gltf_json(const char *json, const char *dir){
    Range root = { json, json + strlen(json) };
    nacc = nbv = nbuf = 0;
    memset(bufs, 0, sizeof bufs);
    jobjects(root, "\"accessors\"", acc_cb, 0);
    jobjects(root, "\"bufferViews\"", bv_cb, 0);
    jobjects(root, "\"buffers\"", buf_cb, 0);
    if(!nacc){ set_err("glTF has no accessors"); return 0; }
    struct primctx ctx = { dir, 0 };
    jobjects(root, "\"primitives\"", prim_cb, &ctx);
    for(int i = 0; i < nbuf; i++) if(bufs[i].data && !bufs[i].borrowed) kfree(bufs[i].data);
    if(ctx.failed && nt == 0){ set_err("glTF buffer read failed"); return 0; }
    return nt > 0;
}

/* ---------- FBX (ASCII) ---------- */
static const char *skip_to(const char *p, char c){
    while(*p && *p != c) p++;
    return p;
}
static int parse_fbx_ascii(const char *text){
    const char *p = text;
    u32 bases[64]; int nb = 0;
    while((p = strstr(p, "Vertices:")) != 0){
        p = skip_to(p, '{');
        if(!*p) break;
        p++;
        u32 base = nv; u32 got = 0;
        double v[3];
        for(int i = 0; i < 3; i++) v[i] = 0;
        while(*p && *p != '}'){
            while(*p && *p != '}' && !((*p >= '0' && *p <= '9') || *p == '-' || *p == '+')) p++;
            if(*p == '}') break;
            const char *e;
            double d;
            if(!kstrtod(p, &d, &e)){ p++; continue; }
            p = e;
            v[got % 3] = d;
            if(++got % 3 == 0) push_vert(v[0], v[1], v[2]);
        }
        if(nb < 64) bases[nb++] = base;
        p++;
    }
    p = text;
    int gi = 0;
    while((p = strstr(p, "PolygonVertexIndex:")) != 0){
        p = skip_to(p, '{');
        if(!*p) break;
        p++;
        u32 base = gi < nb ? bases[gi] : 0;
        gi++;
        int poly[64]; int np = 0;
        while(*p && *p != '}'){
            while(*p && *p != '}' && !((*p >= '0' && *p <= '9') || *p == '-')) p++;
            if(*p == '}') break;
            int neg = 0, val = 0;
            if(*p == '-'){ neg = 1; p++; }
            while(*p >= '0' && *p <= '9') val = val * 10 + (*p++ - '0');
            int idx = neg ? val - 1 : val;   /* stored end value is ~index (signed) */
            if(idx >= 0 && np < 64) poly[np++] = (int)(base + (u32)idx);
            if(neg){
                for(int i = 1; i + 1 < np; i++) push_tri(poly[0], poly[i], poly[i + 1]);
                np = 0;
            }
        }
        p++;
    }
    return nt > 0;
}

/* ---------- FBX (binary) ---------- */
typedef struct { const u8 *buf; u32 len; u32 version; int failed; u32 bases[64]; int nb; } FbxBin;
static void fbx_node(FbxBin *fb, u32 start, u32 end);
static void fbx_array(FbxBin *fb, const u8 *p, u32 bytes, char type, int is_poly){
    if(bytes < 12) return;
    u32 count = rd32(p), enc = rd32(p + 4), clen = rd32(p + 8);
    if(clen + 12 > bytes) return;
    const u8 *data = p + 12;
    u8 *tmp = 0;
    int esz = (type == 'd' || type == 'l') ? 8 : (type == 'i' || type == 'f') ? 4 : 1;
    u32 need = count * (u32)esz;
    if(enc == 1){
        tmp = kmalloc(need ? need : 1);
        if(!tmp){ fb->failed = 1; return; }
        if(amd_zlib_inflate(data, clen, tmp, need) == (u32)-1){ kfree(tmp); fb->failed = 1; return; }
        data = tmp;
    }
    if(!is_poly){
        u32 base = nv;
        if(fb->nb < 64) fb->bases[fb->nb++] = base;
        for(u32 i = 0; i + 2 < count; i += 3){
            double x, y, z;
            if(type == 'd'){ memcpy(&x, data + i * 8, 8); memcpy(&y, data + (i + 1) * 8, 8); memcpy(&z, data + (i + 2) * 8, 8); }
            else if(type == 'f'){ float a, b, c; memcpy(&a, data + i * 4, 4); memcpy(&b, data + (i + 1) * 4, 4); memcpy(&c, data + (i + 2) * 4, 4); x = a; y = b; z = c; }
            else { x = y = z = 0; }
            if(!push_vert(x, y, z)) fb->failed = 1;
        }
    } else {
        u32 base = fb->nb ? fb->bases[0] : 0;
        /* polygons arrive Geometry by Geometry; use the newest base and let
         * the order line up (Vertices node precedes its PolygonVertexIndex) */
        static int poly[64];
        int np = 0;
        for(u32 i = 0; i < count; i++){
            u64 raw;
            if(type == 'i') raw = rd32(data + i * 4);
            else if(type == 'l') raw = rd64(data + i * 8);
            else continue;
            i64 sv = (i64)raw;
            if(sv < 0){
                u32 idx = (u32)~sv;
                if(np < 64) poly[np++] = (int)(base + idx);
                for(int k = 1; k + 1 < np; k++) push_tri(poly[0], poly[k], poly[k + 1]);
                np = 0;
            } else if(np < 64) poly[np++] = (int)(base + (u32)sv);
        }
        /* consume bases up to the one after this geometry if counts line up;
         * keeping bases[0] is wrong for multi-geometry files, so shift them */
        if(fb->nb > 1){
            memmove(fb->bases, fb->bases + 1, sizeof(u32) * (u32)(fb->nb - 1));
            fb->nb--;
        }
    }
    if(tmp) kfree(tmp);
}
static void fbx_node(FbxBin *fb, u32 start, u32 end){
    int wide = fb->version >= 7500;
    u32 hdr = wide ? 25 : 13;
    u32 p = start;
    while(p + hdr <= end){
        u64 endOff, pc, pb;
        if(wide){ endOff = rd64(fb->buf + p); pc = rd64(fb->buf + p + 8); pb = rd64(fb->buf + p + 16); }
        else { endOff = rd32(fb->buf + p); pc = rd32(fb->buf + p + 4); pb = rd32(fb->buf + p + 8); }
        if(endOff == 0 || endOff > fb->len) break;
        u32 nl = fb->buf[p + (wide ? 24 : 12)];
        const u8 *name = fb->buf + p + hdr;
        u32 props = p + hdr + nl;
        u32 props_end = (u32)(props + pb);
        char nm[40];
        u32 cpl = nl < sizeof nm - 1 ? nl : sizeof nm - 1;
        memcpy(nm, name, cpl); nm[cpl] = 0;
        int is_v = !strcmp(nm, "Vertices");
        int is_p = !strcmp(nm, "PolygonVertexIndex");
        if((is_v || is_p) && pc >= 1 && props_end <= (u32)endOff && props < fb->len){
            char type = (char)fb->buf[props];
            if(type == 'd' || type == 'f' || type == 'i' || type == 'l')
                fbx_array(fb, fb->buf + props + 1, (u32)pb - 1, type, is_p);
        }
        if(props_end + hdr <= (u32)endOff && (u32)endOff <= fb->len && endOff > props_end)
            fbx_node(fb, props_end, (u32)endOff);
        p = (u32)endOff;
    }
}
static int parse_fbx_bin(const u8 *buf, u32 len, u32 version){
    FbxBin fb = { buf, len, version, 0, { 0 }, 0 };
    u32 off = 27 + 4;
    if(off > len){ set_err("FBX too small"); return 0; }
    fbx_node(&fb, off, len);
    if(fb.failed && nt == 0){ set_err("FBX array decode failed"); return 0; }
    return nt > 0;
}

/* ---------- the loader ---------- */
static const char *dir_of(const char *path){
    const char *s = strrchr(path, '/');
    (void)s;
    return 0;   /* everything Bender loads lives on the disk root */
}
static int load_mesh(const char *path){
    mesh_free();
    errmsg[0] = 0;
    glb_bin = 0; glb_bin_len = 0;
    u32 len = 0;
    u8 *buf = read_whole(path, &len);
    if(!buf){ set_err("cannot read the file"); return 0; }
    int ok = 0;
    if(len >= 4 && !memcmp(buf, "glTF", 4)){                  /* binary glTF */
        if(len < 20){ set_err("GLB too small"); kfree(buf); return 0; }
        u32 jlen = rd32(buf + 12);
        if(20 + jlen > len){ set_err("GLB JSON truncated"); kfree(buf); return 0; }
        char *json = kmalloc((size_t)jlen + 1);
        if(!json){ kfree(buf); set_err("out of memory"); return 0; }
        memcpy(json, buf + 20, jlen); json[jlen] = 0;
        u32 boff = 20 + jlen;
        if(boff + 8 <= len){
            u32 bl = rd32(buf + boff);
            if(boff + 8 + bl <= len){ glb_bin = buf + boff + 8; glb_bin_len = bl; }
        }
        ok = parse_gltf_json(json, dir_of(path));
        kfree(json);
    } else if(len >= 7 && !memcmp(buf, "Kaydara", 7)){        /* binary FBX */
        u32 version = len >= 31 ? rd32(buf + 27) : 0;
        ok = parse_fbx_bin(buf, len, version);
        if(!ok && !errmsg[0]) set_err("no mesh found in the FBX");
    } else if(ends_with(path, ".FBX")){                       /* ASCII FBX */
        ok = parse_fbx_ascii((const char *)buf);
        if(!ok) set_err("no mesh found in the FBX");
    } else if(ends_with(path, ".GLTF") || ends_with(path, ".GLB")){
        ok = parse_gltf_json((const char *)buf, dir_of(path));
        if(!ok && !errmsg[0]) set_err("no mesh found in the glTF");
    } else if(ends_with(path, ".OBJ")){
        ok = parse_obj((const char *)buf);
        if(!ok && !errmsg[0]) set_err("no mesh found in the OBJ");
    } else {            /* unknown suffix: sniff like Bender would */
        if(strstr((const char *)buf, "Vertices:") && strstr((const char *)buf, "PolygonVertexIndex:"))
            ok = parse_fbx_ascii((const char *)buf);
        else ok = parse_obj((const char *)buf);
        if(!ok && !errmsg[0]) set_err("no triangles found (OBJ/glTF/FBX?)");
    }
    kfree(buf);
    if(!nv || !nt){
        if(!errmsg[0]) set_err("no triangles found");
        return 0;
    }
    return ok;
}

#define BI(name) static Val bi_##name(Val *a, int n)
#define UNUSED_ARGS (void)a; (void)n
BI(mesh_load){
    UNUSED_ARGS; claim();
    if(a[0].t != V_STR) fz_die("mesh_load() expects a string");
    return fz_bool(load_mesh(a[0].s));
}
BI(mesh_nv){ UNUSED_ARGS; claim(); return fz_num((double)nv); }
BI(mesh_nt){ UNUSED_ARGS; claim(); return fz_num((double)nt); }
BI(mesh_v){
    UNUSED_ARGS; claim();
    int i = (int)fz_numof(a[0]), c = (int)fz_numof(a[1]);
    if(i < 0 || (u32)i >= nv || c < 0 || c > 2) return fz_num(0);
    return fz_num(verts[i * 3 + c]);
}
BI(mesh_t){
    UNUSED_ARGS; claim();
    int i = (int)fz_numof(a[0]), c = (int)fz_numof(a[1]);
    if(i < 0 || (u32)i >= nt || c < 0 || c > 2) return fz_num(0);
    return fz_num(tris[i * 3 + c]);
}
BI(mesh_msg){ UNUSED_ARGS; claim(); return fz_strv(fz_strdup(errmsg)); }

const BDef mesh_defs[] = {
    { "mesh_load", 1, bi_mesh_load }, { "mesh_nv", 0, bi_mesh_nv },
    { "mesh_nt", 0, bi_mesh_nt }, { "mesh_v", 2, bi_mesh_v },
    { "mesh_t", 2, bi_mesh_t }, { "mesh_msg", 0, bi_mesh_msg },
};
const int mesh_ndefs = (int)(sizeof mesh_defs / sizeof mesh_defs[0]);
