/* recorder.c — the screen recorder. Every ~1/8 s the drawn screen (fb_backbuffer) is made into a
 * baseline JPEG (4:2:0, the standard Annex K tables, integer DCT) and kept; a turn with nothing
 * redrawn repeats the last picture, so a still screen costs no time. Stopping writes the pictures
 * as an AVI (MJPG) to VIDEOS/RECnnn.AVI, with the frame rate measured from the clock. */
#include "amdroid/recorder.h"
#include "amdroid/fb.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "string.h"

#include "jpegtabs.inc"

static const u8 zz[64] = { 0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63 };
static const int dct_m[8][8] = {{1448,1448,1448,1448,1448,1448,1448,1448},{2009,1703,1138,400,-400,-1138,-1703,-2009},{1892,784,-784,-1892,-1892,-784,784,1892},{1703,-400,-2009,-1138,1138,2009,400,-1703},{1448,-1448,-1448,1448,1448,-1448,-1448,1448},{1138,-2009,400,1703,-1703,-400,2009,-1138},{784,-1892,1892,-784,-784,1892,-1892,784},{400,-1138,1703,-2009,2009,-1703,1138,-400}};

#define QUALITY_SCALE 100              /* percent of the standard tables: about quality 50 */

static u8 qy[64], qc[64];              /* natural order */
static u32 dc_code[16], ac_code[256]; static u8 dc_len[16], ac_len[256];
static int tables_ready;

static void build_codes(const u8 *bits, const u8 *vals, u32 *code, u8 *len){
    u32 c = 0; int k = 0;
    for(int l = 1; l <= 16; l++){
        for(int i = 0; i < bits[l - 1]; i++){ code[vals[k]] = c++; len[vals[k]] = (u8)l; k++; }
        c <<= 1;
    }
}
static void init_tables(void){
    if(tables_ready) return;
    for(int i = 0; i < 64; i++){
        int a = jq_luma_zz[i] * QUALITY_SCALE / 100, b = jq_chroma_zz[i] * QUALITY_SCALE / 100;
        qy[zz[i]] = (u8)(a < 1 ? 1 : a > 255 ? 255 : a);
        qc[zz[i]] = (u8)(b < 1 ? 1 : b > 255 ? 255 : b);
    }
    build_codes(dc_l_bits, dc_l_vals, dc_code, dc_len);
    build_codes(ac_l_bits, ac_l_vals, ac_code, ac_len);
    tables_ready = 1;
}

typedef struct { u8 *p; u32 n, cap; u32 acc; int nb; int over; } bw_t;
static void put_byte(bw_t *w, u8 b){ if(w->n < w->cap) w->p[w->n++] = b; else w->over = 1; }
static void put_bits(bw_t *w, u32 v, int n){
    if(!n) return;
    w->acc = (w->acc << n) | (v & ((1u << n) - 1)); w->nb += n;
    while(w->nb >= 8){
        u8 b = (u8)(w->acc >> (w->nb - 8));
        put_byte(w, b); if(b == 0xFF) put_byte(w, 0);
        w->nb -= 8;
    }
}
static void put16(bw_t *w, u32 v){ put_byte(w, (u8)(v >> 8)); put_byte(w, (u8)v); }

static int nbits_of(int v){ int n = 0; if(v < 0) v = -v; while(v){ n++; v >>= 1; } return n; }

/* one 8x8 block (already level-shifted) -> Huffman bits; returns the DC value for the next diff */
static int block(bw_t *w, int *in, const u8 *q, int prev_dc){
    int tmp[64], out[64];
    /* Screens are mostly flat: a row of equal pixels has only a DC term, a column with only a DC
     * term makes a column of equal values. Both skip most of the multiplying. */
    for(int y = 0; y < 8; y++){
        const int *r = in + y * 8;
        int *t = tmp + y * 8;
        if(r[0] == r[1] && r[1] == r[2] && r[2] == r[3] && r[3] == r[4] && r[4] == r[5] && r[5] == r[6] && r[6] == r[7]){
            t[0] = (1448 * 8 * r[0] + 128) >> 8;
            for(int u = 1; u < 8; u++) t[u] = 0;
            continue;
        }
        for(int u = 0; u < 8; u++){
            int s = 0;
            for(int x = 0; x < 8; x++) s += dct_m[u][x] * r[x];
            t[u] = (s + 128) >> 8;
        }
    }
    for(int u = 0; u < 8; u++){
        int ac = 0;
        for(int y = 1; y < 8; y++) ac |= tmp[y * 8 + u];
        if(!ac){
            for(int v = 0; v < 8; v++) out[v * 8 + u] = (dct_m[v][0] * tmp[u] + 32768) >> 16;
            continue;
        }
        for(int v = 0; v < 8; v++){
            int s = 0;
            for(int y = 0; y < 8; y++) s += dct_m[v][y] * tmp[y * 8 + u];
            out[v * 8 + u] = (s + 32768) >> 16;
        }
    }
    int c[64];
    for(int i = 0; i < 64; i++){
        int v = out[zz[i]], d = q[zz[i]];
        c[i] = v >= 0 ? (v + d / 2) / d : -((-v + d / 2) / d);
    }
    int diff = c[0] - prev_dc, n = nbits_of(diff);
    put_bits(w, dc_code[n], dc_len[n]);
    put_bits(w, (u32)(diff < 0 ? diff - 1 : diff), n);
    int run = 0;
    for(int i = 1; i < 64; i++){
        if(c[i] == 0){ run++; continue; }
        while(run > 15){ put_bits(w, ac_code[0xF0], ac_len[0xF0]); run -= 16; }
        n = nbits_of(c[i]);
        int sym = run << 4 | n;
        put_bits(w, ac_code[sym], ac_len[sym]);
        put_bits(w, (u32)(c[i] < 0 ? c[i] - 1 : c[i]), n);
        run = 0;
    }
    if(run) put_bits(w, ac_code[0], ac_len[0]);
    return c[0];
}

static void dqt(bw_t *w, int id, const u8 *zzq){
    put16(w, 0xFFDB); put16(w, 67); put_byte(w, (u8)id);
    for(int i = 0; i < 64; i++){ int v = zzq[i] * QUALITY_SCALE / 100; put_byte(w, (u8)(v < 1 ? 1 : v > 255 ? 255 : v)); }
}
static void dht(bw_t *w, int cls_id, const u8 *bits, const u8 *vals, int n){
    put16(w, 0xFFC4); put16(w, (u32)(19 + n)); put_byte(w, (u8)cls_id);
    for(int i = 0; i < 16; i++) put_byte(w, bits[i]);
    for(int i = 0; i < n; i++) put_byte(w, vals[i]);
}

u8 *jpeg_encode(const u32 *px, u32 w, u32 h, u32 *size){
    init_tables();
    u32 cap = w * h * 2 + 1024;
    u8 *buf = kmalloc(cap);
    if(!buf) return NULL;
    bw_t o = { buf, 0, cap, 0, 0, 0 };
    put16(&o, 0xFFD8);
    dqt(&o, 0, jq_luma_zz); dqt(&o, 1, jq_chroma_zz);
    put16(&o, 0xFFC0); put16(&o, 17); put_byte(&o, 8); put16(&o, h); put16(&o, w); put_byte(&o, 3);
    put_byte(&o, 1); put_byte(&o, 0x22); put_byte(&o, 0);       /* Y: 2x2, table 0 */
    put_byte(&o, 2); put_byte(&o, 0x11); put_byte(&o, 1);       /* Cb */
    put_byte(&o, 3); put_byte(&o, 0x11); put_byte(&o, 1);       /* Cr */
    dht(&o, 0x00, dc_l_bits, dc_l_vals, 12);
    dht(&o, 0x10, ac_l_bits, ac_l_vals, 162);
    put16(&o, 0xFFDA); put16(&o, 12); put_byte(&o, 3);
    put_byte(&o, 1); put_byte(&o, 0x00); put_byte(&o, 2); put_byte(&o, 0x00); put_byte(&o, 3); put_byte(&o, 0x00);
    put_byte(&o, 0); put_byte(&o, 63); put_byte(&o, 0);
    int dy = 0, dcb = 0, dcr = 0;
    for(u32 my = 0; my < h; my += 16) for(u32 mx = 0; mx < w; mx += 16){
        int cb[64], cr[64];
        for(int by = 0; by < 2; by++) for(int bx = 0; bx < 2; bx++){
            int yb[64];
            for(int y = 0; y < 8; y++) for(int x = 0; x < 8; x++){
                u32 X = mx + (u32)(bx * 8 + x), Y = my + (u32)(by * 8 + y);
                if(X >= w) X = w - 1;
                if(Y >= h) Y = h - 1;
                u32 p = px[Y * w + X];
                int r = (int)(p >> 16 & 255), g = (int)(p >> 8 & 255), b = (int)(p & 255);
                yb[y * 8 + x] = ((77 * r + 150 * g + 29 * b) >> 8) - 128;
            }
            dy = block(&o, yb, qy, dy);
        }
        for(int y = 0; y < 8; y++) for(int x = 0; x < 8; x++){
            int sr = 0, sg = 0, sb = 0;
            for(int k = 0; k < 4; k++){
                u32 X = mx + (u32)(x * 2 + (k & 1)), Y = my + (u32)(y * 2 + (k >> 1));
                if(X >= w) X = w - 1;
                if(Y >= h) Y = h - 1;
                u32 p = px[Y * w + X];
                sr += (int)(p >> 16 & 255); sg += (int)(p >> 8 & 255); sb += (int)(p & 255);
            }
            sr >>= 2; sg >>= 2; sb >>= 2;
            cb[y * 8 + x] = ((-43 * sr - 85 * sg + 128 * sb) >> 8);
            cr[y * 8 + x] = ((128 * sr - 107 * sg - 21 * sb) >> 8);
        }
        dcb = block(&o, cb, qc, dcb);
        dcr = block(&o, cr, qc, dcr);
    }
    if(o.nb) put_bits(&o, 0x7F, 8 - o.nb);
    put16(&o, 0xFFD9);
    if(o.over){ kfree(buf); return NULL; }
    *size = o.n;
    return buf;
}

/* ---- the recording ---- */
#define MAX_FRAMES 16000                   /* pictures actually made */
#define MAX_BYTES  (40u << 20)
#define MAX_TICKS  30000u                  /* five minutes */
#define STEP       8                       /* ticks between pictures when the screen keeps changing */
#define PERIOD     10                      /* the file is 10 pictures a second: slots are filled from the clock */

typedef struct { u8 *p; u32 n, ts; } fr_t;
static fr_t *frames;
static u32 nfr, bytes;
static int on, pending, full_note;
static u64 started, next_at;
static u32 fw, fh;

int rec_active(void){ return on; }
u32 rec_seconds(void){ return on ? (u32)((timer_ticks() - started) / 100) : 0; }
int rec_full(void){ return on && full_note; }

static void say(char *m, u32 cap, const char *t){ if(!m) return; u32 i = 0; while(t[i] && i + 1 < cap){ m[i] = t[i]; i++; } m[i] = 0; }

int rec_start(char *msg, u32 cap){
    if(on){ say(msg, cap, "Already recording"); return -1; }
    if(!fat32_ready()){ say(msg, cap, "There is no disk to save it on"); return -1; }
    if(!fb_backbuffer()){ say(msg, cap, "No screen to record"); return -1; }
    frames = kmalloc(sizeof(fr_t) * MAX_FRAMES);
    if(!frames){ say(msg, cap, "Not enough memory"); return -1; }
    nfr = bytes = 0; fw = fb_width(); fh = fb_height();
    started = timer_ticks(); next_at = 0; on = 1; pending = 1; full_note = 0;
    say(msg, cap, "Recording");
    return 0;
}

/* Called every GUI turn. A picture is made when something was drawn since the last one and STEP
 * ticks have passed since that one began; a still screen makes none (the clock fills the gap). */
void rec_frame(u64 now, int changed){
    if(!on) return;
    if(changed) pending = 1;
    if(!pending || now < next_at) return;
    if(nfr >= MAX_FRAMES || bytes >= MAX_BYTES || now - started >= MAX_TICKS){ full_note = 1; return; }
    u32 n = 0;
    u8 *j = jpeg_encode(fb_backbuffer(), fw, fh, &n);
    if(!j){ full_note = 1; return; }
    u8 *keep = kmalloc(n);                 /* shrink to what it needs */
    if(keep){ memcpy(keep, j, n); kfree(j); } else keep = j;
    frames[nfr].p = keep; frames[nfr].n = n; frames[nfr].ts = (u32)(now - started);
    bytes += n; nfr++;
    pending = 0;
    next_at = now + STEP;
}

static void le32(u8 *p, u32 v){ p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static u8 *w4(u8 *p, const char *s){ memcpy(p, s, 4); return p + 4; }
static u8 *wu(u8 *p, u32 v){ le32(p, v); return p + 4; }

/* the AVI for pictures order[0..m): frame i of the file is picture order[i] */
static u8 *build_avi(const u32 *order, u32 m, u32 fps1000, u32 *out_size){
    u32 movi = 4, maxf = 0;
    for(u32 i = 0; i < m; i++){ u32 n = frames[order[i]].n; movi += 8 + ((n + 1) & ~1u); if(n > maxf) maxf = n; }
    u32 idx = 16 * m;
    u32 total = 12 + 12 + 8 + 56 + 12 + 8 + 56 + 8 + 40 + 12 + (movi - 4) + 8 + idx;
    u8 *file = kmalloc(total + 64);
    if(!file) return NULL;
    u32 usper = (u32)(1000000000ull / fps1000);
    u8 *p = file;
    p = w4(p, "RIFF"); p = wu(p, total - 8); p = w4(p, "AVI ");
    p = w4(p, "LIST"); p = wu(p, 4 + 8 + 56 + 12 + 8 + 56 + 8 + 40); p = w4(p, "hdrl");
    p = w4(p, "avih"); p = wu(p, 56);
    p = wu(p, usper); p = wu(p, maxf * fps1000 / 1000); p = wu(p, 0); p = wu(p, 0x10);
    p = wu(p, m); p = wu(p, 0); p = wu(p, 1); p = wu(p, maxf); p = wu(p, fw); p = wu(p, fh);
    p = wu(p, 0); p = wu(p, 0); p = wu(p, 0); p = wu(p, 0);
    p = w4(p, "LIST"); p = wu(p, 4 + 8 + 56 + 8 + 40); p = w4(p, "strl");
    p = w4(p, "strh"); p = wu(p, 56);
    p = w4(p, "vids"); p = w4(p, "MJPG"); p = wu(p, 0); p = wu(p, 0); p = wu(p, 0);
    p = wu(p, 1000); p = wu(p, fps1000); p = wu(p, 0); p = wu(p, m); p = wu(p, maxf);
    p = wu(p, 0xFFFFFFFFu); p = wu(p, 0);                       /* quality, sample size */
    p = wu(p, 0); p = wu(p, (fw & 0xFFFF) | fh << 16);           /* rcFrame: left/top, right/bottom */
    p = w4(p, "strf"); p = wu(p, 40);
    p = wu(p, 40); p = wu(p, fw); p = wu(p, fh); p = wu(p, 1 | 24u << 16);
    p = w4(p, "MJPG"); p = wu(p, fw * fh * 3); p = wu(p, 0); p = wu(p, 0); p = wu(p, 0); p = wu(p, 0);
    p = w4(p, "LIST"); p = wu(p, movi); p = w4(p, "movi");
    u8 *ix = p + (movi - 4);               /* idx1 follows the chunks */
    u8 *q = p, *ip = w4(ix, "idx1");
    ip = wu(ip, idx);
    u32 off = 4;
    for(u32 i = 0; i < m; i++){
        const fr_t *f = &frames[order[i]];
        q = w4(q, "00dc"); q = wu(q, f->n);
        memcpy(q, f->p, f->n); q += f->n;
        if(f->n & 1) *q++ = 0;
        ip = w4(ip, "00dc"); ip = wu(ip, 0x10); ip = wu(ip, off); ip = wu(ip, f->n);
        off += 8 + ((f->n + 1) & ~1u);
    }
    *out_size = (u32)(ip - file);
    return file;
}

int rec_stop(char *msg, u32 cap){
    if(!on){ say(msg, cap, "Not recording"); return -1; }
    on = 0;
    u32 ticks = (u32)(timer_ticks() - started);
    int rc = -1;
    u8 *file = 0;
    u32 *order = 0;
    if(nfr == 0){ say(msg, cap, "Nothing was recorded"); goto done; }
    /* fixed 10 pictures a second: each slot shows the newest picture made by its time */
    u32 m = ticks / PERIOD + 1, size = 0;
    if(m > MAX_TICKS / PERIOD + 1) m = MAX_TICKS / PERIOD + 1;
    order = kmalloc(sizeof(u32) * (m > nfr ? m : nfr));
    if(!order){ say(msg, cap, "Not enough memory to save it"); goto done; }
    for(u32 k = 0, j = 0; k < m; k++){
        while(j + 1 < nfr && frames[j + 1].ts <= k * PERIOD) j++;
        order[k] = j;
    }
    u32 fps1000 = 1000 * 100 / PERIOD;
    file = build_avi(order, m, fps1000, &size);
    if(!file){                              /* too big to repeat pictures: one slot per picture, the average rate */
        for(u32 i = 0; i < nfr; i++) order[i] = i;
        m = nfr;
        fps1000 = ticks ? (u32)((u64)nfr * 100000 / ticks) : 8000;
        if(fps1000 < 500) fps1000 = 500;
        file = build_avi(order, m, fps1000, &size);
    }
    if(!file){ say(msg, cap, "Not enough memory to save it"); goto done; }
    fat32_mkdir("VIDEOS");
    char path[] = "VIDEOS/REC000.AVI";
    int found = 0;
    for(int k = 1; k < 1000 && !found; k++){
        path[10] = (char)('0' + k / 100); path[11] = (char)('0' + k / 10 % 10); path[12] = (char)('0' + k % 10);
        fat32_file_t f;
        if(fat32_open(path, &f) != 0) found = 1; else fat32_close(&f);
    }
    if(!found){ say(msg, cap, "999 recordings already: delete some"); goto done; }
    if(fat32_write_path(path, file, size) != 0){ say(msg, cap, "The disk is full or read only"); goto done; }
    say(msg, cap, path);
    rc = 0;
done:
    if(file) kfree(file);
    if(order) kfree(order);
    for(u32 i = 0; i < nfr; i++) kfree(frames[i].p);
    kfree(frames); frames = 0; nfr = 0;
    return rc;
}
