/* Screenshots. The GUI draws one whole frame without the pointer, and that frame is written
 * as a PNG. The compression is deflate with the fixed codes and a small match finder, so the
 * file is short: writing it to the disk is the slow part. */
#include "amdroid/screenshot.h"
#include "amdroid/fb.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "string.h"

static u64 due = 0;

void shot_request(u32 delay_ticks){ due = timer_ticks() + delay_ticks + 1; }

int shot_due(u64 now){
    if(!due || now < due) return 0;
    due = 0;
    return 1;
}

/* ---- deflate, fixed Huffman codes ---- */
typedef struct { u8 *p; u32 n, bits; int nbits; } out_t;

static void put_bits(out_t *o, u32 v, int n){           /* least significant bit first */
    o->bits |= v << o->nbits;
    o->nbits += n;
    while(o->nbits >= 8){ o->p[o->n++] = (u8)o->bits; o->bits >>= 8; o->nbits -= 8; }
}
static void put_code(out_t *o, u32 code, int n){        /* Huffman codes go in reversed */
    u32 r = 0;
    for(int i = 0; i < n; i++) r |= ((code >> i) & 1) << (n - 1 - i);
    put_bits(o, r, n);
}
static void put_symbol(out_t *o, u32 s){
    if(s < 144) put_code(o, 0x30 + s, 8);
    else if(s < 256) put_code(o, 0x190 + s - 144, 9);
    else if(s < 280) put_code(o, s - 256, 7);
    else put_code(o, 0xC0 + s - 280, 8);
}

static const u16 len_base[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const u8  len_extra[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const u16 dist_base[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const u8  dist_extra[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

static void put_match(out_t *o, u32 len, u32 dist){
    int i = 28;
    while(len_base[i] > len) i--;
    put_symbol(o, 257 + (u32)i);
    put_bits(o, len - len_base[i], len_extra[i]);
    int d = 29;
    while(dist_base[d] > dist) d--;
    put_code(o, (u32)d, 5);
    put_bits(o, dist - dist_base[d], dist_extra[d]);
}

static u32 run(const u8 *s, u32 at, u32 n, u32 dist){
    if(at < dist) return 0;
    u32 l = 0, max = n - at < 258 ? n - at : 258;
    while(l < max && s[at + l] == s[at + l - dist]) l++;
    return l;
}

/* Matches are looked for in a few likely places: the pixel to the left, the row above, and
 * the last few places the same three bytes were seen. */
#define HASH_N 32768
#define TRIES  16
static u32 hash3(const u8 *p){ return ((u32)p[0] * 2654435u ^ (u32)p[1] * 40503u ^ (u32)p[2] * 2246822u) >> 7 & (HASH_N - 1); }

static int deflate(out_t *o, const u8 *s, u32 n, u32 row){
    u32 *head = kmalloc(HASH_N * 4), *prev = kmalloc(32768 * 4);       /* positions + 1; 0 = none */
    if(!head || !prev){ if(head) kfree(head); if(prev) kfree(prev); return -1; }
    memset(head, 0, HASH_N * 4);
    memset(prev, 0, 32768 * 4);
    put_bits(o, 1, 1);                       /* the last block */
    put_bits(o, 1, 2);                       /* fixed codes */
    u32 seen = 0;                            /* positions entered into the table so far */
    for(u32 at = 0; at < n; ){
        u32 len = run(s, at, n, 3), dist = 3, l;
        if(row <= 32768 && (l = run(s, at, n, row)) > len){ len = l; dist = row; }
        if(at + 3 <= n){
            u32 c = head[hash3(s + at)];
            for(int k = 0; c && k < TRIES && len < 258; k++){
                u32 d = at - (c - 1);
                if(!d || d > 32768) break;
                if((l = run(s, at, n, d)) > len){ len = l; dist = d; }
                u32 next = prev[(c - 1) & 32767];
                if(next >= c) break;
                c = next;
            }
        }
        if(len >= 3 && !(len == 3 && dist > 4096)) put_match(o, len, dist);
        else { len = 1; put_symbol(o, s[at]); }
        at += len;
        for(; seen < at && seen + 3 <= n; seen++){
            u32 h = hash3(s + seen);
            prev[seen & 32767] = head[h];
            head[h] = seen + 1;
        }
    }
    put_symbol(o, 256);
    if(o->nbits) put_bits(o, 0, 8 - o->nbits);
    kfree(head);
    kfree(prev);
    return 0;
}

/* ---- PNG ---- */
static void be32_put(u8 *p, u32 v){ p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

static u32 crc32_of(const u8 *p, u32 n){
    u32 c = 0xFFFFFFFFu;
    while(n--){
        c ^= *p++;
        for(int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* the data is already in place at p + 8; returns the whole chunk's size */
static u32 chunk(u8 *p, const char *type, u32 len){
    be32_put(p, len);
    memcpy(p + 4, type, 4);
    be32_put(p + 8 + len, crc32_of(p + 4, len + 4));
    return len + 12;
}

static u8 *make_png(u32 *size){
    const u32 *px = fb_backbuffer();
    u32 w = fb_width(), h = fb_height();
    if(!px || !w || !h) return NULL;
    u32 row = 1 + 3 * w, raw_n = row * h;
    u8 *raw = kmalloc(raw_n);
    u8 *png = kmalloc(raw_n + raw_n / 8 + 1024);          /* a literal costs at most 9 bits */
    if(!raw || !png){ if(raw) kfree(raw); if(png) kfree(png); return NULL; }
    u32 a = 1, b = 0;                                     /* adler32 of the raw rows */
    for(u32 y = 0, i = 0; y < h; y++){
        raw[i++] = 0;                                     /* filter: none */
        for(u32 x = 0; x < w; x++){
            u32 c = px[y * w + x];
            raw[i++] = (u8)(c >> 16); raw[i++] = (u8)(c >> 8); raw[i++] = (u8)c;
        }
        for(u32 k = i - row; k < i; k++){ a = (a + raw[k]) % 65521; b = (b + a) % 65521; }
    }

    static const u8 sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    memcpy(png, sig, 8);
    u32 n = 8;
    u8 *d = png + n + 8;
    be32_put(d, w); be32_put(d + 4, h);
    d[8] = 8; d[9] = 2; d[10] = d[11] = d[12] = 0;        /* 8 bit RGB */
    n += chunk(png + n, "IHDR", 13);

    out_t o = { png + n + 8, 0, 0, 0 };
    o.p[o.n++] = 0x78; o.p[o.n++] = 0x01;                 /* zlib header */
    if(deflate(&o, raw, raw_n, row) != 0){ kfree(raw); kfree(png); return NULL; }
    be32_put(o.p + o.n, (b << 16) | a);
    o.n += 4;
    n += chunk(png + n, "IDAT", o.n);
    n += chunk(png + n, "IEND", 0);
    kfree(raw);
    *size = n;
    return png;
}

u8 *shot_png(u32 *size){ return make_png(size); }

static void say(char *msg, u32 cap, const char *t){
    u32 i = 0;
    while(t[i] && i + 1 < cap){ msg[i] = t[i]; i++; }
    msg[i] = 0;
}

int shot_save(char *msg, u32 cap){
    if(!fat32_ready()){ say(msg, cap, "There is no disk to save it on"); return -1; }
    fat32_mkdir("PICTURES");                              /* already there is fine */
    char path[] = "PICTURES/SHOT000.PNG";
    int found = 0;
    for(int k = 1; k < 1000 && !found; k++){
        path[13] = (char)('0' + k / 100); path[14] = (char)('0' + k / 10 % 10); path[15] = (char)('0' + k % 10);
        fat32_file_t f;
        if(fat32_open(path, &f) != 0) found = 1;
        else fat32_close(&f);
    }
    if(!found){ say(msg, cap, "999 screenshots already: delete some"); return -1; }
    u32 size = 0;
    u8 *png = make_png(&size);
    if(!png){ say(msg, cap, "Not enough memory"); return -1; }
    int r = fat32_write_path(path, png, size);
    kfree(png);
    if(r != 0){ say(msg, cap, "The disk is full or read only"); return -1; }
    say(msg, cap, path);
    return 0;
}
