#include "amdroid/mouse.h"
#include "amdroid/types.h"

static inline void outb(u16 p,u8 v){__asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p));}
static inline u8 inb(u16 p){u8 v;__asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p));return v;}

/* Packet parser state and what has piled up since the last mouse_poll. mouse_feed() fills
   these from either mouse_poll() or the keyboard IRQ (which sees mouse bytes too). */
static int mouse_cycle = 0;
static signed char mouse_bytes[4];
static int packet_len = 3;             /* 4 when the mouse has a wheel */
static int acc_x = 0, acc_y = 0, acc_wheel = 0, acc_btns = 0, acc_pressed = 0, acc_got = 0;
static int acc_abs = 0, acc_abs_x = 0, acc_abs_y = 0;
static int acc_drag = 0;              /* movement with a button held */
static int scroll_rem = 0;            /* middle button + move = scroll: movement not yet turned into a step */
static int rem_x = 0, rem_y = 0;      /* what the pointer speed-up has not turned into whole pixels yet (1/8 pixel) */
static u32 st_irq, st_pkt, st_drop; static long st_raw, st_acc;   /* for `hw perf`: interrupts, whole packets, bytes thrown away while finding the start of a packet */
static int ps2_on = 0;                /* the PS/2 mouse is being served by its interrupt */

/* The interrupt handler and the GUI both touch the counters: take interrupts away while the GUI does. */
static inline unsigned long irq_save(void){ unsigned long f; __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory"); return f; }
static inline void irq_restore(unsigned long f){ if(f & 0x200) __asm__ volatile("sti" ::: "memory"); }

static void mouse_wait(u8 type){
    int timeout=100000;
    if(type==0){ while(timeout--){ if((inb(0x64)&1)==1) return; } }
    else { while(timeout--){ if((inb(0x64)&2)==0) return; } }
}

static u8 mouse_write(u8 val){
    mouse_wait(1);
    outb(0x64, 0xD4);
    mouse_wait(1);
    outb(0x60, val);
    mouse_wait(0);
    return inb(0x60); /* ack */
}

static void set_rate(u8 hz){ mouse_write(0xF3); mouse_write(hz); }

void mouse_init(void){
    /* keep IRQ1 out while we talk to the controller, otherwise its command
       replies get read as keyboard scancodes */
    __asm__ volatile("cli");
    /* enable aux */
    mouse_wait(1);
    outb(0x64, 0xA8);
    /* enable interrupts (IRQ12) */
    mouse_wait(1);
    outb(0x64, 0x20);
    mouse_wait(0);
    u8 st = inb(0x60);
    st |= 2;
    mouse_wait(1);
    outb(0x64, 0x60);
    mouse_wait(1);
    outb(0x60, st);
    /* set defaults */
    mouse_write(0xF6);
    /* a touchpad that reports 4 counts a millimetre needs a whole pad-width to cross the screen: ask for 8 */
    mouse_write(0xE8); mouse_write(0x03);
    /* the wheel: a mouse that has one answers id 3 after this sequence of sample rates,
       and then sends a fourth byte with the wheel movement */
    set_rate(200); set_rate(100); set_rate(80);
    mouse_write(0xF2);
    mouse_wait(0);
    packet_len = inb(0x60) == 3 ? 4 : 3;
    set_rate(100);
    mouse_cycle = 0;
    acc_x = acc_y = acc_wheel = acc_pressed = acc_got = 0;
    rem_x = rem_y = 0;
    mouse_write(0xF4); /* enable reporting */
    /* Served by its own interrupt (IRQ 12). Left to the GUI's polling, the controller's one-byte buffer
     * overflowed whenever a frame took long, the touchpad lost bytes, and the pointer crawled and lost button
     * changes (so drags and scroll bars failed). Unmask IRQ 12 and the cascade (IRQ 2). */
    outb(0x21, (u8)(inb(0x21) & ~0x04));
    outb(0xA1, (u8)(inb(0xA1) & ~0x10));
    ps2_on = 1;
    __asm__ volatile("sti");
}

/* IRQ 12: drain every aux byte the controller holds. */
void mouse_irq(void){
    st_irq++;
    for(int n = 0; n < 64; n++){
        u8 st = inb(0x64);
        if(!(st & 1)) break;
        if(!(st & 0x20)) break;          /* a keyboard byte is next: its own interrupt takes it */
        mouse_feed(inb(0x60));
    }
}

/* The GUI is leaving (for the text shell, or the login screen). Ask the touchpad to stop streaming, but do NOT rely on it
 * obeying and do NOT mask its interrupt: on the Dell, bytes kept coming, sat in the controller's one-byte output buffer, and
 * a byte from the mouse in that buffer holds back the keyboard's next byte (and its interrupt), so nothing could be typed in the
 * text shell. IRQ 12 stays on and keeps emptying the buffer (the packets are parsed and simply never read), and
 * mouse_drain() does the same from the keyboard poll as a second line of defence. */
void mouse_disable(void){
    __asm__ volatile("cli");
    mouse_write(0xF5);
    mouse_cycle = 0;
    __asm__ volatile("sti");
    mouse_drain();
}

/* Empty the controller of aux bytes (the keyboard cannot get a byte through while a mouse byte waits there). */
void mouse_drain(void){
    unsigned long fl = irq_save();
    for(int n = 0; n < 64; n++){
        u8 st = inb(0x64);
        if((st & 0x21) != 0x21) break;        /* nothing there, or the byte is the keyboard's */
        mouse_feed(inb(0x60));
    }
    irq_restore(fl);
}

static void buttons(int btns){
    acc_pressed |= btns & ~acc_btns;      /* a press is kept even if it is let go before the poll */
    acc_btns = btns;
}

/* Feed one byte from the aux port into the packet parser. */
void mouse_feed(u8 raw){
    signed char b = (signed char)raw;
    if(mouse_cycle==0 && !(b & 0x08)){ st_drop++; return; }   /* resync on the always-set bit */
    mouse_bytes[mouse_cycle++] = b;
    if(mouse_cycle==packet_len){
        mouse_cycle = 0;
        st_pkt++;
        buttons(mouse_bytes[0] & 0x07);
        int x = (unsigned char)mouse_bytes[1];
        int y = (unsigned char)mouse_bytes[2];
        if(mouse_bytes[0]&0x10) x -= 256;
        if(mouse_bytes[0]&0x20) y -= 256;
        /* Middle button held and the pointing stick / pad moved: scroll instead of moving the pointer
         * (a laptop touchpad that reports only plain movement has no two-finger scroll). Up = up. */
        if(mouse_bytes[0] & 0x04){
            scroll_rem += y * 3;                          /* PS/2 y is up-positive */
            while(scroll_rem >= 24){ scroll_rem -= 24; acc_wheel -= 1; }
            while(scroll_rem <= -24){ scroll_rem += 24; acc_wheel += 1; }
            acc_got = 1;
            return;
        }
        scroll_rem = 0;
        /* The pointer speeds up with the finger: 1.5x for a slow move, up to 5x for a fast one. A touchpad
         * at 100 reports a second would otherwise need three swipes to cross a 1366 pixel screen. */
        int speed = (x < 0 ? -x : x) + (y < 0 ? -y : y);
        int g = 12 + speed * speed / 3;
        if(g > 40) g = 40;                       /* in eighths */
        int ax = x * g + rem_x, ay = (-y) * g + rem_y;     /* PS/2 y is up-positive; screen y is down-positive */
        int ox = ax / 8, oy = ay / 8;
        rem_x = ax - ox * 8; rem_y = ay - oy * 8;
        acc_x += ox;
        acc_y += oy;
        st_raw += x < 0 ? -x : x; st_acc += ox < 0 ? -ox : ox;
        if(acc_btns) acc_drag += (x < 0 ? -x : x) + (y < 0 ? -y : y);
        if(packet_len == 4){
            int z = mouse_bytes[3] & 0x0F;      /* 4-bit signed: positive is towards the user */
            if(z & 8) z -= 16;
            acc_wheel += z;
        }
        acc_got = 1;
    }
}

/* Motion from another mouse (USB): dx right-positive, dy down-positive. */
void mouse_inject(int dx, int dy, int btns){
    unsigned long fl = irq_save();
    acc_x += dx;
    acc_y += dy;
    buttons(btns);
    if(acc_btns) acc_drag += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
    acc_got = 1;
    irq_restore(fl);
}

/* An absolute pointer (a USB tablet): ax/ay are the position itself, so the
   cursor goes exactly where the screen was touched instead of drifting. */
void mouse_abs_inject(int x, int y, int btns){
    if(acc_btns && btns)                 /* 0..32767 across the screen: about 40 to a pixel */
        acc_drag += ((x > acc_abs_x ? x - acc_abs_x : acc_abs_x - x) + (y > acc_abs_y ? y - acc_abs_y : acc_abs_y - y)) / 40;
    acc_abs = 1;
    acc_abs_x = x;
    acc_abs_y = y;
    buttons(btns);
    acc_got = 1;
}

/* Drain every pending mouse packet in one call, so the cursor does not lag
   one packet per frame. Only bytes flagged as aux (status bit 5) are read;
   keyboard bytes are left in the buffer for the keyboard driver.
   ev->pressed has a bit for each button that went down since the last call. */
int mouse_poll(mouse_event_t *ev){
    unsigned long fl = irq_save();
    for(int n = 0; n < 256; n++){
        u8 st = inb(0x64);
        if(!(st & 1)) break;          /* output buffer empty */
        if(!(st & 0x20)) break;       /* next byte is keyboard, leave it */
        mouse_feed(inb(0x60));
    }
    if(!acc_got){ irq_restore(fl); return 0; }
    ev->dx = acc_x; ev->dy = acc_y; ev->wheel = acc_wheel;
    ev->btns = acc_btns; ev->pressed = acc_pressed;
    ev->drag = acc_drag; acc_drag = 0;
    ev->abs = acc_abs; ev->ax = acc_abs_x; ev->ay = acc_abs_y;
    acc_x = acc_y = acc_wheel = acc_pressed = acc_got = acc_abs = 0;
    irq_restore(fl);
    return 1;
}

void mouse_stats(u32 *irq, u32 *pkt, u32 *drop){ *irq = st_irq; *pkt = st_pkt; *drop = st_drop; }
void mouse_sums(long *raw, long *acc){ *raw = st_raw; *acc = st_acc; }
