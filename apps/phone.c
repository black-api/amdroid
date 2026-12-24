/* phone.c — the Phone app: keypad, recents, contacts, favourites, the call screen and
 * the phone's own settings.
 *
 * This file is only a user interface. It holds no contacts, no call history and no call
 * state of its own: all of that lives in the telephony service (include/amdroid/tel.h),
 * which is what actually places calls, moves the audio and saves the data. A screen here
 * asks the service what is true and draws it with the components in mui.h, so a change in
 * the look happens in one place and a change in behaviour happens in the service.
 *
 * Every control on the screen does something real. There is no cellular modem in this
 * machine, so there is no cellular UI; what there is, is a call over the network, and the
 * Service card in Settings says exactly which parts of that are present.
 */
#include "amdroid/ui.h"
#include "amdroid/mui.h"
#include "amdroid/tel.h"
#include "amdroid/keyboard.h"
#include "amdroid/font.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/fb.h"
#include "amdroid/timer.h"

/* ---- which screen is up ---- */
enum { TAB_KEYPAD = 0, TAB_RECENTS, TAB_CONTACTS, TAB_FAVS, NTABS };
enum { PG_TABS = 0, PG_DETAIL, PG_EDIT, PG_SETTINGS };
enum { FLD_NAME = 0, FLD_NUMBER, FLD_ADDR, NFLD };
/* Something that cannot be undone asks first. */
enum { CONF_NONE = 0, CONF_CLEAR_LOG, CONF_DELETE_CONTACT };

#define LIST_MAX TEL_CONTACT_MAX

static struct {
    int tab, page;
    char dial[TEL_NUM_MAX];           /* what has been typed on the keypad */
    int  sel;                         /* the contact a detail / edit page is about, or -1 */
    char detail_number[TEL_NUM_MAX];  /* a detail page for a number with no contact */
    tel_contact_t draft;              /* the contact being edited */
    char draft_addr[24];              /* the address field as typed, which may be half an address */
    int  draft_new, field;
    char search[32];
    int  searching;
    int  filter;                      /* Recents: 0 all, 1 missed */
    mui_scroll_t scroll[NTABS];
    mui_scroll_t dscroll;
    int  pressed_key;                 /* the key just tapped: it lights up for a moment */
    u64  pressed_at;
    int  call_pad;                    /* the keypad is up over a call */
    int  opened;
    int  confirm;                     /* CONF_*: a sheet is asking before something final */
    u32  last_dur;                    /* the duration last drawn, so the timer repaints */
} ph;

static const struct { char k; const char *cap; } padkeys[12] = {
    { '1', "" },    { '2', "ABC" },  { '3', "DEF" },
    { '4', "GHI" }, { '5', "JKL" },  { '6', "MNO" },
    { '7', "PQRS" },{ '8', "TUV" },  { '9', "WXYZ" },
    { '*', "" },    { '0', "+" },    { '#', "" },
};

/* ---- small helpers ---- */
static void two(char *o, u32 v){ o[0] = (char)('0' + v / 10); o[1] = (char)('0' + v % 10); o[2] = 0; }

/* A number with the groups a phone shows: twelve digits are an address, so they are
 * grouped in threes; anything else is grouped in threes from the left as well. */
static void fmt_number(const char *n, char *out, u32 cap){
    u32 o = 0, d = 0;
    for(const char *p = n; *p && o + 2 < cap; p++){
        if(*p < '0' || *p > '9'){ out[o++] = *p; continue; }
        if(d && d % 3 == 0) out[o++] = ' ';
        out[o++] = *p;
        d++;
    }
    out[o] = 0;
}

/* "14:02" for a call from today, "28 Nov 14:02" for an older one. */
static void fmt_when(const tel_log_t *e, char *out, u32 cap){
    static const char *mon[13] = { "", "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    rtc_time_t now;
    clock_display_time(&now);
    char hh[4], mm[4];
    two(hh, e->hour); two(mm, e->min);
    out[0] = 0;
    if(!(e->year == now.year && e->month == now.month && e->day == now.day)){
        char dd[8];
        ui_num(e->day, dd);
        ui_cat(out, dd); ui_cat(out, " ");
        ui_cat(out, e->month <= 12 ? mon[e->month] : "?");
        ui_cat(out, " ");
    }
    ui_cat(out, hh); ui_cat(out, ":"); ui_cat(out, mm);
    (void)cap;
}

static const char *kind_word(int kind){
    return kind == TEL_LOG_OUT ? "Outgoing" : (kind == TEL_LOG_MISSED ? "Missed" : "Incoming");
}
static int kind_icon(int kind){
    return kind == TEL_LOG_OUT ? UI_ICO_CALL_OUT : (kind == TEL_LOG_MISSED ? UI_ICO_CALL_MISSED : UI_ICO_CALL_IN);
}

/* what went wrong, in words the user can act on */
static const char *dial_error(int rc){
    switch(rc){
        case TEL_ENOSERVICE: return "Not connected to the calling service";
        case TEL_EBUSY:      return "Already in a call";
        case TEL_EBADNUM:    return "Enter a 9-digit number";
        case TEL_ENOROUTE:   return "That number is not on this network";
        default:             return "The call could not be placed";
    }
}
static char notice[64];
static u64  notice_at;
#define NOTICE_TICKS 500                  /* a message about a call stays for five seconds */
#define FLASH_TICKS  12                   /* how long a tapped key stays lit */
static void say(const char *s){
    ui_copy(notice, s, sizeof notice);
    notice_at = timer_ticks();
    ui_redraw();
}

static void place_call(const char *number){
    int rc = tel_dial(number);
    if(rc != TEL_OK) say(dial_error(rc));
    else { notice[0] = 0; ph.call_pad = 0; }
    ui_redraw();
}

/* ---- the confirmation sheet ----
 * Clearing the call history and deleting a contact cannot be undone, so they ask first.
 * The sheet is drawn over whatever page is up and takes every press while it is open. */
static rect_t confirm_sheet(rect_t b){
    u32 h = 210;
    return (rect_t){ b.x, b.y + b.h - h, b.w, h };
}
static rect_t confirm_btn(rect_t b, int yes){
    rect_t sh = confirm_sheet(b);
    const mui_metrics_t *m = mui_m();
    u32 w = (sh.w - m->gut * 2 - 14) / 2;
    return (rect_t){ sh.x + m->gut + (yes ? w + 14 : 0), sh.y + sh.h - 72, w, 52 };
}
static void draw_confirm(rect_t b){
    if(!ph.confirm) return;
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    ui_fill(b, 0);                                  /* dim what is behind it */
    rect_t sh = confirm_sheet(b);
    mui_sheet(sh, 26);
    const char *title = ph.confirm == CONF_CLEAR_LOG ? "Clear call history?" : "Delete this contact?";
    const char *body  = ph.confirm == CONF_CLEAR_LOG
        ? "Every call in the list is removed from this phone."
        : "The contact is removed from this phone.";
    mui_text(sh, sh.y + 26, title, c->text, m->t_body, MUI_CENTER);
    mui_text(sh, sh.y + 26 + FONT_H * m->t_body + 10, body, c->text_dim, 1, MUI_CENTER);
    mui_button(confirm_btn(b, 0), "Cancel", MUI_PLAIN, 0);
    mui_button(confirm_btn(b, 1), ph.confirm == CONF_CLEAR_LOG ? "Clear" : "Delete", MUI_DANGER, 0);
}
static int click_confirm(rect_t b, int x, int y){
    if(!ph.confirm) return 0;
    if(ui_contains(confirm_btn(b, 1), x, y)){
        if(ph.confirm == CONF_CLEAR_LOG) tel_log_clear();
        else if(ph.sel >= 0){ tel_contact_delete(ph.sel); ph.sel = -1; ph.page = PG_TABS; }
    }
    ph.confirm = CONF_NONE;
    ui_redraw();
    return 1;
}

/* ---- layout: every screen is a bar, a content area and the tab bar ---- */
static rect_t bar_rect(rect_t b){ return (rect_t){ b.x, b.y, b.w, mui_m()->bar_h }; }
static rect_t tabs_rect(rect_t b){
    u32 h = mui_m()->tabs_h;
    return (rect_t){ b.x, b.y + b.h - h, b.w, h };
}
static rect_t content_rect(rect_t b){
    u32 top = mui_m()->bar_h, bot = mui_m()->tabs_h;
    return (rect_t){ b.x, b.y + top, b.w, b.h > top + bot ? b.h - top - bot : 0 };
}

/* ---- the keypad ---- */
/* The pad takes the lower part of the content area; the number typed sits above it. */
static rect_t pad_rect(rect_t b){
    rect_t c = content_rect(b);
    u32 h = c.h * 68 / 100;
    u32 want = 4 * 92 + 110;                     /* four rows of keys plus the call row */
    if(h > want) h = want;
    return (rect_t){ c.x, c.y + c.h - h, c.w, h };
}
static int key_geom(rect_t b, int i, int *cx, int *cy){
    rect_t p = pad_rect(b);
    u32 rows = 4, cols = 3;
    u32 keyh = (p.h - 110) / rows;
    u32 stepx = p.w / cols;
    *cx = (int)(p.x + stepx * (u32)(i % 3) + stepx / 2);
    *cy = (int)(p.y + keyh * (u32)(i / 3) + keyh / 2);
    u32 r = stepx / 2 - 10;
    if(r > keyh / 2 - 4) r = keyh / 2 - 4;
    if(r > 46) r = 46;
    return (int)r;
}
static rect_t call_rect(rect_t b){
    rect_t p = pad_rect(b);
    u32 s = 76;
    return (rect_t){ p.x + p.w / 2 - s / 2, p.y + p.h - 100, s, s };
}
static rect_t backspace_rect(rect_t b){
    rect_t p = pad_rect(b);
    u32 s = 56;
    return (rect_t){ p.x + p.w * 5 / 6 - s / 2, p.y + p.h - 90, s, s };
}
static rect_t addcontact_rect(rect_t b){
    rect_t p = pad_rect(b);
    u32 s = 56;
    return (rect_t){ p.x + p.w / 6 - s / 2, p.y + p.h - 90, s, s };
}
static int key_at(rect_t b, int x, int y){
    for(int i = 0; i < 12; i++){
        int cx, cy, r = key_geom(b, i, &cx, &cy);
        int dx = x - cx, dy = y - cy;
        if(dx * dx + dy * dy <= (r + 6) * (r + 6)) return i;
    }
    return -1;
}

static void dial_push(char c){
    u32 n = ui_len(ph.dial);
    for(int i = 0; i < 12; i++) if(padkeys[i].k == c){ ph.pressed_key = i; ph.pressed_at = timer_ticks(); }
    if(n + 1 < sizeof ph.dial){ ph.dial[n] = c; ph.dial[n + 1] = 0; }
    tel_dtmf(c);                                 /* the key really makes its two tones */
    notice[0] = 0;
    ui_redraw();
}
static void dial_pop(void){
    u32 n = ui_len(ph.dial);
    if(n) ph.dial[n - 1] = 0;
    ui_redraw();
}

static void draw_keypad(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    rect_t cont = content_rect(b);
    rect_t p = pad_rect(b);

    /* What has been typed sits just above the keys, where a thumb is looking, and grows
     * as large as the width allows. Below it goes whoever that number belongs to. */
    u32 bottom = p.y > cont.y + 40 ? p.y - 18 : cont.y + 40;
    if(ph.dial[0]){
        char shown[TEL_NUM_MAX * 2];
        fmt_number(ph.dial, shown, sizeof shown);
        u32 sc = mui_fit_scale(shown, cont.w - m->gut * 2, 5, 2);
        int hits[6];
        int n = tel_contact_match(ph.dial, hits, 6);
        u32 sub_h = (n > 0 || ui_len(ph.dial) >= 3) ? FONT_H * m->t_body + 10 : 0;
        u32 numy = bottom - sub_h - FONT_H * sc;
        mui_text(cont, numy, shown, c->text, sc, MUI_CENTER);
        if(n > 0){
            const tel_contact_t *k = tel_contact(hits[0]);
            if(k){
                mui_text(cont, numy + FONT_H * sc + 8, k->name, c->accent, m->t_body, MUI_CENTER);
                if(n > 1){
                    char more[32], num[8];
                    ui_num((u32)(n - 1), num);
                    ui_copy(more, "and ", sizeof more); ui_cat(more, num); ui_cat(more, " more");
                    mui_text(cont, numy - FONT_H - 8, more, c->text_faint, 1, MUI_CENTER);
                }
            }
        } else if(ui_len(ph.dial) >= 3){
            mui_text(cont, numy + FONT_H * sc + 8, "Not in contacts", c->text_faint, m->t_body, MUI_CENTER);
        }
    } else {
        /* nothing typed: say what the service really is, and what this phone's number is */
        u32 lines = tel_prefs.show_my_number && tel_my_number()[0] ? 2u : 1u;
        u32 y = bottom - (lines == 2 ? FONT_H * m->t_body + FONT_H + 12 : FONT_H);
        mui_text(cont, y, tel_service_text(), c->text_dim, m->t_label, MUI_CENTER);
        if(lines == 2){
            char mine[TEL_NUM_MAX * 2], line[64];
            fmt_number(tel_my_number(), mine, sizeof mine);
            ui_copy(line, "My number  ", sizeof line);
            ui_cat(line, mine);
            mui_text(cont, y + FONT_H + 12, line, c->text, m->t_body, MUI_CENTER);
        }
    }
    if(notice[0]) mui_text(cont, cont.y + 10, notice, c->warn, 1, MUI_CENTER);

    /* the keys */
    for(int i = 0; i < 12; i++){
        int cx, cy, r = key_geom(b, i, &cx, &cy);
        char g[2] = { padkeys[i].k, 0 };
        mui_keycap(cx, cy, r, g, padkeys[i].cap, ph.pressed_key == i);
    }
    /* the call button, and the two keys that only make sense with a number typed */
    rect_t cb = call_rect(b);
    mui_action((int)(cb.x + cb.w / 2), (int)(cb.y + cb.h / 2), (int)(cb.w / 2),
               UI_ICO_PHONE, c->good, 0x06120C, 0);
    if(ph.dial[0]){
        mui_icon_button(backspace_rect(b), UI_ICO_BACKSPACE, c->text_dim, 0, 0);
        mui_icon_button(addcontact_rect(b), UI_ICO_PLUS, c->text_dim, 0, 0);
    }
}

/* ---- recents ---- */
static rect_t chip_rect(rect_t b, int i){
    rect_t c = content_rect(b);
    u32 w = 92, h = 34;
    return (rect_t){ c.x + mui_m()->gut + (u32)i * (w + 8), c.y + 8, w, h };
}
static rect_t recents_list(rect_t b){
    rect_t c = content_rect(b);
    u32 off = 50;
    return (rect_t){ c.x, c.y + off, c.w, c.h > off ? c.h - off : 0 };
}
static int recents_rows(int *out, int max){
    int n = 0;
    for(int i = 0; i < tel_log_count() && n < max; i++){
        const tel_log_t *e = tel_log_at(i);
        if(ph.filter == 1 && e->kind != TEL_LOG_MISSED) continue;
        out[n++] = i;
    }
    return n;
}
static void draw_recents(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    static const char *names[2] = { "All", "Missed" };
    for(int i = 0; i < 2; i++) mui_chip(chip_rect(b, i), names[i], ph.filter == i);

    rect_t lr = recents_list(b);
    int idx[TEL_LOG_MAX];
    int n = recents_rows(idx, TEL_LOG_MAX);
    if(!n){
        mui_empty(lr, UI_ICO_PHONE, ph.filter ? "No missed calls" : "No calls yet",
                  "Calls you make and take appear here");
        return;
    }
    mui_scroll_set_max(&ph.scroll[TAB_RECENTS], n * (int)m->row_h, (int)lr.h);
    fb_set_clip(lr.x, lr.y, lr.w, lr.h);
    for(int k = 0; k < n; k++){
        int y = (int)lr.y + k * (int)m->row_h - ph.scroll[TAB_RECENTS].y;
        if(y + (int)m->row_h < (int)lr.y || y > (int)(lr.y + lr.h)) continue;
        const tel_log_t *e = tel_log_at(idx[k]);
        char sub[80], when[24], dur[16];
        fmt_when(e, when, sizeof when);
        ui_copy(sub, kind_word(e->kind), sizeof sub);
        ui_cat(sub, "  -  ");
        ui_cat(sub, when);
        if(e->dur_s){ mui_duration(dur, e->dur_s); ui_cat(sub, "  -  "); ui_cat(sub, dur); }
        char shown[TEL_NUM_MAX * 2];
        fmt_number(e->number, shown, sizeof shown);
        int ci = tel_contact_by_number(e->number);
        const tel_contact_t *k2 = tel_contact(ci);
        mui_row_t row = {
            .title = e->name[0] ? e->name : shown,
            .subtitle = sub,
            .avatar_name = e->name[0] ? e->name : 0,
            .avatar_accent = k2 ? k2->accent : 0,
            .avatar_icon = e->name[0] ? -1 : kind_icon(e->kind),
            .lead_icon = -1,
            .trail_icon = UI_ICO_PHONE,
            .trail_color = c->good,
        };
        if(e->kind == TEL_LOG_MISSED) row.subtitle_color = c->bad;
        mui_row((rect_t){ lr.x, (u32)y, lr.w, m->row_h }, &row);
        if(e->kind == TEL_LOG_MISSED && e->name[0]){
            /* a small badge on the corner of the portrait, so a missed call reads at a glance */
            int bx = (int)(lr.x + m->gut + m->avatar - 8);
            int by = (int)((u32)y + m->row_h / 2 + m->avatar / 2 - 8);
            ui_disc(bx, by, 11, c->bg);
            ui_icon_scaled(UI_ICO_CALL_MISSED, (u32)(bx - 7), (u32)(by - 7), 14, c->bad);
        }
        if(k < n - 1) ui_fill((rect_t){ lr.x + m->gut, (u32)(y + (int)m->row_h - 1), lr.w - m->gut * 2, 1 }, c->divider);
    }
    fb_clear_clip();
    mui_scroll_bar(&ph.scroll[TAB_RECENTS], lr);
}

/* ---- contacts ---- */
static rect_t search_rect(rect_t b){
    rect_t c = content_rect(b);
    return (rect_t){ c.x + mui_m()->gut, c.y + 8, c.w - mui_m()->gut * 2, 52 };
}
#define CONTACT_GUTTER 30      /* the strip down the left where the A, B, C letters go */
static rect_t contacts_list(rect_t b){
    rect_t c = content_rect(b);
    u32 off = ph.searching ? 68 : 8;
    return (rect_t){ c.x, c.y + off, c.w, c.h > off ? c.h - off : 0 };
}
static void draw_contacts(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    if(ph.searching) mui_field(search_rect(b), "Search", ph.search, 1, 1);
    rect_t lr = contacts_list(b);
    int idx[LIST_MAX];
    int n = tel_contact_search(ph.searching ? ph.search : "", idx, LIST_MAX);
    if(!n){
        mui_empty(lr, UI_ICO_CONTACTS,
                  tel_contact_count() ? "No match" : "No contacts yet",
                  tel_contact_count() ? "Try fewer letters" : "Add one with + above");
        return;
    }
    mui_scroll_set_max(&ph.scroll[TAB_CONTACTS], n * (int)m->row_h + 20, (int)lr.h);
    fb_set_clip(lr.x, lr.y, lr.w, lr.h);
    char last_initial = 0;
    for(int k = 0; k < n; k++){
        const tel_contact_t *k2 = tel_contact(idx[k]);
        int y = (int)lr.y + k * (int)m->row_h - ph.scroll[TAB_CONTACTS].y;
        if(y + (int)m->row_h < (int)lr.y || y > (int)(lr.y + lr.h)){ last_initial = k2->name[0]; continue; }
        char ini = k2->name[0];
        if(ini >= 'a' && ini <= 'z') ini = (char)(ini - 32);
        if(ini != last_initial){
            char t[2] = { ini, 0 };
            ui_text(lr.x + 10, (u32)y + m->row_h / 2 - FONT_H, t, c->accent, 2);
        }
        last_initial = ini;
        char shown[TEL_NUM_MAX * 2];
        fmt_number(k2->number, shown, sizeof shown);
        mui_row_t row = {
            .title = k2->name,
            .subtitle = shown,
            .avatar_name = k2->name,
            .avatar_accent = k2->accent,
            .avatar_icon = -1,
            .lead_icon = -1,
            .trail_icon = UI_ICO_PHONE,
            .trail_color = c->good,
        };
        mui_row((rect_t){ lr.x + CONTACT_GUTTER, (u32)y, lr.w - CONTACT_GUTTER, m->row_h }, &row);
        if(k2->favorite)
            ui_icon_scaled(UI_ICO_STAR, lr.x + CONTACT_GUTTER + m->gut + m->avatar - 16,
                           (u32)y + 10, 18, c->warn);
    }
    fb_clear_clip();
    mui_scroll_bar(&ph.scroll[TAB_CONTACTS], lr);
}

/* ---- favourites ---- */
static int fav_cols(rect_t b){ return content_rect(b).w >= 520 ? 3 : 2; }
static rect_t fav_tile(rect_t b, int i){
    rect_t c = content_rect(b);
    int cols = fav_cols(b);
    u32 gut = mui_m()->gut, gap = mui_m()->gap;
    u32 tw = (c.w - gut * 2 - gap * (u32)(cols - 1)) / (u32)cols;
    u32 th = tw * 5 / 4;
    u32 col = (u32)(i % cols), row = (u32)(i / cols);
    return (rect_t){ c.x + gut + col * (tw + gap),
                     c.y + 10 + row * (th + gap) - (u32)ph.scroll[TAB_FAVS].y,
                     tw, th };
}
static void draw_favs(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    rect_t cont = content_rect(b);
    int idx[LIST_MAX];
    int n = tel_favorites(idx, LIST_MAX);
    if(!n){
        mui_empty(cont, UI_ICO_STAR, "No favourites",
                  "Open a contact and tap the star");
        return;
    }
    int cols = fav_cols(b);
    int rows = (n + cols - 1) / cols;
    rect_t t0 = fav_tile(b, 0);
    mui_scroll_set_max(&ph.scroll[TAB_FAVS], rows * (int)(t0.h + m->gap) + 20, (int)cont.h);
    fb_set_clip(cont.x, cont.y, cont.w, cont.h);
    for(int i = 0; i < n; i++){
        const tel_contact_t *k = tel_contact(idx[i]);
        rect_t t = fav_tile(b, i);
        if((int)t.y + (int)t.h < (int)cont.y || (int)t.y > (int)(cont.y + cont.h)) continue;
        mui_card(t, m->r_card, 0);
        int rad = (int)(t.w / 4);
        mui_avatar((int)(t.x + t.w / 2), (int)(t.y + t.h / 2 - 10), rad, k->name, k->accent, -1);
        u32 nsc = mui_fit_scale(k->name, t.w - 20, 2, 1);
        mui_text_fit(t.x + 10, t.y + t.h - 32 - FONT_H * nsc / 2, t.w - 20, k->name, c->text, nsc);
        ui_icon_scaled(UI_ICO_PHONE, t.x + t.w - 34, t.y + 10, 22, c->good);
    }
    fb_clear_clip();
}

/* ---- a contact, or a number from the log ---- */
static const char *detail_number(void){
    const tel_contact_t *k = tel_contact(ph.sel);
    return k ? k->number : ph.detail_number;
}
static const char *detail_name(void){
    const tel_contact_t *k = tel_contact(ph.sel);
    return k ? k->name : "";
}
/* The detail page is laid out from one chain of offsets, so the name, the number, the
 * action row and the history below them cannot end up on top of each other. */
#define DET_AVATAR   52
static u32 detail_avatar_cy(rect_t b){ return b.y + mui_m()->bar_h + 24 + DET_AVATAR; }
static u32 detail_name_y(rect_t b){ return detail_avatar_cy(b) + DET_AVATAR + 22; }
static u32 detail_number_y(rect_t b){ return detail_name_y(b) + FONT_H * 4 + 8; }   /* name at most 4x */
static rect_t detail_action(rect_t b, int i){        /* 0 call, 1 favourite, 2 edit, 3 delete */
    u32 s = 64, n = 4;
    u32 total = s * n + 18 * (n - 1);
    u32 x0 = b.x + (b.w > total ? (b.w - total) / 2 : 0);
    return (rect_t){ x0 + (u32)i * (s + 18), detail_number_y(b) + FONT_H * 2 + 28, s, s };
}
static rect_t detail_list(rect_t b){
    u32 top = detail_action(b, 0).y + 64 + 24 + 34;      /* the row, its labels, then a gap */
    return (rect_t){ b.x, top, b.w, b.y + b.h > top ? b.y + b.h - top : 0 };
}
static void draw_detail(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    const tel_contact_t *k = tel_contact(ph.sel);
    mui_appbar(bar_rect(b), k ? "Contact" : "Number", 1, k ? UI_ICO_PENCIL : UI_ICO_PLUS, -1);

    int cx = (int)(b.x + b.w / 2);
    mui_avatar(cx, (int)detail_avatar_cy(b), DET_AVATAR, detail_name(), k ? k->accent : 0,
               k ? -1 : UI_ICO_PHONE);
    char shown[TEL_NUM_MAX * 2];
    fmt_number(detail_number(), shown, sizeof shown);
    if(k){
        u32 sc = mui_fit_scale(k->name, b.w - m->gut * 2, 4, 2);
        mui_text(b, detail_name_y(b) + (FONT_H * 4 - FONT_H * sc), k->name, c->text, sc, MUI_CENTER);
        mui_text(b, detail_number_y(b), shown, c->text_dim, m->t_body, MUI_CENTER);
    } else {
        u32 sc = mui_fit_scale(shown, b.w - m->gut * 2, 4, 2);
        mui_text(b, detail_name_y(b) + (FONT_H * 4 - FONT_H * sc), shown, c->text, sc, MUI_CENTER);
        mui_text(b, detail_number_y(b), "Not in contacts", c->text_faint, m->t_body, MUI_CENTER);
    }

    static const int acts[4] = { UI_ICO_PHONE, UI_ICO_STAR, UI_ICO_PENCIL, UI_ICO_TRASH };
    static const char *labs[4] = { "Call", "Favourite", "Edit", "Delete" };
    for(int i = 0; i < 4; i++){
        rect_t r = detail_action(b, i);
        u32 fg = i == 0 ? c->good : (i == 3 ? c->bad : c->text);
        if(i == 1 && k && k->favorite) fg = c->warn;
        if(!k && (i == 1 || i == 2 || i == 3)) fg = c->text_faint;
        mui_icon_button(r, acts[i], fg, c->surface, 0);
        u32 tw = ui_text_w(labs[i], 1);
        ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + r.h + 6, labs[i], c->text_faint, 1);
    }

    /* this number's own history */
    rect_t lr = detail_list(b);
    mui_section((rect_t){ lr.x + m->gut, lr.y, lr.w, lr.h }, lr.y - 26, "RECENT");
    int shown_rows = 0;
    fb_set_clip(lr.x, lr.y, lr.w, lr.h);
    for(int i = 0; i < tel_log_count(); i++){
        const tel_log_t *e = tel_log_at(i);
        if(tel_contact_by_number(e->number) != ph.sel &&
           !(ph.sel < 0 && ui_streq(e->number, ph.detail_number))) continue;
        int y = (int)lr.y + shown_rows * (int)m->row_h - ph.dscroll.y;
        shown_rows++;
        if(y + (int)m->row_h < (int)lr.y || y > (int)(lr.y + lr.h)) continue;
        char sub[64], when[24], dur[16];
        fmt_when(e, when, sizeof when);
        ui_copy(sub, when, sizeof sub);
        if(e->dur_s){ mui_duration(dur, e->dur_s); ui_cat(sub, "  -  "); ui_cat(sub, dur); }
        mui_row_t row = { .title = kind_word(e->kind), .subtitle = sub, .avatar_icon = -1,
                          .lead_icon = kind_icon(e->kind),
                          .lead_color = e->kind == TEL_LOG_MISSED ? c->bad : c->text_dim,
                          .trail_icon = -1 };
        mui_row((rect_t){ lr.x, (u32)y, lr.w, m->row_h }, &row);
    }
    fb_clear_clip();
    mui_scroll_set_max(&ph.dscroll, shown_rows * (int)m->row_h, (int)lr.h);
    if(!shown_rows)
        mui_text((rect_t){ lr.x + m->gut, lr.y, lr.w, lr.h }, lr.y + 8,
                 "No calls with this number yet", c->text_faint, 1, MUI_LEFT);
}

/* ---- editing a contact ---- */
static rect_t edit_field(rect_t b, int i){
    const mui_metrics_t *m = mui_m();
    u32 h = 62;
    return (rect_t){ b.x + m->gut, b.y + m->bar_h + 24 + (u32)i * (h + 12), b.w - m->gut * 2, h };
}
static rect_t edit_swatch(rect_t b, int i){
    const mui_metrics_t *m = mui_m();
    rect_t f = edit_field(b, NFLD - 1);
    u32 s = 38;
    return (rect_t){ b.x + m->gut + (u32)i * (s + 12), f.y + f.h + 44, s, s };
}
static rect_t edit_save(rect_t b){
    const mui_metrics_t *m = mui_m();
    rect_t sw = edit_swatch(b, 0);
    return (rect_t){ b.x + m->gut, sw.y + sw.h + 28, b.w - m->gut * 2, 52 };
}
static rect_t edit_fav(rect_t b){
    rect_t s = edit_save(b);
    return (rect_t){ s.x, s.y + s.h + 14, s.w, 52 };
}
static void draw_edit(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    static const char *labels[NFLD] = { "Name", "Number", "Reaches (IP, optional)" };
    mui_appbar(bar_rect(b), ph.draft_new ? "New contact" : "Edit contact", 1, -1, -1);
    const char *vals[NFLD];
    vals[FLD_NAME] = ph.draft.name;
    vals[FLD_NUMBER] = ph.draft.number;
    vals[FLD_ADDR] = ph.draft_addr;
    for(int i = 0; i < NFLD; i++)
        mui_field(edit_field(b, i), labels[i], vals[i], ph.field == i, 1);
    ui_text(b.x + m->gut, edit_field(b, NFLD - 1).y + edit_field(b, NFLD - 1).h + 18,
            "COLOUR", c->text_faint, 1);
    for(int i = 0; i < 6; i++){
        rect_t s = edit_swatch(b, i);
        ui_disc((int)(s.x + s.w / 2), (int)(s.y + s.h / 2), (int)(s.w / 2), mui_avatar_color(i));
        if(ph.draft.accent == i) ui_ring((int)(s.x + s.w / 2), (int)(s.y + s.h / 2), (int)(s.w / 2) + 4, 3, c->text);
    }
    mui_button(edit_save(b), "Save", MUI_FILLED, 0);
    mui_button(edit_fav(b), ph.draft.favorite ? "Remove from favourites" : "Add to favourites",
               MUI_TONAL, 0);
    mui_text(b, edit_fav(b).y + edit_fav(b).h + 16,
             "A number of twelve digits is an address: 010000002015 is 10.0.2.15",
             c->text_faint, 1, MUI_CENTER);
}

/* ---- the phone's settings ---- */
enum { SET_RING = 0, SET_VOL, SET_EAR, SET_SPK, SET_DTMF, SET_PAD, SET_MYNUM, SET_CLEAR, NSET };
static rect_t set_row(rect_t b, int i){
    const mui_metrics_t *m = mui_m();
    u32 h = 64;
    return (rect_t){ b.x + m->gut, b.y + m->bar_h + 150 + (u32)i * h - (u32)ph.dscroll.y,
                     b.w - m->gut * 2, h };
}
static rect_t set_control(rect_t b, int i){
    rect_t r = set_row(b, i);
    return (rect_t){ r.x + r.w / 2, r.y + 12, r.w / 2, 40 };
}
static void draw_settings(rect_t b){
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    mui_appbar(bar_rect(b), "Call settings", 1, -1, -1);

    /* what this machine can really do */
    rect_t card = { b.x + m->gut, b.y + m->bar_h + 8, b.w - m->gut * 2, 128 };
    mui_card(card, m->r_card, 0);
    int caps = tel_caps();
    ui_text(card.x + 16, card.y + 14, "SERVICE", c->text_faint, 1);
    mui_text_fit(card.x + 16, card.y + 34, card.w - 32, tel_service_text(), c->text, m->t_body);
    static const char *names[4] = { "Network", "Speaker", "Microphone", "Cellular modem" };
    static const int bits[4] = { TEL_CAP_NET, TEL_CAP_SPK, TEL_CAP_MIC, TEL_CAP_CELL };
    for(int i = 0; i < 4; i++){
        int on = (caps & bits[i]) != 0;
        u32 x = card.x + 16 + (u32)(i % 2) * (card.w / 2);
        u32 y = card.y + 66 + (u32)(i / 2) * 26;
        ui_icon_scaled(on ? UI_ICO_CHECK : UI_ICO_CLOSE, x, y, 18, on ? c->good : c->text_faint);
        ui_text(x + 24, y + 2, names[i], on ? c->text_dim : c->text_faint, 1);
    }

    static const char *labs[NSET] = {
        "Ringtone", "Ring volume", "Earpiece volume", "Speaker volume",
        "Keypad tones", "Open on the keypad", "Show my number", "Clear call history",
    };
    static const char *rings[4] = { "Classic", "Chirp", "Rise", "Silent" };
    fb_set_clip(b.x, b.y + m->bar_h + 144, b.w, b.h - m->bar_h - 144);
    for(int i = 0; i < NSET; i++){
        rect_t r = set_row(b, i);
        rect_t ctl = set_control(b, i);
        ui_text(r.x, r.y + 22, labs[i], c->text, m->t_body);
        switch(i){
            case SET_RING: {
                u32 w = ctl.w / 2;
                mui_chip((rect_t){ ctl.x + ctl.w - w, ctl.y, w, 36 }, rings[tel_prefs.ringtone], 1);
                break;
            }
            case SET_VOL: mui_slider(ctl, tel_prefs.ring_volume, 0, 100); break;
            case SET_EAR: mui_slider(ctl, tel_prefs.earpiece_gain, 10, 100); break;
            case SET_SPK: mui_slider(ctl, tel_prefs.speaker_gain, 10, 100); break;
            case SET_DTMF: mui_switch((rect_t){ ctl.x + ctl.w - 68, ctl.y + 4, 64, 32 }, tel_prefs.dtmf_tones); break;
            case SET_PAD:  mui_switch((rect_t){ ctl.x + ctl.w - 68, ctl.y + 4, 64, 32 }, tel_prefs.auto_keypad); break;
            case SET_MYNUM:mui_switch((rect_t){ ctl.x + ctl.w - 68, ctl.y + 4, 64, 32 }, tel_prefs.show_my_number); break;
            case SET_CLEAR: {
                char n[16];
                ui_num((u32)tel_log_count(), n);
                char t[32];
                ui_copy(t, n, sizeof t); ui_cat(t, " calls");
                ui_text(ctl.x + ctl.w - ui_text_w(t, 1) - 4, ctl.y + 12, t, c->bad, 1);
                break;
            }
            default: break;
        }
        ui_fill((rect_t){ r.x, r.y + r.h - 1, r.w, 1 }, c->divider);
    }
    fb_clear_clip();
    mui_scroll_set_max(&ph.dscroll, NSET * 64 + 40, (int)b.h - (int)m->bar_h - 144);
}

/* ---- the call screen (also drawn full screen by the shell) ---- */
enum { CC_MUTE = 0, CC_PAD, CC_SPK, CC_HOLD, NCC };
static rect_t cc_rect(rect_t b, int i){
    u32 s = 76, cols = 4;
    u32 total = s * cols + 16 * (cols - 1);
    u32 x0 = b.x + (b.w > total ? (b.w - total) / 2 : 0);
    u32 y = b.y + b.h - 230;
    return (rect_t){ x0 + (u32)i * (s + 16), y, s, s };
}
static rect_t cc_end(rect_t b){
    u32 s = 84;
    return (rect_t){ b.x + b.w / 2 - s / 2, b.y + b.h - 120, s, s };
}
/* with the keypad up: a button to put it away again, beside the end-call button */
static rect_t cc_hide(rect_t b){
    u32 s = 60;
    return (rect_t){ b.x + b.w * 3 / 4 - s / 2, b.y + b.h - 120 + (84 - s) / 2, s, s };
}
static rect_t cc_answer(rect_t b, int accept){
    u32 s = 92;
    u32 y = b.y + b.h - 150;
    return accept ? (rect_t){ b.x + b.w * 3 / 4 - s / 2, y, s, s }
                  : (rect_t){ b.x + b.w / 4 - s / 2, y, s, s };
}
/* The in-call keypad takes everything below a compact header, with room left at the
 * bottom for the end-call button. */
/* "Block this number", above Decline and Answer, shown for a call from a stranger */
static rect_t cc_block(rect_t b){
    u32 w = 300, h = 44;
    return (rect_t){ b.x + b.w / 2 - w / 2, b.y + b.h - 150 - 64, w, h };      /* above the two round buttons */
}
static rect_t cc_pad(rect_t b){
    u32 top = b.h > 620 ? 160u : 120u;
    return (rect_t){ b.x, b.y + top, b.w, b.h - top };
}
static int cc_pad_geom(rect_t b, int i, int *cx, int *cy){
    rect_t p = cc_pad(b);
    u32 strip = 36;                                /* the digits sent so far are written above the keys */
    u32 keyh = (p.h - 150 - strip) / 4, stepx = p.w / 3;
    *cx = (int)(p.x + stepx * (u32)(i % 3) + stepx / 2);
    *cy = (int)(p.y + strip + keyh * (u32)(i / 3) + keyh / 2);
    u32 r = stepx / 2 - 14;
    if(r > keyh / 2 - 4) r = keyh / 2 - 4;
    if(r > 40) r = 40;
    return (int)r;
}

static const char *call_status(const tel_call_t *k){
    switch(k->state){
        case TEL_DIALING:  return "Calling...";
        case TEL_RINGING:  return "Ringing";
        case TEL_INCOMING: return k->unknown ? "Call request" : "Incoming call";
        case TEL_ACTIVE:   return k->hold ? "On hold" : (!k->media ? "Connecting audio..." : "");
        case TEL_ENDED:    return tel_end_text(k->end_reason);
        default:           return "";
    }
}

/* The two things on the call screen that change by themselves: the running clock and the audio meters.
 * Drawing them is cheap, but the frame is only cheap if the damage is small, so the caller repaints these
 * rectangles ten times a second instead of the whole screen (which freezes and then jumps). */
static rect_t dyn_dur, dyn_meters;
extern void gui_damage(int x, int y, int w, int h);
void phone_call_dyn_damage(void){
    if(dyn_dur.w) gui_damage((int)dyn_dur.x, (int)dyn_dur.y, (int)dyn_dur.w, (int)dyn_dur.h);
    if(dyn_meters.w) gui_damage((int)dyn_meters.x, (int)dyn_meters.y, (int)dyn_meters.w, (int)dyn_meters.h);
}

void phone_call_draw(rect_t b){
    const tel_call_t *k = tel_call();
    dyn_dur = (rect_t){ 0, 0, 0, 0 };
    dyn_meters = (rect_t){ 0, 0, 0, 0 };
    mui_begin(b);
    const mui_colors_t *c = mui_c();
    const mui_metrics_t *m = mui_m();
    ui_fill(b, 0x090D12);

    char shown[TEL_NUM_MAX * 2];
    fmt_number(k->number, shown, sizeof shown);
    const char *who = k->name[0] ? k->name : shown;

    /* With the keypad up there is no room for the portrait: the header shrinks to who it
     * is and how long it has run, and the keys take the rest. */
    if(k->state == TEL_ACTIVE && ph.call_pad){
        char d[16];
        mui_duration(d, tel_duration_s());
        u32 sc = mui_fit_scale(who, b.w - m->gut * 2, 3, 2);
        mui_text(b, b.y + 28, who, c->text, sc, MUI_CENTER);
        mui_text(b, b.y + 28 + FONT_H * sc + 8, d, c->accent, m->t_body, MUI_CENTER);
        dyn_dur = (rect_t){ b.x, b.y + 28 + FONT_H * sc + 6, b.w, FONT_H * m->t_body + 6 };
        rect_t p = cc_pad(b);
        if(!ui_glass_panel(p.x, p.y, p.w, p.h, 24)) ui_rrect(p.x, p.y, p.w, p.h, 24, c->surface);
        const char *sent = tel_dtmf_sent();
        { u32 n = 0; while(sent[n]) n++; if(n > 16) sent += n - 16; }  /* the last ones, so it never runs off */
        if(sent[0]) mui_text(p, p.y + 10, sent, c->text, m->t_body, MUI_CENTER);
        for(int i = 0; i < 12; i++){
            int kx, ky, r = cc_pad_geom(b, i, &kx, &ky);
            char g[2] = { padkeys[i].k, 0 };
            mui_keycap(kx, ky, r, g, "", ph.pressed_key == i);
        }
        rect_t e = cc_end(b);
        mui_action((int)(e.x + e.w / 2), (int)(e.y + e.h / 2), (int)(e.w / 2),
                   UI_ICO_HANGUP, c->bad, 0xFFFFFF, 0);
        rect_t hd = cc_hide(b);
        mui_action((int)(hd.x + hd.w / 2), (int)(hd.y + hd.h / 2), (int)(hd.w / 2),
                   UI_ICO_CLOSE, c->surface, c->text, 0);
        mui_text(hd, hd.y + hd.h + 6, "Hide", c->text_dim, m->t_label, MUI_CENTER);
        return;
    }

    /* who, and what the call is doing */
    int cx = (int)(b.x + b.w / 2);
    u32 topy = b.y + (b.h > 700 ? 70 : 40);
    mui_text(b, topy, call_status(k), c->text_dim, m->t_body, MUI_CENTER);
    mui_avatar(cx, (int)topy + 110, b.h > 700 ? 62 : 52, k->name[0] ? k->name : 0,
               k->contact >= 0 && tel_contact(k->contact) ? tel_contact(k->contact)->accent : 0,
               k->name[0] ? -1 : UI_ICO_PHONE);
    /* The name, the number under it, the clock and the meters are stacked one after the
     * other rather than at fixed heights, so a long name cannot land on the clock. */
    u32 sc = mui_fit_scale(who, b.w - m->gut * 2, 4, 2);
    u32 y = topy + 190;
    mui_text(b, y, who, c->text, sc, MUI_CENTER);
    y += FONT_H * sc + 8;
    if(k->name[0]){
        mui_text(b, y, shown, c->text_dim, m->t_label, MUI_CENTER);
        y += FONT_H + 10;
    }
    if(k->state == TEL_ACTIVE || (k->state == TEL_ENDED && tel_duration_s())){
        char d[16];
        mui_duration(d, tel_duration_s());
        mui_text(b, y, d, c->accent, m->t_title, MUI_CENTER);
        dyn_dur = (rect_t){ b.x, y - 2, b.w, FONT_H * m->t_title + 6 };
        y += FONT_H * m->t_title + 18;
    }

    /* the safety code: both people read it out, and if it differs somebody is in the middle */
    if(k->state == TEL_ACTIVE && k->safety[0]){
        mui_text(b, y, "Safety code", c->text_faint, 1, MUI_CENTER);
        y += FONT_H + 4;
        mui_text(b, y, k->safety, c->text, m->t_label, MUI_CENTER);
        y += FONT_H * m->t_label + 6;
        if(k->key_changed){
            mui_text(b, y, "Their key changed since last time", c->bad, 1, MUI_CENTER);
            y += FONT_H + 6;
        }
        y += 6;
    }
    if(k->state == TEL_INCOMING && k->unknown){
        mui_text(b, y, "Not in your contacts", c->warn, 1, MUI_CENTER);
        y += FONT_H + 6;
        if(k->key_changed) mui_text(b, y, "Their key changed since last time", c->bad, 1, MUI_CENTER);
    }

    /* the audio that is really moving, so a silent call looks silent */
    if(k->state == TEL_ACTIVE){
        u32 mw = b.w / 3;
        rect_t tx = { b.x + b.w / 2 - mw - 8, y, mw, 6 };
        rect_t rx = { b.x + b.w / 2 + 8, y, mw, 6 };
        mui_meter(tx, k->mute ? 0 : tel_level_tx(), k->mute ? c->bad : c->accent);
        mui_meter(rx, tel_level_rx(), c->good);
        dyn_meters = (rect_t){ tx.x, y - 3, (rx.x + rx.w) - tx.x, 12 + FONT_H + 8 };
        ui_text(tx.x, tx.y + 12, k->mute ? "mic muted" : "mic", c->text_faint, 1);
        ui_text(rx.x, rx.y + 12, "them", c->text_faint, 1);
        y += 12 + FONT_H + 12;
        if(!(tel_caps() & TEL_CAP_MIC))
            mui_text(b, y, "No microphone: they cannot hear you", c->warn, 1, MUI_CENTER);
        else if(!(tel_caps() & TEL_CAP_SPK))
            mui_text(b, y, "No sound card: this call has no audio", c->warn, 1, MUI_CENTER);
    }

    if(k->state == TEL_INCOMING){
        mui_action((int)(cc_answer(b, 1).x + 46), (int)(cc_answer(b, 1).y + 46), 46,
                   UI_ICO_PHONE, c->good, 0x06120C, 0);
        mui_action((int)(cc_answer(b, 0).x + 46), (int)(cc_answer(b, 0).y + 46), 46,
                   UI_ICO_HANGUP, c->bad, 0xFFFFFF, 0);
        ui_text(cc_answer(b, 0).x + 10, cc_answer(b, 0).y + 100, "Decline", c->text_faint, 1);
        ui_text(cc_answer(b, 1).x + 20, cc_answer(b, 1).y + 100, "Answer", c->text_faint, 1);
        if(k->unknown) mui_button(cc_block(b), "Block this number", MUI_TONAL, 0);
        return;
    }

    if(k->state == TEL_ACTIVE){
        static const int icons[NCC] = { UI_ICO_MIC_OFF, UI_ICO_DIALPAD, UI_ICO_SPEAKER, UI_ICO_PAUSE };
        static const char *labs[NCC] = { "Mute", "Keypad", "Speaker", "Hold" };
        int on[NCC] = { k->mute, ph.call_pad, k->speaker, k->hold };
        for(int i = 0; i < NCC; i++){
            rect_t r = cc_rect(b, i);
            mui_icon_button(r, icons[i], on[i] ? c->on_accent : c->text,
                            on[i] ? c->accent : c->surface_hi, 0);
            u32 tw = ui_text_w(labs[i], 1);
            ui_text(r.x + (r.w > tw ? (r.w - tw) / 2 : 0), r.y + r.h + 8, labs[i], c->text_faint, 1);
        }
    }
    if(k->state != TEL_ENDED){
        rect_t e = cc_end(b);
        mui_action((int)(e.x + e.w / 2), (int)(e.y + e.h / 2), (int)(e.w / 2),
                   UI_ICO_HANGUP, c->bad, 0xFFFFFF, 0);
    }
}

int phone_call_click(rect_t b, int x, int y){
    const tel_call_t *k = tel_call();
    mui_begin(b);
    if(k->state == TEL_IDLE) return 0;
    if(k->state == TEL_INCOMING){
        if(ui_contains(cc_answer(b, 1), x, y)){ tel_answer(); return 1; }
        if(ui_contains(cc_answer(b, 0), x, y)){ tel_reject(); return 1; }
        if(k->unknown && ui_contains(cc_block(b), x, y)){ tel_block(k->number); return 1; }
        return 1;                                 /* nothing else on this screen does anything */
    }
    if(k->state == TEL_ACTIVE && ph.call_pad){
        if(ui_contains(cc_hide(b), x, y) || (u32)y < cc_pad(b).y){ ph.call_pad = 0; ui_redraw(); return 1; }
        for(int i = 0; i < 12; i++){
            int kx, ky, r = cc_pad_geom(b, i, &kx, &ky);
            int dx = x - kx, dy = y - ky;
            if(dx * dx + dy * dy <= (r + 6) * (r + 6)){
                tel_dtmf(padkeys[i].k);
                ph.pressed_key = i;
                ph.pressed_at = timer_ticks();
                ui_redraw();
                return 1;
            }
        }
    } else if(k->state == TEL_ACTIVE){
        for(int i = 0; i < NCC; i++){
            if(!ui_contains(cc_rect(b, i), x, y)) continue;
            switch(i){
                case CC_MUTE: tel_set_mute(!k->mute); break;
                case CC_PAD:  ph.call_pad = !ph.call_pad; break;
                case CC_SPK:  tel_set_speaker(!k->speaker); break;
                case CC_HOLD: tel_set_hold(!k->hold); break;
                default: break;
            }
            ui_redraw();
            return 1;
        }
    }
    if(k->state != TEL_ENDED && ui_contains(cc_end(b), x, y)){
        if(ph.call_pad) ph.call_pad = 0;
        tel_hangup();
        return 1;
    }
    return 1;                                     /* the call screen owns the whole screen */
}

int phone_call_wants_screen(void){ return tel_call_ui_wanted(); }

/* ---- the app ---- */
static void go_detail_contact(int i){
    ph.sel = i;
    ph.detail_number[0] = 0;
    ph.page = PG_DETAIL;
    mui_scroll_reset(&ph.dscroll);
    ui_keyboard_show(0);
}
static void go_detail_number(const char *num){
    ph.sel = tel_contact_by_number(num);
    ui_copy(ph.detail_number, num, sizeof ph.detail_number);
    ph.page = PG_DETAIL;
    mui_scroll_reset(&ph.dscroll);
    ui_keyboard_show(0);
}
/* "10.0.2.16" -> the address, or 0 when it is not a whole one yet */
static u32 parse_addr(const char *t){
    u32 o[4] = { 0, 0, 0, 0 };
    int part = 0, digits = 0;
    for(const char *p = t; *p; p++){
        if(*p == '.'){
            if(!digits || part >= 3) return 0;
            part++; digits = 0;
        } else if(*p >= '0' && *p <= '9'){
            o[part] = o[part] * 10 + (u32)(*p - '0');
            if(++digits > 3) return 0;
        } else return 0;
    }
    if(part != 3 || !digits) return 0;
    if(o[0] > 255 || o[1] > 255 || o[2] > 255 || o[3] > 255) return 0;
    return (o[0] << 24) | (o[1] << 16) | (o[2] << 8) | o[3];
}

static void go_edit(int i, const char *prefill){
    ph.draft_new = i < 0;
    const tel_contact_t *k = tel_contact(i);
    if(k) ph.draft = *k;
    else {
        tel_contact_t fresh = { .accent = (u8)(tel_contact_count() % 6) };
        ph.draft = fresh;
        if(prefill) ui_copy(ph.draft.number, prefill, sizeof ph.draft.number);
    }
    ph.sel = i;
    ph.draft_addr[0] = 0;
    if(ph.draft.addr) ui_ip(ph.draft_addr, ph.draft.addr);
    ph.field = FLD_NAME;
    ph.page = PG_EDIT;
    ui_keyboard_show(1);
}
static void save_draft(void){
    int at = ph.draft_new ? tel_contact_add(&ph.draft) : tel_contact_set(ph.sel, &ph.draft);
    if(at < 0){ say("Could not save that contact"); return; }
    ph.sel = at;
    ph.page = PG_DETAIL;
    ui_keyboard_show(0);
    ui_redraw();
}

static void p_open(void){
    tel_init();
    if(!ph.opened){
        ph.opened = 1;
        ph.sel = -1;
        ph.pressed_key = -1;
        ph.tab = tel_prefs.auto_keypad ? TAB_KEYPAD : TAB_RECENTS;
        for(int i = 0; i < NTABS; i++) mui_scroll_reset(&ph.scroll[i]);
    }
    if(tel_prefs.auto_keypad) ph.tab = TAB_KEYPAD;
    ph.page = PG_TABS;
    notice[0] = 0;
}
static void p_close(void){
    ui_keyboard_show(0);
    ph.searching = 0;
    tel_flush();
}

static void draw_tab_bar(rect_t b){
    static const char *labels[NTABS] = { "Keypad", "Recents", "Contacts", "Favourites" };
    static const int icons[NTABS] = { UI_ICO_DIALPAD, UI_ICO_CLOCK, UI_ICO_CONTACTS, UI_ICO_STAR };
    int badges[NTABS] = { 0, tel_log_missed(), 0, 0 };
    mui_tabs(tabs_rect(b), labels, icons, badges, NTABS, ph.tab);
}

static void p_draw(rect_t b, int focused){
    (void)focused;
    mui_begin(b);
    const mui_colors_t *c = mui_c();
    mui_page(b);
    if(phone_call_wants_screen()){ phone_call_draw(b); return; }

    switch(ph.page){
        case PG_DETAIL:   draw_detail(b); draw_confirm(b); return;
        case PG_EDIT:     draw_edit(b); return;
        case PG_SETTINGS: draw_settings(b); draw_confirm(b); return;
        default: break;
    }

    static const char *titles[NTABS] = { "Phone", "Recents", "Contacts", "Favourites" };
    (void)c;
    int act1 = -1, act2 = -1;
    if(ph.tab == TAB_CONTACTS){ act1 = UI_ICO_PLUS; act2 = UI_ICO_SEARCH; }
    else if(ph.tab == TAB_RECENTS){ act1 = UI_ICO_SETTINGS; act2 = UI_ICO_TRASH; }
    else act1 = UI_ICO_SETTINGS;
    mui_appbar(bar_rect(b), titles[ph.tab], 0, act1, act2);

    switch(ph.tab){
        case TAB_KEYPAD:   draw_keypad(b); break;
        case TAB_RECENTS:  draw_recents(b); break;
        case TAB_CONTACTS: draw_contacts(b); break;
        default:           draw_favs(b); break;
    }
    draw_tab_bar(b);
    draw_confirm(b);
}

/* ---- input ---- */
static void click_detail(rect_t b, int x, int y){
    const tel_contact_t *k = tel_contact(ph.sel);
    if(ui_contains(mui_appbar_back(bar_rect(b)), x, y)){ ph.page = PG_TABS; ui_redraw(); return; }
    if(ui_contains(mui_appbar_act(bar_rect(b), 0), x, y)){
        if(k) go_edit(ph.sel, 0); else go_edit(-1, ph.detail_number);
        ui_redraw(); return;
    }
    for(int i = 0; i < 4; i++){
        if(!ui_contains(detail_action(b, i), x, y)) continue;
        switch(i){
            case 0: place_call(detail_number()); break;
            case 1: if(k){ tel_contact_favorite(ph.sel, !k->favorite); } break;
            case 2: if(k) go_edit(ph.sel, 0); else go_edit(-1, ph.detail_number); break;
            case 3: if(k) ph.confirm = CONF_DELETE_CONTACT; break;
            default: break;
        }
        ui_redraw();
        return;
    }
}

static void click_edit(rect_t b, int x, int y){
    if(ui_contains(mui_appbar_back(bar_rect(b)), x, y)){
        ph.page = ph.draft_new ? PG_TABS : PG_DETAIL;
        ui_keyboard_show(0);
        ui_redraw();
        return;
    }
    for(int i = 0; i < NFLD; i++)
        if(ui_contains(edit_field(b, i), x, y)){ ph.field = i; ui_keyboard_show(1); ui_redraw(); return; }
    for(int i = 0; i < 6; i++)
        if(ui_contains(edit_swatch(b, i), x, y)){ ph.draft.accent = (u8)i; ui_redraw(); return; }
    if(ui_contains(edit_save(b), x, y)){ save_draft(); return; }
    if(ui_contains(edit_fav(b), x, y)){ ph.draft.favorite = ph.draft.favorite ? 0 : 1; ui_redraw(); return; }
}

static void click_settings(rect_t b, int x, int y){
    if(ui_contains(mui_appbar_back(bar_rect(b)), x, y)){ ph.page = PG_TABS; ui_redraw(); return; }
    for(int i = 0; i < NSET; i++){
        rect_t r = set_row(b, i);
        if(!ui_contains(r, x, y)) continue;
        rect_t ctl = set_control(b, i);
        switch(i){
            case SET_RING: tel_prefs.ringtone = (tel_prefs.ringtone + 1) % 4; break;
            case SET_VOL:  tel_prefs.ring_volume = mui_slider_value(ctl, x, 0, 100); break;
            case SET_EAR:  tel_prefs.earpiece_gain = mui_slider_value(ctl, x, 10, 100); break;
            case SET_SPK:  tel_prefs.speaker_gain = mui_slider_value(ctl, x, 10, 100); break;
            case SET_DTMF: tel_prefs.dtmf_tones = !tel_prefs.dtmf_tones; break;
            case SET_PAD:  tel_prefs.auto_keypad = !tel_prefs.auto_keypad; break;
            case SET_MYNUM:tel_prefs.show_my_number = !tel_prefs.show_my_number; break;
            case SET_CLEAR: if(tel_log_count()) ph.confirm = CONF_CLEAR_LOG; return;
            default: break;
        }
        tel_prefs_changed();
        ui_redraw();
        return;
    }
}

static void p_click(rect_t b, int x, int y){
    mui_begin(b);
    if(phone_call_wants_screen()){ phone_call_click(b, x, y); return; }
    if(click_confirm(b, x, y)) return;
    switch(ph.page){
        case PG_DETAIL:   click_detail(b, x, y); return;
        case PG_EDIT:     click_edit(b, x, y); return;
        case PG_SETTINGS: click_settings(b, x, y); return;
        default: break;
    }

    int t = mui_tabs_hit(tabs_rect(b), NTABS, x, y);
    if(t >= 0){
        ph.tab = t;
        ph.searching = 0;
        if(t == TAB_RECENTS) tel_log_seen();
        ui_keyboard_show(0);
        ui_redraw();
        return;
    }
    rect_t bar = bar_rect(b);
    if(ui_contains(bar, x, y)){
        if(ph.tab == TAB_CONTACTS){
            if(ui_contains(mui_appbar_act(bar, 0), x, y)){ go_edit(-1, 0); ui_redraw(); return; }
            if(ui_contains(mui_appbar_act(bar, 1), x, y)){
                ph.searching = !ph.searching;
                ph.search[0] = 0;
                ui_keyboard_show(ph.searching);
                ui_redraw();
                return;
            }
        } else if(ph.tab == TAB_RECENTS){
            if(ui_contains(mui_appbar_act(bar, 0), x, y)){
                ph.page = PG_SETTINGS; mui_scroll_reset(&ph.dscroll); ui_redraw(); return;
            }
            if(ui_contains(mui_appbar_act(bar, 1), x, y)){
                if(tel_log_count()) ph.confirm = CONF_CLEAR_LOG;
                ui_redraw();
                return;
            }
        } else if(ui_contains(mui_appbar_act(bar, 0), x, y)){
            ph.page = PG_SETTINGS; mui_scroll_reset(&ph.dscroll); ui_redraw(); return;
        }
        return;
    }

    if(ph.tab == TAB_KEYPAD){
        int k = key_at(b, x, y);
        if(k >= 0){ dial_push(padkeys[k].k); return; }
        if(ui_contains(call_rect(b), x, y)){
            if(ph.dial[0]) place_call(ph.dial);
            else if(tel_log_count()) ui_copy(ph.dial, tel_log_at(0)->number, sizeof ph.dial);  /* the last number */
            ui_redraw();
            return;
        }
        if(ph.dial[0] && ui_contains(backspace_rect(b), x, y)){ dial_pop(); return; }
        if(ph.dial[0] && ui_contains(addcontact_rect(b), x, y)){ go_edit(-1, ph.dial); ui_redraw(); return; }
        return;
    }
    if(ph.tab == TAB_RECENTS){
        rect_t lr = recents_list(b);
        for(int i = 0; i < 2; i++)
            if(ui_contains(chip_rect(b, i), x, y)){ ph.filter = i; mui_scroll_reset(&ph.scroll[TAB_RECENTS]); ui_redraw(); return; }
        int idx[TEL_LOG_MAX];
        int n = recents_rows(idx, TEL_LOG_MAX);
        if(!ui_contains(lr, x, y)) return;
        int row = (y - (int)lr.y + ph.scroll[TAB_RECENTS].y) / (int)mui_m()->row_h;
        if(row < 0 || row >= n) return;
        const tel_log_t *e = tel_log_at(idx[row]);
        rect_t rr = { lr.x, lr.y, lr.w, mui_m()->row_h };
        if(ui_contains(mui_row_trail(rr), x, (int)lr.y + (int)mui_m()->row_h / 2)){
            place_call(e->number);
            return;
        }
        go_detail_number(e->number);
        ui_redraw();
        return;
    }
    if(ph.tab == TAB_CONTACTS){
        if(ph.searching && ui_contains(search_rect(b), x, y)){ ui_keyboard_show(1); return; }
        rect_t lr = contacts_list(b);
        if(!ui_contains(lr, x, y)) return;
        int idx[LIST_MAX];
        int n = tel_contact_search(ph.searching ? ph.search : "", idx, LIST_MAX);
        int row = (y - (int)lr.y + ph.scroll[TAB_CONTACTS].y) / (int)mui_m()->row_h;
        if(row < 0 || row >= n) return;
        rect_t rr = { lr.x + CONTACT_GUTTER, lr.y, lr.w - CONTACT_GUTTER, mui_m()->row_h };
        if(ui_contains(mui_row_trail(rr), x, (int)lr.y + (int)mui_m()->row_h / 2)){
            const tel_contact_t *k = tel_contact(idx[row]);
            if(k) place_call(k->number);
            return;
        }
        go_detail_contact(idx[row]);
        ui_redraw();
        return;
    }
    /* favourites: the tile calls, the little handset in its corner opens the contact */
    int idx[LIST_MAX];
    int n = tel_favorites(idx, LIST_MAX);
    for(int i = 0; i < n; i++){
        rect_t t = fav_tile(b, i);
        if(!ui_contains(t, x, y)) continue;
        const tel_contact_t *k = tel_contact(idx[i]);
        if(!k) return;
        if(x > (int)(t.x + t.w - 44) && y < (int)(t.y + 44)) place_call(k->number);
        else go_detail_contact(idx[i]);
        ui_redraw();
        return;
    }
}

static int p_key(int c){
    if(phone_call_wants_screen()){
        const tel_call_t *k = tel_call();
        if(k->state == TEL_INCOMING && (c == '\n' || c == '\r')){ tel_answer(); return 1; }
        if((c >= '0' && c <= '9') || c == '*' || c == '#'){ tel_dtmf((char)c); return 1; }
        if(c == 27){ tel_hangup(); return 1; }
        return 1;
    }
    if(ph.confirm){
        if(c == 27 || c == '\n' || c == '\r'){ ph.confirm = CONF_NONE; ui_redraw(); }
        return 1;
    }
    if(ph.page == PG_EDIT){
        char *f = ph.field == FLD_NAME ? ph.draft.name
                : ph.field == FLD_NUMBER ? ph.draft.number : ph.draft_addr;
        u32 cap = ph.field == FLD_NAME ? TEL_NAME_MAX
                : (ph.field == FLD_NUMBER ? TEL_NUM_MAX : (u32)sizeof ph.draft_addr);
        u32 n = ui_len(f);
        if(c == '\b' || c == 127){ if(n) f[n - 1] = 0; }
        else if(c == '\n' || c == '\r'){
            if(ph.field == NFLD - 1) save_draft();
            else ph.field++;
        }
        else if(c == 27){ ph.page = ph.draft_new ? PG_TABS : PG_DETAIL; ui_keyboard_show(0); }
        else if(c == KEY_DOWN) ph.field = (ph.field + 1) % NFLD;
        else if(c == KEY_UP)   ph.field = (ph.field + NFLD - 1) % NFLD;
        else if(c >= ' ' && c < 127 && n + 1 < cap){ f[n] = (char)c; f[n + 1] = 0; }
        /* an address only counts once all four parts are there; until then it stays unset
         * and the number itself says where the call goes */
        ph.draft.addr = parse_addr(ph.draft_addr);
        ui_redraw();
        return 1;
    }
    if(ph.tab == TAB_CONTACTS && ph.searching){
        u32 n = ui_len(ph.search);
        if(c == '\b' || c == 127){ if(n) ph.search[n - 1] = 0; }
        else if(c == 27){ ph.searching = 0; ph.search[0] = 0; ui_keyboard_show(0); }
        else if(c >= ' ' && c < 127 && n + 1 < sizeof ph.search){ ph.search[n] = (char)c; ph.search[n + 1] = 0; }
        mui_scroll_reset(&ph.scroll[TAB_CONTACTS]);
        ui_redraw();
        return 1;
    }
    if(ph.page == PG_DETAIL || ph.page == PG_SETTINGS){
        if(c == 27){ ph.page = PG_TABS; ui_redraw(); return 1; }
        return 0;
    }
    /* the keypad takes digits from a real keyboard too */
    if(ph.tab == TAB_KEYPAD){
        if((c >= '0' && c <= '9') || c == '*' || c == '#' || c == '+'){ dial_push((char)c); return 1; }
        if(c == '\b' || c == 127){ dial_pop(); return 1; }
        if((c == '\n' || c == '\r') && ph.dial[0]){ place_call(ph.dial); return 1; }
    }
    return 0;
}

static void p_scroll_px(rect_t b, int x, int y, int dy){
    (void)x; (void)y;
    mui_begin(b);
    if(phone_call_wants_screen()) return;
    if(ph.page == PG_DETAIL || ph.page == PG_SETTINGS){ mui_scroll_drag(&ph.dscroll, -dy); ui_redraw(); return; }
    if(ph.page != PG_TABS) return;
    if(ph.tab == TAB_KEYPAD) return;
    mui_scroll_drag(&ph.scroll[ph.tab], -dy);
    ui_redraw();
}
static void p_scroll(rect_t b, int x, int y, int dz){ p_scroll_px(b, x, y, -dz * 48); }

static void p_tick(void){
    const tel_call_t *k = tel_call();
    if(ph.pressed_key >= 0 && timer_ticks() - ph.pressed_at > FLASH_TICKS){
        ph.pressed_key = -1;                 /* the key that was tapped stops being lit */
        ui_redraw();
    }
    if(phone_call_wants_screen()){
        /* the duration, the meters and the state all change without a touch; the shell
         * repaints the call screen on its own clock, so this only has to keep up when the
         * app is the thing drawing it (the desktop build) */
        u32 d = tel_duration_s();
        if(d != ph.last_dur){ ph.last_dur = d; ui_redraw(); }
        (void)k;
        return;
    }
    if(notice[0] && timer_ticks() - notice_at > NOTICE_TICKS){ notice[0] = 0; ui_redraw(); }
    if(ph.page == PG_DETAIL || ph.page == PG_SETTINGS){
        if(ph.dscroll.vy){ mui_scroll_tick(&ph.dscroll); ui_redraw(); }
        return;
    }
    if(ph.page == PG_TABS && ph.tab < NTABS && ph.scroll[ph.tab].vy){
        mui_scroll_tick(&ph.scroll[ph.tab]);
        ui_redraw();
    }
}

/* Another part of the system wants the dialer on a number (a voice command, a tap on a
 * call notification): open the keypad with it typed in. */
void phone_show_number(const char *number){
    ui_copy(ph.dial, number ? number : "", sizeof ph.dial);
    ph.page = PG_TABS;
    ph.tab = TAB_KEYPAD;
    ui_redraw();
}

/* Copy and paste in the phone's text places: the keypad's number, the contact fields and the search box */
static int p_clip(int op, char *buf, u32 cap){
    char *f = 0;
    u32 fcap = 0;
    if(phone_call_wants_screen() || ph.confirm) return 0;
    if(ph.page == PG_EDIT){
        f = ph.field == FLD_NAME ? ph.draft.name : ph.field == FLD_NUMBER ? ph.draft.number : ph.draft_addr;
        fcap = ph.field == FLD_NAME ? TEL_NAME_MAX : (ph.field == FLD_NUMBER ? TEL_NUM_MAX : (u32)sizeof ph.draft_addr);
    }
    else if(ph.page == PG_TABS && ph.tab == TAB_KEYPAD){ f = ph.dial; fcap = (u32)sizeof ph.dial; }
    else if(ph.page == PG_TABS && ph.tab == TAB_CONTACTS && ph.searching){ f = ph.search; fcap = (u32)sizeof ph.search; }
    if(!f) return 0;
    if(op == CLIP_CAN_PASTE) return 1;
    u32 n = ui_len(f);
    if(!n) return 0;
    if(n > cap - 1) n = cap - 1;
    for(u32 i = 0; i < n; i++) buf[i] = f[i];
    buf[n] = 0;
    if(op == CLIP_CUT){ f[0] = 0; (void)fcap; if(ph.page == PG_EDIT) ph.draft.addr = parse_addr(ph.draft_addr); }
    return (int)n;
}

const app_t app_phone = {
    .clip = p_clip,
    .name = "Phone",
    .icon = UI_ICO_PHONE,
    .open = p_open,
    .close = p_close,
    .draw = p_draw,
    .key = p_key,
    .click = p_click,
    .tick = p_tick,
    .scroll = p_scroll,
    .scroll_px = p_scroll_px,
    .home = UI_HOME_NORMAL,
    .nochrome = 1,                 /* the Phone app draws its own bars, full screen */
};
