/* Images: fetched by the browser over HTTP(S), decoded here, drawn by the layout engine.
 * Formats: PNG (zlib/DEFLATE, all colour types, no interlace), JPEG (baseline DCT,
 * Huffman, grey/YCbCr with any chroma subsampling; progressive is declined), GIF (LZW,
 * first frame, interlace handled), BMP (uncompressed 8/24/32-bit). Anything else is
 * reported as failed and the page keeps the <img> alt text instead. */
#include "amdroid/web.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "web_internal.h"
#include "string.h"
#include "amdroid/img.h"

#define IMAGES_MAX   240
#define IMG_BUDGET   (64u * 1024 * 1024)    /* decoded pixels of one page, at most */
/* the limits for pictures inside web pages; img_decode raises them for its one picture */
static u32 img_max_side = 2048;
static u32 img_max_out  = 16u * 1024 * 1024;
#define IMG_MAX_SIDE img_max_side
#define IMG_MAX_OUT  img_max_out

typedef struct {
    char *url;              /* as written in the page (not resolved) */
    u32 *pixels;            /* 0xRRGGBB, w*h, or NULL while not decoded */
    u32 w, h;
    int state;              /* 0 pending, 1 ready, 2 failed */
    int wanted;             /* the layout reached it (images in hidden menus are never fetched) */
    int ss;                 /* pixels per page px: an SVG is drawn larger than its size, for sharpness */
    u32 *anim;              /* animated GIF: every frame in one buffer (pixels == anim) */
    u32 *fdelay;            /* per-frame delay in ms */
    int nframes;            /* frames in anim (1 = static, anim may still hold it for a GIF) */
    u32 ftotal;             /* one loop of the animation, ms */
} image_t;
static image_t images[IMAGES_MAX];
static int nimages = 0;
static u32 img_bytes = 0;

void web_images_reset(void){
    for(int i = 0; i < nimages; i++){
        if(images[i].url) kfree(images[i].url);
        if(images[i].anim) kfree(images[i].anim);
        else if(images[i].pixels) kfree(images[i].pixels);
        if(images[i].fdelay) kfree(images[i].fdelay);
    }
    nimages = 0;
    img_bytes = 0;
    memset(images, 0, sizeof images);
}

/* Registers an <img> URL. Returns its index, or -1 when the table is full / url already there.
 * data: URLs are decoded right away (they can be far longer than the URL cap —
 * a canvas toDataURL snapshot is hundreds of KB) and stored with an empty URL:
 * the pixels live in the slot, so no fetch is ever needed for them. */
int img_register(const char *url){
    if(!url) return -1;
    int is_data = strncmp(url, "data:", 5) == 0;
    if(!is_data){
        for(int i = 0; i < nimages; i++){
            if(images[i].url && strcmp(images[i].url, url) == 0) return i;
        }
    }
    if(nimages >= IMAGES_MAX) return -1;
    u32 n = is_data ? 0 : (u32)strlen(url);
    if(!is_data && n >= 1024) return -1;
    char *copy = kmalloc(n + 1);
    if(!copy) return -1;
    memcpy(copy, url, n + 1);
    images[nimages].url = copy;
    images[nimages].state = 0;
    int idx = nimages++;
    if(is_data) web_add_image_data_url(idx, url);
    return idx;
}

int web_image_natural(int i, u32 *w, u32 *h){
    if(i < 0 || i >= nimages || images[i].state != 1) return 0;
    int ss = images[i].ss > 0 ? images[i].ss : 1;
    if(w) *w = (images[i].w + (u32)ss / 2) / (u32)ss;
    if(h) *h = (images[i].h + (u32)ss / 2) / (u32)ss;
    return 1;
}

int web_image_count(void){ return nimages; }
void img_mark_wanted(int idx){ if(idx >= 0 && idx < nimages) images[idx].wanted = 1; }
int web_image_wanted(int i){ return i >= 0 && i < nimages && images[i].wanted; }
const char *web_image(int i){ return (i >= 0 && i < nimages) ? images[i].url : NULL; }
int web_image_state(int i){ return (i >= 0 && i < nimages) ? images[i].state : 2; }
const u32 *web_image_pixels(int i, u32 *w, u32 *h){
    if(i < 0 || i >= nimages || images[i].state != 1) return NULL;
    if(w) *w = images[i].w;
    if(h) *h = images[i].h;
    image_t *im = &images[i];
    if(im->anim && im->nframes > 1 && im->ftotal){
        u32 t = (u32)(timer_ticks() * 10) % im->ftotal;
        u32 acc = 0;
        for(int f = 0; f < im->nframes; f++){
            if(t < acc + im->fdelay[f]) return im->anim + (u64)f * im->w * im->h;
            acc += im->fdelay[f];
        }
        return im->anim + (u64)(im->nframes - 1) * im->w * im->h;
    }
    return im->pixels;
}

/* 1 while a visible animated GIF should loop (drives anim_tick -> repaint). */
int web_gif_animating(void){
    for(int i = 0; i < nimages; i++)
        if(images[i].state == 1 && images[i].wanted && images[i].nframes > 1) return 1;
    return 0;
}

/* ================= inflate (RFC 1951) ================= */

typedef struct { const u8 *src; u32 n, pos; } br_t;

static u32 br_bits(br_t *b, int cnt){
    u32 v = 0, lim = b->n * 8;          /* pos is in bits, n in bytes */
    for(int i = 0; i < cnt; i++){
        u32 bit = b->pos < lim ? ((b->src[b->pos >> 3] >> (b->pos & 7)) & 1) : 0;
        v |= bit << i;
        b->pos++;
    }
    return v;
}
static u32 br_align_byte(br_t *b){ b->pos = (b->pos + 7) & ~7u; return 0; }

typedef struct { u16 counts[16]; u16 symbols[288]; } huff_t;

static void huff_build(huff_t *h, const u8 *lengths, int n){
    memset(h->counts, 0, sizeof h->counts);
    for(int i = 0; i < n; i++) h->counts[lengths[i]]++;
    h->counts[0] = 0;
    u16 offs[16] = { 0 };
    for(int l = 1; l < 16; l++) offs[l] = (u16)(offs[l - 1] + h->counts[l - 1]);
    for(int i = 0; i < n; i++) if(lengths[i]) h->symbols[offs[lengths[i]]++] = (u16)i;
}

static int huff_decode(br_t *b, const huff_t *h){
    int code = 0, first = 0, index = 0;
    for(int len = 1; len <= 15; len++){
        code |= (int)br_bits(b, 1);
        int count = h->counts[len];
        if(code - first < count) return h->symbols[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

static const u16 len_base[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
static const u8  len_extra[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
static const u16 dist_base[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
static const u8  dist_extra[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };

/* Inflates src[0..n) into out (cap bytes). Returns the output size, or (u32)-1 on error. */
static u32 inflate_all(const u8 *src, u32 n, u8 *out, u32 out_cap){
    br_t b = { src, n, 0 };
    u32 produced = 0;
    int last = 0;
    while(!last){
        last = (int)br_bits(&b, 1);
        int type = (int)br_bits(&b, 2);
        if(type == 0){                       /* stored */
            br_align_byte(&b);
            if(b.pos + 32 > b.n * 8) return (u32)-1;
            const u8 *p = b.src + (b.pos >> 3);
            u16 len = (u16)(p[0] | (p[1] << 8));
            u16 nlen = (u16)(p[2] | (p[3] << 8));
            if((len ^ nlen) != 0xFFFF) return (u32)-1;
            b.pos += 32;
            if(b.pos + (u32)len * 8 > b.n * 8) return (u32)-1;
            if(produced + len > out_cap) return (u32)-1;
            memcpy(out + produced, b.src + (b.pos >> 3), len);
            b.pos += (u32)len * 8;
            produced += len;
            continue;
        }
        huff_t lit, dist;
        if(type == 1){                       /* fixed */
            u8 lengths[288];
            for(int i = 0; i < 144; i++) lengths[i] = 8;
            for(int i = 144; i < 256; i++) lengths[i] = 9;
            for(int i = 256; i < 280; i++) lengths[i] = 7;
            for(int i = 280; i < 288; i++) lengths[i] = 8;
            huff_build(&lit, lengths, 288);
            u8 dlengths[32];
            for(int i = 0; i < 32; i++) dlengths[i] = 5;
            huff_build(&dist, dlengths, 32);
        } else if(type == 2){                /* dynamic */
            int hlit = (int)br_bits(&b, 5) + 257;
            int hdist = (int)br_bits(&b, 5) + 1;
            int hclen = (int)br_bits(&b, 4) + 4;
            static const u8 order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
            u8 cl_lengths[19] = { 0 };
            for(int i = 0; i < hclen; i++) cl_lengths[order[i]] = (u8)br_bits(&b, 3);
            huff_t cl;
            huff_build(&cl, cl_lengths, 19);
            u8 lengths[288 + 32] = { 0 };
            int got = 0, total = hlit + hdist;
            while(got < total){
                int sym = huff_decode(&b, &cl);
                if(sym < 0) return (u32)-1;
                if(sym < 16) lengths[got++] = (u8)sym;
                else if(sym == 16){
                    int rep = (int)br_bits(&b, 2) + 3;
                    if(got == 0) return (u32)-1;
                    u8 prev = lengths[got - 1];
                    while(rep-- && got < total) lengths[got++] = prev;
                } else if(sym == 17){ int rep = (int)br_bits(&b, 3) + 3; while(rep-- && got < total) lengths[got++] = 0; }
                else { int rep = (int)br_bits(&b, 7) + 11; while(rep-- && got < total) lengths[got++] = 0; }
            }
            huff_build(&lit, lengths, hlit);
            huff_build(&dist, lengths + hlit, hdist);
        } else return (u32)-1;               /* reserved */
        for(;;){
            int sym = huff_decode(&b, &lit);
            if(sym < 0) return (u32)-1;
            if(sym < 256){
                if(produced >= out_cap) return (u32)-1;
                out[produced++] = (u8)sym;
                continue;
            }
            if(sym == 256) break;            /* end of block */
            if(sym > 285) return (u32)-1;
            int len = len_base[sym - 257] + (int)br_bits(&b, len_extra[sym - 257]);
            int dsym = huff_decode(&b, &dist);
            if(dsym < 0 || dsym > 29) return (u32)-1;
            int dlen = dist_base[dsym] + (int)br_bits(&b, dist_extra[dsym]);
            if((u32)dlen > produced) return (u32)-1;
            if(produced + (u32)len > out_cap) return (u32)-1;
            for(int i = 0; i < len; i++){ out[produced] = out[produced - (u32)dlen]; produced++; }
        }
    }
    return produced;
}

/* zlib-stream inflate (2-byte header + raw DEFLATE + Adler-32) for other
 * subsystems (the Fuss mesh loader's compressed FBX arrays). Returns the
 * output size, or (u32)-1 on error. */
u32 amd_zlib_inflate(const u8 *src, u32 n, u8 *out, u32 out_cap){
    if(n > 2 && src[0] == 0x78) return inflate_all(src + 2, n - 2, out, out_cap);
    return inflate_all(src, n, out, out_cap);
}

/* ================= PNG ================= */

static u32 rd32be(const u8 *p){ return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }

static u32 paeth(int a, int b, int c){
    int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    if(pa <= pb && pa <= pc) return (u32)a;
    if(pb <= pc) return (u32)b;
    return (u32)c;
}

static int png_decode(const u8 *data, u32 len, u32 **out_px, u32 *out_w, u32 *out_h){
    if(len < 8 || data[0] != 0x89 || data[1] != 'P' || data[2] != 'N' || data[3] != 'G') return -1;
    u32 pos = 8;
    u32 width = 0, height = 0;
    int bitdepth = 0, colour = 0, interlace = 0;
    u8 palette[256 * 3];
    u8 pal_alpha[256];
    int have_palette = 0;
    for(int k = 0; k < 256; k++) pal_alpha[k] = 255;
    const u8 *idat = NULL;         /* runs of IDAT (may be split) are gathered below */
    u32 idat_total = 0;
    u8 *idat_buf = NULL;
    while(pos + 8 <= len){
        u32 clen = rd32be(data + pos);
        const u8 *chunk = data + pos + 8;
        if(pos + 12 + clen > len) break;
        const u8 *type = data + pos + 4;
        if(!memcmp(type, "IHDR", 4) && clen == 13){
            width = rd32be(chunk);
            height = rd32be(chunk + 4);
            bitdepth = chunk[8];
            colour = chunk[9];
            /* chunk[10] compression, chunk[11] filter: both must be 0 in practice */
            interlace = chunk[12];
        } else if(!memcmp(type, "PLTE", 4)){
            u32 n = clen / 3;
            if(n > 256) n = 256;
            memcpy(palette, chunk, n * 3);
            have_palette = 1;
        } else if(!memcmp(type, "tRNS", 4)){
            /* palette transparency: one alpha per entry */
            for(u32 k = 0; k < clen && k < 256; k++) pal_alpha[k] = chunk[k];
        } else if(!memcmp(type, "IDAT", 4)){
            if(!idat_buf){
                /* all the IDAT chunks, sized up front: one buffer, no copying as they come */
                u32 total = 0;
                for(u32 q = pos; q + 12 <= len; ){
                    u32 ql = rd32be(data + q);
                    if(q + 12 + ql > len) break;
                    if(!memcmp(data + q + 4, "IDAT", 4)) total += ql;
                    if(!memcmp(data + q + 4, "IEND", 4)) break;
                    q += 12 + ql;
                }
                idat_buf = kmalloc(total ? total : 1);
                if(!idat_buf) return -1;
            }
            memcpy(idat_buf + idat_total, chunk, clen);
            idat_total += clen;
        } else if(!memcmp(type, "IEND", 4)) break;
        pos += 12 + clen;
    }
    if(!width || !height || !idat_buf) goto png_fail;
    if(width > IMG_MAX_SIDE || height > IMG_MAX_SIDE) goto png_fail;
    if(interlace != 0) goto png_fail;               /* Adam7 not supported */
    if(bitdepth != 1 && bitdepth != 2 && bitdepth != 4 && bitdepth != 8 && bitdepth != 16) goto png_fail;
    /* sub-8-bit colour only has meaning for grey and palette */
    if(bitdepth < 8 && colour != 0 && colour != 3) goto png_fail;
    {
        int channels;
        switch(colour){
            case 0: channels = 1; break;
            case 2: channels = 3; break;
            case 3: channels = 1; break;
            case 4: channels = 2; break;
            case 6: channels = 4; break;
            default: goto png_fail;
        }
        if(colour == 3 && !have_palette) goto png_fail;
        int bpp = (channels * bitdepth + 7) / 8;      /* filter unit: bytes per pixel */
        if(bpp < 1) bpp = 1;
        u32 stride = ((u32)width * (u32)channels * (u32)bitdepth + 7) / 8;
        u32 raw_size = (stride + 1) * height;
        if(raw_size > IMG_MAX_OUT) goto png_fail;
        u8 *raw = kmalloc(raw_size);
        if(!raw) goto png_fail;
        u32 got = inflate_all(idat_buf + 2, idat_total - 2, raw, raw_size);   /* skip zlib header */
        kfree(idat_buf); idat_buf = NULL;
        if(got != raw_size){ kfree(raw); return -1; }
        /* unfilter */
        u8 *prev = kmalloc(stride);
        if(!prev){ kfree(raw); return -1; }
        memset(prev, 0, stride);
        u8 *line = raw;
        for(u32 y = 0; y < height; y++){
            u8 ft = line[0];
            u8 *cur = line + 1;
            for(u32 x = 0; x < stride; x++){
                u8 a = x >= (u32)bpp ? cur[x - bpp] : 0;
                u8 b = prev[x];
                u8 c = x >= (u32)bpp ? prev[x - bpp] : 0;
                u8 v = cur[x];
                switch(ft){
                    case 0: break;
                    case 1: cur[x] = (u8)(v + a); break;
                    case 2: cur[x] = (u8)(v + b); break;
                    case 3: cur[x] = (u8)(v + ((a + b) >> 1)); break;
                    case 4: cur[x] = (u8)(v + paeth(a, b, c)); break;
                    default: kfree(prev); kfree(raw); return -1;
                }
            }
            memcpy(prev, cur, stride);
            line += stride + 1;
        }
        kfree(prev);
        /* to 0xRRGGBB */
        u32 *px = kmalloc((u32)width * height * 4);
        if(!px){ kfree(raw); return -1; }
        u8 *src2 = raw;
        for(u32 y = 0; y < height; y++){
            u8 *l = src2 + 1;
            for(u32 x = 0; x < width; x++){
                u32 r = 0, g = 0, b2 = 0, a = 255;
                if(bitdepth == 16){
                    /* big-endian; keep the high byte */
                    if(colour == 0){ r = g = b2 = l[0]; }
                    else if(colour == 4){ r = g = b2 = l[0]; a = l[2]; }
                    else { r = l[0]; g = l[2]; b2 = l[4]; if(colour == 6) a = l[6]; }   /* 2 bytes per sample */
                    l += bpp;
                } else if(bitdepth == 8){
                    if(colour == 0){ r = g = b2 = l[0]; }
                    else if(colour == 4){ r = g = b2 = l[0]; a = l[1]; }
                    else if(colour == 3){ u32 i = l[0]; r = palette[i * 3]; g = palette[i * 3 + 1]; b2 = palette[i * 3 + 2]; a = pal_alpha[i]; }
                    else { r = l[0]; g = l[1]; b2 = l[2]; if(colour == 6) a = l[3]; }
                    l += bpp;
                } else {   /* 1, 2 or 4 bits per channel, single channel (grey or palette) */
                    const u8 *bitrow = src2 + 1;
                    u32 bit_off = x * (u32)bitdepth;
                    u32 byte_i = bit_off >> 3, shift = 8 - bitdepth - (bit_off & 7);
                    u32 mask = (1u << bitdepth) - 1;
                    u32 sample = (bitrow[byte_i] >> shift) & mask;
                    if(colour == 3){
                        if(sample > 255) sample = 0;
                        r = palette[sample * 3]; g = palette[sample * 3 + 1]; b2 = palette[sample * 3 + 2];
                        a = pal_alpha[sample];
                    } else {   /* grey: scale to 8 bits */
                        u32 v = sample * 255 / mask;
                        r = g = b2 = v;
                    }
                }
                /* the top byte is transparency (0 opaque): JPEG pixels, which leave it 0, stay opaque */
                px[y * width + x] = ((255 - a) << 24) | (r << 16) | (g << 8) | b2;
            }
            src2 += stride + 1;
        }
        kfree(raw);
        *out_px = px; *out_w = width; *out_h = height;
        return 0;
    }
png_fail:
    if(idat_buf) kfree(idat_buf);
    (void)idat;
    return -1;
}

/* ================= BMP ================= */

static int bmp_decode(const u8 *data, u32 len, u32 **out_px, u32 *out_w, u32 *out_h){
    if(len < 54 || data[0] != 'B' || data[1] != 'M') return -1;
    u32 off = rd32be(data + 10) >> 24 | 0;   /* placeholder, replaced below */
    (void)off;
    u32 pixel_off = (u32)data[10] | ((u32)data[11] << 8) | ((u32)data[12] << 16) | ((u32)data[13] << 24);
    i32 width = (i32)((u32)data[18] | ((u32)data[19] << 8) | ((u32)data[20] << 16) | ((u32)data[21] << 24));
    i32 height = (i32)((u32)data[22] | ((u32)data[23] << 8) | ((u32)data[24] << 16) | ((u32)data[25] << 24));
    u16 planes = (u16)(data[26] | (data[27] << 8));
    u16 bpp = (u16)(data[28] | (data[29] << 8));
    u32 compression = (u32)data[30] | ((u32)data[31] << 8) | ((u32)data[32] << 16) | ((u32)data[33] << 24);
    if(planes != 1) return -1;
    if(compression != 0 && !(bpp == 32 && compression == 3)) return -1;   /* only BI_RGB / 32-bit BITFIELDS */
    int top_down = height < 0;
    if(top_down) height = -height;
    if(width <= 0 || height <= 0 || width > (i32)IMG_MAX_SIDE || height > (i32)IMG_MAX_SIDE) return -1;
    u32 stride = ((u32)width * bpp + 31) / 32 * 4;
    if(pixel_off + stride * (u32)height > len + 3) {
        /* some writers pad less; be lenient about the check for the last row */
        if(pixel_off >= len) return -1;
    }
    u32 pal[256];
    if(bpp == 8){
        u32 pal_off = 54;                     /* after BITMAPINFOHEADER */
        for(int i = 0; i < 256; i++){
            if(pal_off + 4 * (u32)i + 4 > len) return -1;
            pal[i] = ((u32)data[pal_off + 4 * i + 2] << 16) | ((u32)data[pal_off + 4 * i + 1] << 8) | data[pal_off + 4 * i];
        }
    }
    u32 *px = kmalloc((u32)width * (u32)height * 4);
    if(!px) return -1;
    for(i32 y = 0; y < height; y++){
        i32 src_y = top_down ? y : height - 1 - y;
        u32 row = pixel_off + (u32)src_y * stride;
        if(row >= len){ kfree(px); return -1; }
        for(i32 x = 0; x < width; x++){
            u32 c;
            if(bpp == 24){
                u32 p = row + (u32)x * 3;
                if(p + 3 > len){ kfree(px); return -1; }
                c = ((u32)data[p + 2] << 16) | ((u32)data[p + 1] << 8) | data[p];
            } else if(bpp == 32){
                u32 p = row + (u32)x * 4;
                if(p + 4 > len){ kfree(px); return -1; }
                c = ((u32)data[p + 2] << 16) | ((u32)data[p + 1] << 8) | data[p];
            } else if(bpp == 8){
                u32 p = row + (u32)x;
                if(p >= len){ kfree(px); return -1; }
                c = pal[data[p]];
            } else { kfree(px); return -1; }
            px[y * (u32)width + x] = c;
        }
    }
    *out_px = px; *out_w = (u32)width; *out_h = (u32)height;
    return 0;
}

/* ================= GIF (LZW), animated =================
 * Every frame is decoded onto a persistent canvas (frame offsets, transparency and
 * disposal handled) and snapshotted after compositing, so an animated GIF plays by
 * picking the frame for the current time. gif_decode_all returns all frames in one
 * buffer; gif_decode is the old first-frame-only entry (still what a plain picture
 * file wants). A damaged later frame ends the animation at the frames collected. */

#define GIF_MAX_FRAMES 128
#define GIF_ANIM_MAX_BYTES (96u * 1024 * 1024)

static int gif_decode_all(const u8 *data, u32 len, u32 **out_px, u32 *out_w, u32 *out_h,
                          u32 **out_anim, int *out_nframes, u32 **out_delays, u32 *out_total_ms){
    *out_anim = NULL; *out_nframes = 0; *out_delays = NULL; *out_total_ms = 0;
    if(len < 13) return -1;
    if(memcmp(data, "GIF87a", 6) && memcmp(data, "GIF89a", 6)) return -1;
    u32 width = (u32)data[6] | ((u32)data[7] << 8);
    u32 height = (u32)data[8] | ((u32)data[9] << 8);
    if(!width || !height || width > IMG_MAX_SIDE || height > IMG_MAX_SIDE) return -1;
    u32 npix = width * height;
    u32 pos = 10;
    u8 packed = data[10];
    int gct = (packed & 0x80) ? (2 << (packed & 7)) : 0;
    pos = 13;                           /* width(2) height(2) packed(1) bg(1) aspect(1) */
    u8 gct_table[256 * 3];
    if(gct){
        if(pos + (u32)gct * 3 > len) return -1;
        memcpy(gct_table, data + pos, (u32)gct * 3);
        pos += (u32)gct * 3;
    }
    u32 bg = 0xFF000000u;
    if(gct){
        u32 bgidx = data[11];
        bg = ((u32)gct_table[bgidx * 3] << 16) | ((u32)gct_table[bgidx * 3 + 1] << 8) | gct_table[bgidx * 3 + 2];
    }
    u32 *canvas = kmalloc((u64)npix * 4);
    u32 *prev = kmalloc((u64)npix * 4);
    if(!canvas || !prev){ kfree(canvas); kfree(prev); return -1; }
    for(u32 i = 0; i < npix; i++) canvas[i] = bg;
    u32 *anim = NULL; u32 anim_cap = 0; int nframes = 0;
    u32 delays[GIF_MAX_FRAMES]; u32 total_ms = 0;
    u32 transparent = 0xFFFFFFFFu;
    u32 delay_ms = 100;
    int disposal = 0;
    for(;;){
        if(pos >= len) break;
        u8 sep = data[pos++];
        if(sep == 0x3B) break;                       /* trailer */
        if(sep == 0x21){                             /* extension */
            if(pos >= len) break;
            u8 label = data[pos++];
            if(label == 0xF9 && pos + 2 <= len){     /* graphics control */
                u8 blk = data[pos];
                if(blk >= 4 && pos + 1 + (u32)blk + 1 <= len){
                    u8 gp = data[pos + 1];
                    disposal = (gp >> 2) & 7;
                    u32 dcs = (u32)data[pos + 2] | ((u32)data[pos + 3] << 8);
                    delay_ms = dcs * 10;
                    if(delay_ms < 20) delay_ms = 100;
                    transparent = (gp & 1) ? data[pos + 4] : 0xFFFFFFFFu;
                }
            }
            while(pos < len){ u8 sz = data[pos++]; if(sz == 0) break; pos += sz; }
            continue;
        }
        if(sep != 0x2C) break;                       /* not an image separator */
        if(pos + 9 > len) break;
        u32 left = (u32)data[pos] | ((u32)data[pos + 1] << 8);
        u32 top = (u32)data[pos + 2] | ((u32)data[pos + 3] << 8);
        u32 iw = (u32)data[pos + 4] | ((u32)data[pos + 5] << 8);
        u32 ih = (u32)data[pos + 6] | ((u32)data[pos + 7] << 8);
        u8 ipacked = data[pos + 8];
        pos += 9;
        const u8 *ct = NULL;
        u8 lct_table[256 * 3];
        if(ipacked & 0x80){                          /* local colour table */
            u32 n = 2u << (ipacked & 7);
            if(pos + n * 3 > len) break;
            memcpy(lct_table, data + pos, n * 3);
            ct = lct_table;
            pos += n * 3;
        } else if(gct) ct = gct_table;
        int interlaced = (ipacked & 0x40) != 0;
        if(!ct || iw == 0 || ih == 0 || pos >= len) break;
        u32 *dst_of = kmalloc(ih * 4);
        if(!dst_of) break;
        if(interlaced){
            static const u32 start[4] = { 0, 4, 2, 1 };
            static const u32 step[4] = { 8, 8, 4, 2 };
            u32 src = 0;
            for(int p = 0; p < 4; p++)
                for(u32 dst = start[p]; dst < ih; dst += step[p]) dst_of[src++] = dst;
        } else {
            for(u32 y = 0; y < ih; y++) dst_of[y] = y;
        }
        u8 min_code = data[pos++];
        if(min_code > 11){ kfree(dst_of); break; }
        /* the LZW data is a series of sub-blocks: gather them first */
        u8 *lzw = kmalloc(len - pos + 1);
        if(!lzw){ kfree(dst_of); break; }
        u32 lzw_n = 0;
        int bad = 0;
        for(;;){
            if(pos >= len){ bad = 1; break; }
            u8 sz = data[pos++];
            if(sz == 0) break;
            if(pos + sz > len){ bad = 1; break; }
            memcpy(lzw + lzw_n, data + pos, sz);
            lzw_n += sz;
            pos += sz;
        }
        if(bad){ kfree(lzw); kfree(dst_of); break; }
        /* LZW decode (variable code size, early-change = 1 as per the GIF spec) */
        int clear = 1 << min_code, eoi = clear + 1;
        int code_size = min_code + 1;
        int next = eoi + 1;
        u16 *prefix = kmalloc(4096 * 2);
        u8 *suffix = kmalloc(4096);
        u8 *stack_buf = kmalloc(4096 + 1);
        u8 *out = kmalloc((u64)iw * ih + 1);
        if(!prefix || !suffix || !stack_buf || !out){
            kfree(prefix); kfree(suffix); kfree(stack_buf); kfree(out);
            kfree(lzw); kfree(dst_of); break;
        }
        for(int i = 0; i < clear; i++){ prefix[i] = 0xFFFF; suffix[i] = (u8)i; }
        u32 bitpos = 0, o = 0;
        int prev_code = -1, dict_reset = 1;
        u8 first_char = 0;
        while(bitpos + (u32)code_size <= lzw_n * 8){
            u32 code = 0;
            for(int i = 0; i < code_size; i++){
                u8 bb = lzw[bitpos >> 3];
                code |= (u32)((bb >> (bitpos & 7)) & 1) << i;
                bitpos++;
            }
            if((int)code == clear){ code_size = min_code + 1; next = eoi + 1; prev_code = -1; dict_reset = 1; continue; }
            if((int)code == eoi) break;
            if(dict_reset){
                if((int)code >= clear){ bad = 1; break; }
                if(o >= iw * ih){ bad = 1; break; }
                out[o++] = (u8)code;
                first_char = (u8)code;
                prev_code = (int)code;
                dict_reset = 0;
                continue;
            }
            int cur = (int)code;
            int added = 0;
            if(cur > next){ bad = 1; break; }
            if(cur == next){                     /* KwKwK: prev + first(prev) */
                if(prev_code < 0 || next >= 4096){ bad = 1; break; }
                prefix[next] = (u16)prev_code;
                suffix[next] = first_char;
                next++;
                if(next == (1 << code_size) && code_size < 12) code_size++;
                added = 1;
            }
            int c = cur, stack_n = 0;
            while(c >= clear){
                if(stack_n >= 4096){ bad = 1; break; }
                stack_buf[stack_n++] = suffix[c];
                int pc = prefix[c];
                if(pc == 0xFFFF || pc >= next){ bad = 1; break; }
                c = pc;
            }
            if(bad) break;
            stack_buf[stack_n++] = (u8)c;
            first_char = (u8)c;
            while(stack_n){
                if(o >= iw * ih) break;
                out[o++] = stack_buf[--stack_n];
            }
            if(prev_code >= 0 && !added && next < 4096){
                prefix[next] = (u16)prev_code;
                suffix[next] = first_char;
                next++;
                if(next == (1 << code_size) && code_size < 12) code_size++;
            }
            prev_code = cur;
        }
        kfree(prefix); kfree(suffix); kfree(stack_buf); kfree(lzw);
        if(bad){ kfree(out); kfree(dst_of); break; }
        if(disposal == 3) memcpy(prev, canvas, (u64)npix * 4);
        /* composite this frame onto the canvas at its offset (clipped) */
        for(u32 y = 0; y < ih; y++){
            u32 dy = top + dst_of[y];
            if(dy >= height) continue;
            for(u32 x = 0; x < iw; x++){
                u32 dx = left + x;
                if(dx >= width) continue;
                u32 idx = out[y * iw + x];
                if(idx == transparent) continue;
                const u8 *p = ct + (idx & 255) * 3;
                canvas[dy * width + dx] = ((u32)p[0] << 16) | ((u32)p[1] << 8) | p[2];
            }
        }
        kfree(dst_of); kfree(out);
        /* snapshot the canvas as this frame */
        if(nframes < GIF_MAX_FRAMES && (u64)(nframes + 1) * npix * 4 <= GIF_ANIM_MAX_BYTES){
            if((u32)nframes == anim_cap){
                u32 ncap = anim_cap ? anim_cap * 2 : 4;
                u32 *na = kmalloc((u64)ncap * npix * 4);
                if(!na) break;
                if(anim) memcpy(na, anim, (u64)nframes * npix * 4);
                kfree(anim);
                anim = na; anim_cap = ncap;
            }
            memcpy(anim + (u64)nframes * npix, canvas, (u64)npix * 4);
            delays[nframes] = delay_ms;
            total_ms += delay_ms;
            nframes++;
        }
        /* disposal for the next frame */
        if(disposal == 2){
            u32 fill = transparent != 0xFFFFFFFFu ? 0xFF000000u : bg;
            for(u32 y = top; y < top + ih && y < height; y++)
                for(u32 x = left; x < left + iw && x < width; x++)
                    canvas[y * width + x] = fill;
        } else if(disposal == 3){
            memcpy(canvas, prev, (u64)npix * 4);
        }
        disposal = 0;
        transparent = 0xFFFFFFFFu;
        delay_ms = 100;
    }
    kfree(canvas); kfree(prev);
    if(nframes == 0){ kfree(anim); return -1; }
    u32 *dout = kmalloc(sizeof(u32) * (u32)nframes);
    if(!dout){ kfree(anim); return -1; }
    memcpy(dout, delays, sizeof(u32) * (u32)nframes);
    *out_px = anim; *out_w = width; *out_h = height;
    *out_anim = anim; *out_nframes = nframes; *out_delays = dout; *out_total_ms = total_ms;
    return 0;
}

static int gif_decode(const u8 *data, u32 len, u32 **out_px, u32 *out_w, u32 *out_h){
    u32 *anim = NULL, *delays = NULL, total = 0; int nf = 0;
    if(gif_decode_all(data, len, out_px, out_w, out_h, &anim, &nf, &delays, &total) != 0) return -1;
    if(nf > 1){
        u32 *one = kmalloc((u64)(*out_w) * (*out_h) * 4);
        if(one){ memcpy(one, anim, (u64)(*out_w) * (*out_h) * 4); *out_px = one; }
        kfree(anim);
    }
    kfree(delays);
    return 0;
}

/* ================= entry point ================= */

/* ================= JPEG (baseline DCT, Huffman) ================= */
/* Decodes baseline (SOF0/SOF1) and progressive (SOF2) JFIF/Exif JPEGs. A progressive
 * picture's coefficients are gathered over all its scans first, then transformed as a
 * baseline one would be. Integer IDCT and fixed-point YCbCr, so no floating point at
 * run time. */

typedef struct {
    u8  fast[512];          /* 9-bit fast path: code -> symbol index, or 255 */
    u8  size[257];
    u16 code[257];
    u8  values[256];
    u32 maxcode[18];
    int delta[17];
} jhuff_t;

typedef struct {
    const u8 *s, *end;      /* entropy byte stream */
    u32 code_buffer;        /* MSB-aligned bit buffer */
    int code_bits;
    u8  marker;             /* a marker that stopped the stream, else 0 */
    int nomore;
} jbits_t;

typedef struct {
    int id, h, v, tq;       /* component id, h/v sampling, quant table */
    int td, ta;             /* DC/AC Huffman tables (from the scan header) */
    int dcpred;
    int w2, h2;             /* decoded plane size (block-padded) */
    u8 *data;               /* the plane, w2*h2, one byte per sample */
    short *coef;            /* progressive: every block's coefficients (natural order, not dequantized) */
    int bw, bh;             /* ... blocks across and down (MCU-padded) */
} jcomp_t;

typedef struct {
    u16 quant[4][64];       /* natural order */
    jhuff_t hdc[4], hac[4];
    jcomp_t comp[4];
    int ncomp, W, H, hmax, vmax, mcux, mcuy, restart;
    int progressive;
    jbits_t b;
} jpeg_t;

static const u8 jdezig[64] = {
     0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};
static const u32 jbmask[17] = {0,1,3,7,15,31,63,127,255,511,1023,2047,4095,8191,16383,32767,65535};
static const int jbias[17]  = {0,-1,-3,-7,-15,-31,-63,-127,-255,-511,-1023,-2047,-4095,-8191,-16383,-32767,-65535};

static inline u8 jclamp(int x){ return x < 0 ? 0 : x > 255 ? 255 : (u8)x; }

static int jbuild_huff(jhuff_t *h, const u8 *count, const u8 *vals){
    int i, j, k = 0; u32 code;
    for(i = 0; i < 16; i++) for(j = 0; j < count[i]; j++){ if(k > 255) return -1; h->size[k++] = (u8)(i + 1); }
    h->size[k] = 0;
    code = 0; { int kk = 0;
    for(j = 1; j <= 16; j++){
        h->delta[j] = (int)((u32)kk - code);
        if(h->size[kk] == j){ while(h->size[kk] == j) h->code[kk++] = (u16)(code++); if(code - 1 >= (1u << j)) return -1; }
        h->maxcode[j] = code << (16 - j);
        code <<= 1;
    }
    h->maxcode[17] = 0xffffffff;
    memset(h->fast, 255, sizeof h->fast);
    for(i = 0; i < kk; i++){ int s = h->size[i]; if(s <= 9){ int c = h->code[i] << (9 - s), m = 1 << (9 - s); for(j = 0; j < m; j++) h->fast[c + j] = (u8)i; } }
    memcpy(h->values, vals, (u32)kk);
    }
    return 0;
}

static void jgrow(jbits_t *j){
    do {
        u32 b = j->nomore ? 0 : (j->s < j->end ? *j->s++ : (j->nomore = 1, 0));
        if(b == 0xff){
            int c = j->s < j->end ? *j->s++ : 0;
            while(c == 0xff) c = j->s < j->end ? *j->s++ : 0;
            if(c != 0){ j->marker = (u8)c; j->nomore = 1; }   /* keep b=0xff only if stuffed */
            if(c != 0) b = 0; /* a real marker: feed zeros from here */
        }
        if(j->nomore && b == 0 && j->marker) { j->code_bits += 8; continue; }
        j->code_buffer |= b << (24 - j->code_bits);
        j->code_bits += 8;
    } while(j->code_bits <= 24);
}

static int jdecode(jbits_t *j, const jhuff_t *h){
    if(j->code_bits < 16) jgrow(j);
    int c = (int)((j->code_buffer >> 23) & 511);
    int k = h->fast[c];
    if(k < 255){
        int s = h->size[k];
        if(s > j->code_bits) return -1;
        j->code_buffer <<= s; j->code_bits -= s;
        return h->values[k];
    }
    u32 temp = j->code_buffer >> 16;
    for(k = 10; k < 17; k++) if(temp < h->maxcode[k]) break;
    if(k == 17 || k > j->code_bits) return -1;
    c = (int)(((j->code_buffer >> (32 - k)) & jbmask[k]) + (u32)h->delta[k]);
    j->code_bits -= k; j->code_buffer <<= k;
    return h->values[c];
}

static int jreceive(jbits_t *j, int n){     /* n bits, sign-extended (JPEG coefficient) */
    if(n <= 0) return 0;
    if(j->code_bits < n) jgrow(j);
    int sgn = (i32)j->code_buffer >> 31;     /* 0 or -1 */
    u32 k = (j->code_buffer << n) | (j->code_buffer >> (32 - n));
    j->code_buffer = k & ~jbmask[n];
    k &= jbmask[n];
    j->code_bits -= n;
    return (int)k + (jbias[n] & ~sgn);
}

#define jf2f(x) ((int)((x) * 4096 + 0.5))
#define jfsh(x) ((x) * 4096)
#define JIDCT_1D(s0,s1,s2,s3,s4,s5,s6,s7) \
    int t0,t1,t2,t3,p1,p2,p3,p4,p5,x0,x1,x2,x3; \
    p2 = (s2); p3 = (s6); \
    p1 = (p2 + p3) * jf2f(0.5411961f); \
    t2 = p1 + p3 * jf2f(-1.847759065f); \
    t3 = p1 + p2 * jf2f(0.765366865f); \
    p2 = (s0); p3 = (s4); \
    t0 = jfsh(p2 + p3); t1 = jfsh(p2 - p3); \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2; \
    t0 = (s7); t1 = (s5); t2 = (s3); t3 = (s1); \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2; \
    p5 = (p3 + p4) * jf2f(1.175875602f); \
    t0 = t0 * jf2f(0.298631336f); t1 = t1 * jf2f(2.053119869f); \
    t2 = t2 * jf2f(3.072711026f); t3 = t3 * jf2f(1.501321110f); \
    p1 = p5 + p1 * jf2f(-0.899976223f); p2 = p5 + p2 * jf2f(-2.562915447f); \
    p3 = p3 * jf2f(-1.961570560f); p4 = p4 * jf2f(-0.390180644f); \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

static void jidct(u8 *out, int stride, short *data){
    int i, val[64], *v = val; short *d = data;
    for(i = 0; i < 8; i++, d++, v++){
        if(d[8]==0 && d[16]==0 && d[24]==0 && d[32]==0 && d[40]==0 && d[48]==0 && d[56]==0){
            int dc = d[0] * 4;
            v[0]=v[8]=v[16]=v[24]=v[32]=v[40]=v[48]=v[56] = dc;
        } else {
            JIDCT_1D(d[0],d[8],d[16],d[24],d[32],d[40],d[48],d[56])
            x0+=512; x1+=512; x2+=512; x3+=512;
            v[0]=(x0+t3)>>10; v[56]=(x0-t3)>>10;
            v[8]=(x1+t2)>>10; v[48]=(x1-t2)>>10;
            v[16]=(x2+t1)>>10; v[40]=(x2-t1)>>10;
            v[24]=(x3+t0)>>10; v[32]=(x3-t0)>>10;
        }
    }
    for(i = 0, v = val; i < 8; i++, v += 8, out += stride){
        JIDCT_1D(v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7])
        x0 += 65536 + (128<<17); x1 += 65536 + (128<<17);
        x2 += 65536 + (128<<17); x3 += 65536 + (128<<17);
        out[0]=jclamp((x0+t3)>>17); out[7]=jclamp((x0-t3)>>17);
        out[1]=jclamp((x1+t2)>>17); out[6]=jclamp((x1-t2)>>17);
        out[2]=jclamp((x2+t1)>>17); out[5]=jclamp((x2-t1)>>17);
        out[3]=jclamp((x3+t0)>>17); out[4]=jclamp((x3-t0)>>17);
    }
}

/* Returns -1 on error, else 1 if the block has only its DC (flat) coefficient, else 0. */
/* data must be all zero on entry; after use, jclear_block puts it back (cheaper than a
 * memset of all 64 for blocks that are mostly empty). */
static u8 jtouched[64]; static int njtouched;
static void jclear_block(short data[64]){
    data[0] = 0;
    for(int i = 0; i < njtouched; i++) data[jtouched[i]] = 0;
    njtouched = 0;
}
static int jdecode_block(jpeg_t *J, jcomp_t *c, short data[64]){
    njtouched = 0;
    int ac = 0;
    int t = jdecode(&J->b, &J->hdc[c->td]);
    if(t < 0) return -1;
    int diff = t ? jreceive(&J->b, t) : 0;
    c->dcpred += diff;
    u16 *q = J->quant[c->tq];
    data[0] = (short)(c->dcpred * q[0]);
    int k = 1;
    do {
        int rs = jdecode(&J->b, &J->hac[c->ta]);
        if(rs < 0) return -1;
        int s = rs & 15, r = rs >> 4;
        if(s == 0){ if(r != 15) break; k += 16; }
        else { k += r; if(k > 63) return -1; int z = jdezig[k]; data[z] = (short)(jreceive(&J->b, s) * q[z]); jtouched[njtouched++] = (u8)z; k++; ac = 1; }
    } while(k < 64);
    return ac ? 0 : 1;
}
/* Smaller pictures straight from the coefficients (as libjpeg's scaled decoding):
 * out(k) = sum over the lowest frequencies of c(u)/2 F(u) cos((2k+1)u pi/(2n)), which is
 * the full 8-point picture averaged over 2x2 (n=4) or 4x4 (n=2) pixels. */
static const int jT4[4][4] = {{1448,1892,1448,784},{1448,784,-1448,-1892},{1448,-784,-1448,1892},{1448,-1892,1448,-784}};
static const int jT2[2][2] = {{1448,1448},{1448,-1448}};
static void jidct_n(u8 *out, int stride, const short *d, int n){
    const int *T = n == 4 ? &jT4[0][0] : &jT2[0][0];
    i64 rows[16];
    for(int v = 0; v < n; v++)                       /* along x, for each frequency row v */
        for(int k = 0; k < n; k++){
            i64 acc = 0;
            for(int u = 0; u < n; u++) acc += (i64)T[k * n + u] * d[v * 8 + u];
            rows[v * n + k] = acc;                   /* scaled by 4096 */
        }
    for(int l = 0; l < n; l++, out += stride)
        for(int k = 0; k < n; k++){
            i64 acc = 0;
            for(int v = 0; v < n; v++) acc += (i64)T[l * n + v] * rows[v * n + k];
            out[k] = jclamp((int)((acc + ((i64)1 << 23)) >> 24) + 128);
        }
}
/* a flat block at any size */
static void jfill(u8 *out, int stride, int dc, int bs){
    int v = (dc * 4 * 4096 + 65536 + (128 << 17)) >> 17;
    u8 c = jclamp(v);
    for(int i = 0; i < bs; i++, out += stride) for(int k = 0; k < bs; k++) out[k] = c;
}
/* a block with only its DC coefficient is one flat colour */
static void jidct_dc(u8 *out, int stride, int dc){
    int v = (dc * 4 * 4096 + 65536 + (128 << 17)) >> 17;   /* the same rounding as jidct */
    u8 c = jclamp(v);
    u32 four = (u32)c * 0x01010101u;
    for(int i = 0; i < 8; i++, out += stride){ ((u32 *)out)[0] = four; ((u32 *)out)[1] = four; }
}

static void jrestart(jpeg_t *J){
    if(J->b.code_bits < 24) jgrow(&J->b);
    J->b.code_buffer = 0; J->b.code_bits = 0; J->b.nomore = 0; J->b.marker = 0;
    for(int i = 0; i < J->ncomp; i++) J->comp[i].dcpred = 0;
}

/* The decoder works in steps, so a video player can spread a frame over several GUI
 * ticks: jpeg_setup (headers, up to the scan), jpeg_rows (some rows of blocks), jpeg_colour
 * (some rows of pixels). jpeg_decode runs them all at once. */
typedef struct {
    jpeg_t J;
    int scale;                /* 0: full size, 1: 1/2, 2: 1/4, 3: 1/8 */
    int ow, oh;               /* the output size */
    int row, todo;            /* next MCU row; MCUs left until a restart marker */
    int crow;                 /* next pixel row to colour-convert */
    u32 *out;
    int *mapy, *mapb, *mapr;  /* per column: the sample each component uses */
} jjob_t;

static void jjob_free(jjob_t *jb){
    if(!jb) return;
    for(int i = 0; i < 4; i++){
        if(jb->J.comp[i].data) kfree(jb->J.comp[i].data);
        if(jb->J.comp[i].coef) kfree(jb->J.comp[i].coef);
    }
    if(jb->out) kfree(jb->out);
    if(jb->mapy) kfree(jb->mapy);
    kfree(jb);
}

/* ---- progressive JPEG ---- */

static int jgetbits(jbits_t *j, int n){                 /* n bits, unsigned */
    if(n <= 0) return 0;
    if(j->code_bits < n) jgrow(j);
    u32 k = j->code_buffer >> (32 - n);
    j->code_buffer <<= n; j->code_bits -= n;
    return (int)k;
}

/* Where a scan's entropy-coded data ends: the first marker that is not a restart. */
static const u8 *jscan_end(const u8 *p, const u8 *end){
    while(p + 1 < end){
        if(p[0] == 0xFF && p[1] != 0 && p[1] != 0xFF && !(p[1] >= 0xD0 && p[1] <= 0xD7)) return p;
        p++;
    }
    return end;
}

/* One block of one scan. ss..se: the band of coefficients; ah/al: successive approximation. */
static int jprog_block(jpeg_t *J, jcomp_t *c, short *d, int ss, int se, int ah, int al, int *eobrun){
    jbits_t *b = &J->b;
    if(ss == 0){                                        /* DC */
        if(ah == 0){
            int t = jdecode(b, &J->hdc[c->td]);
            if(t < 0 || t > 16) return -1;
            c->dcpred += t ? jreceive(b, t) : 0;
            d[0] = (short)(c->dcpred * (1 << al));
        } else if(jgetbits(b, 1)) d[0] = (short)(d[0] | (1 << al));
        return 0;
    }
    if(ah == 0){                                        /* AC, first pass over this band */
        if(*eobrun){ (*eobrun)--; return 0; }
        for(int k = ss; k <= se; ){
            int rs = jdecode(b, &J->hac[c->ta]);
            if(rs < 0) return -1;
            int s = rs & 15, r = rs >> 4;
            if(s == 0){
                if(r < 15){ *eobrun = (1 << r) - 1; if(r) *eobrun += jgetbits(b, r); break; }
                k += 16;
                continue;
            }
            k += r;
            if(k > 63) return -1;
            d[jdezig[k]] = (short)(jreceive(b, s) * (1 << al));
            k++;
        }
        return 0;
    }
    /* AC refinement: one more bit for coefficients already non-zero, and new ones of +-1 */
    short bit = (short)(1 << al);
    if(*eobrun){
        (*eobrun)--;
        for(int k = ss; k <= se; k++){
            short *p = &d[jdezig[k]];
            if(*p && jgetbits(b, 1) && !(*p & bit)) *p = (short)(*p > 0 ? *p + bit : *p - bit);
        }
        return 0;
    }
    int k = ss;
    do {
        int rs = jdecode(b, &J->hac[c->ta]);
        if(rs < 0) return -1;
        int s = rs & 15, r = rs >> 4;
        if(s == 0){
            if(r < 15){ *eobrun = (1 << r) - 1; if(r) *eobrun += jgetbits(b, r); r = 64; }
        } else {
            if(s != 1) return -1;
            s = jgetbits(b, 1) ? bit : -bit;
        }
        while(k <= se){
            short *p = &d[jdezig[k++]];
            if(*p){
                if(jgetbits(b, 1) && !(*p & bit)) *p = (short)(*p > 0 ? *p + bit : *p - bit);
            } else {
                if(r == 0){ *p = (short)s; break; }
                r--;
            }
        }
    } while(k <= se);
    return 0;
}

/* Reads every scan of a progressive JPEG (the first SOS segment is sos, its data starts at p),
 * then turns the coefficients into the component planes. */
static int jprog_decode(jjob_t *jb, const u8 *sos, const u8 *p, const u8 *end){
    jpeg_t *J = &jb->J;
    for(int i = 0; i < J->ncomp; i++){
        jcomp_t *c = &J->comp[i];
        c->bw = J->mcux * c->h; c->bh = J->mcuy * c->v;
        u64 n = (u64)c->bw * c->bh * 64 * sizeof(short);
        if(n > IMG_MAX_OUT * 2) return -1;
        c->coef = kmalloc((u32)n);
        if(!c->coef) return -1;
        memset(c->coef, 0, (u32)n);
    }
    for(;;){
        /* the scan header */
        int ns = sos[0];
        if(ns < 1 || ns > 4) return -1;
        jcomp_t *sc[4];
        const u8 *c = sos + 1;
        for(int i = 0; i < ns; i++){
            sc[i] = NULL;
            for(int k = 0; k < J->ncomp; k++) if(J->comp[k].id == c[0]){ sc[i] = &J->comp[k]; sc[i]->td = c[1] >> 4; sc[i]->ta = c[1] & 15; }
            if(!sc[i]) return -1;
            c += 2;
        }
        int ss = c[0], se = c[1], ah = c[2] >> 4, al = c[2] & 15;
        if(ss > 63 || se > 63 || ss > se || al > 13 || (ss == 0 && se != 0) || (ss && ns != 1)) return -1;
        const u8 *se_end = jscan_end(p, end);
        J->b.s = p; J->b.end = se_end;
        J->b.code_buffer = 0; J->b.code_bits = 0; J->b.marker = 0; J->b.nomore = 0;
        for(int i = 0; i < J->ncomp; i++) J->comp[i].dcpred = 0;
        int eobrun = 0, todo = J->restart ? J->restart : 0x7fffffff;
        if(ns == 1){
            /* one component: its own blocks in raster order (not MCU-padded) */
            jcomp_t *cp = sc[0];
            int cw = (J->W * cp->h + J->hmax - 1) / J->hmax, ch = (J->H * cp->v + J->vmax - 1) / J->vmax;
            int nbx = (cw + 7) / 8, nby = (ch + 7) / 8;
            for(int by = 0; by < nby; by++) for(int bx = 0; bx < nbx; bx++){
                if(jprog_block(J, cp, cp->coef + ((u32)by * cp->bw + bx) * 64, ss, se, ah, al, &eobrun) != 0) return -1;
                if(J->restart && --todo == 0){ jrestart(J); eobrun = 0; todo = J->restart; }
            }
        } else {
            for(int my = 0; my < J->mcuy; my++) for(int mx = 0; mx < J->mcux; mx++){
                for(int i = 0; i < ns; i++){
                    jcomp_t *cp = sc[i];
                    for(int by = 0; by < cp->v; by++) for(int bx = 0; bx < cp->h; bx++){
                        int x = mx * cp->h + bx, y = my * cp->v + by;
                        if(jprog_block(J, cp, cp->coef + ((u32)y * cp->bw + x) * 64, ss, se, ah, al, &eobrun) != 0) return -1;
                    }
                }
                if(J->restart && --todo == 0){ jrestart(J); eobrun = 0; todo = J->restart; }
            }
        }
        /* the segments up to the next scan (tables can change between scans), or the end */
        p = se_end;
        const u8 *next = NULL;
        while(p + 4 <= end){
            if(p[0] != 0xFF){ p++; continue; }
            u8 m = p[1];
            if(m == 0xFF){ p++; continue; }
            if(m == 0xD9){ p = end; break; }               /* EOI */
            if(m == 0 || (m >= 0xD0 && m <= 0xD7)){ p += 2; continue; }
            int L = (p[2] << 8) | p[3];
            const u8 *seg = p + 4, *segend = p + 2 + L;
            if(L < 2 || segend > end) { p = end; break; }
            if(m == 0xC4){
                while(seg < segend){
                    int tc = seg[0] >> 4, th = seg[0] & 15; seg++;
                    if(th > 3) return -1;
                    int total = 0; for(int i = 0; i < 16; i++) total += seg[i];
                    if(seg + 16 + total > segend) return -1;
                    if(jbuild_huff(tc ? &J->hac[th] : &J->hdc[th], seg, seg + 16) != 0) return -1;
                    seg += 16 + total;
                }
            } else if(m == 0xDD && L >= 4) J->restart = (seg[0] << 8) | seg[1];
            p = segend;
            if(m == 0xDA){ next = seg; break; }
        }
        if(!next) break;                                   /* EOI, or a truncated file: show what came */
        sos = next;
    }
    /* dequantize and transform every block into the planes */
    int bs = 8 >> jb->scale;
    static short blk[64];
    for(int i = 0; i < J->ncomp; i++){
        jcomp_t *cp = &J->comp[i];
        const u16 *q = J->quant[cp->tq];
        for(int by = 0; by < cp->bh; by++) for(int bx = 0; bx < cp->bw; bx++){
            const short *co = cp->coef + ((u32)by * cp->bw + bx) * 64;
            int flat = 1;
            for(int z = 0; z < 64; z++){ blk[z] = (short)(co[z] * q[z]); if(z && co[z]) flat = 0; }
            u8 *dst = cp->data + by * bs * cp->w2 + bx * bs;
            if(jb->scale == 0){ if(flat) jidct_dc(dst, cp->w2, blk[0]); else jidct(dst, cp->w2, blk); }
            else if(flat || bs == 1) jfill(dst, cp->w2, blk[0], bs);
            else jidct_n(dst, cp->w2, blk, bs);
        }
        kfree(cp->coef); cp->coef = NULL;
    }
    return 0;
}

/* Reads the headers and gets ready to decode the scan. NULL if the JPEG cannot be decoded. */
static jjob_t *jpeg_setup(const u8 *data, u32 len, int scale){
    if(len < 2 || data[0] != 0xFF || data[1] != 0xD8) return NULL;
    jjob_t *jb = kmalloc(sizeof *jb);
    if(!jb) return NULL;
    memset(jb, 0, sizeof *jb);
    jb->scale = scale < 0 ? 0 : scale > 3 ? 3 : scale;
    jpeg_t *J = &jb->J;
    const u8 *p = data + 2, *end = data + len;
    int got_sof = 0;
    for(;;){
        if(p >= end) goto fail;
        if(*p != 0xFF){ p++; continue; }
        while(p < end && *p == 0xFF) p++;         /* skip fill bytes */
        if(p >= end) goto fail;
        u8 m = *p++;
        if(m == 0xD9) goto fail;                   /* EOI */
        if(m == 0x01 || (m >= 0xD0 && m <= 0xD7)) continue;   /* standalone */
        if(p + 2 > end) goto fail;
        int L = (p[0] << 8) | p[1];
        const u8 *seg = p + 2, *segend = p + L;
        if(segend > end || L < 2) goto fail;
        p = segend;

        if(m == 0xDB){                              /* DQT */
            while(seg < segend){
                int pq = seg[0] >> 4, tq = seg[0] & 15; seg++;
                if(tq > 3) goto fail;
                for(int i = 0; i < 64; i++){
                    int val = pq ? ((seg[0] << 8) | seg[1]) : seg[0];
                    seg += pq ? 2 : 1;
                    J->quant[tq][jdezig[i]] = (u16)val;
                }
            }
        } else if(m == 0xC4){                        /* DHT */
            while(seg < segend){
                int tc = seg[0] >> 4, th = seg[0] & 15; seg++;
                if(th > 3) goto fail;
                int total = 0; for(int i = 0; i < 16; i++) total += seg[i];
                if(seg + 16 + total > segend) goto fail;
                if(jbuild_huff(tc ? &J->hac[th] : &J->hdc[th], seg, seg + 16) != 0) goto fail;
                seg += 16 + total;
            }
        } else if(m == 0xDD){                        /* DRI */
            if(seg + 2 > segend) goto fail;
            J->restart = (seg[0] << 8) | seg[1];
        } else if(m == 0xC0 || m == 0xC1 || m == 0xC2){   /* SOF0/SOF1 baseline, SOF2 progressive */
            J->progressive = m == 0xC2;
            if(seg[0] != 8) goto fail;               /* 8-bit only */
            J->H = (seg[1] << 8) | seg[2];
            J->W = (seg[3] << 8) | seg[4];
            J->ncomp = seg[5];
            if(J->ncomp < 1 || J->ncomp > 4) goto fail;
            if(J->W < 1 || J->H < 1 || J->W > (int)IMG_MAX_SIDE || J->H > (int)IMG_MAX_SIDE) goto fail;
            const u8 *c = seg + 6;
            for(int i = 0; i < J->ncomp; i++){
                J->comp[i].id = c[0];
                J->comp[i].h  = c[1] >> 4;
                J->comp[i].v  = c[1] & 15;
                J->comp[i].tq = c[2];
                if(J->comp[i].h < 1 || J->comp[i].h > 4 || J->comp[i].v < 1 || J->comp[i].v > 4) goto fail;
                c += 3;
            }
            got_sof = 1;
        } else if(m == 0xDA){                         /* SOS */
            if(!got_sof) goto fail;
            int ns = seg[0]; const u8 *c = seg + 1;
            if(!J->progressive)
            for(int i = 0; i < ns; i++){
                int cs = c[0], td = c[1] >> 4, ta = c[1] & 15; c += 2;
                for(int k = 0; k < J->ncomp; k++) if(J->comp[k].id == cs){ J->comp[k].td = td; J->comp[k].ta = ta; }
            }
            J->b.s = p; J->b.end = end;
            J->b.code_buffer = 0; J->b.code_bits = 0; J->b.marker = 0; J->b.nomore = 0;
            J->hmax = J->vmax = 1;
            for(int i = 0; i < J->ncomp; i++){
                if(J->comp[i].h > J->hmax) J->hmax = J->comp[i].h;
                if(J->comp[i].v > J->vmax) J->vmax = J->comp[i].v;
            }
            J->mcux = (J->W + 8 * J->hmax - 1) / (8 * J->hmax);
            J->mcuy = (J->H + 8 * J->vmax - 1) / (8 * J->vmax);
            int bs = 8 >> jb->scale;                    /* pixels per block side */
            for(int i = 0; i < J->ncomp; i++){
                J->comp[i].w2 = J->mcux * J->comp[i].h * bs;
                J->comp[i].h2 = J->mcuy * J->comp[i].v * bs;
                J->comp[i].data = kmalloc((u32)J->comp[i].w2 * J->comp[i].h2);
                if(!J->comp[i].data) goto fail;
            }
            jb->ow = (J->W + (1 << jb->scale) - 1) >> jb->scale;
            jb->oh = (J->H + (1 << jb->scale) - 1) >> jb->scale;
            u64 need = (u64)jb->ow * jb->oh * 4;
            if(need > IMG_MAX_OUT) goto fail;
            jb->out = kmalloc((u32)need);
            if(!jb->out) goto fail;
            jb->todo = J->restart ? J->restart : 0x7fffffff;
            if(J->progressive){
                if(jprog_decode(jb, seg, p, end) != 0) goto fail;
                jb->row = J->mcuy;                     /* every block is already in the planes */
            }
            return jb;
        }
    }
fail:
    jjob_free(jb);
    return NULL;
}

/* Decodes up to n rows of MCUs. 1 when every row is done, 0 if more remain, -1 on error. */
static int jpeg_rows(jjob_t *jb, int n){
    jpeg_t *J = &jb->J;
    for(; n > 0 && jb->row < J->mcuy; n--, jb->row++){
        int my = jb->row;
        for(int mx = 0; mx < J->mcux; mx++){
            for(int ci = 0; ci < J->ncomp; ci++){
                jcomp_t *cp = &J->comp[ci];
                for(int by = 0; by < cp->v; by++){
                    for(int bx = 0; bx < cp->h; bx++){
                        static short blk[64];             /* stays zeroed between blocks */
                        int flat = jdecode_block(J, cp, blk);
                        if(flat < 0){ jclear_block(blk); return -1; }
                        int bs = 8 >> jb->scale;
                        int ox = (mx * cp->h + bx) * bs, oy = (my * cp->v + by) * bs;
                        u8 *dst = cp->data + oy * cp->w2 + ox;
                        if(jb->scale == 0){
                            if(flat) jidct_dc(dst, cp->w2, blk[0]);
                            else jidct(dst, cp->w2, blk);
                        } else if(flat || bs == 1) jfill(dst, cp->w2, blk[0], bs);
                        else jidct_n(dst, cp->w2, blk, bs);
                        jclear_block(blk);
                    }
                }
            }
            if(J->restart && --jb->todo == 0 && !(mx == J->mcux - 1 && my == J->mcuy - 1)){
                jrestart(J); jb->todo = J->restart;
            }
        }
    }
    return jb->row >= J->mcuy ? 1 : 0;
}

/* Converts up to n rows of pixels to RGB (all MCU rows must be decoded first).
 * 1 when the picture is complete. */
static int jpeg_colour(jjob_t *jb, int n){
    jpeg_t *J = &jb->J;
    jcomp_t *Y = &J->comp[0];
    u32 *out = jb->out;
    static int cr_r[256], cb_b[256], cr_g[256], cb_g[256], tables = 0;
    static u8 rl[1024];
    if(!tables){
        for(int i = 0; i < 256; i++){
            int c = i - 128;
            cr_r[i] = (91881 * c + 32768) >> 16; cb_b[i] = (116130 * c + 32768) >> 16;
            cr_g[i] = 46802 * c; cb_g[i] = 22554 * c;
        }
        for(int i = 0; i < 1024; i++) rl[i] = jclamp(i - 384);
        tables = 1;
    }
    const u8 *R = rl + 384;
    if(J->ncomp == 1){
        for(; n > 0 && jb->crow < jb->oh; n--, jb->crow++){
            int y = jb->crow;
            const u8 *yr = Y->data + (y * Y->v / J->vmax) * Y->w2;
            u32 *o = out + (u64)y * jb->ow;
            for(int x = 0; x < jb->ow; x++){ u32 v = yr[x * Y->h / J->hmax]; o[x] = (v << 16) | (v << 8) | v; }
        }
        return jb->crow >= jb->oh;
    }
    jcomp_t *Cb = &J->comp[1], *Cr = &J->comp[2];
    if(!jb->mapy){
        jb->mapy = kmalloc(sizeof(int) * (u32)jb->ow * 3);
        if(!jb->mapy) return -1;
        jb->mapb = jb->mapy + jb->ow; jb->mapr = jb->mapb + jb->ow;
        for(int x = 0; x < jb->ow; x++){
            jb->mapy[x] = x * Y->h / J->hmax; jb->mapb[x] = x * Cb->h / J->hmax; jb->mapr[x] = x * Cr->h / J->hmax;
        }
    }
    int *mapy = jb->mapy, *mapb = jb->mapb, *mapr = jb->mapr;
    int fast = Y->h == J->hmax && Y->v == J->vmax && Cb->h == 1 && Cr->h == 1 && Cb->v == Cr->v && J->hmax == 2;
    for(; n > 0 && jb->crow < jb->oh; n--, jb->crow++){
        int y = jb->crow;
        const u8 *yr = Y->data + (y * Y->v / J->vmax) * Y->w2;
        const u8 *br = Cb->data + (y * Cb->v / J->vmax) * Cb->w2;
        const u8 *rr = Cr->data + (y * Cr->v / J->vmax) * Cr->w2;
        u32 *o = out + (u64)y * jb->ow;
        int x = 0;
        if(fast){
            /* 4:2:0 and 4:2:2: one chroma pair for each two pixels */
            for(; x + 1 < jb->ow; x += 2){
                int cb = br[x >> 1], cr = rr[x >> 1];
                int ra = cr_r[cr], ga = (cb_g[cb] + cr_g[cr] + 32768) >> 16, ba = cb_b[cb];
                int y0 = yr[x], y1 = yr[x + 1];
                o[x]     = ((u32)R[y0 + ra] << 16) | ((u32)R[y0 - ga] << 8) | R[y0 + ba];
                o[x + 1] = ((u32)R[y1 + ra] << 16) | ((u32)R[y1 - ga] << 8) | R[y1 + ba];
            }
        }
        for(; x < jb->ow; x++){
            int yy = yr[mapy[x]], cb = br[mapb[x]], cr = rr[mapr[x]];
            o[x] = ((u32)R[yy + cr_r[cr]] << 16) | ((u32)R[yy - ((cb_g[cb] + cr_g[cr] + 32768) >> 16)] << 8) | R[yy + cb_b[cb]];
        }
    }
    return jb->crow >= jb->oh;
}

static int jpeg_decode(const u8 *data, u32 len, u32 **out_px, u32 *out_w, u32 *out_h){
    jjob_t *jb = jpeg_setup(data, len, 0);
    if(!jb) return -1;
    if(jpeg_rows(jb, 1 << 30) != 1 || jpeg_colour(jb, 1 << 30) != 1){ jjob_free(jb); return -1; }
    *out_px = jb->out; *out_w = (u32)jb->ow; *out_h = (u32)jb->oh;
    jb->out = NULL;
    jjob_free(jb);
    return 0;
}

/* ---- steps, for the video player ---- */
/* scale: 0 full size, 1 half, 2 quarter, 3 eighth (each side) */
void *jpeg_job_start(const u8 *data, u32 len, int scale){ return jpeg_setup(data, len, scale); }
/* The picture's full size, from the headers (for choosing a scale). */
void jpeg_job_size(void *job, u32 *w, u32 *h){ jjob_t *jb = job; *w = (u32)jb->J.W; *h = (u32)jb->J.H; }
/* Does about 'work' rows (of 16 pixels decoded, or of pixels converted). 1: the picture
 * is ready, 0: more to do, -1: broken. */
int jpeg_job_step(void *job, int work){
    jjob_t *jb = job;
    if(jb->row < jb->J.mcuy){ int r = jpeg_rows(jb, work); return r < 0 ? -1 : 0; }
    return jpeg_colour(jb, work * 16);
}
u32 *jpeg_job_take(void *job, u32 *w, u32 *h){
    jjob_t *jb = job;
    u32 *px = jb->out; *w = (u32)jb->ow; *h = (u32)jb->oh;
    jb->out = NULL;
    jjob_free(jb);
    return px;
}
void jpeg_job_abort(void *job){ jjob_free(job); }

/* The JPEG decoder for other users (the video player): RGB pixels in a kmalloc'd buffer. */
int jpeg_decode_rgb(const u8 *data, u32 len, u32 **px, u32 *w, u32 *h){ return jpeg_decode(data, len, px, w, h); }

int web_add_image(int idx, const char *data, u32 len){
    if(idx < 0 || idx >= nimages) return -1;
    image_t *im = &images[idx];
    if(im->state == 1) return 0;                        /* already decoded */
    u32 *px = NULL; u32 w = 0, h = 0;
    const u8 *d = (const u8 *)data;
    int ok = -1, ss = 1;
    int is_svg = 0;
    u32 *animbuf = NULL, *fdelays = NULL, ftotal = 0; int nfr = 0;
    if(len >= 5){
        /* "<svg" or an XML header with an <svg> tag soon after it (after a BOM or spaces) */
        u32 lim = len < 1024 ? len : 1024;
        for(u32 k = 0; k + 4 <= lim && !is_svg; k++)
            if(d[k] == '<' && (d[k + 1] | 32) == 's' && (d[k + 2] | 32) == 'v' && (d[k + 3] | 32) == 'g' && (d[k + 4] == ' ' || d[k + 4] == '>' || d[k + 4] == '\n' || d[k + 4] == '\t' || d[k + 4] == '\r')) is_svg = 1;
        if(is_svg && d[0] == 0x89) is_svg = 0;
    }
    if(is_svg) ok = svg_decode(d, len, &px, &w, &h, &ss);
    else if(len >= 8 && d[0] == 0x89 && d[1] == 'P') ok = png_decode(d, len, &px, &w, &h);
    else if(len >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) ok = jpeg_decode(d, len, &px, &w, &h);
    else if(len >= 2 && d[0] == 'B' && d[1] == 'M') ok = bmp_decode(d, len, &px, &w, &h);
    else if(len >= 6 && !memcmp(d, "GIF8", 4)) ok = gif_decode_all(d, len, &px, &w, &h, &animbuf, &nfr, &fdelays, &ftotal);
    else if(len >= 16 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) ok = webp_decode(d, len, &px, &w, &h);
    if(ok != 0){ im->state = 2; return -1; }
    {
        u64 bytes = animbuf ? (u64)nfr * w * h * 4 : (u64)w * h * 4;
        if(img_bytes + bytes > IMG_BUDGET && animbuf && nfr > 1){
            /* too much animation for this page's budget: keep frame 0, static */
            u32 *one = kmalloc((u64)w * h * 4);
            if(one){
                memcpy(one, animbuf, (u64)w * h * 4);
                kfree(animbuf); kfree(fdelays);
                animbuf = NULL; fdelays = NULL; nfr = 0; ftotal = 0;
                px = one; bytes = (u64)w * h * 4;
            }
        }
        if(img_bytes + bytes > IMG_BUDGET){ kfree(px); kfree(fdelays); im->state = 2; return -1; }   /* px is animbuf when animated: freed once */
        if(im->pixels) kfree(im->pixels);
        im->pixels = px; im->w = w; im->h = h; im->state = 1; im->ss = ss;
        im->anim = animbuf; im->fdelay = fdelays; im->nframes = nfr; im->ftotal = ftotal;
        img_bytes += (u32)bytes;
    }
    return 0;
}

/* ================= whole picture files (include/amdroid/img.h) ================= */

#define FILE_MAX_SIDE 8192
#define FILE_MAX_PIX  (9u * 1024 * 1024)      /* what fits in the kernel heap while decoding */

static u32 be32(const u8 *p){ return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 le32(const u8 *p){ return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0]; }

int img_probe(const u8 *d, u32 len, u32 *w, u32 *h){
    *w = *h = 0;
    if(len >= 24 && !memcmp(d, "\x89PNG", 4)){ *w = be32(d + 16); *h = be32(d + 20); }
    else if(len >= 10 && !memcmp(d, "GIF8", 4)){ *w = d[6] | d[7] << 8; *h = d[8] | d[9] << 8; }
    else if(len >= 26 && d[0] == 'B' && d[1] == 'M'){
        i32 bh = (i32)le32(d + 22);
        *w = le32(d + 18); *h = (u32)(bh < 0 ? -bh : bh);
    }
    else if(len >= 30 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)){
        if(!memcmp(d + 12, "VP8 ", 4)){ *w = (d[26] | d[27] << 8) & 0x3FFF; *h = (d[28] | d[29] << 8) & 0x3FFF; }
        else if(!memcmp(d + 12, "VP8L", 4)){ u32 v = le32(d + 21); *w = (v & 0x3FFF) + 1; *h = ((v >> 14) & 0x3FFF) + 1; }
        else if(!memcmp(d + 12, "VP8X", 4)){ *w = (le32(d + 24) & 0xFFFFFF) + 1; *h = (le32(d + 27) & 0xFFFFFF) + 1; }
    }
    else if(len >= 4 && d[0] == 0xFF && d[1] == 0xD8){
        u32 i = 2;
        while(i + 9 < len){
            if(d[i] != 0xFF){ i++; continue; }
            u8 m = d[i + 1];
            if(m == 0xFF){ i++; continue; }
            if(m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC){
                *h = d[i + 5] << 8 | d[i + 6]; *w = d[i + 7] << 8 | d[i + 8];
                break;
            }
            if(m == 0x01 || (m >= 0xD0 && m <= 0xD9)){ i += 2; continue; }
            i += 2 + (u32)(d[i + 2] << 8 | d[i + 3]);
        }
    }
    return *w && *h ? 0 : -1;
}

const char *img_decode(const u8 *d, u32 len, u32 want_w, u32 want_h,
                       u32 **px, u32 *w, u32 *h, u32 *full_w, u32 *full_h){
    *px = 0; *w = *h = *full_w = *full_h = 0;
    if(!d || len < 12) return "that is not a picture";
    int jpeg = d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF;
    int svg = 0;
    for(u32 k = 0; k + 4 < len && k < 1024 && d[0] != 0x89; k++)
        if(d[k] == '<' && (d[k + 1] | 32) == 's' && (d[k + 2] | 32) == 'v' && (d[k + 3] | 32) == 'g'){ svg = 1; break; }
    u32 fw = 0, fh = 0;
    if(!svg){
        if(img_probe(d, len, &fw, &fh) != 0) return "not a PNG, JPEG, BMP, GIF, WebP or SVG picture";
        *full_w = fw; *full_h = fh;
        if(fw > FILE_MAX_SIDE || fh > FILE_MAX_SIDE) return "the picture is too large (8192 pixels a side at most)";
        if(!jpeg && (u64)fw * fh > FILE_MAX_PIX) return "the picture is too large for this format (9 megapixels at most)";
    }
    u32 keep_side = img_max_side, keep_out = img_max_out;
    img_max_side = FILE_MAX_SIDE;
    img_max_out = FILE_MAX_PIX * 4 + 65536;
    int ok = -1, ss = 1;
    if(svg) ok = svg_decode(d, len, px, w, h, &ss);
    else if(d[0] == 0x89 && d[1] == 'P') ok = png_decode(d, len, px, w, h);
    else if(jpeg){
        /* halve while it stays at least as big as asked, and until it fits */
        int scale = 0;
        while(scale < 3 && ((u64)(fw >> scale) * (fh >> scale) > FILE_MAX_PIX ||
              ((fw >> (scale + 1)) >= want_w && (fh >> (scale + 1)) >= want_h))) scale++;
        void *job = jpeg_job_start(d, len, scale);
        if(job){
            int r;
            while((r = jpeg_job_step(job, 64)) == 0){}
            if(r == 1){ *px = jpeg_job_take(job, w, h); ok = *px ? 0 : -1; }
            else jpeg_job_abort(job);
        }
    }
    else if(d[0] == 'B') ok = bmp_decode(d, len, px, w, h);
    else if(d[0] == 'G') ok = gif_decode(d, len, px, w, h);
    else ok = webp_decode(d, len, px, w, h);
    img_max_side = keep_side; img_max_out = keep_out;
    if(ok != 0 || !*px){ *px = 0; return "the picture could not be read (damaged, interlaced, or too large)"; }
    if(svg){ *full_w = *w / (u32)(ss > 0 ? ss : 1); *full_h = *h / (u32)(ss > 0 ? ss : 1); }
    return 0;
}

void img_scale(const u32 *src, u32 sw, u32 sh, u32 *dst, u32 dw, u32 dh, int fit, u32 back){
    if(!src || !dst || !sw || !sh || !dw || !dh) return;
    /* source pixels per destination pixel, 16.16 */
    u64 rx = ((u64)sw << 16) / dw, ry = ((u64)sh << 16) / dh;
    u64 r = fit ? (rx > ry ? rx : ry) : (rx < ry ? rx : ry);
    if(!r) r = 1;
    long long ox = ((long long)((u64)sw << 16) - (long long)(r * dw)) / 2;
    long long oy = ((long long)((u64)sh << 16) - (long long)(r * dh)) / 2;
    /* several samples a pixel when shrinking, so it does not sparkle */
    int n = (int)((r + 0xFFFF) >> 16);
    if(n < 1) n = 1;
    if(n > 4) n = 4;
    u32 br = (back >> 16) & 255, bg = (back >> 8) & 255, bb = back & 255;
    for(u32 y = 0; y < dh; y++)
        for(u32 x = 0; x < dw; x++){
            u32 R = 0, G = 0, B = 0;
            for(int j = 0; j < n; j++)
                for(int i = 0; i < n; i++){
                    long long fx = ox + (long long)(r * x) + (long long)(r * (u32)(2 * i + 1) / (u32)(2 * n));
                    long long fy = oy + (long long)(r * y) + (long long)(r * (u32)(2 * j + 1) / (u32)(2 * n));
                    if(fx < 0 || fy < 0 || (fx >> 16) >= (long long)sw || (fy >> 16) >= (long long)sh){ R += br; G += bg; B += bb; continue; }
                    /* bilinear between the four pixels around the sample */
                    long long cx = fx - 0x8000, cy = fy - 0x8000;
                    if(cx < 0) cx = 0;
                    if(cy < 0) cy = 0;
                    u32 x0 = (u32)(cx >> 16), y0 = (u32)(cy >> 16);
                    u32 x1 = x0 + 1 < sw ? x0 + 1 : x0, y1 = y0 + 1 < sh ? y0 + 1 : y0;
                    u32 wx = (u32)(cx >> 8) & 255, wy = (u32)(cy >> 8) & 255;
                    u32 p[4] = { src[(u64)y0 * sw + x0], src[(u64)y0 * sw + x1], src[(u64)y1 * sw + x0], src[(u64)y1 * sw + x1] };
                    u32 wt[4] = { (256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy };
                    u32 sr = 0, sg = 0, sb = 0;
                    for(int k = 0; k < 4; k++){
                        u32 a = 255 - (p[k] >> 24);
                        sr += ((((p[k] >> 16) & 255) * a + br * (255 - a)) / 255) * wt[k] >> 8;
                        sg += ((((p[k] >> 8) & 255) * a + bg * (255 - a)) / 255) * wt[k] >> 8;
                        sb += (((p[k] & 255) * a + bb * (255 - a)) / 255) * wt[k] >> 8;
                    }
                    R += sr >> 8; G += sg >> 8; B += sb >> 8;
                }
            u32 nn = (u32)(n * n);
            dst[(u64)y * dw + x] = (R / nn) << 16 | (G / nn) << 8 | (B / nn);
        }
}

/* ================= data: URLs ================= */

static int b64_val(int c){
    if(c >= 'A' && c <= 'Z') return c - 'A';
    if(c >= 'a' && c <= 'z') return c - 'a' + 26;
    if(c >= '0' && c <= '9') return c - '0' + 52;
    if(c == '+') return 62;
    if(c == '/') return 63;
    return -1;
}

/* Decodes a data:[<mediatype>][;base64],<payload> URL into the image slot idx. 0 on success. */
int web_add_image_data_url(int idx, const char *url){
    if(idx < 0 || idx >= nimages) return -1;
    const char *comma = url;
    while(*comma && *comma != ',') comma++;
    if(!*comma) return -1;
    int is_b64 = 0;
    for(const char *q = url; q < comma; q++)
        if(q[0] == ';' && q[1] == 'b' && q[2] == 'a' && q[3] == 's' && q[4] == 'e' && q[5] == '6' && q[6] == '4') is_b64 = 1;
    if(!is_b64){
        /* percent-decoded raw bytes */
        u32 n = (u32)strlen(comma + 1);
        u8 *raw = kmalloc(n + 1);
        if(!raw) return -1;
        u32 k = 0;
        for(const char *q = comma + 1; *q; q++){
            if(*q == '%' && q[1] && q[2]){
                int hi = q[1], lo = q[2];
                hi = hi >= '0' && hi <= '9' ? hi - '0' : hi >= 'a' && hi <= 'f' ? hi - 'a' + 10 : hi >= 'A' && hi <= 'F' ? hi - 'A' + 10 : -1;
                lo = lo >= '0' && lo <= '9' ? lo - '0' : lo >= 'a' && lo <= 'f' ? lo - 'a' + 10 : lo >= 'A' && lo <= 'F' ? lo - 'A' + 10 : -1;
                if(hi >= 0 && lo >= 0){ raw[k++] = (u8)((hi << 4) | lo); q += 2; continue; }
            }
            raw[k++] = (u8)*q;
        }
        int r = web_add_image(idx, (const char *)raw, k);
        kfree(raw);
        return r;
    }
    u32 n = (u32)strlen(comma + 1);
    u8 *raw = kmalloc(n / 4 * 3 + 4);
    if(!raw) return -1;
    u32 k = 0;
    u32 acc = 0;
    int bits = 0;
    for(const char *q = comma + 1; *q; q++){
        if(*q == '=' || *q == ' ' || *q == '\n' || *q == '\r') continue;
        int v = b64_val((unsigned char)*q);
        if(v < 0) continue;
        acc = (acc << 6) | (u32)v;
        bits += 6;
        if(bits >= 8){ bits -= 8; raw[k++] = (u8)((acc >> bits) & 0xFF); }
    }
    int r = web_add_image(idx, (const char *)raw, k);
    kfree(raw);
    return r;
}
