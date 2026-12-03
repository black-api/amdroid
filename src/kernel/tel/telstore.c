/* telstore.c — the phone's data: contacts, the call log and the phone settings.
 *
 * The UI never owns any of this. It asks for a count and for item i, and changes go
 * through the functions here, which keep the list sorted, write the files and tell the
 * screen. Each file is written a moment after the last change (as the desktop settings
 * are), so holding a finger on a switch does not write the disk sixty times.
 *
 *   CONTACTS.DB   header + tel_contact_t records, sorted by name
 *   CALLLOG.DB    header + tel_log_t records, newest first
 *   PHONE.CFG     tel_prefs_t
 */
#include "amdroid/tel.h"
#include "amdroid/fat32.h"
#include "amdroid/timer.h"
#include "string.h"

#define C_MAGIC   0x414D4301        /* "AMC" + version 1 */
#define L_MAGIC   0x414D4C01        /* "AML" + version 1 */
#define P_MAGIC   0x414D5001        /* "AMP" + version 1 */
#define C_FILE    "CONTACTS.DB"
#define L_FILE    "CALLLOG.DB"
#define P_FILE    "PHONE.CFG"
#define SAVE_DELAY 150              /* 1.5 s at the 100 Hz tick */

typedef struct { u32 magic; u32 count; } hdr_t;

static tel_contact_t cons[TEL_CONTACT_MAX];
static int ncons = 0;
static tel_log_t logs[TEL_LOG_MAX];
static int nlogs = 0;
static int missed = 0;
tel_prefs_t tel_prefs;

static int cdirty = 0, ldirty = 0, pdirty = 0;
static u64 cat_t = 0, lat_t = 0, pat_t = 0;
static int loaded = 0;

/* ---- small string helpers (there is no libc in the kernel) ---- */
static char lower(char c){ return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
static int icmp(const char *a, const char *b){
    while(*a && *b){
        char x = lower(*a), y = lower(*b);
        if(x != y) return x < y ? -1 : 1;
        a++; b++;
    }
    return *a ? 1 : (*b ? -1 : 0);
}
static void copy(char *d, const char *s, u32 n){
    u32 i = 0;
    for(; s && s[i] && i + 1 < n; i++) d[i] = s[i];
    d[i] = 0;
}
static int has_sub(const char *hay, const char *needle){      /* case-insensitive contains */
    if(!needle || !needle[0]) return 1;
    for(const char *h = hay; *h; h++){
        const char *a = h, *b = needle;
        while(*a && *b && lower(*a) == lower(*b)){ a++; b++; }
        if(!*b) return 1;
    }
    return 0;
}
/* the digits of a number, without spaces, dashes or brackets */
static void digits_of(const char *s, char *out, u32 cap){
    u32 n = 0;
    for(; s && *s && n + 1 < cap; s++) if(*s >= '0' && *s <= '9') out[n++] = *s;
    out[n] = 0;
}
/* which key a letter sits on, on a phone keypad */
static char key_of(char c){
    static const char *rows[8] = { "abc", "def", "ghi", "jkl", "mno", "pqrs", "tuv", "wxyz" };
    c = lower(c);
    for(int k = 0; k < 8; k++) for(const char *p = rows[k]; *p; p++) if(*p == c) return (char)('2' + k);
    return 0;
}

/* ---- loading and saving ---- */
static void defaults(void){
    tel_prefs = (tel_prefs_t){
        .ringtone = 0, .ring_volume = 80,
        .earpiece_gain = 70, .speaker_gain = 100,
        .dtmf_tones = 1, .auto_keypad = 0, .show_my_number = 1,
    };
}
static int clampv(int v, int lo, int hi){ return v < lo ? lo : v > hi ? hi : v; }
static void sanitize_prefs(void){
    tel_prefs.ringtone      = clampv(tel_prefs.ringtone, 0, 3);
    tel_prefs.ring_volume   = clampv(tel_prefs.ring_volume, 0, 100);
    tel_prefs.earpiece_gain = clampv(tel_prefs.earpiece_gain, 10, 100);
    tel_prefs.speaker_gain  = clampv(tel_prefs.speaker_gain, 10, 100);
    tel_prefs.dtmf_tones    = tel_prefs.dtmf_tones ? 1 : 0;
    tel_prefs.auto_keypad   = tel_prefs.auto_keypad ? 1 : 0;
    tel_prefs.show_my_number= tel_prefs.show_my_number ? 1 : 0;
}

static void load_all(void){
    if(loaded) return;
    loaded = 1;
    defaults();
    static u8 buf[sizeof(hdr_t) + sizeof(tel_contact_t) * TEL_CONTACT_MAX];
    u32 size = 0;
    if(fat32_read_path(C_FILE, buf, sizeof buf, &size) == 0 && size >= sizeof(hdr_t)){
        hdr_t *h = (hdr_t *)buf;
        if(h->magic == C_MAGIC){
            u32 n = h->count;
            if(n > TEL_CONTACT_MAX) n = TEL_CONTACT_MAX;
            if(sizeof(hdr_t) + n * sizeof(tel_contact_t) <= size){
                memcpy(cons, buf + sizeof(hdr_t), n * sizeof(tel_contact_t));
                ncons = (int)n;
                for(int i = 0; i < ncons; i++){
                    cons[i].name[TEL_NAME_MAX - 1] = 0;
                    cons[i].number[TEL_NUM_MAX - 1] = 0;
                    cons[i].favorite = cons[i].favorite ? 1 : 0;
                    if(cons[i].accent > 5) cons[i].accent = 0;
                }
            }
        }
    }
    size = 0;
    if(fat32_read_path(L_FILE, buf, sizeof buf, &size) == 0 && size >= sizeof(hdr_t)){
        hdr_t *h = (hdr_t *)buf;
        if(h->magic == L_MAGIC){
            u32 n = h->count;
            if(n > TEL_LOG_MAX) n = TEL_LOG_MAX;
            if(sizeof(hdr_t) + n * sizeof(tel_log_t) <= size){
                memcpy(logs, buf + sizeof(hdr_t), n * sizeof(tel_log_t));
                nlogs = (int)n;
                for(int i = 0; i < nlogs; i++){
                    logs[i].name[TEL_NAME_MAX - 1] = 0;
                    logs[i].number[TEL_NUM_MAX - 1] = 0;
                    if(logs[i].kind > TEL_LOG_MISSED) logs[i].kind = TEL_LOG_IN;
                }
            }
        }
    }
    size = 0;
    struct { u32 magic; tel_prefs_t p; } pf;
    if(fat32_read_path(P_FILE, &pf, sizeof pf, &size) == 0 && size == sizeof pf && pf.magic == P_MAGIC)
        tel_prefs = pf.p;
    sanitize_prefs();
}

static void save_contacts(void){
    static u8 buf[sizeof(hdr_t) + sizeof(tel_contact_t) * TEL_CONTACT_MAX];
    hdr_t h = { C_MAGIC, (u32)ncons };
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, cons, (u32)ncons * sizeof(tel_contact_t));
    fat32_write_path(C_FILE, buf, (u32)(sizeof h + (u32)ncons * sizeof(tel_contact_t)));
}
static void save_log(void){
    static u8 buf[sizeof(hdr_t) + sizeof(tel_log_t) * TEL_LOG_MAX];
    hdr_t h = { L_MAGIC, (u32)nlogs };
    memcpy(buf, &h, sizeof h);
    memcpy(buf + sizeof h, logs, (u32)nlogs * sizeof(tel_log_t));
    fat32_write_path(L_FILE, buf, (u32)(sizeof h + (u32)nlogs * sizeof(tel_log_t)));
}
static void save_prefs(void){
    struct { u32 magic; tel_prefs_t p; } f = { P_MAGIC, tel_prefs };
    fat32_write_path(P_FILE, &f, sizeof f);
}

void tel_store_tick(u64 now){
    if(cdirty && now - cat_t >= SAVE_DELAY){ cdirty = 0; save_contacts(); }
    if(ldirty && now - lat_t >= SAVE_DELAY){ ldirty = 0; save_log(); }
    if(pdirty && now - pat_t >= SAVE_DELAY){ pdirty = 0; save_prefs(); }
}
void tel_store_flush(void){
    if(cdirty){ cdirty = 0; save_contacts(); }
    if(ldirty){ ldirty = 0; save_log(); }
    if(pdirty){ pdirty = 0; save_prefs(); }
}
void tel_prefs_changed(void){ sanitize_prefs(); pdirty = 1; pat_t = timer_ticks(); }
void tel_store_load(void){ load_all(); }

/* ---- contacts ---- */
int tel_contact_count(void){ load_all(); return ncons; }
const tel_contact_t *tel_contact(int i){
    load_all();
    return i >= 0 && i < ncons ? &cons[i] : 0;
}

/* where a name belongs in the sorted list */
static int slot_for(const char *name){
    int i = 0;
    while(i < ncons && icmp(cons[i].name, name) < 0) i++;
    return i;
}

int tel_contact_add(const tel_contact_t *c){
    load_all();
    if(!c || ncons >= TEL_CONTACT_MAX) return -1;
    tel_contact_t n = *c;
    n.name[TEL_NAME_MAX - 1] = 0;
    n.number[TEL_NUM_MAX - 1] = 0;
    if(!n.name[0] && !n.number[0]) return -1;
    if(!n.name[0]) copy(n.name, n.number, TEL_NAME_MAX);
    if(n.accent > 5) n.accent = 0;
    int at = slot_for(n.name);
    for(int i = ncons; i > at; i--) cons[i] = cons[i - 1];
    cons[at] = n;
    ncons++;
    cdirty = 1; cat_t = timer_ticks();
    return at;
}

int tel_contact_set(int i, const tel_contact_t *c){
    load_all();
    if(i < 0 || i >= ncons || !c) return -1;
    tel_contact_t n = *c;
    n.name[TEL_NAME_MAX - 1] = 0;
    n.number[TEL_NUM_MAX - 1] = 0;
    if(!n.name[0]) copy(n.name, n.number, TEL_NAME_MAX);
    if(n.accent > 5) n.accent = 0;
    for(int k = i; k < ncons - 1; k++) cons[k] = cons[k + 1];      /* take it out... */
    ncons--;
    int at = slot_for(n.name);                                     /* ...and put it back in order */
    for(int k = ncons; k > at; k--) cons[k] = cons[k - 1];
    cons[at] = n;
    ncons++;
    cdirty = 1; cat_t = timer_ticks();
    return at;
}

int tel_contact_delete(int i){
    load_all();
    if(i < 0 || i >= ncons) return -1;
    for(int k = i; k < ncons - 1; k++) cons[k] = cons[k + 1];
    ncons--;
    cdirty = 1; cat_t = timer_ticks();
    return 0;
}

void tel_contact_favorite(int i, int on){
    load_all();
    if(i < 0 || i >= ncons) return;
    cons[i].favorite = on ? 1 : 0;
    cdirty = 1; cat_t = timer_ticks();
}

int tel_contact_by_number(const char *number){
    load_all();
    if(!number || !number[0]) return -1;
    char want[TEL_NUM_MAX], have[TEL_NUM_MAX];
    digits_of(number, want, sizeof want);
    if(!want[0]) return -1;
    for(int i = 0; i < ncons; i++){
        digits_of(cons[i].number, have, sizeof have);
        if(have[0] && !strcmp(have, want)) return i;
    }
    return -1;
}

const char *tel_name_for(const char *number){
    int i = tel_contact_by_number(number);
    return i >= 0 ? cons[i].name : "";
}

/* The keypad match: a contact counts when its number starts with the digits typed, or when
 * the words of its name start with the letters those digits stand for (2 -> a, b or c). */
static int name_matches_keys(const char *name, const char *digits){
    const char *p = name;
    while(*p){
        const char *w = p, *d = digits;
        while(*w && *d && key_of(*w) == *d){ w++; d++; }
        if(!*d) return 1;                              /* this word matched every digit */
        while(*p && *p != ' ') p++;                    /* try the next word */
        while(*p == ' ') p++;
    }
    return 0;
}

int tel_contact_match(const char *digits, int *out, int max){
    load_all();
    if(!digits || !digits[0] || !out || max <= 0) return 0;
    char want[TEL_NUM_MAX], have[TEL_NUM_MAX];
    digits_of(digits, want, sizeof want);
    if(!want[0]) return 0;
    u32 wl = (u32)strlen(want);
    int n = 0;
    for(int i = 0; i < ncons && n < max; i++){
        digits_of(cons[i].number, have, sizeof have);
        int hit = (have[0] && !strncmp(have, want, wl)) || name_matches_keys(cons[i].name, want);
        if(hit) out[n++] = i;
    }
    return n;
}

int tel_contact_search(const char *text, int *out, int max){
    load_all();
    if(!out || max <= 0) return 0;
    int n = 0;
    for(int i = 0; i < ncons && n < max; i++)
        if(!text || !text[0] || has_sub(cons[i].name, text) || has_sub(cons[i].number, text)) out[n++] = i;
    return n;
}

int tel_favorites(int *out, int max){
    load_all();
    int n = 0;
    for(int i = 0; i < ncons && n < max; i++) if(cons[i].favorite) out[n++] = i;
    return n;
}

/* ---- call log ---- */
int tel_log_count(void){ load_all(); return nlogs; }
const tel_log_t *tel_log_at(int i){ load_all(); return i >= 0 && i < nlogs ? &logs[i] : 0; }

void tel_log_add(const tel_log_t *e){
    load_all();
    if(!e) return;
    if(nlogs >= TEL_LOG_MAX) nlogs = TEL_LOG_MAX - 1;              /* the oldest falls off */
    for(int i = nlogs; i > 0; i--) logs[i] = logs[i - 1];
    logs[0] = *e;
    logs[0].name[TEL_NAME_MAX - 1] = 0;
    logs[0].number[TEL_NUM_MAX - 1] = 0;
    nlogs++;
    if(e->kind == TEL_LOG_MISSED) missed++;
    ldirty = 1; lat_t = timer_ticks();
}

void tel_log_remove(int i){
    load_all();
    if(i < 0 || i >= nlogs) return;
    for(int k = i; k < nlogs - 1; k++) logs[k] = logs[k + 1];
    nlogs--;
    ldirty = 1; lat_t = timer_ticks();
}
void tel_log_clear(void){ load_all(); nlogs = 0; missed = 0; ldirty = 1; lat_t = timer_ticks(); }
int  tel_log_missed(void){ return missed; }
void tel_log_seen(void){ missed = 0; }
