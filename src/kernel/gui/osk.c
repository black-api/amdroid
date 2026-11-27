/* osk.c — an on-screen keyboard for touch devices.
 *
 * A phone has no hardware keys. This panel sits over the bottom of the desktop and sends
 * ordinary key presses through keyboard_inject(), so every app that already takes input
 * (Notes, the browser's address bar and page inputs, the Start menu's search) can be typed
 * into without knowing the keyboard exists. Apps only call ui_keyboard_show() when a text
 * field gets focus; Esc or the X on the panel closes it.
 */
#include "amdroid/ui.h"
#include "amdroid/keyboard.h"
#include "gui_internal.h"

/* codes below 32 that are not characters */
enum { K_SHIFT = -1, K_BKSP = -2, K_ENTER = -3, K_NUMS = -4, K_LETS = -5 };

typedef struct { const char *lab; int code; int w; } key_t;

#define K(s, c)     { s, c, 10 }
#define KW(s, c, w) { s, c, w }

static const key_t letters[4][12] = {
    { K("q",'q'), K("w",'w'), K("e",'e'), K("r",'r'), K("t",'t'), K("y",'y'),
      K("u",'u'), K("i",'i'), K("o",'o'), K("p",'p') },
    { K("a",'a'), K("s",'s'), K("d",'d'), K("f",'f'), K("g",'g'), K("h",'h'),
      K("j",'j'), K("k",'k'), K("l",'l') },
    { KW("SHIFT",K_SHIFT,16), K("z",'z'), K("x",'x'), K("c",'c'), K("v",'v'), K("b",'b'),
      K("n",'n'), K("m",'m'), KW("DEL",K_BKSP,16) },
    { KW("#",K_NUMS,16), K(",",','), KW("SPACE",' ',42), K(".",'.'), KW("OK",K_ENTER,16) }
};

static const key_t numbers[4][12] = {
    { K("1",'1'), K("2",'2'), K("3",'3'), K("4",'4'), K("5",'5'), K("6",'6'),
      K("7",'7'), K("8",'8'), K("9",'9'), K("0",'0') },
    { K("-",'-'), K("/",'/'), K(":",':'), K(";",';'), K("(", '('), K(")",')'),
      K("$",'$'), K("&",'&'), K("@",'@'), K("\"",'"') },
    { KW("abc",K_LETS,16), K("?",'?'), K("!",'!'), K("'",'\''), K("+",'+'), K("_",'_'),
      K("*",'*'), K("#",'#'), KW("DEL",K_BKSP,16) },
    { KW("abc",K_LETS,16), K(",",','), KW("SPACE",' ',42), K(".",'.'), KW("OK",K_ENTER,16) }
};

#define ROWS     4
#define KEY_H    36
#define KEY_GAP  4
#define HDR_H    26
#define PAD      10

static int sw = 0, sh = 0;
static int visible = 0, nums = 0, shift_on = 0;
static int px = 0, py = 0, pw = 0, ph = 0;
static int hover = -1, pressed = -1;

static const key_t *layout(void){ return nums ? numbers[0] : letters[0]; }
static int row_n(int row){ return nums ? (row == 2 ? 9 : row == 0 || row == 1 ? 10 : 5)
                                       : (row == 0 ? 10 : row == 1 ? 9 : row == 2 ? 9 : 5); }

/* Layout depends on the screen, so work it out from the current width each draw/press. */
static void place(void){
    pw = sw - 24;
    if(pw > 620) pw = 620;
    if(pw < 320) pw = 320;
    ph = HDR_H + PAD + ROWS * KEY_H + (ROWS - 1) * KEY_GAP + PAD;
    px = (sw - pw) / 2;
    py = sh - ph - 4;
}

/* Report the panel (or the hole it leaves when it goes away) to the repainter. */
void osk_damage(void){
    if(!sw) return;
    place();
    gui_damage(px - 4, py - 4, pw + 8, ph + 8);
}

void osk_init(u32 w, u32 h){ sw = (int)w; sh = (int)h; place(); }

/* The public form used by apps when a text field takes or loses focus. */
void ui_keyboard_show(int on){ osk_show(on); }
int ui_keyboard_visible(void){ return osk_visible(); }

void osk_show(int on){
    on = !!on;
    if(on == visible) return;
    osk_damage();                       /* before */
    visible = on;
    hover = pressed = -1;
    if(on){ nums = 0; shift_on = 0; }
    osk_damage();                       /* after */
}

int osk_visible(void){ return visible; }
static int osk_hit(int x, int y);
int osk_contains(int x, int y){ return visible && osk_hit(x, y) >= 0; }   /* a key, not the whole panel */

/* The index under a point, or -1. Row keys are centred and share the row's width by weight. */
static int osk_hit(int x, int y){
    if(!visible) return -1;
    if(x < px || x >= px + pw || y < py || y >= py + ph) return -1;
    int ry = y - (py + HDR_H + PAD);
    int row = -1;
    for(int r = 0; r < ROWS; r++){
        int top = r * (KEY_H + KEY_GAP);
        if(ry >= top && ry < top + KEY_H){ row = r; break; }
    }
    if(row < 0) return -1;
    const key_t *keys = layout();
    int n = row_n(row), total = 0;
    for(int k = 0; k < n; k++) total += keys[row * 12 + k].w;
    int avail = pw - 2 * PAD - (n - 1) * KEY_GAP;
    int cx = px + PAD;
    for(int k = 0; k < n; k++){
        int w = avail * keys[row * 12 + k].w / total;
        if(x >= cx && x < cx + w) return row * 12 + k;
        cx += w + KEY_GAP;
    }
    return -1;
}

int osk_press(int x, int y){
    if(!visible) return 0;
    place();
    /* the X in the header */
    if(x >= px + pw - 34 && x < px + pw - 4 && y >= py + 2 && y < py + HDR_H - 2){
        osk_show(0);
        return 1;
    }
    int k = osk_hit(x, y);
    if(k < 0){
        /* a press outside the panel still belongs to the desktop */
        return x >= px && x < px + pw && y >= py && y < py + ph;
    }
    pressed = k;
    osk_damage();

    const key_t *keys = layout();
    int code = keys[k].code;
    if(code == K_SHIFT){ shift_on = !shift_on; osk_damage(); return 1; }
    if(code == K_NUMS || code == K_LETS){
        nums = code == K_NUMS; shift_on = 0; osk_damage(); return 1;
    }
    if(code == K_BKSP) code = '\b';
    else if(code == K_ENTER) code = '\n';
    else if(shift_on && code >= 'a' && code <= 'z'){ code -= 32; shift_on = 0; }
    else if(shift_on) shift_on = 0;
    keyboard_inject(code);
    return 1;
}

void osk_update(int x, int y){
    if(!visible) return;
    place();
    int h = osk_hit(x, y);
    if(h != hover){ hover = h; osk_damage(); }
}

void osk_release(void){
    if(pressed >= 0){
        pressed = -1;
        if(visible) osk_damage();
    }
}

/* Drawn after every other layer, just before the pointer. */
void osk_draw(void){
    if(!visible) return;
    place();
    const key_t *keys = layout();
    ui_rrect((u32)px, (u32)py, (u32)pw, (u32)ph, 12, 0x12181D);
    ui_rrect((u32)(px + 1), (u32)(py + 1), (u32)(pw - 2), (u32)(ph - 2), 11, 0x1E262C);
    ui_text((u32)(px + PAD + 2), (u32)(py + 6), shift_on ? "Keyboard  SHIFT" : "Keyboard", C_MUTED, 1);
    ui_rrect((u32)(px + pw - 34), (u32)(py + 4), 30, HDR_H - 8, 6, C_CARD);
    ui_text((u32)(px + pw - 25), (u32)(py + 7), "X", C_TEXT, 1);

    for(int r = 0; r < ROWS; r++){
        int n = row_n(r), total = 0;
        for(int k = 0; k < n; k++) total += keys[r * 12 + k].w;
        int avail = pw - 2 * PAD - (n - 1) * KEY_GAP;
        int cx = px + PAD;
        int cy = py + HDR_H + PAD + r * (KEY_H + KEY_GAP);
        for(int k = 0; k < n; k++){
            const key_t *key = &keys[r * 12 + k];
            int w = avail * key->w / total;
            int idx = r * 12 + k;
            int down = pressed == idx || (k == 0 && key->code == K_SHIFT && shift_on);
            ui_rrect((u32)cx, (u32)cy, (u32)w, KEY_H, 7,
                     down ? C_CARD_HI : hover == idx ? C_HOVER : C_CARD);
            const char *lab = key->lab;
            char up[2];
            if(shift_on && lab[0] >= 'a' && lab[0] <= 'z' && lab[1] == 0){
                up[0] = (char)(lab[0] - 32); up[1] = 0; lab = up;
            }
            int tw = (int)ui_text_w(lab, 1);
            ui_text((u32)(cx + (w - tw) / 2), (u32)(cy + KEY_H / 2 - 8), lab,
                    down ? ui_accent() : C_TEXT, 1);
            cx += w + KEY_GAP;
        }
    }
}
