/* voicecmd.c — runs the calls Needle made for a voice command (include/amdroid/voice_tools.h
 * declares the tools). The list is grammar-made, so its shape is fixed:
 *   [{"name":"N","arguments":{"k":"v","k":12,"k":true}},...]
 * with plain strings; every value is still checked here before it touches anything. */
#include "amdroid/voicecmd.h"
#include "amdroid/ui.h"
#include "amdroid/keyboard.h"
#include "amdroid/timer.h"
#include "amdroid/rtc.h"
#include "amdroid/tel.h"
#include "amdroid/recorder.h"
#include "amdroid/screenshot.h"
#include "gui_internal.h"

void browser_open_text(const char *s);
void notes_add_line(const char *s);

static int ncmp(const char *a, const char *b, int n){ for(int i = 0; i < n; i++){ if(a[i] != b[i]) return 1; if(!a[i]) return 0; } return 0; }
static void cat_n(char *dst, const char *src, u32 cap){ u32 l = ui_len(dst); while(*src && l + 1 < cap) dst[l++] = *src++; dst[l] = 0; }

#define MAXARG 4
typedef struct { char name[32]; int n; char key[MAXARG][24]; char val[MAXARG][208]; int num[MAXARG]; } call_t;

/* the next call in *p; 0 when there is none */
static int next_call(const char **pp, call_t *c){
    const char *p = *pp;
    while(*p && *p != '{') p++;
    if(!*p) return 0;
    p++;
    c->name[0] = 0; c->n = 0;
    int depth = 1;
    while(*p && depth > 0){
        if(*p == '}'){ depth--; p++; continue; }
        if(*p == '{'){ depth++; p++; continue; }
        if(*p != '"'){ p++; continue; }
        const char *k = ++p;
        while(*p && *p != '"') p++;
        int kl = (int)(p - k);
        if(!*p) break;
        p++;
        if(*p != ':') continue;
        p++;
        if(kl == 9 && !ncmp(k, "arguments", 9)) continue;
        char key[24]; int i = 0;
        for(; i < kl && i < 23; i++) key[i] = k[i];
        key[i] = 0;
        char val[208]; int vl = 0, num = 0, isnum = 0;
        if(*p == '"'){
            p++;
            while(*p && *p != '"'){ if(vl < 207) val[vl++] = *p; p++; }
            if(*p) p++;
        } else {
            int neg = 0;
            if(*p == '-'){ neg = 1; p++; }
            while(*p >= '0' && *p <= '9'){ num = num * 10 + (*p - '0'); if(vl < 207) val[vl++] = *p; p++; }
            while((*p >= 'a' && *p <= 'z') || *p == '.'){ if(vl < 207) val[vl++] = *p; p++; }
            if(neg) num = -num;
            isnum = 1;
        }
        val[vl] = 0;
        if(depth == 1 && !ui_streq(key, "name")) continue;
        if(ui_streq(key, "name") && depth == 1){ ui_copy(c->name, val, sizeof c->name); continue; }
        if(c->n < MAXARG){
            ui_copy(c->key[c->n], key, sizeof c->key[0]);
            ui_copy(c->val[c->n], val, sizeof c->val[0]);
            c->num[c->n] = isnum ? num : 0;
            c->n++;
        }
    }
    *pp = p;
    return c->name[0] != 0;
}

static const char *arg(const call_t *c, const char *key){
    for(int i = 0; i < c->n; i++) if(ui_streq(c->key[i], key)) return c->val[i];
    return 0;
}
static int argnum(const call_t *c, const char *key, int *out){
    for(int i = 0; i < c->n; i++) if(ui_streq(c->key[i], key)){ *out = c->num[i]; return 1; }
    return 0;
}

static char lc(char c){ return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
static int same_ci(const char *a, const char *b){
    while(*a && *b){ if(lc(*a) != lc(*b)) return 0; a++; b++; }
    return *a == *b;
}
/* the tool's app names -> the desktop's apps; -2 for the terminal, -1 unknown */
static int app_index(const char *name){
    if(!name) return -1;
    if(same_ci(name, "terminal")) return -2;
    if(same_ci(name, "video player")) name = "MVP";
    for(int a = 0; a < ui_app_count(); a++) if(same_ci(ui_apps[a]->name, name)) return a;
    return -1;
}

static void say(char *out, u32 cap, const char *a, const char *b){
    if(!out) return;
    if(out[0]) cat_n(out, ", ", cap);
    cat_n(out, a, cap);
    if(b) cat_n(out, b, cap);
}

static void num_str(int v, char *s){ ui_num((u32)(v < 0 ? 0 : v), s); }

/* what a call would do, in words ("Open Notes"); 0 when the call is not one of ours or is out of range */
static int describe(const call_t *c, char *out, u32 cap, int past){
    char n[16];
    if(ui_streq(c->name, "open_app")){
        int a = app_index(arg(c, "app"));
        if(a == -1) return 0;
        say(out, cap, past ? "Opened " : "Open ", a == -2 ? "Terminal" : ui_apps[a]->name);
        return 1;
    }
    if(ui_streq(c->name, "close_app")){
        const char *nm = arg(c, "app");
        if(nm){ int a = app_index(nm); if(a < 0) return 0; say(out, cap, past ? "Closed " : "Close ", ui_apps[a]->name); }
        else say(out, cap, past ? "Closed the window" : "Close the window", 0);
        return 1;
    }
    if(ui_streq(c->name, "search_web")){ const char *q = arg(c, "query"); if(!q || !q[0]) return 0; say(out, cap, past ? "Searched for " : "Search for ", q); return 1; }
    if(ui_streq(c->name, "open_website")){ const char *q = arg(c, "address"); if(!q || !q[0]) return 0; say(out, cap, past ? "Opened " : "Open ", q); return 1; }
    int v;
    if(ui_streq(c->name, "set_volume") || ui_streq(c->name, "set_brightness")){
        if(!argnum(c, "level", &v) || v < 0 || v > 100) return 0;
        num_str(v, n); ui_cat(n, "%");
        say(out, cap, c->name[4] == 'v' ? "Volume " : "Brightness ", n);
        return 1;
    }
    if(ui_streq(c->name, "do_not_disturb")){
        const char *a = arg(c, "action");
        if(!a || !(ui_streq(a, "on") || ui_streq(a, "off"))) return 0;
        say(out, cap, "Do Not Disturb ", a);
        return 1;
    }
    if(ui_streq(c->name, "add_note")){ const char *t = arg(c, "text"); if(!t || !t[0]) return 0; say(out, cap, past ? "Noted: " : "Note: ", t); return 1; }
    if(ui_streq(c->name, "show_date_and_time")){ say(out, cap, past ? "Showed the time" : "Show the time", 0); return 1; }
    if(ui_streq(c->name, "call")){
        const char *w = arg(c, "who");
        if(!w || !w[0]) return 0;
        const char *nm = tel_name_for(w);
        say(out, cap, past ? "Calling " : "Call ", nm && nm[0] ? nm : w);
        return 1;
    }
    if(ui_streq(c->name, "hang_up")){ say(out, cap, past ? "Hung up" : "Hang up", 0); return 1; }
    if(ui_streq(c->name, "answer_call")){ say(out, cap, past ? "Answered the call" : "Answer the call", 0); return 1; }
    if(ui_streq(c->name, "screen_recording")){
        const char *a = arg(c, "action");
        if(!a || !(ui_streq(a, "start") || ui_streq(a, "stop"))) return 0;
        say(out, cap, a[2] == 'a' ? (past ? "Started recording the screen" : "Start recording the screen")
                                  : (past ? "Stopped recording" : "Stop recording"), 0);
        return 1;
    }
    if(ui_streq(c->name, "screenshot")){ say(out, cap, past ? "Took a screenshot" : "Take a screenshot", 0); return 1; }
    return 0;
}

static void notify_plain(const char *title, const char *body){
    int was = ui_prefs.dnd; ui_prefs.dnd = 0;
    ui_notify(-1, title, body);
    ui_prefs.dnd = was;
}

static const char *months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static void run(const call_t *c, int *next_vt){
    u64 now = timer_ticks();
    int v;
    if(ui_streq(c->name, "open_app")){
        int a = app_index(arg(c, "app"));
        if(a == -2) *next_vt = 2;
        else if(a >= 0) win_open_app(a, now);
    } else if(ui_streq(c->name, "close_app")){
        const char *nm = arg(c, "app");
        int a = nm ? app_index(nm) : win_top_app();
        if(a >= 0 && win_is_open(a)) win_close_app(a);
    } else if(ui_streq(c->name, "search_web") || ui_streq(c->name, "open_website")){
        const char *q = arg(c, c->name[0] == 's' ? "query" : "address");
        int b = app_index("Browser");
        if(q && b >= 0){ win_open_app(b, now); browser_open_text(q); }
    } else if(ui_streq(c->name, "set_volume") && argnum(c, "level", &v)){
        ui_prefs.volume = v; ui_prefs_live();
    } else if(ui_streq(c->name, "set_brightness") && argnum(c, "level", &v)){
        ui_prefs.brightness = 20 + v * 80 / 100; ui_prefs_live();
    } else if(ui_streq(c->name, "do_not_disturb")){
        const char *a = arg(c, "action");
        ui_prefs.dnd = a && ui_streq(a, "on");
        ui_prefs_changed();
    } else if(ui_streq(c->name, "add_note")){
        const char *t = arg(c, "text");
        int nt = app_index("Notes");
        if(t){ notes_add_line(t); if(nt >= 0) win_open_app(nt, now); }
    } else if(ui_streq(c->name, "call")){
        const char *w = arg(c, "who");
        int rc = w ? tel_dial(w) : TEL_EBADNUM;
        int ph = app_index("Phone");
        if(rc == TEL_OK){ if(ph >= 0) win_open_app(ph, now); }
        else notify_plain("Could not call", rc == TEL_ENOSERVICE ? "Not connected to the calling service" : rc == TEL_EBUSY ? "Already in a call" :
                          rc == TEL_ENOROUTE ? "That number is not on this network" : "Check the number");
    } else if(ui_streq(c->name, "hang_up")){
        const tel_call_t *k = tel_call();
        if(k->state == TEL_INCOMING) tel_reject(); else if(k->state != TEL_IDLE && k->state != TEL_ENDED) tel_hangup();
    } else if(ui_streq(c->name, "answer_call")){
        if(tel_call()->state == TEL_INCOMING) tel_answer();
    } else if(ui_streq(c->name, "screen_recording")){
        const char *a = arg(c, "action");
        if(a && ((a[2] == 'a') != rec_active())) gui_rec_toggle();      /* start: only if idle; stop: only if recording */
    } else if(ui_streq(c->name, "screenshot")){
        shot_request(30);
    } else if(ui_streq(c->name, "show_date_and_time")){
        rtc_time_t t; rtc_read(&t);
        char s[48] = "", n[8];
        ui_num(t.hour, n); if(t.hour < 10) ui_cat(s, "0"); ui_cat(s, n); ui_cat(s, ":");
        ui_num(t.min, n); if(t.min < 10) ui_cat(s, "0"); ui_cat(s, n);
        char d[48] = "";
        ui_num(t.day, n); ui_cat(d, n); ui_cat(d, " ");
        ui_cat(d, t.month >= 1 && t.month <= 12 ? months[t.month - 1] : "?"); ui_cat(d, " ");
        ui_num(t.year, n); ui_cat(d, n);
        int was = ui_prefs.dnd; ui_prefs.dnd = 0;           /* the answer is asked for: show it */
        ui_notify(-1, s, d);
        ui_prefs.dnd = was;
    }
}

int vc_describe(const char *calls, char *out, u32 cap, int past){
    out[0] = 0;
    const char *p = calls;
    call_t c;
    int n = 0;
    while(next_call(&p, &c)){ if(!describe(&c, out, cap, past)) return 0; n++; }
    return n;
}

int vc_execute(const char *calls, int *next_vt){
    char tmp[256];
    if(!vc_describe(calls, tmp, sizeof tmp, 0)) return 0;     /* all or nothing: every call must be valid */
    const char *p = calls;
    call_t c;
    int n = 0;
    while(next_call(&p, &c)){ run(&c, next_vt); n++; }
    return n;
}

/* ---- phrases said as they are: calls, hanging up, recording, screenshots ----
 * Needle is best with few tools, and these are short fixed phrases whose words a person says the
 * same way every time, so they are read here. A phrase that is not exactly one of these goes on to
 * Needle as before. Anything with "not", "don't" or "never" in it does nothing. */
#define PW 14
typedef struct { int n; char w[PW][40]; char o[PW][40]; } words_t;

static int is_punct(char c){ return c == '.' || c == ',' || c == '!' || c == '?' || c == ';' || c == ':' || c == '"' || c == '(' || c == ')'; }

static void split_words(const char *s, words_t *ws){
    ws->n = 0;
    while(*s && ws->n < PW){
        while(*s == ' ' || *s == '\t') s++;
        if(!*s) break;
        const char *b = s;
        while(*s && *s != ' ' && *s != '\t') s++;
        const char *e = s;
        while(b < e && is_punct(*b)) b++;
        while(e > b && is_punct(e[-1])) e--;
        int l = (int)(e - b);
        if(l <= 0) continue;
        if(l > 39) l = 39;
        char *o = ws->o[ws->n], *w = ws->w[ws->n];
        for(int i = 0; i < l; i++){ o[i] = b[i]; w[i] = lc(b[i]); }
        o[l] = w[l] = 0;
        if(w[0] == '\'' ) { }       /* a leading apostrophe stays: harmless */
        ws->n++;
    }
}

/* the words from index i on start with this space-separated phrase */
static int starts(const words_t *ws, int i, const char *ph){
    while(*ph){
        const char *e = ph;
        while(*e && *e != ' ') e++;
        int l = (int)(e - ph);
        if(i >= ws->n) return 0;
        const char *w = ws->w[i];
        for(int k = 0; k < l; k++) if(w[k] != ph[k]) return 0;
        if(w[l]) return 0;
        i++;
        ph = *e ? e + 1 : e;
    }
    return 1;
}
static int word_is(const words_t *ws, int i, const char *a){ return i < ws->n && ui_streq(ws->w[i], a); }
static int skip_fillers(const words_t *ws){
    static const char *f[] = { "hey", "ok", "okay", "please", "can you", "could you", "will you", "would you",
                               "i want to", "i need to", "i'd like to", "i would like to", "let's", "lets", "now", "just", 0 };
    int i = 0, again = 1;
    while(again){
        again = 0;
        for(int k = 0; f[k]; k++){
            if(starts(ws, i, f[k])){ int l = 1; for(const char *c = f[k]; *c; c++) if(*c == ' ') l++; i += l; again = 1; break; }
        }
    }
    return i;
}
static int negated(const words_t *ws){
    for(int i = 0; i < ws->n; i++){
        const char *w = ws->w[i];
        if(ui_streq(w, "not") || ui_streq(w, "never") || ui_streq(w, "dont") || ui_streq(w, "don't") || ui_streq(w, "no") ||
           ui_streq(w, "cant") || ui_streq(w, "can't") || ui_streq(w, "without")) return 1;
    }
    return 0;
}
static int digit_word(const char *w){
    static const char *d[] = { "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", 0 };
    for(int k = 0; d[k]; k++) if(ui_streq(w, d[k])) return k;
    if(ui_streq(w, "oh")) return 0;
    return -1;
}

/* the digits of a spoken or written phone number from words i.., or 0 digits when it is a name */
static int number_from(const words_t *ws, int i, char *dig, int cap){
    int n = 0;
    for(; i < ws->n; i++){
        const char *w = ws->w[i];
        int d = digit_word(w);
        if(d >= 0){ if(n + 1 >= cap) return 0; dig[n++] = (char)('0' + d); continue; }
        for(const char *c = w; *c; c++){
            if(*c >= '0' && *c <= '9'){ if(n + 1 >= cap) return 0; dig[n++] = *c; }
            else if(*c != '-' && *c != '+' && *c != '(' && *c != ')' && *c != '.') return 0;
        }
    }
    dig[n] = 0;
    return n;
}

static int lower_contains(const char *hay, const char *needle){
    for(; *hay; hay++){
        const char *a = hay, *b = needle;
        while(*a && *b && lc(*a) == lc(*b)){ a++; b++; }
        if(!*b) return 1;
    }
    return 0;
}

static void put_msg(char *msg, u32 cap, const char *a, const char *b){
    ui_copy(msg, a, cap);
    if(b){ u32 l = ui_len(msg); while(*b && l + 1 < cap) msg[l++] = *b++; msg[l] = 0; }
}

static void make_call(char *calls, u32 cap, const char *name, const char *key, const char *val){
    ui_copy(calls, "[{\"name\":\"", cap); cat_n(calls, name, cap);
    if(key){ cat_n(calls, "\",\"arguments\":{\"", cap); cat_n(calls, key, cap); cat_n(calls, "\":\"", cap); cat_n(calls, val, cap); cat_n(calls, "\"}}]", cap); }
    else cat_n(calls, "\",\"arguments\":{}}]", cap);
}

int vc_phrase(const char *heard, char *calls, u32 ccap, char *msg, u32 mcap){
    words_t ws;
    split_words(heard, &ws);
    int i = skip_fillers(&ws);
    if(i >= ws.n) return 0;
    int n = ws.n - i;                 /* the words that count */
    int hit = 0;                      /* 1 = call (who), 2 = hang up, 3 = answer, 4 = record start, 5 = record stop, 6 = screenshot */
    char who[48] = "";

    if(starts(&ws, i, "call") || starts(&ws, i, "phone") || starts(&ws, i, "ring") || starts(&ws, i, "dial")){
        int j = i + 1;
        if(word_is(&ws, j, "up")) j++;
        if(j < ws.n){
            char dig[32];
            int nd = number_from(&ws, j, dig, sizeof dig);
            if(nd >= 3){ ui_copy(who, dig, sizeof who); hit = 1; }
            else if(nd == 0){
                /* a name: the words as they were said */
                char nm[48] = "";
                for(int k = j; k < ws.n; k++){ if(nm[0]) cat_n(nm, " ", sizeof nm); cat_n(nm, ws.o[k], sizeof nm); }
                static const char *vague[] = { "someone", "somebody", "anyone", "anybody", "me", "back", "him", "her", "them", "it", "a number", "a friend", 0 };
                for(int k = 0; vague[k]; k++) if(same_ci(nm, vague[k])){ if(negated(&ws)) return -1; put_msg(msg, mcap, "Who should I call?", 0); return -1; }
                ui_copy(who, nm, sizeof who); hit = 1;
            }
        }
    } else if(starts(&ws, i, "hang up") || starts(&ws, i, "hangup") || starts(&ws, i, "end the call") || starts(&ws, i, "end call") ||
              starts(&ws, i, "end this call") || starts(&ws, i, "decline the call") || starts(&ws, i, "decline call") ||
              starts(&ws, i, "decline this call") || starts(&ws, i, "reject the call") || starts(&ws, i, "reject call") ||
              starts(&ws, i, "cut the call") || starts(&ws, i, "drop the call")){
        if(n <= 4) hit = 2;
    } else if(starts(&ws, i, "answer") || starts(&ws, i, "pick up") || starts(&ws, i, "accept the call") || starts(&ws, i, "accept call") ||
              starts(&ws, i, "take the call")){
        if(n <= 4) hit = 3;
    } else if(starts(&ws, i, "stop recording") || starts(&ws, i, "stop the recording") || starts(&ws, i, "stop screen recording") ||
              starts(&ws, i, "stop the screen recording") || starts(&ws, i, "end recording") || starts(&ws, i, "end the recording") ||
              starts(&ws, i, "finish recording") || starts(&ws, i, "stop the screen")){
        if(n <= 5) hit = 5;
    } else if(starts(&ws, i, "start recording") || starts(&ws, i, "begin recording") || starts(&ws, i, "start the recording") ||
              starts(&ws, i, "start screen recording") || starts(&ws, i, "start a screen recording") || starts(&ws, i, "start the screen recording") ||
              starts(&ws, i, "record the screen") || starts(&ws, i, "record my screen") || starts(&ws, i, "record screen") ||
              starts(&ws, i, "screen record") || starts(&ws, i, "screen recording")){
        if(n <= 6) hit = 4;
    } else if(starts(&ws, i, "screenshot") || starts(&ws, i, "take a screenshot") || starts(&ws, i, "take screenshot") ||
              starts(&ws, i, "take a screen shot") || starts(&ws, i, "capture the screen") || starts(&ws, i, "screen capture") ||
              starts(&ws, i, "take a picture of the screen")){
        if(n <= 7) hit = 6;
    }
    if(!hit) return 0;
    if(negated(&ws)){ put_msg(msg, mcap, "You said not to - doing nothing", 0); return -1; }

    if(hit == 1){
        const tel_contact_t *ct = 0;
        char dig[32]; int all_digits = 1;
        for(const char *c = who; *c; c++) if(*c < '0' || *c > '9') all_digits = 0;
        if(all_digits && who[0]) ui_copy(dig, who, sizeof dig);
        else {
            int idx[8], exact = -1, cnt = 0;
            for(int k = 0; k < tel_contact_count() && cnt < 8; k++){
                const tel_contact_t *t = tel_contact(k);
                if(!t) continue;
                if(same_ci(t->name, who)){ exact = k; break; }
                if(lower_contains(t->name, who)) idx[cnt++] = k;
            }
            int pick = exact >= 0 ? exact : cnt == 1 ? idx[0] : -1;
            if(pick < 0){
                if(cnt == 0){ put_msg(msg, mcap, "No contact called ", who); return -1; }
                char names[96] = "";
                for(int k = 0; k < cnt && k < 3; k++){ if(k) cat_n(names, ", ", sizeof names); cat_n(names, tel_contact(idx[k])->name, sizeof names); }
                put_msg(msg, mcap, "Which one? ", names);
                return -1;
            }
            ct = tel_contact(pick);
            ui_copy(dig, ct->number, sizeof dig);
        }
        make_call(calls, ccap, "call", "who", dig);
    } else if(hit == 2) make_call(calls, ccap, "hang_up", 0, 0);
    else if(hit == 3) make_call(calls, ccap, "answer_call", 0, 0);
    else if(hit == 4) make_call(calls, ccap, "screen_recording", "action", "start");
    else if(hit == 5) make_call(calls, ccap, "screen_recording", "action", "stop");
    else make_call(calls, ccap, "screenshot", 0, 0);
    return 1;
}

/* a call to a person is asked about first: a misheard name must not ring the wrong one */
int vc_needs_confirm(const char *calls){
    const char *p = calls;
    call_t c;
    while(next_call(&p, &c)) if(ui_streq(c.name, "call")) return 1;
    return 0;
}
