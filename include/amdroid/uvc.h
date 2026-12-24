#ifndef AMDROID_UVC_H
#define AMDROID_UVC_H
#include "amdroid/types.h"

/* USB Video Class (UVC 1.0/1.1) camera: descriptor parsing, format/frame
 * selection, payload-header parsing, frame assembly and YUYV->gray / MJPEG
 * conversion. The parsing/conversion core is freestanding C shared with the
 * host test harness (compiled with -DUVC_HOST_TEST); the kernel glue at the
 * bottom is only built into the OS.
 *
 * A new header (not usb.h) because usb.h is the mass-storage API; UVC is a
 * class driver of its own, like the HID code inside xhci.c.
 */

#define UVC_FMT_MJPEG 1
#define UVC_FMT_YUYV  2

#define UVC_MAX_FORMATS 8
#define UVC_MAX_FRAMES  32
#define UVC_MAX_EPS     8

typedef struct {
    u8  frame_index;
    u8  format_index;
    u16 w, h;
    u32 max_frame_size;
    u32 frame_interval;          /* first interval, 100 ns units */
} uvc_frame_desc_t;

typedef struct {
    int alt;
    u8  ep_addr;                 /* endpoint address (IN) */
    u16 mps_raw;                 /* wMaxPacketSize as in the descriptor */
    u8  attrs;                   /* bmAttributes */
} uvc_ep_desc_t;

typedef struct {
    int present;
    u16 vid, pid;
    int vc_iface;                /* VideoControl interface number, -1 */
    int vs_iface;                /* VideoStreaming interface number, -1 */
    int fmt_type[UVC_MAX_FORMATS];       /* per format slot: UVC_FMT_* or 0 */
    u8  fmt_index[UVC_MAX_FORMATS];       /* bFormatIndex of each slot */
    int n_fmt;
    uvc_frame_desc_t frames[UVC_MAX_FRAMES];
    int n_frames;
    uvc_ep_desc_t eps[UVC_MAX_EPS];       /* streaming endpoints, per altsetting */
    int n_eps;
} uvc_info_t;

/* Walk a configuration descriptor blob. Returns 0 and fills *out (present set
 * when a VideoControl interface was seen), or -1 on a malformed blob. */
int uvc_parse_config(const u8 *cfg, u32 total, uvc_info_t *out);

/* Effective transactions per microframe * max packet for a raw wMaxPacketSize
 * (high-speed isochronous multiplier lives in bits 12:11). */
u32 uvc_ep_packet_size(u16 mps_raw);

/* Choose a frame: any MJPEG frame first, else YUYV. Within a format prefer
 * the frame closest to (but at least) 640x480, else the largest. Returns
 * NULL when nothing usable was parsed; stores the format type when asked. */
const uvc_frame_desc_t *uvc_pick_frame(const uvc_info_t *info, int *fmt_type);

/* One UVC payload packet: bHeaderLength, then bmHeaderInfo. */
typedef struct {
    int header_len;
    int fid;                     /* bit 0: frame ID (toggles per frame) */
    int eof;                     /* bit 1: end of frame */
    int pts;                     /* bit 2: PTS present */
    int scr;                     /* bit 3: SCR present */
    int has_payload;             /* bit 6/7 semantics aside: bytes follow */
} uvc_payload_hdr_t;

/* Parse the payload header of pkt[0..n). Returns the header length (payload
 * starts at pkt+that), or -1 when the packet is malformed/short. */
int uvc_parse_payload(const u8 *pkt, u32 n, uvc_payload_hdr_t *h);

/* Streaming frame assembler: strips payload headers, appends payload bytes
 * into a caller buffer, completes a frame on EOF or on an FID toggle. */
typedef struct {
    u8  *buf;
    u32  cap;
    u32  len;                    /* bytes assembled of the current frame */
    int  cur_fid;
    int  started;
    int  overflow;               /* current frame exceeded cap (dropped) */
} uvc_assembler_t;

void uvc_asm_init(uvc_assembler_t *a, u8 *buf, u32 cap);
/* Feed one streaming packet. Returns 1 when a frame just completed (its
 * bytes are buf[0..len)), 0 when more packets are needed, -1 on a malformed
 * packet (current partial frame dropped). */
int uvc_asm_feed(uvc_assembler_t *a, const u8 *pkt, u32 n);

/* YUYV (Y0 U Y1 V ...) to grayscale: gray is the Y plane. */
void uvc_yuyv_to_gray(const u8 *src, u32 w, u32 h, u8 *dst);

/* YUYV to RGB (BT.601 limited range, clamped): dst is w*h*3 bytes R,G,B. */
void uvc_yuyv_to_rgb(const u8 *src, u32 w, u32 h, u8 *dst);

/* RGB (w*h*3) to grayscale with the same luminance weights the MJPEG gray
 * path uses, so QR scanning sees identical values either way. */
void uvc_rgb_to_gray(const u8 *rgb, u32 w, u32 h, u8 *dst);

/* MJPEG frame -> grayscale. Implemented by the kernel glue (reusing the web
 * JPEG decoder, img_decode) and by the host harness stub. Writes w*h gray
 * bytes into dst (cap bytes) and the actual size into out_w/out_h; 0 ok. */
int uvc_mjpeg_to_gray(const u8 *frame, u32 len, u8 *dst, u32 cap, u32 *w, u32 *h);

/* Convert one assembled frame to gray. Returns 0 on success, -1 otherwise.
 * For MJPEG the decoded size may differ from w,h (cameras send what was
 * negotiated, so it should not); out_w/out_h (may be NULL) report it. */
int uvc_frame_to_gray(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                      u8 *dst, u32 cap, u32 *out_w, u32 *out_h);

/* MJPEG frame -> RGB. Same contract as uvc_mjpeg_to_gray, dst cap is
 * w*h*3 bytes. Kernel implementation decodes once via img_decode. */
int uvc_mjpeg_to_rgb(const u8 *frame, u32 len, u8 *dst, u32 cap, u32 *w, u32 *h);

/* Convert one assembled frame to RGB. 0 on success, -1 otherwise. */
int uvc_frame_to_rgb(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                     u8 *dst, u32 cap, u32 *out_w, u32 *out_h);

/* Convert one assembled frame to BOTH RGB (cap_rgb bytes) and grayscale
 * (cap_gray bytes) in a single decode/conversion pass: YUYV gives the exact
 * Y plane for gray; MJPEG decodes once to RGB and derives gray from it.
 * This is the live-preview path (colour display + QR scan per frame). */
int uvc_frame_both(int fmt_type, const u8 *frame, u32 len, u32 w, u32 h,
                   u8 *rgb, u32 cap_rgb, u8 *gray, u32 cap_gray,
                   u32 *out_w, u32 *out_h);

#ifndef UVC_HOST_TEST
/* ---- kernel glue (src/kernel/drivers/uvc.c) ---- */
int uvc_present(void);                       /* a camera was enumerated */
void uvc_info_copy(uvc_info_t *out);
int uvc_slot(void);                          /* xHCI slot, or -1 */
/* Called by xhci.c enumeration for a class-0x0E device: parses descriptors,
 * selects config, negotiates PROBE/COMMIT, configures the streaming
 * endpoint. Returns 0 when the camera is ready to stream. */
int uvc_attach(int slot, const u8 *cfg, u32 total, u16 vid, u16 pid, u8 cfg_value);
/* Capture one frame to grayscale. On success gray_out is a kmalloc'd buffer
 * (caller kfrees), w/h set, returns 0. -1 no camera, -2 timeout/no frame,
 * -3 decode/format failure. */
int uvc_capture_gray(u8 **gray, u32 *w, u32 *h);
/* Persistent streaming session for live preview: uvc_stream_start puts the
 * VS interface on its streaming altsetting ONCE (no per-frame restart);
 * uvc_stream_frame grabs the next frame while streaming; uvc_stream_stop
 * releases the altsetting. Balanced selection is the one uvc_attach made
 * (MJPEG-preferred, closest-to->=640x480), so fps is whatever the device
 * advertises for that frame and the kernel JPEG/YUYV conversion allows.
 * Return codes as uvc_capture_gray; *_frame returns -1 with no camera. */
int uvc_stream_start(void);
void uvc_stream_stop(void);
int uvc_streaming(void);
int uvc_stream_frame(u8 **rgb, u8 **gray, u32 *w, u32 *h, int *fmt_type);
/* One-shot both: start + one frame + stop. Buffers kmalloc'd, caller kfrees. */
int uvc_capture_both(u8 **rgb, u8 **gray, u32 *w, u32 *h, int *fmt_type);
#endif

#endif
