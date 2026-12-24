/* osk.c — Android-style on-screen keyboard with slide animation and Material keycaps.
 *
 * Native C (kernel GUI) so it works in every app and even at the login screen before any
 * user process starts. Features:
 *  - Smooth slide-up / slide-down animation (respects ui_anim_on)
 *  - Android Gboard-inspired dark Material surface, tonal modifier keys, pill Spacebar,
 *    accented Enter pill, vector Shift/Caps/Backspace/Hide glyphs, and raised key-preview popup
 *  - Four modes (ABC, 123, #+=, NAV), double-tap Shift for Caps Lock, 1-tap ".com",
 *    hold-to-repeat on Backspace/Space/Arrows, and zero hover-redraw overhead on touch.
 */
#include "amdroid/ui.h"
#include "amdroid/clipboard.h"
#include "amdroid/keyboard.h"
#include "amdroid/timer.h"
#include "gui_internal.h"

/* Special key codes (negative so they never collide with ASCII / KEY_*). */
enum {
    K_SHIFT = -1, K_BKSP = -2, K_ENTER = -3,
    K_MODE_ABC = -4, K_MODE_NUM = -5, K_MODE_SYM = -6, K_MODE_NAV = -7,
    K_DOTCOM = -8,
    K_UP_K = -10, K_DOWN_K = -11, K_LEFT_K = -12, K_RIGHT_K = -13,
    K_HOME_K = -14, K_END_K = -15, K_PGUP_K = -16, K_PGDN_K = -17,
    K_ESC_K = -18, K_TAB_K = -19, K_DEL_K = -20
};

enum { MODE_ABC = 0, MODE_NUM = 1, MODE_SYM = 2, MODE_NAV = 3 };

/* ---- colour themes (Android Gboard-style; chosen with the toolbar swatch, saved in prefs) ---- */
typedef struct {
    const char *name;
    u32 outer, inner;     /* the keyboard sheet */
    u32 key, key_down;    /* letter / number keycaps */
    u32 mod;              /* modifier keycaps (?123, shift, backspace) and toolbar pills */
    u32 shadow;           /* keycap drop shadow */
    u32 text, muted;      /* glyph colours */
    u32 accent, on_accent;/* highlight (shift active, Enter, suggestion) and text on it */
    u32 pop;              /* key-preview popup fill */
} osk_theme_t;

static const osk_theme_t THEMES[UI_KBD_THEMES] = {
    { "Night", 0x10151A, 0x161B20, 0x2B343E, 0x3A4653, 0x212830, 0x0D1115, 0xE6ECF2, 0x8A95A1, 0x3B82F6, 0x0B1014, 0x333E4A },
    { "Light", 0xC9CDD3, 0xDEE1E6, 0xFFFFFF, 0xE4E7EB, 0xCBCFD6, 0xBFC3CA, 0x11151A, 0x5A636E, 0x1A73E8, 0xFFFFFF, 0xF1F3F5 },
    { "Ocean", 0x062030, 0x0B2E42, 0x124A66, 0x1C6286, 0x0E3A52, 0x041824, 0xE6F2FA, 0x7FA8BE, 0x27C0DE, 0x04202C, 0x15536F },
    { "Rose",  0x24101A, 0x2E1524, 0x4A2436, 0x63324C, 0x3A1C2C, 0x180A12, 0xFAE6F0, 0xC08AA2, 0xF0569A, 0x2A0A18, 0x512A3C },
};
static const osk_theme_t *THEME(void){
    int t = ui_prefs.kbd_theme;
    if(t < 0 || t >= UI_KBD_THEMES) t = 0;
    return &THEMES[t];
}

typedef struct { const char *lab; int code; int w; } key_t;

#define K(s, c)     { s, c, 10 }
#define KW(s, c, w) { s, c, w }

static const key_t k_abc[4][12] = {
    { K("q",'q'), K("w",'w'), K("e",'e'), K("r",'r'), K("t",'t'), K("y",'y'),
      K("u",'u'), K("i",'i'), K("o",'o'), K("p",'p') },
    { K("a",'a'), K("s",'s'), K("d",'d'), K("f",'f'), K("g",'g'), K("h",'h'),
      K("j",'j'), K("k",'k'), K("l",'l') },
    { KW("",K_SHIFT,16), K("z",'z'), K("x",'x'), K("c",'c'), K("v",'v'), K("b",'b'),
      K("n",'n'), K("m",'m'), KW("",K_BKSP,16) },
    { KW("?123",K_MODE_NUM,15), K("/",'/'), K(",",','), KW("am-droid",' ',38), K(".",'.'), KW("OK",K_ENTER,16) }
};

static const key_t k_num[4][12] = {
    { K("1",'1'), K("2",'2'), K("3",'3'), K("4",'4'), K("5",'5'), K("6",'6'),
      K("7",'7'), K("8",'8'), K("9",'9'), K("0",'0') },
    { K("-",'-'), K("/",'/'), K(":",':'), K(";",';'), K("(",'('), K(")",')'),
      K("$",'$'), K("&",'&'), K("@",'@'), K("\"",'"') },
    { KW("=\\<",K_MODE_SYM,16), K("?",'?'), K("!",'!'), K("'",'\''), K("+",'+'), K("_",'_'),
      K("*",'*'), K("#",'#'), KW("",K_BKSP,16) },
    { KW("ABC",K_MODE_ABC,15), KW(".com",K_DOTCOM,14), K(",",','), KW("SPACE",' ',32), K(".",'.'), KW("OK",K_ENTER,16) }
};

static const key_t k_sym[4][12] = {
    { K("[",'['), K("]",']'), K("{",'{'), K("}",'}'), K("#",'#'), K("%",'%'),
      K("^",'^'), K("*",'*'), K("+",'+'), K("=",'=') },
    { K("_",'_'), K("\\",'\\'), K("|",'|'), K("~",'~'), K("<",'<'), K(">",'>'),
      K("$",'$'), K("&",'&'), K("@",'@'), K("\"",'"') },
    { KW("123",K_MODE_NUM,16), K(".",'.'), K(",",','), K("?",'?'), K("!",'!'), K("'",'\''),
      K(":",':'), K(";",';'), KW("",K_BKSP,16) },
    { KW("ABC",K_MODE_ABC,15), K("/",'/'), K("-",'-'), KW("SPACE",' ',36), K(".",'.'), KW("OK",K_ENTER,16) }
};

static const key_t k_nav[4][12] = {
    { KW("ESC",K_ESC_K,14), KW("TAB",K_TAB_K,14), KW("HOME",K_HOME_K,15), KW("UP",K_UP_K,14), KW("END",K_END_K,15), KW("PGUP",K_PGUP_K,15) },
    { KW("DEL",K_DEL_K,14), KW("LEFT",K_LEFT_K,16), KW("DOWN",K_DOWN_K,16), KW("RIGHT",K_RIGHT_K,16), KW("PGDN",K_PGDN_K,15) },
    { KW("ABC",K_MODE_ABC,16), K("-",'-'), K("_",'_'), K("/",'/'), K(":",':'), K("=",'='), KW("",K_BKSP,18) },
    { KW("123",K_MODE_NUM,16), KW("SPACE",' ',44), KW("OK",K_ENTER,20) }
};

#define ROWS       4
#define KEY_H      40
#define KEY_GAP    5
#define HDR_H      32
#define PAD        8
#define POP_H      46
#define ANIM_TICKS 14

static int sw = 0, sh = 0;
static int visible = 0, want_visible = 0;
static int mode = MODE_ABC, shift_on = 0, caps_lock = 0;
static int px = 0, py = 0, pw = 0, ph = 0, slide_off = 0;
static int hover = -1, pressed = -1;
static u64 last_shift_at = 0, anim_at = 0;
static u64 press_at = 0, next_rep_at = 0;

/* ---- Autocomplete / word suggestions ---- */
static char cur_word[24];
static int cur_len = 0;
static const char *sugg[3] = { "the", "youtube", "help" };

static const char * const dict[] = {
    "about", "after", "again", "all", "also", "always", "amdroid", "and", "android",
    "another", "any", "are", "around", "ask", "autocomplete", "back", "because",
    "been", "before", "best", "better", "between", "big", "browser", "but", "call",
    "can", "cat", "cats", "change", "check", "clear", "close", "code", "come",
    "cool", "could", "day", "desktop", "did", "different", "does", "done", "down",
    "download", "echo", "even", "every", "example", "fast", "feel", "file", "files",
    "find", "first", "for", "from", "game", "games", "gaming", "get", "give",
    "good", "google", "great", "had", "has", "have", "help", "here", "hello",
    "high", "home", "how", "install", "into", "just", "keep", "keyboard", "know",
    "large", "last", "left", "let", "life", "like", "line", "list", "little",
    "load", "loading", "lofi", "long", "look", "made", "make", "many", "may",
    "more", "most", "much", "music", "must", "name", "need", "never", "new",
    "next", "nice", "not", "notes", "now", "off", "often", "old", "one", "only",
    "open", "other", "our", "out", "over", "own", "page", "part", "people",
    "place", "play", "please", "point", "put", "quick", "quickjs", "read", "really",
    "right", "run", "said", "same", "say", "search", "see", "set", "settings",
    "she", "should", "show", "side", "small", "some", "something", "sound", "space",
    "start", "state", "status", "still", "stop", "store", "study", "such", "system",
    "take", "tell", "terminal", "test", "than", "thank", "thanks", "that", "the",
    "their", "them", "then", "there", "these", "they", "thing", "think", "this",
    "those", "though", "three", "through", "time", "today", "together", "too",
    "touch", "try", "turn", "two", "under", "update", "use", "used", "using",
    "very", "video", "videos", "want", "watch", "water", "way", "well", "went",
    "were", "what", "when", "where", "which", "while", "who", "why", "will",
    "with", "without", "word", "words", "work", "world", "would", "write",
    "year", "years", "yes", "you", "your", "youtube", NULL
};

static int str_starts_ci(const char *s, const char *p, int plen){
    for(int i = 0; i < plen; i++){
        char a = s[i], b = p[i];
        if(!a) return 0;
        if(a >= 'A' && a <= 'Z') a += 32;
        if(b >= 'A' && b <= 'Z') b += 32;
        if(a != b) return 0;
    }
    return 1;
}

/* The clipboard chips: Paste leads the word chips when nothing is being typed and something was
 * copied; in the 123 / #+= / NAV pages the three chips are Copy, Cut and Paste. */
static const char paste_chip[] = "Paste";
static const char *chip_text(int i){
    if(mode == MODE_ABC){
        if(i == 0 && cur_len == 0 && clip_count() > 0) return paste_chip;
        return sugg[i];
    }
    return i == 0 ? "Copy" : i == 1 ? "Cut" : "Paste";
}
static int chip_key(int i){
    const char *t = chip_text(i);
    if(t == paste_chip) return 22;
    if(mode != MODE_ABC) return i == 0 ? 3 : i == 1 ? 24 : 22;
    return 0;
}

static void update_suggestions(void){
    if(cur_len == 0){
        sugg[0] = "the"; sugg[1] = "youtube"; sugg[2] = "help";
        return;
    }
    int found = 0;
    sugg[0] = sugg[1] = sugg[2] = NULL;
    for(int i = 0; dict[i] && found < 3; i++){
        if(str_starts_ci(dict[i], cur_word, cur_len)) sugg[found++] = dict[i];
    }
    if(!found) sugg[0] = cur_word;
}

static void word_push(int c){
    if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')){
        if(cur_len < (int)sizeof(cur_word) - 1){
            cur_word[cur_len++] = (char)c;
            cur_word[cur_len] = 0;
        }
    } else if(c == '\b'){
        if(cur_len > 0) cur_word[--cur_len] = 0;
    } else {
        cur_len = 0; cur_word[0] = 0;
    }
    update_suggestions();
}

static const key_t *layout(void){
    if(mode == MODE_NUM) return k_num[0];
    if(mode == MODE_SYM) return k_sym[0];
    if(mode == MODE_NAV) return k_nav[0];
    return k_abc[0];
}

static int row_n(int row){
    if(mode == MODE_ABC) return row == 0 ? 10 : row == 1 ? 9 : row == 2 ? 9 : 6;
    if(mode == MODE_NUM) return row == 0 ? 10 : row == 1 ? 10 : row == 2 ? 9 : 6;
    if(mode == MODE_SYM) return row == 0 ? 10 : row == 1 ? 10 : row == 2 ? 9 : 6;
    return row == 0 ? 6 : row == 1 ? 5 : row == 2 ? 7 : 3;
}

static void place(void){
    int wide = sw >= 700;
    pw = wide ? 620 : sw;
    if(pw < 320) pw = 320;
    ph = HDR_H + PAD + ROWS * KEY_H + (ROWS - 1) * KEY_GAP + PAD + 4;
    px = (sw - pw) / 2;
    py = sh - ph - (wide ? 4 : 0) + slide_off;
}

static int key_rect(int idx, int *ox, int *oy, int *ow, int *oh){
    int r = idx / 12, k = idx % 12;
    if(r < 0 || r >= ROWS || k < 0 || k >= row_n(r)) return 0;
    const key_t *keys = layout();
    int n = row_n(r), total = 0;
    for(int i = 0; i < n; i++) total += keys[r * 12 + i].w;
    int avail = pw - 2 * PAD - (n - 1) * KEY_GAP;
    int cx = px + PAD;
    for(int i = 0; i < k; i++) cx += avail * keys[r * 12 + i].w / total + KEY_GAP;
    *ox = cx;
    *oy = py + HDR_H + PAD + r * (KEY_H + KEY_GAP);
    *ow = avail * keys[r * 12 + k].w / total;
    *oh = KEY_H;
    return 1;
}

static int has_popup(int idx){
    if(idx < 0) return 0;
    int c = layout()[idx].code;
    return c > ' ' && c <= 126;
}

void osk_damage(void){
    if(!sw) return;
    place();
    gui_damage(px - 6, py - POP_H - 6, pw + 12, ph + POP_H + 12);
}

void osk_init(u32 w, u32 h){ sw = (int)w; sh = (int)h; place(); }
void ui_keyboard_show(int on){ osk_show(on); }
int ui_keyboard_visible(void){ return osk_visible(); }

void osk_show(int on){
    on = !!on;
    if(on == want_visible) return;
    want_visible = on;
    anim_at = timer_ticks();
#ifdef PHONE
    /* The shell's app bar shows whether the keyboard is up, and it is nowhere near the
     * keyboard, so it has to be told to paint itself again. */
    gui_damage(0, PHONE_STATUS_H, sw, PHONE_BAR_H);
#endif
    if(on){
        if(!visible){
            visible = 1;
            mode = MODE_ABC; shift_on = 0; caps_lock = 0;
            hover = pressed = -1;
            press_at = next_rep_at = 0;
            cur_len = 0; cur_word[0] = 0; update_suggestions();
            place();
            slide_off = ui_anim_on ? ph : 0;
        }
        osk_damage();
    } else {
        hover = pressed = -1;
        press_at = next_rep_at = 0;
        if(!ui_anim_on){
            osk_damage();
            visible = 0;
            slide_off = 0;
        }
        osk_damage();
    }
}

int osk_visible(void){ return visible && want_visible; }
int osk_top(void){ if(!visible || !want_visible) return sh; place(); return py - POP_H - 4; }   /* the first row of the screen the keyboard may cover */
static int osk_hit(int x, int y);
int osk_contains(int x, int y){ return visible && osk_hit(x, y) >= 0; }

static int osk_hit(int x, int y){
    if(!visible || !want_visible) return -1;
    place();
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

static int translate_code(int code){
    if(code == K_BKSP) return '\b';
    if(code == K_ENTER) return '\n';
    if(code == K_ESC_K) return 27;
    if(code == K_TAB_K) return '\t';
    if(code == K_UP_K) return KEY_UP;
    if(code == K_DOWN_K) return KEY_DOWN;
    if(code == K_LEFT_K) return KEY_LEFT;
    if(code == K_RIGHT_K) return KEY_RIGHT;
    if(code == K_HOME_K) return KEY_HOME;
    if(code == K_END_K) return KEY_END;
    if(code == K_PGUP_K) return KEY_PGUP;
    if(code == K_PGDN_K) return KEY_PGDN;
    if(code == K_DEL_K) return KEY_DEL;
    return code;
}

static int repeatable(int code){
    return code == K_BKSP || code == ' ' || code == K_LEFT_K || code == K_RIGHT_K ||
           code == K_UP_K || code == K_DOWN_K || code == K_DEL_K;
}

static rect_t mode_pill(int m){
    return (rect_t){ (u32)(px + PAD + m * 42), (u32)(py + 5), 38, HDR_H - 10 };
}

/* the palette swatch that cycles the keyboard theme, just left of the hide chevron */
static rect_t theme_btn(void){ return (rect_t){ (u32)(px + pw - 76), (u32)(py + 5), 30, HDR_H - 10 }; }

static rect_t sugg_pill(int i){
    int x0 = px + PAD + 4 * 42 + 6;
    int avail = (px + pw - 80) - x0;          /* leave room for the theme swatch + hide chevron */
    int w = avail / 3 - 4;
    if(w < 36) w = 36;
    return (rect_t){ (u32)(x0 + i * (w + 4)), (u32)(py + 5), (u32)w, HDR_H - 10 };
}

int osk_press(int x, int y){
    if(!visible || !want_visible) return 0;
    place();
    /* Hide button (down chevron) */
    if(x >= px + pw - 42 && x < px + pw - 4 && y >= py + 2 && y < py + HDR_H){
        osk_show(0);
        return 1;
    }
    /* Theme swatch: cycle Night -> Light -> Ocean -> Rose and save */
    if(ui_contains(theme_btn(), x, y)){
        ui_prefs.kbd_theme = (ui_prefs.kbd_theme + 1) % UI_KBD_THEMES;
        ui_prefs_changed();               /* repaints the desktop + keyboard and persists */
        return 1;
    }
    /* Header mode pills: ABC, 123, #+=, NAV */
    for(int m = 0; m < 4; m++){
        if(ui_contains(mode_pill(m), x, y)){
            if(mode != m){ mode = m; shift_on = 0; caps_lock = 0; pressed = -1; osk_damage(); }
            return 1;
        }
    }
    /* Autocomplete suggestion chips */
    for(int i = 0; i < 3; i++){
        int ck = chip_key(i);
        if(ck && ui_contains(sugg_pill(i), x, y)){ keyboard_inject(ck); osk_damage(); return 1; }
    }
    if(mode == MODE_ABC){
        for(int i = 0; i < 3; i++){
            if(sugg[i] && chip_text(i) == sugg[i] && ui_contains(sugg_pill(i), x, y)){
                const char *w = sugg[i];
                for(int k = cur_len; w[k]; k++) keyboard_inject(w[k]);
                keyboard_inject(' ');
                cur_len = 0; cur_word[0] = 0; update_suggestions();
                osk_damage();
                return 1;
            }
        }
    }
    int k = osk_hit(x, y);
    if(k < 0) return x >= px && x < px + pw && y >= py && y < py + ph;

    pressed = k;
    press_at = timer_ticks();
    next_rep_at = press_at + 35;

    int code = layout()[k].code;
    if(code == K_SHIFT){
        if(caps_lock){ caps_lock = 0; shift_on = 0; }
        else if(shift_on && press_at - last_shift_at < 40){ caps_lock = 1; shift_on = 1; }
        else { shift_on = !shift_on; }
        last_shift_at = press_at;
        osk_damage();
        return 1;
    }
    if(code == K_MODE_ABC || code == K_MODE_NUM || code == K_MODE_SYM || code == K_MODE_NAV){
        mode = code == K_MODE_ABC ? MODE_ABC : code == K_MODE_NUM ? MODE_NUM : code == K_MODE_SYM ? MODE_SYM : MODE_NAV;
        shift_on = 0; caps_lock = 0; pressed = -1;
        osk_damage();
        return 1;
    }
    if(code == K_DOTCOM){
        keyboard_inject('.'); keyboard_inject('c'); keyboard_inject('o'); keyboard_inject('m');
        osk_damage();
        return 1;
    }
    int out = translate_code(code);
    if((shift_on || caps_lock) && out >= 'a' && out <= 'z') out -= 32;
    if(shift_on && !caps_lock) shift_on = 0;
    word_push(out);
    keyboard_inject(out);
    osk_damage();
    return 1;
}

void osk_tick(u64 now){
    if(!visible) return;
    /* Slide-up / slide-down animation */
    if(ui_anim_on){
        int target = want_visible ? 0 : ph;
        if(slide_off != target){
            osk_damage();
            u64 dt = now >= anim_at ? now - anim_at : ANIM_TICKS;
            int t = dt >= ANIM_TICKS ? 255 : (int)(dt * 255 / ANIM_TICKS);
            int e = ui_ease(t);
            slide_off = want_visible ? ph * (255 - e) / 255 : ph * e / 255;
            if(t >= 255){
                slide_off = target;
                if(!want_visible) visible = 0;
            }
            osk_damage();
        }
    } else if(!want_visible){
        visible = 0; slide_off = 0;
    }
    if(!want_visible || pressed < 0) return;
    int code = layout()[pressed].code;
    if(!repeatable(code)) return;
    if(now >= next_rep_at){
        next_rep_at = now + 6;
        int out = translate_code(code);
        word_push(out);
        keyboard_inject(out);
        osk_damage();
    }
}

void osk_update(int x, int y, int touch){
    if(!visible || !want_visible) return;
    if(touch){
        if(hover != -1){ hover = -1; osk_damage(); }
        return;
    }
    place();
    int h = osk_hit(x, y);
    if(h != hover){ hover = h; osk_damage(); }
}

void osk_release(void){
    if(pressed >= 0){
        pressed = -1;
        press_at = next_rep_at = 0;
        if(visible) osk_damage();
    }
}

static void draw_shift_glyph(int cx, int cy, u32 col, int caps){
    ui_line(cx, cy - 6, cx - 6, cy + 1, 2, col);
    ui_line(cx, cy - 6, cx + 6, cy + 1, 2, col);
    ui_line(cx - 3, cy + 1, cx - 3, cy + 6, 2, col);
    ui_line(cx + 3, cy + 1, cx + 3, cy + 6, 2, col);
    ui_line(cx - 3, cy + 6, cx + 3, cy + 6, 2, col);
    if(caps) ui_line(cx - 5, cy + 9, cx + 5, cy + 9, 2, col);
}

static void draw_bksp_glyph(int cx, int cy, u32 col){
    ui_line(cx - 7, cy, cx - 2, cy - 5, 2, col);
    ui_line(cx - 7, cy, cx - 2, cy + 5, 2, col);
    ui_line(cx - 7, cy, cx + 7, cy, 2, col);
}

void osk_draw(void){
    if(!visible) return;
    place();
    const key_t *keys = layout();
    const osk_theme_t *T = THEME();
    int wide = sw >= 700;

    /* Android Material surface */
    ui_rrect((u32)px, (u32)py, (u32)pw, (u32)ph, wide ? 16 : 14, T->outer);
    ui_rrect((u32)(px + 1), (u32)(py + 1), (u32)(pw - 2), (u32)(ph - 2), wide ? 15 : 13, T->inner);

    /* Toolbar strip with mode pills, autocomplete suggestion chips, and hide chevron */
    static const char *mnames[4] = { "ABC", "123", "#+=", "NAV" };
    for(int m = 0; m < 4; m++){
        rect_t p = mode_pill(m);
        int act = (mode == m);
        ui_rrect(p.x, p.y, p.w, p.h, 8, act ? T->accent : T->mod);
        u32 tw = ui_text_w(mnames[m], 1);
        ui_text(p.x + (p.w - tw) / 2, p.y + 3, mnames[m], act ? T->on_accent : T->muted, 1);
    }
    for(int i = 0; i < 3; i++){
        const char *lab = chip_text(i);
        if(!lab) continue;
        int clipchip = chip_key(i) != 0;
        rect_t sp = sugg_pill(i);
        ui_rrect(sp.x, sp.y, sp.w, sp.h, 8, clipchip ? T->accent : (i == 0 && cur_len > 0 ? T->key_down : T->mod));
        u32 tw = ui_text_w(lab, 1);
        if(tw + 8 <= sp.w)
            ui_text(sp.x + (sp.w - tw) / 2, sp.y + 3, lab, clipchip ? T->on_accent : (i == 0 && cur_len > 0 ? T->accent : T->text), 1);
    }
    if(mode != MODE_ABC && caps_lock){
        ui_text((u32)(px + PAD + 4 * 42 + 8), (u32)(py + 8), "CAPS", T->accent, 1);
    }

    /* Theme swatch: a palette dot in the current theme's accent (tap to cycle) */
    rect_t tb = theme_btn();
    ui_rrect(tb.x, tb.y, tb.w, tb.h, 8, T->mod);
    ui_rrect(tb.x + tb.w / 2 - 7, tb.y + tb.h / 2 - 7, 14, 14, 7, T->accent);

    /* Hide keyboard chevron */
    int hx = px + pw - 24, hy = py + HDR_H / 2;
    ui_rrect((u32)(px + pw - 40), (u32)(py + 5), 32, HDR_H - 10, 8, T->mod);
    ui_line(hx - 5, hy - 2, hx, hy + 3, 2, T->muted);
    ui_line(hx, hy + 3, hx + 5, hy - 2, 2, T->muted);

    /* Keys */
    int up_letters = (shift_on || caps_lock);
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
            int is_shift = (key->code == K_SHIFT);
            int is_bksp  = (key->code == K_BKSP);
            int is_enter = (key->code == K_ENTER);
            int is_space = (key->code == ' ');
            int is_mod   = (key->code < 0 && !is_enter);
            int down     = (pressed == idx) || (is_shift && up_letters);
            u32 rad      = (is_space || is_enter) ? 16 : 9;

            u32 bg = is_enter ? (down ? T->key_down : T->accent)
                   : down ? (is_shift ? T->accent : T->key_down)
                   : hover == idx ? T->key_down
                   : is_mod ? T->mod
                   : T->key;
            u32 fg = is_enter ? (down ? T->accent : T->on_accent)
                   : (is_shift && up_letters) ? T->on_accent
                   : down ? T->accent
                   : is_space ? T->muted
                   : T->text;

            /* Subtle Material keycap shadow */
            ui_rrect((u32)cx, (u32)(cy + 2), (u32)w, KEY_H - 1, rad, T->shadow);
            ui_rrect((u32)cx, (u32)(down ? cy + 1 : cy), (u32)w, KEY_H - 1, rad, bg);

            int kcx = cx + w / 2, kcy = cy + (down ? 1 : 0) + KEY_H / 2;
            if(is_shift){
                draw_shift_glyph(kcx, kcy, fg, caps_lock);
            } else if(is_bksp){
                draw_bksp_glyph(kcx, kcy, fg);
            } else {
                const char *lab = key->lab;
                char up[2];
                if(up_letters && lab[0] >= 'a' && lab[0] <= 'z' && lab[1] == 0){
                    up[0] = (char)(lab[0] - 32); up[1] = 0; lab = up;
                }
                int tw = (int)ui_text_w(lab, 1);
                ui_text((u32)(cx + (w - tw) / 2), (u32)(kcy - 8), lab, fg, 1);
            }
            cx += w + KEY_GAP;
        }
    }

    /* Android-style floating key preview popup */
    if(has_popup(pressed)){
        int kx, ky, kw, kh;
        if(key_rect(pressed, &kx, &ky, &kw, &kh)){
            int pw2 = kw < 42 ? 42 : kw;
            int px2 = kx + (kw - pw2) / 2;
            int py2 = ky - POP_H + 2;
            char buf[2] = { (char)layout()[pressed].code, 0 };
            if(up_letters && buf[0] >= 'a' && buf[0] <= 'z') buf[0] -= 32;
            const osk_theme_t *T = THEME();
            ui_rrect((u32)(px2 - 1), (u32)(py2 - 1), (u32)(pw2 + 2), POP_H, 12, T->accent);
            ui_rrect((u32)px2, (u32)py2, (u32)pw2, POP_H - 2, 11, T->pop);
            int tw = (int)ui_text_w(buf, 2);
            ui_text((u32)(px2 + (pw2 - tw) / 2), (u32)(py2 + 6), buf, T->text, 2);
        }
    }
}
