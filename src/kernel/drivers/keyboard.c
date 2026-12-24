#include "amdroid/keyboard.h"
#include "amdroid/mouse.h"
#include "amdroid/types.h"

#define KBD_DATA 0x60
#define KBD_STATUS 0x64

static u8 keybuf[256];          /* unsigned: KEY_* codes are 0x80..0x89 */
static int kb_head=0, kb_tail=0;

static inline u8 inb(u16 p){ u8 v; __asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p)); return v; }

static const char scancode_map[128] = {
    0,  27,'1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,'a','s',
    'd','f','g','h','j','k','l',';','\'','`',0,'\\','z','x','c','v',
    'b','n','m',',','.','/',0,'*',0,' ',0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,'7','8','9','-','4','5','6','+','1','2','3','0','.',0,0,0,0,0
};

/* Shifted characters (US layout). */
static const char scancode_shift_map[128] = {
    0,  27,'!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,'A','S',
    'D','F','G','H','J','K','L',':','"','~',0,'|','Z','X','C','V',
    'B','N','M','<','>','?',0,'*',0,' ',0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,'7','8','9','-','4','5','6','+','1','2','3','0','.',0,0,0,0,0
};


static int ctrl=0, alt=0, shift=0;
static u8 held[256];             /* which keys are down right now: scancode, +128 for the E0 (extended) ones */
static int e0=0;
volatile int requested_vt = -1;

void keyboard_init(void){ ctrl=0; alt=0; e0=0; requested_vt=-1; for(int i = 0; i < 256; i++) held[i] = 0; }

/* Is this key down right now? c is the character it types (either case) or KEY_UP/DOWN/LEFT/RIGHT.
 * Only a PS/2 keyboard reports releases; for any other keyboard this is always 0. */
int keyboard_down(int c){
    if(c >= 'A' && c <= 'Z') c += 32;
    if(c == KEY_UP) return held[128 | 0x48];
    if(c == KEY_DOWN) return held[128 | 0x50];
    if(c == KEY_LEFT) return held[128 | 0x4B];
    if(c == KEY_RIGHT) return held[128 | 0x4D];
    if(c <= 0 || c > 127) return 0;
    for(int sc = 0; sc < 128; sc++) if(scancode_map[sc] == c && held[sc]) return 1;
    return 0;
}

int keyboard_shift_down(void){ return shift; }

void keyboard_irq(void){
    /* Status bit 5 marks a byte from the aux (mouse) port. It must not be
       treated as a scancode, so hand it to the mouse parser instead. */
    u8 st = inb(KBD_STATUS);
    if(!(st & 1)) return;          /* output buffer empty: nothing to read */
    if(st & 0x20){
        mouse_feed(inb(KBD_DATA));
        return;
    }
    u8 sc = inb(KBD_DATA);
    if(sc == 0xE0){ e0=1; return; }
    int release = sc & 0x80;
    sc &= 0x7F;
    held[(e0 ? 128 : 0) | sc] = release ? 0 : 1;
    if(e0){
        e0=0;
        /* extended: ctrl/alt on right, and the navigation keys */
        if(sc==0x1D){ if(release) ctrl=0; else ctrl=1; return; }
        if(sc==0x38){ if(release) alt=0; else alt=1; return; }
        if(release) return;
        u8 k = 0;
        switch(sc){
            case 0x48: k = KEY_UP; break;
            case 0x50: k = KEY_DOWN; break;
            case 0x4B: k = KEY_LEFT; break;
            case 0x4D: k = KEY_RIGHT; break;
            case 0x47: k = KEY_HOME; break;
            case 0x4F: k = KEY_END; break;
            case 0x53: k = KEY_DEL; break;
            case 0x49: k = KEY_PGUP; break;
            case 0x51: k = KEY_PGDN; break;
            case 0x37: k = KEY_SCREENSHOT; break;      /* Print Screen */
        }
        if(k){
            int next = (kb_head+1)%256;
            if(next != kb_tail){ keybuf[kb_head]=k; kb_head=next; }
        }
        return;
    }
    /* modifiers */
    if(sc==0x1D){ if(release) ctrl=0; else ctrl=1; return; }
    if(sc==0x38){ if(release) alt=0; else alt=1; return; }
    if(sc==0x2A || sc==0x36){ shift = release ? 0 : 1; return; }
    if(release) return;
    /* F1-F9 */
    if(sc>=0x3B && sc<=0x43){
        int f = sc - 0x3B + 1; /* 1..9 */
        if(ctrl && alt){
            requested_vt = f; /* 1..9 */
        }
        return;
    }
    /* Ctrl+Alt+1..9 as well as Ctrl+Alt+F1..F9: the messages on screen say "Ctrl+Alt+2" */
    if(ctrl && alt && sc >= 0x02 && sc <= 0x0A){ requested_vt = sc - 0x01; return; }
    if(ctrl && !alt && sc == 0x39){ keyboard_inject(0x9A); return; }   /* Ctrl+Space: KEY_DICTATE */
    if(alt && !ctrl && sc == 0x39){ keyboard_inject(0x9B); return; }   /* Alt+Space: KEY_VOICE */
    if(alt && !ctrl && sc == 0x1F){ keyboard_inject(KEY_SCREENSHOT); return; }   /* Alt+S */
    if(alt && !ctrl && sc == 0x13){ keyboard_inject(KEY_RECORD); return; }       /* Alt+R */
    char c = (sc < 128) ? (shift ? scancode_shift_map[sc] : scancode_map[sc]) : 0;
    if(ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);   /* Ctrl+letter: 1..26 */
    if(c){
        int next = (kb_head+1)%256;
        if(next != kb_tail){ keybuf[kb_head]=c; kb_head=next; }
    }
}

/* other keyboards (USB) register a hook that is run while we wait for keys */
void (*keyboard_poll_hook)(void);

void keyboard_inject(int c){
    int next = (kb_head+1)%256;
    if(next != kb_tail){ keybuf[kb_head]=(char)c; kb_head=next; }
}

int keyboard_has_input(void){
    if(keyboard_poll_hook) keyboard_poll_hook();
    mouse_drain();                       /* a waiting mouse byte would hold the keyboard's next one back */
    return kb_head != kb_tail;
}
int keyboard_getchar(void){
    if(kb_head==kb_tail) return -1;
    u8 c = keybuf[kb_tail];
    kb_tail = (kb_tail+1)%256;
    return c;
}

/* Next queued character without consuming it (front of the queue). */
int keyboard_peek_char(void){
    if(kb_head==kb_tail) return -1;
    return keybuf[kb_tail];
}

/* Consumes the pending VT switch request (1..9), or returns -1 if none. */
int keyboard_get_requested_vt(void){
    int v = requested_vt;
    requested_vt = -1;
    return v;
}

/* Returns the pending VT switch request without consuming it. */
int keyboard_peek_requested_vt(void){
    return requested_vt;
}

/* Queues a VT switch request, e.g. when a GUI launched from the shell exits. */
void keyboard_request_vt(int vt){
    requested_vt = vt;
}
