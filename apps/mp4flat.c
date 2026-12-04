/* mp4flat.c — ordinary MP4 in, init segment + fragments out (see amdroid/mp4flat.h).
 * Every number in the file is checked before it is used: the file may be cut short or wrong.
 * Written for this OS; nothing here comes from another project. */
#include "amdroid/mp4flat.h"
#include "amdroid/heap.h"
#include "string.h"

#define MOOV_MAX     (24u << 20)
#define SAMPLES_MAX  (1u << 21)          /* 19 hours of 30 fps */
#define FRAG_US      1000000             /* a fragment holds about this much */
#define FRAG_MAX     (24u << 20)

typedef struct { u64 dts; u32 off, size; i32 cts; u32 key; } sample_t;
typedef struct {
    int on;
    u32 id, timescale;
    i64 shift;                           /* edit-list start, in ticks */
    sample_t *s;
    u32 n, next;
    u32 last_dur;
} track_t;

struct mp4flat {
    mp4_read_fn read;
    void *ctx;
    u32 size;
    track_t t[2];                        /* 0 pictures, 1 sound */
    u8 *init;
    u32 init_len;
    i64 at_us;                           /* where the next fragment starts */
    u32 seq;
};

static u32 be32(const u8 *p){ return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 be64(const u8 *p){ return (u64)be32(p) << 32 | be32(p + 4); }
static void put32(u8 *p, u32 v){ p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static int tag(const u8 *p, const char *t){ return p[0] == (u8)t[0] && p[1] == (u8)t[1] && p[2] == (u8)t[2] && p[3] == (u8)t[3]; }

/* ---- boxes in memory ---- */
typedef struct { const u8 *p, *body, *end; } box_t;

static int box_at(const u8 *p, const u8 *end, box_t *b){
    if(end - p < 8) return 0;
    u64 sz = be32(p);
    u32 hdr = 8;
    if(sz == 1){ if(end - p < 16) return 0; sz = be64(p + 8); hdr = 16; }
    else if(sz == 0) sz = (u64)(end - p);
    if(sz < hdr || sz > (u64)(end - p)) return 0;
    b->p = p; b->body = p + hdr; b->end = p + sz;
    return 1;
}
static int child(const u8 *p, const u8 *end, const char *type, box_t *out){
    box_t b;
    while(box_at(p, end, &b)){
        if(tag(b.p + 4, type)){ *out = b; return 1; }
        p = b.end;
    }
    return 0;
}
#define LEN(b) ((u32)((b).end - (b).body))

/* ---- what a track holds ---- */

/* an MPEG-4 descriptor's tag, stepping over it and its length; -1 past the end */
static int descriptor(const u8 **q, const u8 *end){
    if(*q >= end) return -1;
    int t = *(*q)++;
    while(*q < end && (**q & 0x80)) (*q)++;
    if(*q < end) (*q)++;
    return t;
}

/* the sample description: 1 when Reel has a decoder for it */
static int decodable(const box_t *stsd, int video, const char **name){
    box_t e, c;
    if(LEN(*stsd) < 8 || !box_at(stsd->body + 8, stsd->end, &e)) return 0;
    const u8 *f = e.p + 4;
    if(video){
        if(tag(f, "hvc1") || tag(f, "hev1")) *name = "HEVC (H.265) video: MVP can't play it.";
        else if(tag(f, "mp4v")) *name = "Old MPEG-4 video: MVP can't play it.";
        else *name = "MVP can't play this kind of video.";
        if(LEN(e) < 78) return 0;
        if(tag(f, "vp09") || tag(f, "av01")) return 1;
        return (tag(f, "avc1") || tag(f, "avc3")) && child(e.body + 78, e.end, "avcC", &c);
    }
    *name = "MVP can't play this kind of sound.";
    if(LEN(e) < 28) return 0;
    if(tag(f, "Opus")) return child(e.body + 28, e.end, "dOps", &c);
    /* AAC: an esds saying so. MP3 inside MP4 uses the same box with another object type. */
    if(!tag(f, "mp4a") || !child(e.body + 28, e.end, "esds", &c) || LEN(c) < 8) return 0;
    const u8 *q = c.body + 4;
    if(descriptor(&q, c.end) != 0x03 || c.end - q < 3) return 0;      /* ES_Descriptor */
    u32 fl = q[2];
    q += 3;
    if(fl & 0x80) q += 2;
    if(fl & 0x40){ if(q >= c.end) return 0; q += 1 + *q; }
    if(fl & 0x20) q += 2;
    if(descriptor(&q, c.end) != 0x04 || q >= c.end) return 0;         /* DecoderConfigDescriptor */
    return *q == 0x40 || *q == 0x66 || *q == 0x67 || *q == 0x68;
}

/* a table box: version/flags, `skip` more bytes, a count, then count entries of `each` bytes */
static const u8 *table(const box_t *stbl, const char *type, u32 skip, u32 each, u32 *count){
    box_t b;
    *count = 0;
    if(!child(stbl->body, stbl->end, type, &b) || LEN(b) < 8 + skip) return NULL;
    u32 n = be32(b.body + 4 + skip), room = (LEN(b) - 8 - skip) / each;
    *count = n < room ? n : room;
    return b.body + 8 + skip;
}

/* The sample tables into one list: where each frame is, how big, when, and whether decoding
 * can start there. A file that is cut short keeps the frames it has. */
static int read_samples(mp4flat_t *m, track_t *t, const box_t *stbl){
    box_t sz;
    if(!child(stbl->body, stbl->end, "stsz", &sz) || LEN(sz) < 12) return -1;
    u32 fixed = be32(sz.body + 4), n = be32(sz.body + 8);
    if(!n || n > SAMPLES_MAX || (!fixed && n > (LEN(sz) - 12) / 4)) return -1;

    u32 nstts, nctts, nstsc, nstco, nstss;
    const u8 *stts = table(stbl, "stts", 0, 8, &nstts);
    const u8 *ctts = table(stbl, "ctts", 0, 8, &nctts);
    const u8 *stsc = table(stbl, "stsc", 0, 12, &nstsc);
    const u8 *stss = table(stbl, "stss", 0, 4, &nstss);
    const u8 *stco = table(stbl, "stco", 0, 4, &nstco);
    int wide = 0;
    if(!stco){ stco = table(stbl, "co64", 0, 8, &nstco); wide = 1; }
    if(!stts || !nstts || !stsc || !nstsc || !stco || !nstco) return -1;

    t->s = kmalloc((size_t)n * sizeof *t->s);
    if(!t->s) return -2;

    /* where: chunk by chunk */
    u32 k = 0, run = 0;
    for(u32 chunk = 0; chunk < nstco && k < n; chunk++){
        while(run + 1 < nstsc && be32(stsc + (run + 1) * 12) <= chunk + 1) run++;
        u32 per = be32(stsc + run * 12 + 4);
        u64 off = wide ? be64(stco + chunk * 8) : be32(stco + chunk * 4);
        for(u32 i = 0; i < per && k < n; i++){
            u32 len = fixed ? fixed : be32(sz.body + 12 + k * 4);
            if(off + len > m->size || len > FRAG_MAX) goto cut;
            t->s[k].off = (u32)off; t->s[k].size = len;
            off += len; k++;
        }
    }
cut:
    t->n = k;
    if(!t->n) return -1;

    /* when */
    u64 dts = 0;
    k = 0;
    t->last_dur = 1;
    for(u32 i = 0; i < nstts && k < t->n; i++){
        u32 cnt = be32(stts + i * 8), d = be32(stts + i * 8 + 4);
        for(u32 j = 0; j < cnt && k < t->n; j++){ t->s[k++].dts = dts; dts += d; }
        if(d) t->last_dur = d;
    }
    if(k < t->n) t->n = k;
    if(!t->n) return -1;
    for(u32 i = 0; i < t->n; i++){ t->s[i].cts = 0; t->s[i].key = stss ? 0 : 1; }
    k = 0;
    for(u32 i = 0; i < nctts && k < t->n; i++){
        u32 cnt = be32(ctts + i * 8);
        i32 o = (i32)be32(ctts + i * 8 + 4);
        for(u32 j = 0; j < cnt && k < t->n; j++) t->s[k++].cts = o;
    }
    for(u32 i = 0; stss && i < nstss; i++){
        u32 at = be32(stss + i * 4);
        if(at >= 1 && at <= t->n) t->s[at - 1].key = 1;
    }
    return 0;
}

/* ---- the init segment: the moov with only the tracks that play, without their tables ---- */
static u32 copy_box(u8 *out, const box_t *b, int depth){
    const u8 *f = b->p + 4;
    if(tag(f, "stts") || tag(f, "ctts") || tag(f, "stsc") || tag(f, "stsz") || tag(f, "stco") || tag(f, "co64") ||
       tag(f, "stss") || tag(f, "stsh") || tag(f, "sdtp") || tag(f, "sbgp") || tag(f, "sgpd") || tag(f, "udta")) return 0;
    if(tag(f, "trak") || tag(f, "mdia") || tag(f, "minf") || tag(f, "stbl")){
        if(depth > 3) return 0;                       /* only that deep in a real file */
        u32 n = 8;
        box_t c;
        for(const u8 *p = b->body; box_at(p, b->end, &c); p = c.end) n += copy_box(out + n, &c, depth + 1);
        put32(out, n);
        memcpy(out + 4, f, 4);
        return n;
    }
    u32 n = (u32)(b->end - b->p);
    memcpy(out, b->p, n);
    return n;
}

/* ---- opening ---- */
static int parse(mp4flat_t *m, const u8 *moov, u32 len, const char **err){
    const u8 *end = moov + len;
    box_t b, mvhd;
    if(!box_at(moov, end, &b)) return -1;
    const u8 *kids = b.body, *kend = b.end;
    if(child(kids, kend, "mvex", &mvhd)) return 0;              /* fragmented already */
    if(!child(kids, kend, "mvhd", &mvhd)) return -1;

    /* ftyp, then a moov: mvhd, the tracks, and mvex ("fragments follow") */
    static const u8 ftyp[24] = { 0,0,0,24, 'f','t','y','p', 'i','s','o','5', 0,0,2,0, 'i','s','o','5', 'i','s','o','6' };
    m->init = kmalloc(len + 128);
    if(!m->init){ *err = "Not enough memory for this video."; return -1; }
    memcpy(m->init, ftyp, sizeof ftyp);
    u8 *mv = m->init + sizeof ftyp;
    u32 at = 8 + copy_box(mv + 8, &mvhd, 0);

    const char *why_video = NULL;
    for(const u8 *p = kids; box_at(p, kend, &b); p = b.end){
        if(!tag(b.p + 4, "trak")) continue;
        box_t tkhd, mdia, mdhd, hdlr, minf, stbl, stsd, edts, elst;
        if(!child(b.body, b.end, "tkhd", &tkhd) || !child(b.body, b.end, "mdia", &mdia)) continue;
        if(!child(mdia.body, mdia.end, "mdhd", &mdhd) || !child(mdia.body, mdia.end, "hdlr", &hdlr)) continue;
        if(!child(mdia.body, mdia.end, "minf", &minf) || !child(minf.body, minf.end, "stbl", &stbl)) continue;
        if(!child(stbl.body, stbl.end, "stsd", &stsd) || LEN(hdlr) < 12 || LEN(tkhd) < 24 || LEN(mdhd) < 24) continue;
        int video = tag(hdlr.body + 8, "vide");
        if(!video && !tag(hdlr.body + 8, "soun")) continue;
        track_t *t = &m->t[video ? 0 : 1];
        if(t->on) continue;                                     /* the first of each kind */
        const char *why = NULL;
        if(!decodable(&stsd, video, &why)){ if(video) why_video = why; continue; }
        t->id = be32(tkhd.body + (tkhd.body[0] == 1 ? 20 : 12));
        t->timescale = be32(mdhd.body + (mdhd.body[0] == 1 ? 20 : 12));
        if(!t->timescale) t->timescale = 1000;
        if(child(b.body, b.end, "edts", &edts) && child(edts.body, edts.end, "elst", &elst) && LEN(elst) >= 8){
            int v1 = elst.body[0] == 1;
            u32 cnt = be32(elst.body + 4), each = v1 ? 20 : 12;
            const u8 *e = elst.body + 8;
            for(u32 i = 0; i < cnt && (u32)(elst.end - e) >= each; i++, e += each){
                i64 mt = v1 ? (i64)be64(e + 8) : (i64)(i32)be32(e + 4);
                if(mt >= 0){ t->shift = mt; break; }
            }
        }
        int r = read_samples(m, t, &stbl);
        if(r == -2){ *err = "Not enough memory for this video."; return -1; }
        if(r != 0) continue;
        t->on = 1;
        at += copy_box(mv + at, &b, 0);
    }
    /* a picture that cannot be decoded is not passed off as a sound file */
    if(why_video && !m->t[0].on){ *err = why_video; return -1; }
    if(!m->t[0].on && !m->t[1].on) return -1;
    u8 *mvex = mv + at;
    u32 n = 8;
    for(int i = 0; i < 2; i++){
        if(!m->t[i].on) continue;
        u8 *x = mvex + n;
        memset(x, 0, 32);
        put32(x, 32); memcpy(x + 4, "trex", 4);
        put32(x + 12, m->t[i].id); put32(x + 16, 1);
        n += 32;
    }
    put32(mvex, n); memcpy(mvex + 4, "mvex", 4);
    at += n;
    put32(mv, at); memcpy(mv + 4, "moov", 4);
    m->init_len = (u32)sizeof ftyp + at;
    return 1;
}

void mp4flat_close(mp4flat_t *m){
    if(!m) return;
    for(int i = 0; i < 2; i++) if(m->t[i].s) kfree(m->t[i].s);
    if(m->init) kfree(m->init);
    kfree(m);
}

mp4flat_t *mp4flat_open(mp4_read_fn read, void *ctx, u32 size, const char **err){
    *err = NULL;
    /* walk the top-level boxes to the moov (it may be at the end of the file) */
    u8 h[16];
    u64 off = 0, moov_off = 0, moov_len = 0;
    int ftyp = 0;
    for(int boxes = 0; boxes < 64 && off + 8 <= size; boxes++){
        u32 got = size - (u32)off < 16 ? 8 : 16;
        if(read(ctx, (u32)off, h, got) != 0) return NULL;
        u64 sz = be32(h);
        if(sz == 1){ if(got < 16) break; sz = be64(h + 8); }
        else if(sz == 0) sz = size - off;
        if(tag(h + 4, "ftyp")) ftyp = 1;
        if(tag(h + 4, "moof")) return NULL;              /* fragmented: Reel reads it itself */
        if(tag(h + 4, "moov")){ moov_off = off; moov_len = sz; break; }
        if(sz < 8) break;
        off += sz;
    }
    if(!moov_len){
        if(ftyp) *err = "This video file is incomplete.";    /* e.g. a recording cut off */
        return NULL;
    }
    if(moov_off + moov_len > size){ *err = "This video file is incomplete."; return NULL; }
    if(moov_len > MOOV_MAX){ *err = "This video is too long to open."; return NULL; }

    mp4flat_t *m = kmalloc(sizeof *m);
    u8 *moov = kmalloc((size_t)moov_len);
    if(!m || !moov){ if(m) kfree(m); if(moov) kfree(moov); *err = "Not enough memory for this video."; return NULL; }
    memset(m, 0, sizeof *m);
    m->read = read; m->ctx = ctx; m->size = size;
    int r = -1;
    if(read(ctx, (u32)moov_off, moov, (u32)moov_len) == 0) r = parse(m, moov, (u32)moov_len, err);
    kfree(moov);
    if(r != 1){
        if(r < 0 && !*err) *err = "This video file is damaged.";
        mp4flat_close(m);
        return NULL;
    }
    return m;
}

const u8 *mp4flat_init(const mp4flat_t *m, u32 *len){ *len = m->init_len; return m->init; }

/* ---- fragments ---- */
static i64 to_us(const track_t *t, i64 ticks){
    i64 q = ticks / (i64)t->timescale, r = ticks % (i64)t->timescale;
    return q * 1000000 + r * 1000000 / (i64)t->timescale;
}
static i64 dts_us(const track_t *t, u32 i){ return to_us(t, (i64)t->s[i].dts); }

int mp4flat_next(mp4flat_t *m, u8 **buf, u32 *len){
    /* the window: from the earliest frame not handed out yet */
    i64 first = -1;
    for(int i = 0; i < 2; i++){
        track_t *t = &m->t[i];
        if(t->on && t->next < t->n){
            i64 d = dts_us(t, t->next);
            if(first < 0 || d < first) first = d;
        }
    }
    if(first < 0) return 0;
    i64 until = (first > m->at_us ? first : m->at_us) + FRAG_US;

    u32 from[2], cnt[2], bytes = 0, moof = 8 + 16;
    for(int i = 0; i < 2; i++){
        track_t *t = &m->t[i];
        from[i] = t->next; cnt[i] = 0;
        if(!t->on) continue;
        u32 k = t->next;
        while(k < t->n && dts_us(t, k) < until && bytes + t->s[k].size <= FRAG_MAX){ bytes += t->s[k].size; k++; }
        cnt[i] = k - t->next;
        if(cnt[i]) moof += 8 + 16 + 20 + 20 + cnt[i] * 16;
    }
    if(!cnt[0] && !cnt[1]) return -1;
    u32 total = moof + 8 + bytes;
    u8 *out = kmalloc(total);
    if(!out) return -1;

    put32(out, moof); memcpy(out + 4, "moof", 4);
    put32(out + 8, 16); memcpy(out + 12, "mfhd", 4); put32(out + 16, 0); put32(out + 20, ++m->seq);
    u8 *p = out + 24;
    u32 data = moof + 8;
    for(int i = 0; i < 2; i++){
        track_t *t = &m->t[i];
        if(!cnt[i]) continue;
        u32 trun = 20 + cnt[i] * 16;
        put32(p, 8 + 16 + 20 + trun); memcpy(p + 4, "traf", 4); p += 8;
        put32(p, 16); memcpy(p + 4, "tfhd", 4); put32(p + 8, 0x020000); put32(p + 12, t->id); p += 16;
        put32(p, 20); memcpy(p + 4, "tfdt", 4); put32(p + 8, 0x01000000);
        put32(p + 12, (u32)(t->s[from[i]].dts >> 32)); put32(p + 16, (u32)t->s[from[i]].dts); p += 20;
        /* version 1 (signed picture offsets); data offset, and per frame: length, size, flags, offset */
        put32(p, trun); memcpy(p + 4, "trun", 4); put32(p + 8, 0x01000F01); put32(p + 12, cnt[i]); put32(p + 16, data); p += 20;
        for(u32 k = from[i]; k < from[i] + cnt[i]; k++){
            sample_t *s = &t->s[k];
            u32 dur = k + 1 < t->n ? (u32)(t->s[k + 1].dts - s->dts) : t->last_dur;
            put32(p, dur); put32(p + 4, s->size);
            put32(p + 8, s->key ? 0x02000000 : 0x01010000); put32(p + 12, (u32)s->cts);
            p += 16;
            data += s->size;
        }
    }
    put32(p, 8 + bytes); memcpy(p + 4, "mdat", 4); p += 8;

    /* the frames themselves; neighbours in the file are read in one go */
    for(int i = 0; i < 2; i++){
        track_t *t = &m->t[i];
        for(u32 k = from[i]; k < from[i] + cnt[i]; ){
            u32 off = t->s[k].off, n = t->s[k].size;
            for(k++; k < from[i] + cnt[i] && t->s[k].off == off + n; k++) n += t->s[k].size;
            if(n && m->read(m->ctx, off, p, n) != 0){ kfree(out); return -1; }
            p += n;
        }
        t->next = from[i] + cnt[i];
    }
    m->at_us = until;
    *buf = out;
    *len = total;
    return 1;
}

void mp4flat_seek(mp4flat_t *m, i64 us){
    track_t *v = &m->t[0], *a = &m->t[1];
    i64 start = us < 0 ? 0 : us;
    if(v->on){
        /* the last key frame that is shown at or before the target */
        u32 best = 0;
        for(u32 k = 0; k < v->n; k++){
            if(v->s[k].key && to_us(v, (i64)v->s[k].dts + v->s[k].cts - v->shift) <= start) best = k;
            if(to_us(v, (i64)v->s[k].dts - v->shift) > start) break;
        }
        v->next = best;
        start = to_us(v, (i64)v->s[best].dts - v->shift);
    }
    if(a->on){
        u32 k = 0;
        while(k + 1 < a->n && to_us(a, (i64)a->s[k + 1].dts - a->shift) <= start) k++;
        a->next = k;
    }
    m->at_us = 0;
}
