/* Icons, drawn from rectangles so no image files are needed. Each is 32x32. */
#include "amdroid/ui.h"
#include "amdroid/logo.h"
#include "amdroid/fb.h"
#include "amdroid/heap.h"

/* The handset every call icon is built from: a thick arc with a wider piece at each end,
 * which is what a telephone receiver looks like from the side. kind 0 is the usual tilt
 * (a call button), kind 1 is turned the other way (hanging up), kind 2 is a smaller one
 * in the bottom-left corner, leaving the top right free for an arrow. */
static void handset(int ix, int iy, u32 c, int kind){
    /* the arc, as points along it, in a 32x32 box */
    static const signed char up[10]   = { 5,10, 5,17, 9,23, 16,27, 23,27 };
    static const signed char down[10] = { 27,10, 27,17, 23,23, 16,27, 9,27 };
    static const signed char small[10]= { 3,13, 3,18, 6,23, 11,26, 16,26 };
    const signed char *pt = kind == 1 ? down : (kind == 2 ? small : up);
    int th = kind == 2 ? 5 : 6;
    for(int i = 0; i < 4; i++)
        ui_line(ix + pt[i*2], iy + pt[i*2+1], ix + pt[i*2+2], iy + pt[i*2+3], th, c);
    /* the earpiece and the mouthpiece: a disc at each end, wider than the handle */
    int er = kind == 2 ? 4 : 5;
    ui_disc(ix + pt[0], iy + pt[1], er, c);
    ui_disc(ix + pt[8], iy + pt[9], er, c);
}

/* A diagonal arrow in a 12x12 box at (ax, ay): down-left for a call that came in (dir 0),
 * up-right for one that went out (dir 1). */
static void arrow(int ax, int ay, u32 c, int dir){
    if(dir == 1){
        ui_line(ax, ay + 11, ax + 11, ay, 3, c);
        ui_line(ax + 4, ay, ax + 11, ay, 3, c);
        ui_line(ax + 11, ay, ax + 11, ay + 7, 3, c);
    } else {
        ui_line(ax + 11, ay, ax, ay + 11, 3, c);
        ui_line(ax, ay + 11, ax + 7, ay + 11, 3, c);
        ui_line(ax, ay + 11, ax, ay + 4, 3, c);
    }
}

static void draw_icon(int which, u32 x, u32 y, u32 c){
    int ix = (int)x, iy = (int)y;
    switch(which){
        case UI_ICO_START:                               /* the Wings logo */
            logo_mono(ix, iy, 32, c);
            break;
        case UI_ICO_SEARCH:                              /* lens ring + handle */
            ui_ring(ix + 13, iy + 13, 9, 3, c);
            ui_line(ix + 19, iy + 19, ix + 28, iy + 28, 3, c);
            break;
        case UI_ICO_FILES:                               /* folder */
            ui_rrect(x + 2, y + 6,  13, 7,  2, c);
            ui_rrect(x + 2, y + 10, 28, 18, 3, c);
            break;
        case UI_ICO_TASKS:                               /* bar chart, rounded tops */
            ui_rrect(x + 4,  y + 18, 6, 10, 2, c);
            ui_rrect(x + 13, y + 10, 6, 18, 2, c);
            ui_rrect(x + 22, y + 4,  6, 24, 2, c);
            break;
        case UI_ICO_SETTINGS: {                          /* sliders: tracks + round knobs */
            const int ys[3] = { 8, 16, 24 }, kx[3] = { 10, 21, 14 };
            for(int i = 0; i < 3; i++){
                ui_line(ix + 3, iy + ys[i], ix + 28, iy + ys[i], 2, c);
                ui_disc(ix + kx[i], iy + ys[i], 4, c);
            }
            break;
        }
        case UI_ICO_ABOUT:                               /* the Wings logo */
            logo_mono(ix, iy, 32, c);
            break;
        case UI_ICO_CALC:                                /* rounded body, screen, keys */
            ui_rrect(x + 5, y + 2, 22, 28, 4, c);
            ui_rrect(x + 8, y + 6, 16, 5, 2, 0x000000);
            for(int r = 0; r < 2; r++)
                for(int k = 0; k < 3; k++)
                    ui_disc(ix + 11 + k * 6, iy + 18 + r * 6, 2, 0x000000);
            break;
        case UI_ICO_MUSIC:                               /* a beamed pair of eighth notes */
            ui_line(ix + 13, iy + 6, ix + 13, iy + 22, 3, c);
            ui_line(ix + 25, iy + 8, ix + 25, iy + 24, 3, c);
            ui_line(ix + 13, iy + 6, ix + 25, iy + 8, 5, c);
            ui_disc(ix + 9, iy + 24, 5, c);
            ui_disc(ix + 21, iy + 26, 5, c);
            break;
        case UI_ICO_IMAGE:                               /* a picture: frame, sun, mountains */
            ui_rrect(x + 3, y + 5, 26, 22, 3, c);
            ui_disc(ix + 10, iy + 12, 3, 0x000000);
            ui_line(ix + 7, iy + 24, ix + 15, iy + 16, 3, 0x000000);
            ui_line(ix + 15, iy + 16, ix + 20, iy + 21, 3, 0x000000);
            ui_line(ix + 20, iy + 21, ix + 25, iy + 17, 3, 0x000000);
            break;
        case UI_ICO_CODE:                                /* angle brackets and a slash */
            ui_line(ix + 12, iy + 10, ix + 6, iy + 16, 3, c);
            ui_line(ix + 6, iy + 16, ix + 12, iy + 22, 3, c);
            ui_line(ix + 20, iy + 10, ix + 26, iy + 16, 3, c);
            ui_line(ix + 26, iy + 16, ix + 20, iy + 22, 3, c);
            ui_line(ix + 18, iy + 9, ix + 14, iy + 23, 2, c);
            break;
        case UI_ICO_ARCHIVE:                             /* a box with a band and clasp */
            ui_rrect(x + 6, y + 4, 20, 24, 3, c);
            ui_line(ix + 6, iy + 11, ix + 26, iy + 11, 3, 0x000000);
            ui_line(ix + 6, iy + 19, ix + 26, iy + 19, 2, 0x000000);
            ui_disc(ix + 16, iy + 15, 3, 0x000000);
            break;
        case UI_ICO_EXE:                                 /* a runnable program: play in a disc */
            ui_disc(ix + 16, iy + 16, 13, c);
            ui_line(ix + 13, iy + 11, ix + 13, iy + 21, 3, 0x000000);
            ui_line(ix + 13, iy + 11, ix + 21, iy + 16, 3, 0x000000);
            ui_line(ix + 13, iy + 21, ix + 21, iy + 16, 3, 0x000000);
            break;
        case UI_ICO_VIDEO:                               /* a screen with a play button */
            ui_rrect(x + 3, y + 6, 26, 20, 4, c);
            ui_line(ix + 13, iy + 11, ix + 13, iy + 21, 3, 0x000000);
            ui_line(ix + 13, iy + 11, ix + 21, iy + 16, 3, 0x000000);
            ui_line(ix + 13, iy + 21, ix + 21, iy + 16, 3, 0x000000);
            break;
        case UI_ICO_CLOCK:                               /* clock face + hands */
            ui_ring(ix + 16, iy + 16, 13, 2, c);
            ui_line(ix + 16, iy + 16, ix + 16, iy + 8,  2, c);   /* minute */
            ui_line(ix + 16, iy + 16, ix + 22, iy + 16, 2, c);   /* hour   */
            ui_disc(ix + 16, iy + 16, 2, c);
            break;
        case UI_ICO_NOTES:                               /* page with lines */
            ui_rrect(x + 6, y + 2, 20, 28, 3, c);
            for(int r = 0; r < 4; r++)
                ui_rrect(x + 10, y + 8 + r * 5, 12, 2, 1, 0x000000);
            break;
        case UI_ICO_NET:                                 /* signal bars */
            ui_rrect(x + 4,  y + 22, 4, 6,  1, c);
            ui_rrect(x + 11, y + 16, 4, 12, 1, c);
            ui_rrect(x + 18, y + 10, 4, 18, 1, c);
            ui_rrect(x + 25, y + 4,  4, 24, 1, c);
            break;
        case UI_ICO_BROWSER:                             /* globe */
            ui_ring(ix + 16, iy + 16, 13, 2, c);
            ui_line(ix + 3,  iy + 16, ix + 29, iy + 16, 2, c);   /* equator  */
            ui_line(ix + 16, iy + 3,  ix + 16, iy + 29, 2, c);   /* meridian */
            break;
        case UI_ICO_STORE:                               /* shopping bag */
            ui_rrect(x + 6, y + 11, 20, 18, 3, c);
            ui_line(ix + 11, iy + 11, ix + 11, iy + 6,  2, c);   /* left handle  */
            ui_line(ix + 21, iy + 11, ix + 21, iy + 6,  2, c);   /* right handle */
            ui_line(ix + 11, iy + 6,  ix + 21, iy + 6,  2, c);   /* handle top   */
            break;
        case UI_ICO_CC:                                  /* two toggles: Control Center */
            ui_rrect(x + 2, y + 5,  28, 10, 5, c);
            ui_disc(ix + 24, iy + 10, 3, 0x000000);
            ui_rrect(x + 2, y + 17, 28, 10, 5, c);
            ui_disc(ix + 8,  iy + 22, 3, 0x000000);
            break;
        /* ---- the phone set ---- */
        case UI_ICO_PHONE:                               /* a handset, tilted as on a dial key */
            handset(ix, iy, c, 0);
            break;
        case UI_ICO_HANGUP:                              /* the same handset, hung up */
            handset(ix, iy, c, 1);
            break;
        case UI_ICO_CALL_IN:                             /* handset + an arrow coming down into it */
            handset(ix, iy, c, 2);
            arrow(ix + 17, iy + 3, c, 0);
            break;
        case UI_ICO_CALL_OUT:                            /* handset + an arrow leaving it */
            handset(ix, iy, c, 2);
            arrow(ix + 17, iy + 3, c, 1);
            break;
        case UI_ICO_CALL_MISSED:                         /* a call that came in and was not taken:
                                                          * the arrow arrives, the handset is down */
            handset(ix, iy, c, 1);
            arrow(ix + 1, iy + 1, c, 0);
            break;
        case UI_ICO_CONTACTS:                            /* head and shoulders */
            ui_disc(ix + 16, iy + 11, 6, c);
            ui_rrect(x + 5, y + 20, 22, 12, 9, c);
            break;
        case UI_ICO_STAR: {                              /* a five-pointed star, drawn as its outline */
            static const signed char pts[22] = {
                16,2, 20,11, 29,12, 22,18, 24,27, 16,22, 8,27, 10,18, 3,12, 12,11, 16,2 };
            for(int i = 0; i < 10; i++)
                ui_line(ix + pts[i*2], iy + pts[i*2+1], ix + pts[i*2+2], iy + pts[i*2+3], 3, c);
            break;
        }
        case UI_ICO_DIALPAD:                             /* the keypad: three columns of dots */
            for(int r = 0; r < 4; r++)
                for(int k = 0; k < 3; k++){
                    if(r == 3 && k != 1) continue;
                    ui_disc(ix + 9 + k * 7, iy + 6 + r * 7, 2, c);
                }
            break;
        case UI_ICO_MIC:
            ui_rrect(x + 12, y + 3, 9, 15, 4, c);
            ui_line(ix + 16, iy + 20, ix + 16, iy + 26, 3, c);
            ui_line(ix + 10, iy + 27, ix + 22, iy + 27, 3, c);
            break;
        case UI_ICO_MIC_OFF:
            ui_rrect(x + 12, y + 3, 9, 15, 4, c);
            ui_line(ix + 16, iy + 20, ix + 16, iy + 26, 3, c);
            ui_line(ix + 10, iy + 27, ix + 22, iy + 27, 3, c);
            ui_line(ix + 5, iy + 28, ix + 27, iy + 4, 3, c);      /* struck through */
            break;
        case UI_ICO_SPEAKER:                             /* a cone and the sound leaving it */
            ui_rrect(x + 4, y + 12, 7, 8, 2, c);
            ui_line(ix + 13, iy + 7, ix + 13, iy + 25, 3, c);
            ui_line(ix + 13, iy + 7, ix + 11, iy + 12, 3, c);
            ui_line(ix + 13, iy + 25, ix + 11, iy + 20, 3, c);
            ui_line(ix + 19, iy + 12, ix + 19, iy + 20, 2, c);
            ui_line(ix + 24, iy + 8, ix + 24, iy + 24, 2, c);
            break;
        case UI_ICO_PAUSE:
            ui_rrect(x + 9,  y + 6, 5, 20, 2, c);
            ui_rrect(x + 18, y + 6, 5, 20, 2, c);
            break;
        case UI_ICO_PLUS:
            ui_rrect(x + 14, y + 6, 4, 20, 2, c);
            ui_rrect(x + 6, y + 14, 20, 4, 2, c);
            break;
        case UI_ICO_BACKSPACE:                           /* a key with a cross, pointing left */
            ui_line(ix + 3, iy + 16, ix + 11, iy + 8,  3, c);
            ui_line(ix + 3, iy + 16, ix + 11, iy + 24, 3, c);
            ui_rrect(x + 10, y + 8, 19, 17, 4, c);
            ui_line(ix + 16, iy + 12, ix + 24, iy + 21, 2, 0x000000);
            ui_line(ix + 24, iy + 12, ix + 16, iy + 21, 2, 0x000000);
            break;
        case UI_ICO_CHECK:
            ui_line(ix + 5,  iy + 17, ix + 13, iy + 25, 4, c);
            ui_line(ix + 13, iy + 25, ix + 27, iy + 8,  4, c);
            break;
        case UI_ICO_TRASH:
            ui_rrect(x + 8,  y + 4,  16, 4, 2, c);
            ui_rrect(x + 13, y + 2,  6,  3, 1, c);
            ui_rrect(x + 7,  y + 9,  18, 20, 4, c);
            ui_line(ix + 13, iy + 13, ix + 13, iy + 25, 2, 0x000000);
            ui_line(ix + 19, iy + 13, ix + 19, iy + 25, 2, 0x000000);
            break;
        case UI_ICO_PENCIL:
            ui_line(ix + 9, iy + 23, ix + 24, iy + 8, 6, c);
            ui_line(ix + 5, iy + 27, ix + 10, iy + 25, 3, c);
            break;
        case UI_ICO_APPS:                                /* the app drawer: nine dots */
            for(int r = 0; r < 3; r++)
                for(int k = 0; k < 3; k++) ui_disc(ix + 8 + k * 8, iy + 8 + r * 8, 3, c);
            break;
        case UI_ICO_LOCK:
            ui_ring(ix + 16, iy + 13, 7, 3, c);
            ui_rrect(x + 6, y + 14, 20, 15, 4, c);
            ui_disc(ix + 16, iy + 21, 2, 0x000000);
            break;
        case UI_ICO_BATTERY:
            ui_rrect(x + 3, y + 10, 24, 13, 3, c);
            ui_rrect(x + 5, y + 12, 20, 9,  2, 0x000000);
            ui_rrect(x + 27, y + 14, 3, 5, 1, c);
            break;
        case UI_ICO_ETH:                                 /* a network plug */
            ui_rrect(x + 4, y + 13, 18, 12, 3, c);
            for(int i = 0; i < 4; i++) ui_rrect(x + 7 + (u32)i * 4, y + 16, 2, 5, 1, 0x000000);
            ui_line(ix + 22, iy + 19, ix + 28, iy + 19, 3, c);
            ui_line(ix + 28, iy + 19, ix + 28, iy + 8, 3, c);
            break;
        case UI_ICO_CLOSE:
            ui_line(ix + 7,  iy + 7,  ix + 25, iy + 25, 4, c);
            ui_line(ix + 25, iy + 7,  ix + 7,  iy + 25, 4, c);
            break;
        case UI_ICO_MORE:
            ui_disc(ix + 16, iy + 7,  3, c);
            ui_disc(ix + 16, iy + 16, 3, c);
            ui_disc(ix + 16, iy + 25, 3, c);
            break;
        case UI_ICO_MESSAGE:
            ui_rrect(x + 3, y + 6, 26, 18, 5, c);
            ui_line(ix + 10, iy + 23, ix + 8, iy + 29, 4, c);
            break;
        default:                                         /* terminal */
            ui_rrect(x + 2, y + 4, 28, 24, 4, c);
            ui_text(ix + 7, iy + 9, ">_", 0x000000, 1);
            break;
    }
}

/* Drawing an icon from its shapes costs far more than copying it, so each icon is made
 * once in each colour it is used in and kept as a picture to lay over the screen. */
#define ICO 32
#define ICON_KEEP 96          /* enough for the phone's icons in several colours */
typedef struct { int which; u32 color; u32 px[ICO * ICO]; } icon_pic_t;
static icon_pic_t *pics[ICON_KEEP];
static int npics = 0, next_out = 0;

/* The icon drawn over black gives its colour times its coverage; drawn over white as well,
 * the difference tells how much of the background shows through each pixel. */
static void make_pic(icon_pic_t *p, int which, u32 c){
    static u32 white[ICO * ICO];
    p->which = which; p->color = c;
    fb_target(p->px, ICO, ICO);
    fb_clear(0x000000);
    draw_icon(which, 0, 0, c);
    fb_target_screen();
    fb_target(white, ICO, ICO);
    fb_clear(0xFFFFFF);
    draw_icon(which, 0, 0, c);
    fb_target_screen();
    for(int i = 0; i < ICO * ICO; i++){
        u32 through = ((white[i] >> 8) & 255) - ((p->px[i] >> 8) & 255);
        p->px[i] = (p->px[i] & 0xFFFFFF) | (through << 24);
    }
}

/* The kept picture of an icon in a colour, made on first use; NULL when it could not be kept. */
static icon_pic_t *get_pic(int which, u32 c){
    icon_pic_t *p = 0;
    for(int i = 0; i < npics && !p; i++) if(pics[i]->which == which && pics[i]->color == c) p = pics[i];
    if(!p){
        if(npics < ICON_KEEP){
            int save = heap_owner; heap_owner = 0;       /* the kernel's, not the app's that drew it first */
            p = kmalloc(sizeof *p);
            heap_owner = save;
            if(p) pics[npics++] = p;
        }
        if(!p && npics){ p = pics[next_out]; next_out = (next_out + 1) % npics; }   /* full: an old one goes */
        if(!p) return 0;
        make_pic(p, which, c);
    }
    return p;
}

void ui_icon(int which, u32 x, u32 y, u32 c){
    if(!fb_clip_hits((i32)x, (i32)y, ICO, ICO)) return;
    icon_pic_t *p = get_pic(which, c);
    if(!p){ draw_icon(which, x, y, c); return; }
    fb_blit_over((i32)x, (i32)y, ICO, ICO, p->px);
}

/* The same icon stretched to size x size pixels (the dock magnifies with it). */
void ui_icon_scaled(int which, u32 x, u32 y, u32 size, u32 c){
    if(size == ICO){ ui_icon(which, x, y, c); return; }
    if(!fb_clip_hits((i32)x, (i32)y, (i32)size, (i32)size)) return;
    icon_pic_t *p = get_pic(which, c);
    if(!p) return;
    fb_blit_over_scaled((i32)x, (i32)y, size, size, ICO, ICO, p->px);
}

/* The mouse pointer. */
static const char cursor_bitmap[UI_CURSOR_H][UI_CURSOR_W+1] = {
    "X           ", "XX          ", "X.X         ", "X..X        ",
    "X...X       ", "X....X      ", "X.....X     ", "X......X    ",
    "X.......X   ", "X........X  ", "X.....XXXXX ", "X..X..X     ",
    "X.X X..X    ", "XX  X..X    ", "     X..X   ", "      XX    ",
};

void ui_cursor(int x, int y){
    for(int row = 0; row < UI_CURSOR_H; row++)
        for(int col = 0; col < UI_CURSOR_W; col++){
            char ch = cursor_bitmap[row][col];
            if(ch == ' ') continue;
            u32 color = (ch == 'X') ? 0x000000 : C_TEXT;
            int px = x + col, py = y + row;
            if(px >= 0 && py >= 0) fb_putpixel((u32)px, (u32)py, color);
        }
}

