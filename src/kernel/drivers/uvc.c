/* uvc.c — USB Video Class (UVC 1.0/1.1) camera driver.
 *
 * Pure core (descriptor parsing, format/frame selection, payload headers,
 * frame assembly, YUYV->gray) is shared with the host test harness, which
 * compiles this file with -DUVC_HOST_TEST. The kernel glue (EP0 negotiation,
 * streaming over the xHCI endpoints added for this driver, MJPEG through the
 * web JPEG decoder) is compiled only into the OS.
 *
 * Format choice: MJPEG preferred (cameras offer it at every size and the
 * kernel already decodes baseline JPEG via img_decode), YUYV fallback
 * (direct gray conversion, no chroma work needed for QR scanning).
 */
#include "amdroid/uvc.h"
#include "amdroid/types.h"
#include <string.h>

#ifndef UVC_HOST_TEST
#include "amdroid/usb.h"
#include "amdroid/console.h"
#include "amdroid/heap.h"
#include "amdroid/img.h"
#include "amdroid/pmm.h"
#include "amdroid/timer.h"
#endif

static u16 le16(const u8 *p){ return (u16)(p[0] | (p[1] << 8)); }
static u32 le32(const u8 *p){ return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

u32 uvc_ep_packet_size(u16 mps_raw){
    u32 base = mps_raw & 0x7FFu;
    u32 mult = ((mps_raw >> 11) & 3u) + 1u;    /* high-speed isochronous */
    if(!base) return 0;
    return base * mult;
}

/* GUID first-four-cc matches for the uncompressed formats we convert. */
static int fmt_from_guid(const u8 *g){
    if(!memcmp(g, "YUY2", 4) || !memcmp(g, "YUYV", 4) || !memcmp(g, "422P", 4)) return UVC_FMT_YUYV;
    return 0;
}

int uvc_parse_config(const u8 *cfg, u32 total, uvc_info_t *out){
    if(!cfg || !out || total < 9) return -1;
    memset(out, 0, sizeof *out);
    out->vc_iface = -1;
    out->vs_iface = -1;
    int cur_iface = -1, cur_alt = 0, cur_class = 0, cur_sub = 0;
    int cur_fmt_index = -1;                    /* bFormatIndex of last format */
    u32 i = 0;
    /* first descriptor must be the configuration descriptor */
    if(cfg[0] < 9 || cfg[1] != 2) return -1;
    while(i + 2 <= total){
        u32 len = cfg[i], type = cfg[i + 1];
        if(len < 2 || i + len > total) return -1;
        const u8 *d = cfg + i;
        if(type == 4){                                        /* interface */
            if(len < 9) return -1;
            cur_iface = d[2]; cur_alt = d[3]; cur_class = d[5]; cur_sub = d[6];
            cur_fmt_index = -1;
            if(cur_class == 0x0E && cur_sub == 1 && out->vc_iface < 0) out->vc_iface = cur_iface;
            if(cur_class == 0x0E && cur_sub == 2 && out->vs_iface < 0) out->vs_iface = cur_iface;
        } else if(type == 5){                                 /* endpoint */
            if(len >= 7 && cur_class == 0x0E && (d[2] & 0x80)){
                int seen = 0;
                for(int e = 0; e < out->n_eps; e++) if(out->eps[e].alt == cur_alt && out->eps[e].ep_addr == d[2]) seen = 1;
                if(!seen && out->n_eps < UVC_MAX_EPS){
                    uvc_ep_desc_t *e = &out->eps[out->n_eps++];
                    e->alt = cur_alt; e->ep_addr = d[2]; e->attrs = d[3]; e->mps_raw = le16(d + 4);
                }
            }
        } else if(type == 36 && cur_class == 0x0E && cur_sub == 2 && len >= 3){
            int subtype = d[2];
            if(subtype == 6){                                 /* VS_FORMAT_MJPEG */
                cur_fmt_index = len >= 4 ? d[3] : -1;
                if(out->n_fmt < UVC_MAX_FORMATS){
                    out->fmt_index[out->n_fmt] = (u8)cur_fmt_index;
                    out->fmt_type[out->n_fmt++] = UVC_FMT_MJPEG;
                }
            } else if(subtype == 4){                          /* VS_FORMAT_UNCOMPRESSED */
                cur_fmt_index = len >= 4 ? d[3] : -1;
                if(out->n_fmt < UVC_MAX_FORMATS){
                    out->fmt_index[out->n_fmt] = (u8)cur_fmt_index;
                    /* GUID follows bFormatIndex+bNumFrameDescriptors: offset 5 */
                    out->fmt_type[out->n_fmt++] = len >= 21 ? fmt_from_guid(d + 5) : 0;
                }
            } else if(subtype == 8){                          /* VS_FORMAT_FRAME_BASED */
                cur_fmt_index = len >= 4 ? d[3] : -1;
                if(out->n_fmt < UVC_MAX_FORMATS){
                    out->fmt_index[out->n_fmt] = (u8)cur_fmt_index;
                    out->fmt_type[out->n_fmt++] = 0;          /* e.g. H.264: not converted */
                }
            } else if(subtype == 5 || subtype == 7 || subtype == 9){
                /* frame descriptors share the w/h/max-frame-size offsets */
                if(len >= 26 && out->n_frames < UVC_MAX_FRAMES && cur_fmt_index >= 0){
                    uvc_frame_desc_t *f = &out->frames[out->n_frames++];
                    f->frame_index = d[3];
                    f->format_index = (u8)cur_fmt_index;
                    f->w = le16(d + 5);
                    f->h = le16(d + 7);
                    f->max_frame_size = le32(d + 17);
                    f->frame_interval = le32(d + 21);
                    if(len >= 30 && d[25] >= 1){
                        u32 iv = le32(d + 26);
                        if(iv) f->frame_interval = iv;
                    }
                }
            }
        }
        i += len;
    }
    if(i != total) return -1;
    out->present = out->vc_iface >= 0;
    return 0;
}

static int fmt_type_of(const uvc_info_t *info, u8 format_index){
    for(int i = 0; i < info->n_fmt; i++)
        if(info->fmt_index[i] == format_index) return info->fmt_type[i];
    return 0;
}

const uvc_frame_desc_t *uvc_pick_frame(const uvc_info_t *info, int *fmt_type){
    static const int pref[2] = { UVC_FMT_MJPEG, UVC_FMT_YUYV };
    for(int p = 0; p < 2; p++){
        const uvc_frame_desc_t *over = NULL, *under = NULL;
        u32 over_area = 0xFFFFFFFFu, under_area = 0;
        for(int i = 0; i < info->n_frames; i++){
            const uvc_frame_desc_t *f = &info->frames[i];
            if(fmt_type_of(info, f->format_index) != pref[p]) continue;
            if(!f->w || !f->h) continue;
            u32 area = (u32)f->w * f->h;
            if(area >= 640u * 480u){
                if(area < over_area){ over_area = area; over = f; }
            } else if(area > under_area){
                under_area = area; under = f;
            }
        }
        const uvc_frame_desc_t *best = over ? over : under;
        if(best){ if(fmt_type) *fmt_type = pref[p]; return best; }
    }
    return NULL;
}

int uvc_parse_payload(const u8 *pkt, u32 n, uvc_payload_hdr_t *h){
    if(!pkt || !h || n < 2) return -1;
    u32 hl = pkt[0];
    if(hl < 2 || hl > n) return -1;
    u8 flags = pkt[1];
    h->header_len = (int)hl;
    h->fid = flags & 1;
    h->eof = (flags >> 1) & 1;
    h->pts = (flags >> 2) & 1;
    h->scr = (flags >> 3) & 1;
    h->has_payload = hl < n;
    return (int)hl;
}

void uvc_asm_init(uvc_assembler_t *a, u8 *buf, u32 cap){
    if(!a) return;
    a->buf = buf; a->cap = cap; a->len = 0;
    a->cur_fid = 0; a->started = 0; a->overflow = 0;
}

int uvc_asm_feed(uvc_assembler_t *a, const u8 *pkt, u32 n){
    if(!a || !a->buf) return -1;
    uvc_payload_hdr_t h;
    int hl = uvc_parse_payload(pkt, n, &h);
    if(hl < 0){ a->len = 0; a->started = 0; a->overflow = 0; return -1; }
    if(!a->started || h.fid != a->cur_fid){
        a->len = 0; a->cur_fid = h.fid; a->started = 1; a->overflow = 0;
    }
    const u8 *pay = pkt + hl;
    u32 pn = n - (u32)hl;
    if(a->len + pn > a->cap){
        a->overflow = 1;
    } else if(pn){
        memcpy(a->buf + a->len, pay, pn);
        a->len += pn;
    }
    if(h.eof){
        a->started = 0;
        if(a->overflow){ a->len = 0; a->overflow = 0; return -1; }
        return 1;                     /* frame in buf[0..len) */
    }
    return 0;
}

void uvc_yuyv_to_gray(const u8 *src, u32 w, u32 h, u8 *dst){
    if(!src || !dst) return;
    for(u32 y = 0; y < h; y++){
        const u8 *row = src + (usize)y * w * 2;
        u8 *drow = dst + (usize)y * w;
        for(u32 x = 0; x < w; x++) drow[x] = row[x * 2];
    }
}

static u8 clamp255(int v){ return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

void uvc_yuyv_to_rgb(const u8 *src, u32 w, u32 h, u8 *dst){
    if(!src || !dst) return;
    for(u32 y = 0; y < h; y++){
        const u8 *row = src + (usize)y * w * 2;
        u8 *drow = dst + (usize)y * w * 3;
        for(u32 x = 0; x + 1 < w; x += 2){
            const u8 *p = row + (usize)x * 2;   /* Y0 U Y1 V */
            int u = (int)p[1] - 128, v = (int)p[3] - 128;
            for(int k = 0; k < 2; k++){
                int c = (int)p[k * 2] - 16;
                u8 *o = drow + (usize)(x + k) * 3;
                o[0] = clamp255((298 * c + 409 * v + 128) >> 8);
                o[1] = clamp255((298 * c - 100 * u - 208 * v + 128) >> 8);
                o[2] = clamp255((298 * c + 516 * u + 128) >> 8);
            }
        }
        if(w & 1){   /* odd trailing pixel: reuse the last pair's chroma */
            const u8 *p = row + (usize)(w - 1) * 2 - 2;
            int u = (int)p[1] - 128, v = (int)p[3] - 128;
            int c = (int)row[(usize)(w - 1) * 2] - 16;
            u8 *o = drow + (usize)(w - 1) * 3;
            o[0] = clamp255((298 * c + 409 * v + 128) >> 8);
            o[1] = clamp255((298 * c - 100 * u - 208 * v + 128) >> 8);
            o[2] = clamp255((298 * c + 516 * u + 128) >> 8);
        }
    }
}

void uvc_rgb_to_gray(const u8 *rgb, u32 w, u32 h, u8 *dst){
    if(!rgb || !dst) return;
    for(u32 i = 0; i < w * h; i++)
        dst[i] = (u8)(((u32)rgb[i * 3] * 77 + (u32)rgb[i * 3 + 1] * 150 +
                       (u32)rgb[i * 3 + 2] * 29) >> 8);
}

int uvc_frame_to_gray(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                      u8 *dst, u32 cap, u32 *out_w, u32 *out_h){
    if(!frame || !dst || !w || !h) return -1;
    if(fmt_type == UVC_FMT_YUYV){
        if((u64)len < (u64)w * h * 2) return -1;
        if((u64)cap < (u64)w * h) return -1;
        uvc_yuyv_to_gray(frame, w, h, dst);
        if(out_w) *out_w = w;
        if(out_h) *out_h = h;
        return 0;
    }
    if(fmt_type == UVC_FMT_MJPEG){
        u32 mw = 0, mh = 0;
        if(uvc_mjpeg_to_gray(frame, len, dst, cap, &mw, &mh) != 0) return -1;
        if(out_w) *out_w = mw;
        if(out_h) *out_h = mh;
        return 0;
    }
    return -1;
}

int uvc_frame_to_rgb(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                     u8 *dst, u32 cap, u32 *out_w, u32 *out_h){
    if(!frame || !dst || !w || !h) return -1;
    if(fmt_type == UVC_FMT_YUYV){
        if((u64)len < (u64)w * h * 2) return -1;
        if((u64)cap < (u64)w * h * 3) return -1;
        uvc_yuyv_to_rgb(frame, w, h, dst);
        if(out_w) *out_w = w;
        if(out_h) *out_h = h;
        return 0;
    }
    if(fmt_type == UVC_FMT_MJPEG){
        u32 mw = 0, mh = 0;
        if(uvc_mjpeg_to_rgb(frame, len, dst, cap, &mw, &mh) != 0) return -1;
        if(out_w) *out_w = mw;
        if(out_h) *out_h = mh;
        return 0;
    }
    return -1;
}

int uvc_frame_both(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                   u8 *rgb, u32 cap_rgb, u8 *gray, u32 cap_gray,
                   u32 *out_w, u32 *out_h){
    if(!frame || !rgb || !gray || !w || !h) return -1;
    if(fmt_type == UVC_FMT_YUYV){
        if((u64)len < (u64)w * h * 2) return -1;
        if((u64)cap_rgb < (u64)w * h * 3 || (u64)cap_gray < (u64)w * h) return -1;
        uvc_yuyv_to_rgb(frame, w, h, rgb);
        uvc_yuyv_to_gray(frame, w, h, gray);   /* exact Y plane for QR */
        if(out_w) *out_w = w;
        if(out_h) *out_h = h;
        return 0;
    }
    if(fmt_type == UVC_FMT_MJPEG){
        u32 mw = 0, mh = 0;
        if(uvc_mjpeg_to_rgb(frame, len, rgb, cap_rgb, &mw, &mh) != 0) return -1;
        if((u64)cap_gray < (u64)mw * mh){ if(out_w) *out_w = mw; if(out_h) *out_h = mh; return -1; }
        uvc_rgb_to_gray(rgb, mw, mh, gray);
        if(out_w) *out_w = mw;
        if(out_h) *out_h = mh;
        return 0;
    }
    return -1;
}

#ifdef UVC_HOST_TEST
/* The host harness stubs JPEG decoding itself (as for mjpeg_to_gray); the
 * real decoder lives in the kernel glue below. */
int uvc_mjpeg_to_rgb(const u8 *frame, u32 len, u8 *dst, u32 cap, u32 *w, u32 *h){
    (void)frame; (void)len; (void)dst; (void)cap; (void)w; (void)h;
    return -1;
}
#endif

#ifndef UVC_HOST_TEST
/* ================= kernel glue ================= */

static uvc_info_t cam_info;
static int cam_slot = -1;
static int cam_fmt_type = 0;
static uvc_frame_desc_t cam_frame;
static int cam_ep_alt = 0, cam_dci = -1;
static u16 cam_mps_raw = 0;
static u8 cam_ep_attrs = 0;
static u8 cam_ep_addr = 0;
/* persistent streaming state: buffers and assembler survive across frames
 * of a session (uvc_stream_start/stop), so preview does not restart the
 * stream per frame the way the one-shot captures used to. */
static u8 *cam_framebuf = NULL;
static u32 cam_framebuf_cap = 0;
static u8 *cam_pktbuf = NULL;
static u32 cam_pktsz = 0;
static uvc_assembler_t cam_asm;
static int cam_streaming = 0;

int uvc_present(void){ return cam_slot > 0; }
int uvc_slot(void){ return cam_slot; }
void uvc_info_copy(uvc_info_t *out){ if(out) *out = cam_info; }

static void put32(u8 *p, u32 v){ p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* VS_PROBE_CONTROL / VS_COMMIT_CONTROL payload (26 bytes, UVC 1.0/1.1). */
#define VS_PROBE_OFF_FMT   2
#define VS_PROBE_OFF_FRAME 3
#define VS_PROBE_OFF_INT   4
#define VS_PROBE_OFF_MAXFS 18
#define VS_PROBE_OFF_MAXPL 22

static int vs_control(int slot, int commit, int set, u8 *data){
    /* bmRequestType class/interface, bRequest SET_CUR(1)/GET_CUR(0x81),
     * wValue = control selector 0x0100 (probe) / 0x0101 (commit),
     * wIndex = VS interface (high byte). */
    u8 setup[8];
    setup[0] = set ? 0x21 : 0xA1;
    setup[1] = set ? 0x01 : 0x81;
    setup[2] = 0; setup[3] = commit ? 1 : 0;
    setup[4] = 0; setup[5] = (u8)cam_info.vs_iface;
    setup[6] = 26; setup[7] = 0;
    return usb_xfer_control(slot, setup, !set, data, 26);
}

int uvc_attach(int slot, const u8 *cfg, u32 total, u16 vid, u16 pid, u8 cfg_value){
    uvc_info_t info;
    if(uvc_parse_config(cfg, total, &info) != 0 || !info.present) return -1;
    info.vid = vid; info.pid = pid;
    int fmt = 0;
    const uvc_frame_desc_t *fr = uvc_pick_frame(&info, &fmt);
    if(!fr || info.vs_iface < 0) return -1;

    u8 setcfg[8] = { 0x00, 9, cfg_value, 0, 0, 0, 0, 0 };
    if(usb_xfer_control(slot, setcfg, 0, 0, 0) != 0) return -1;

    /* streaming endpoint with the largest packet size (usually the top
     * isochronous altsetting; a bulk endpoint, when offered, competes by
     * the same measure and wins on packet size alone) */
    const uvc_ep_desc_t *best_ep = NULL;
    u32 best_pk = 0;
    for(int i = 0; i < info.n_eps; i++){
        u32 pk = uvc_ep_packet_size(info.eps[i].mps_raw);
        if(pk > best_pk){ best_pk = pk; best_ep = &info.eps[i]; }
    }
    if(!best_ep || !best_pk) return -1;
    int dci = usb_configure_stream_ep(slot, best_ep->ep_addr, best_ep->mps_raw, best_ep->attrs);
    if(dci < 0) return -1;

    cam_info = info;
    cam_slot = slot;
    cam_fmt_type = fmt;
    cam_frame = *fr;
    cam_ep_alt = best_ep->alt;
    cam_dci = dci;
    cam_mps_raw = best_ep->mps_raw;
    cam_ep_attrs = best_ep->attrs;
    cam_ep_addr = best_ep->ep_addr;

    /* negotiate: start from GET_DEF, then pin format/frame/interval */
    u8 probe[26];
    memset(probe, 0, sizeof probe);
    (void)vs_control(slot, 0, 0, probe);          /* GET_DEF probe (best effort) */
    probe[VS_PROBE_OFF_FMT] = fr->format_index;
    probe[VS_PROBE_OFF_FRAME] = fr->frame_index;
    put32(probe + VS_PROBE_OFF_INT, fr->frame_interval ? fr->frame_interval : 333333);
    if(fr->max_frame_size) put32(probe + VS_PROBE_OFF_MAXFS, fr->max_frame_size);
    u32 pk = best_pk > 65536 ? 65536 : best_pk;   /* max payload (fits field) */
    put32(probe + VS_PROBE_OFF_MAXPL, pk);
    if(vs_control(slot, 0, 1, probe) != 0){ console_printf("[uvc] PROBE SET failed\n"); return -1; }
    u8 cur[26];
    if(vs_control(slot, 0, 0, cur) == 0){
        cam_frame.format_index = cur[VS_PROBE_OFF_FMT];
        cam_frame.frame_index = cur[VS_PROBE_OFF_FRAME];
        /* the camera may adjust interval/frame size; trust its frame index
         * only if it names one of the advertised frames */
        for(int i = 0; i < cam_info.n_frames; i++){
            if(cam_info.frames[i].format_index == cam_frame.format_index &&
               cam_info.frames[i].frame_index == cam_frame.frame_index){
                cam_frame = cam_info.frames[i];
                break;
            }
        }
    }
    if(vs_control(slot, 1, 1, probe) != 0){ console_printf("[uvc] COMMIT failed\n"); return -1; }
    console_printf("[uvc] camera %04x:%04x slot %d: %s %ux%u, VS iface %d alt %d ep %02x (%s)\n",
                   vid, pid, slot,
                   cam_fmt_type == UVC_FMT_MJPEG ? "MJPEG" : "YUYV",
                   cam_frame.w, cam_frame.h, cam_info.vs_iface, cam_ep_alt, cam_ep_addr,
                   (cam_ep_attrs & 3) == 2 ? "bulk" : "isochronous");
    return 0;
}

int uvc_mjpeg_to_gray(const u8 *frame, u32 len, u8 *dst, u32 cap, u32 *w, u32 *h){
    u32 *px = NULL, iw = 0, ih = 0, fw = 0, fh = 0;
    const char *err = img_decode(frame, len, 0x3fffffffu, 0x3fffffffu, &px, &iw, &ih, &fw, &fh);
    if(err || !px || !iw || !ih) return -1;
    if((u64)iw * ih > cap){ kfree(px); return -1; }
    for(u32 i = 0; i < iw * ih; i++){
        u32 p = px[i];
        u32 r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
        u32 tt = (p >> 24) & 255;
        if(tt){ r = (r * (255 - tt) + 255 * tt) / 255; g = (g * (255 - tt) + 255 * tt) / 255; b = (b * (255 - tt) + 255 * tt) / 255; }
        dst[i] = (u8)((r * 77 + g * 150 + b * 29) >> 8);
    }
    kfree(px);
    *w = iw; *h = ih;
    return 0;
}

int uvc_mjpeg_to_rgb(const u8 *frame, u32 len, u8 *dst, u32 cap, u32 *w, u32 *h){
    u32 *px = NULL, iw = 0, ih = 0, fw = 0, fh = 0;
    const char *err = img_decode(frame, len, 0x3fffffffu, 0x3fffffffu, &px, &iw, &ih, &fw, &fh);
    if(err || !px || !iw || !ih) return -1;
    if((u64)iw * ih * 3 > cap){ kfree(px); return -1; }
    for(u32 i = 0; i < iw * ih; i++){
        u32 p = px[i];
        u32 r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
        u32 tt = (p >> 24) & 255;
        if(tt){ r = (r * (255 - tt) + 255 * tt) / 255; g = (g * (255 - tt) + 255 * tt) / 255; b = (b * (255 - tt) + 255 * tt) / 255; }
        dst[i * 3] = (u8)r; dst[i * 3 + 1] = (u8)g; dst[i * 3 + 2] = (u8)b;
    }
    kfree(px);
    *w = iw; *h = ih;
    return 0;
}

static int cam_ensure_bufs(void){
    u32 fw = cam_frame.w, fh = cam_frame.h;
    u32 need = cam_fmt_type == UVC_FMT_YUYV ? fw * fh * 2
             : (cam_frame.max_frame_size > 256u * 1024 ? cam_frame.max_frame_size : 256u * 1024);
    if(need > 4u * 1024 * 1024) need = 4u * 1024 * 1024;
    if(!cam_framebuf || cam_framebuf_cap < need){
        if(cam_framebuf) kfree(cam_framebuf);
        cam_framebuf = kmalloc(need);
        if(!cam_framebuf){ cam_framebuf_cap = 0; return -3; }
        cam_framebuf_cap = need;
    }
    if(!cam_pktbuf){
        cam_pktbuf = pmm_alloc_page();
        if(!cam_pktbuf) return -3;
        memset(cam_pktbuf, 0, 4096);
    }
    cam_pktsz = uvc_ep_packet_size(cam_mps_raw);
    if(cam_pktsz > 4096) cam_pktsz = 4096;
    if(!cam_pktsz) cam_pktsz = 512;
    return 0;
}

/* Grab one assembled frame into cam_framebuf. Streaming must be on.
 * Returns 1 on a completed frame (bytes in cam_framebuf[0..cam_asm.len)),
 * -2 on timeout. */
static int cam_grab_raw(u64 deadline_ticks){
    int misses = 0;
    u64 deadline = timer_ticks() + deadline_ticks;
    while(timer_ticks() < deadline && misses < 200){
        int n = usb_stream_in(cam_slot, cam_dci, cam_pktbuf, cam_pktsz, 100);
        if(n <= 0){ misses++; continue; }
        misses = 0;
        int r = uvc_asm_feed(&cam_asm, cam_pktbuf, (u32)n);
        if(r == 1) return 1;
        /* r == -1: malformed/oversize packet; assembly already reset */
    }
    uvc_asm_init(&cam_asm, cam_framebuf, cam_framebuf_cap);  /* drop partial */
    return -2;
}

int uvc_stream_start(void){
    if(cam_slot <= 0) return -1;
    if(cam_streaming) return 0;
    int rc = cam_ensure_bufs();
    if(rc != 0) return rc;
    uvc_asm_init(&cam_asm, cam_framebuf, cam_framebuf_cap);
    if(usb_set_interface(cam_slot, cam_info.vs_iface, cam_ep_alt) != 0) return -2;
    cam_streaming = 1;
    return 0;
}

void uvc_stream_stop(void){
    if(cam_streaming && cam_slot > 0)
        usb_set_interface(cam_slot, cam_info.vs_iface, 0);
    cam_streaming = 0;
    cam_asm.len = 0;
    cam_asm.started = 0;
    cam_asm.overflow = 0;
}

int uvc_streaming(void){ return cam_streaming; }

int uvc_stream_frame(u8 **rgb, u8 **gray, u32 *w, u32 *h, int *fmt_type){
    if(!rgb || !gray || !w || !h) return -1;
    *rgb = NULL; *gray = NULL;
    if(cam_slot <= 0) return -1;
    if(!cam_streaming){
        int rc = uvc_stream_start();
        if(rc != 0) return rc;
    }
    u32 fw = cam_frame.w, fh = cam_frame.h;
    if(cam_grab_raw(300) != 1) return -2;    /* ~3 s at 100 Hz, session stays on */
    u8 *rout = kmalloc((usize)fw * fh * 3);
    u8 *gout = kmalloc((usize)fw * fh);
    if(!rout || !gout){ kfree(rout); kfree(gout); return -3; }
    u32 ow = 0, oh = 0;
    if(uvc_frame_both(cam_fmt_type, cam_framebuf, cam_asm.len, fw, fh,
                      rout, fw * fh * 3, gout, fw * fh, &ow, &oh) != 0){
        kfree(rout); kfree(gout);
        return -3;
    }
    *rgb = rout; *gray = gout; *w = ow; *h = oh;
    if(fmt_type) *fmt_type = cam_fmt_type;
    return 0;
}

int uvc_capture_both(u8 **rgb, u8 **gray, u32 *w, u32 *h, int *fmt_type){
    if(!rgb || !gray || !w || !h) return -1;
    *rgb = NULL; *gray = NULL;
    if(cam_slot <= 0) return -1;
    int started_here = !cam_streaming;
    int rc = uvc_stream_frame(rgb, gray, w, h, fmt_type);
    if(started_here) uvc_stream_stop();
    return rc;
}

int uvc_capture_gray(u8 **gray, u32 *w, u32 *h){
    if(!gray || !w || !h) return -1;
    *gray = NULL;
    if(cam_slot <= 0) return -1;
    u32 fw = cam_frame.w, fh = cam_frame.h;
    int started_here = !cam_streaming;
    int rc = uvc_stream_start();
    if(rc != 0) return rc;
    int done = cam_grab_raw(300) == 1;
    if(started_here) uvc_stream_stop();
    if(!done) return -2;

    u8 *out = kmalloc((usize)fw * fh);
    if(!out) return -3;
    u32 ow = 0, oh = 0;
    if(uvc_frame_to_gray(cam_fmt_type, cam_framebuf, cam_asm.len, fw, fh, out, fw * fh, &ow, &oh) != 0){
        kfree(out);
        return -3;
    }
    *gray = out; *w = ow; *h = oh;
    return 0;
}
#endif
