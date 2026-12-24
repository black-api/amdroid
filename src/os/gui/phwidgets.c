/* The phone's home screen widgets and the weather (see include/amdroid/phwidgets.h). */
#include "amdroid/phwidgets.h"
#include "gui_internal.h"
#include "amdroid/fetch.h"
#include "amdroid/net.h"
#include "amdroid/rtc.h"
#include "amdroid/netclock.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/timer.h"
#include "string.h"

#define CFG        "PHWID.CFG"
#define FRESH      (30u * 60 * 100)     /* a forecast is asked for again after 30 minutes */
#define RETRY      (5u * 60 * 100)
#define NDAY       5

static u32 mask = 1u << PHW_WEATHER;
static char city[48], lat[16], lon[16];
static int loaded = 0, version = 0;
static struct {
    int have, temp, code, n;
    struct { int wd, code, hi; } day[NDAY];
} wx;
static const char *status = "";
static int want = 0;                    /* ticks until a fetch that was asked for */
static u64 next_at = 0;
static char note[240];
static u64 note_at = 0;

/* ---- the settings file: mask, city, latitude, longitude, a line each ---- */
static void load(void){
    if(loaded || !fat32_ready()) return;
    loaded = 1;
    char s[128];
    u32 n = 0;
    if(fat32_read_path(CFG, s, sizeof s - 1, &n) != 0) return;
    if(n > sizeof s - 1) n = sizeof s - 1;
    s[n] = 0;
    char *line[4] = { s, "", "", "" };
    for(u32 i = 0, k = 1; i < n; i++) if(s[i] == '\n'){ s[i] = 0; if(k < 4) line[k++] = s + i + 1; }
    u32 m = 0;
    for(const char *p = line[0]; *p >= '0' && *p <= '9'; p++) m = m * 10 + (u32)(*p - '0');
    mask = m & ((1u << PHW_N) - 1);
    ui_copy(city, line[1], sizeof city);
    ui_copy(lat, line[2], sizeof lat);
    ui_copy(lon, line[3], sizeof lon);
}

static void save(void){
    if(!fat32_ready()) return;          /* no disk: until the restart */
    char s[128], num[12];
    ui_num(mask, num);
    ui_copy(s, num, sizeof s); ui_cat(s, "\n");
    ui_cat(s, city); ui_cat(s, "\n"); ui_cat(s, lat); ui_cat(s, "\n"); ui_cat(s, lon); ui_cat(s, "\n");
    fat32_write_path(CFG, s, ui_len(s));
}

u32 phw_mask(void){ load(); return mask; }
void phw_toggle(int w){ load(); mask ^= 1u << w; version++; save(); gui_damage_all(); }
const char *phw_name(int w){
    static const char *names[PHW_N] = { "Weather", "Clock", "Calendar", "System", "Network", "Notes" };
    return names[w];
}
void phw_span(int w, int *cols, int *rows){
    *cols = 2;
    *rows = (w == PHW_WEATHER || w == PHW_CALENDAR) ? 2 : 1;
}

const char *wx_city(void){ load(); return city; }
const char *wx_status(void){ return status; }

void wx_set_city(const char *name){
    load();
    while(*name == ' ') name++;
    ui_copy(city, name, sizeof city);
    lat[0] = lon[0] = 0;
    wx.have = 0;
    version++;
    save();
    status = city[0] ? "Getting the weather..." : "";
    want = city[0] ? 3 : 0;
    gui_damage_all();
}

void wx_refresh(void){
    if(!wx_city()[0]) return;
    status = "Getting the weather...";
    want = 3;
    gui_damage_all();
}

/* ---- just enough JSON reading ---- */
static const char *after(const char *s, const char *key){
    if(!s) return 0;
    u32 n = ui_len(key);
    for(; *s; s++){
        u32 i = 0;
        while(i < n && s[i] == key[i]) i++;
        if(i == n) return s + n;
    }
    return 0;
}
/* a number, rounded to a whole one */
static int number(const char **p){
    const char *s = *p;
    int neg = 0, v = 0;
    while(*s == ' ' || *s == ',' || *s == '[') s++;
    if(*s == '-'){ neg = 1; s++; }
    while(*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    if(*s == '.'){
        s++;
        if(*s >= '5' && *s <= '9') v++;
        while(*s >= '0' && *s <= '9') s++;
    }
    *p = s;
    return neg ? -v : v;
}
static void copy_number(char *out, u32 max, const char *p){
    u32 n = 0;
    while(p && n + 1 < max && (*p == '-' || *p == '.' || (*p >= '0' && *p <= '9'))) out[n++] = *p++;
    out[n] = 0;
}
static int weekday(int y, int m, int d){
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if(m < 1 || m > 12) return 0;
    if(m < 3) y--;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

/* the answer as a string the caller frees, or 0 with the reason in status */
static char *get(const char *url){
    u8 *data = 0;
    u32 len = 0;
    const char *why = net_fetch(url, &data, &len, 16384);
    if(why){ status = why; return 0; }
    char *s = kmalloc(len + 1);
    if(s){ memcpy(s, data, len); s[len] = 0; }
    else status = "not enough memory";
    kfree(data);
    return s;
}

static int find_city(void){
    static char url[320];
    ui_copy(url, "https://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=", sizeof url);
    static const char hx[] = "0123456789ABCDEF";
    u32 n = ui_len(url);
    for(const char *p = city; *p && n + 4 < sizeof url; p++){
        u8 c = (u8)*p;
        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) url[n++] = (char)c;
        else { url[n++] = '%'; url[n++] = hx[c >> 4]; url[n++] = hx[c & 15]; }
    }
    url[n] = 0;
    char *s = get(url);
    if(!s) return -1;
    const char *r = after(s, "\"results\":[");
    copy_number(lat, sizeof lat, after(r, "\"latitude\":"));
    copy_number(lon, sizeof lon, after(r, "\"longitude\":"));
    kfree(s);
    if(!lat[0] || !lon[0]){ status = "no city with that name was found"; return -1; }
    save();
    return 0;
}

static void fetch(void){
    if(!net_up()){ status = "there is no network"; return; }
    if((!lat[0] || !lon[0]) && find_city() != 0) return;
    static char url[320];
    ui_copy(url, "https://api.open-meteo.com/v1/forecast?latitude=", sizeof url);
    ui_cat(url, lat); ui_cat(url, "&longitude="); ui_cat(url, lon);
    ui_cat(url, "&current=temperature_2m,weather_code&daily=weather_code,temperature_2m_max&timezone=auto&forecast_days=5");
    char *s = get(url);
    if(!s) return;
    const char *cur = after(s, "\"current\":{"), *daily = after(s, "\"daily\":{");
    const char *t = after(cur, "\"temperature_2m\":"), *c = after(cur, "\"weather_code\":");
    const char *days = after(daily, "\"time\":["), *codes = after(daily, "\"weather_code\":["), *his = after(daily, "\"temperature_2m_max\":[");
    if(!t || !c || !days || !codes || !his){ status = "the weather answer was not understood"; kfree(s); return; }
    wx.temp = number(&t);
    wx.code = number(&c);
    for(wx.n = 0; wx.n < NDAY; wx.n++){
        while(*days == ' ' || *days == ',') days++;
        if(*days != '"') break;
        const char *p = days + 1;
        int y = number(&p); if(*p == '-') p++;
        int m = number(&p); if(*p == '-') p++;
        int d = number(&p);
        while(*p && *p != '"') p++;
        days = *p ? p + 1 : p;
        wx.day[wx.n].wd = weekday(y, m, d);
        wx.day[wx.n].code = number(&codes);
        wx.day[wx.n].hi = number(&his);
    }
    kfree(s);
    wx.have = 1;
    status = "Updated.";
}

void phw_tick(u64 now, int idle){
    load();
    int go = 0;
    if(want){ if(--want == 0) go = 1; }
    else if(idle && city[0] && (mask & (1u << PHW_WEATHER)) && net_up() && now > 300 && now >= next_at) go = 1;
    if(!go) return;
    fetch();
    next_at = timer_ticks() + (wx.have ? FRESH : RETRY);
    version++;
    gui_damage_all();
}

/* ---- drawing ---- */
static const char *WD[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };

static void cloud(int x, int y, int s, u32 c){          /* s: half the width */
    ui_disc(x - s / 3, y, s / 2, c);
    ui_disc(x + s / 5, y - s / 4, s * 3 / 5, c);
    ui_disc(x + s / 2, y + s / 12, s * 2 / 5, c);
    ui_rrect((u32)(x - s * 5 / 6), (u32)y, (u32)(s * 7 / 4), (u32)(s / 2), (u32)(s / 4), c);
}
static void sun(int x, int y, int r){
    ui_disc(x, y, r, 0xFFD23F);
    int a = r + r / 3, b = r + r * 3 / 4, d = a * 7 / 10, e = b * 7 / 10, t = r > 8 ? 3 : 2;
    ui_line(x, y - b, x, y - a, t, 0xFFD23F); ui_line(x, y + a, x, y + b, t, 0xFFD23F);
    ui_line(x - b, y, x - a, y, t, 0xFFD23F); ui_line(x + a, y, x + b, y, t, 0xFFD23F);
    ui_line(x - e, y - e, x - d, y - d, t, 0xFFD23F); ui_line(x + d, y + d, x + e, y + e, t, 0xFFD23F);
    ui_line(x + d, y - d, x + e, y - e, t, 0xFFD23F); ui_line(x - e, y + e, x - d, y + d, t, 0xFFD23F);
}
/* WMO weather codes, as Open-Meteo gives them */
static void sky(int code, int x, int y, int s){
    if(code == 0) sun(x, y, s / 2);
    else if(code <= 2){ sun(x + s / 3, y - s / 3, s / 3); cloud(x - s / 8, y + s / 8, s * 3 / 4, 0xE6ECF2); }
    else if(code == 45 || code == 48)
        for(int i = -1; i <= 1; i++) ui_line(x - s * 3 / 4, y + i * s / 3, x + s * 3 / 4, y + i * s / 3, 3, 0xC9D4DC);
    else {
        cloud(x, y - s / 5, s * 3 / 4, code == 3 ? 0xD5DEE6 : 0xAFBECB);
        int snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
        if(code >= 95) ui_line(x + 2, y + s / 6, x - 3, y + s * 2 / 3, 4, 0xFFD23F);
        else if(code >= 51) for(int i = -1; i <= 1; i++){
            if(snow) ui_disc(x + i * s / 3, y + s / 2, 2, 0xFFFFFF);
            else ui_line(x + i * s / 3 + 3, y + s / 3, x + i * s / 3 - 1, y + s * 2 / 3, 2, 0x6EC3FF);
        }
    }
}

static void back(rect_t r){
    if(!ui_glass_panel(r.x, r.y, r.w, r.h, 26)) ui_rrect(r.x, r.y, r.w, r.h, 26, 0x1B252D);
}

/* a temperature with a small ring for the degree sign (the font is plain ASCII) */
static u32 degrees(u32 x, u32 y, int t, u32 scale, u32 c){
    char s[8], n[12];
    s[0] = 0;
    if(t < 0) ui_copy(s, "-", sizeof s);
    ui_num((u32)(t < 0 ? -t : t), n);
    ui_cat(s, n);
    ui_text(x, y, s, c, scale);
    u32 w = ui_text_w(s, scale);
    int r = scale > 2 ? 5 : 3;
    ui_disc((int)(x + w) + r + 1, (int)y + r + 2, r, c);
    ui_disc((int)(x + w) + r + 1, (int)y + r + 2, r - 2, 0x1B252D);
    return w + (u32)(2 * r) + 3;
}

static void draw_weather(rect_t r){
    back(r);
    if(!city[0]){
        sky(2, (int)(r.x + r.w / 2), (int)r.y + 60, 34);
        const char *a = "Weather", *b = "Tap to choose your city";
        ui_text(r.x + (r.w - ui_text_w(a, 2)) / 2, r.y + 112, a, C_TEXT, 2);
        ui_text(r.x + (r.w - ui_text_w(b, 1)) / 2, r.y + 150, b, C_MUTED, 1);
        return;
    }
    char name[28];
    ui_copy(name, city, (r.w - 36) / 8 < sizeof name ? (r.w - 36) / 8 : sizeof name);
    ui_text(r.x + 18, r.y + 14, name, C_TEXT, 1);
    if(!wx.have){
        sky(3, (int)(r.x + r.w / 2), (int)r.y + 80, 34);
        char s[40];
        ui_copy(s, status[0] ? status : "Waiting for the network", (r.w - 28) / 8 < sizeof s ? (r.w - 28) / 8 : sizeof s);
        ui_text(r.x + (r.w - ui_text_w(s, 1)) / 2, r.y + 140, s, C_MUTED, 1);
        return;
    }
    sky(wx.code, (int)r.x + 52, (int)r.y + 68, 30);
    degrees(r.x + 108, r.y + 44, wx.temp, 5, C_TEXT);
    int n = wx.n < 4 ? wx.n : 4;
    u32 cw = (r.w - 16) / 4;
    for(int i = 0; i < n; i++){
        u32 cx = r.x + 8 + (u32)i * cw + cw / 2;
        ui_text(cx - 12, r.y + r.h - 78, WD[wx.day[i].wd], C_MUTED, 1);
        sky(wx.day[i].code, (int)cx, (int)(r.y + r.h) - 44, 14);
        char t[8];
        ui_num((u32)(wx.day[i].hi < 0 ? -wx.day[i].hi : wx.day[i].hi), t);
        degrees(cx - (ui_text_w(t, 1) + 9) / 2, r.y + r.h - 24, wx.day[i].hi, 1, C_TEXT);
    }
}

static int days_in(int y, int m){
    static const int d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if(m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return d[m - 1];
}

static void draw_calendar(rect_t r){
    static const char *MN[12] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                  "September", "October", "November", "December" };
    static const char *DN[7] = { "Su", "Mo", "Tu", "We", "Th", "Fr", "Sa" };
    rtc_time_t t; clock_display_time(&t);
    if(t.month < 1 || t.month > 12) t.month = 1;
    back(r);
    char title[24], n[12];
    ui_copy(title, MN[t.month - 1], sizeof title); ui_cat(title, " "); ui_num(t.year, n); ui_cat(title, n);
    ui_text(r.x + 18, r.y + 12, title, ui_accent(), 1);
    u32 cw = (r.w - 20) / 7;
    int first = weekday(t.year, t.month, 1), dim = days_in(t.year, t.month);
    int rows = (first + dim + 6) / 7;
    u32 rh = (r.h - 62) / (u32)rows;
    for(int i = 0; i < 7; i++) ui_text(r.x + 10 + (u32)i * cw + (cw - 16) / 2, r.y + 36, DN[i], C_DIM, 1);
    for(int d = 1; d <= dim; d++){
        int idx = first + d - 1;
        u32 cx = r.x + 10 + (u32)(idx % 7) * cw + cw / 2, cy = r.y + 58 + (u32)(idx / 7) * rh + rh / 2;
        char ds[4]; ui_num((u32)d, ds);
        u32 tw = ui_text_w(ds, 1);
        if(d == t.day){ ui_disc((int)cx, (int)cy, 12, ui_accent()); ui_text(cx - tw / 2, cy - 8, ds, 0x0B0F12, 1); }
        else ui_text(cx - tw / 2, cy - 8, ds, C_TEXT, 1);
    }
}

static void meter(u32 x, u32 y, u32 w, u32 pct, u32 col){
    ui_rrect(x, y, w, 10, 5, 0x34414B);
    u32 f = w * (pct > 100 ? 100 : pct) / 100;
    if(f) ui_rrect(x, y, f < 10 ? 10 : f, 10, 5, col);
}

static void notes_read(void){
    if(note_at && timer_ticks() - note_at < 3000) return;
    note_at = timer_ticks() + 1;
    u32 n = 0;
    if(!fat32_ready() || fat32_read_path("NOTES.MD", note, sizeof note - 1, &n) != 0) n = 0;
    if(n > sizeof note - 1) n = sizeof note - 1;
    note[n] = 0;
}

void phw_draw(int w, rect_t r){
    load();
    if(w == PHW_WEATHER){ draw_weather(r); return; }
    if(w == PHW_CALENDAR){ draw_calendar(r); return; }
    back(r);
    if(w == PHW_CLOCK){
        char c[8], d[32];
        ui_clock(c);
        ui_date_text(d, sizeof d);
        ui_text(r.x + 20, r.y + 14, c, C_TEXT, 4);
        ui_text(r.x + 22, r.y + r.h - 26, d, C_MUTED, 1);
    } else if(w == PHW_SYSTEM){
        char s[24], n[12];
        u32 cpu = tb_cpu_tenths() / 10, ram = tb_ram_pct();
        ui_num(cpu, n); ui_copy(s, "CPU ", sizeof s); ui_cat(s, n); ui_cat(s, "%");
        ui_text(r.x + 18, r.y + 14, s, C_TEXT, 1);
        meter(r.x + 18, r.y + 34, r.w - 36, cpu, ui_accent());
        ui_num(ram, n); ui_copy(s, "Memory ", sizeof s); ui_cat(s, n); ui_cat(s, "%");
        ui_text(r.x + 18, r.y + 54, s, C_TEXT, 1);
        meter(r.x + 18, r.y + 74, r.w - 36, ram, C_GOOD);
    } else if(w == PHW_NETWORK){
        ui_text(r.x + 18, r.y + 14, "Network", C_MUTED, 1);
        ui_disc((int)r.x + 24, (int)r.y + 46, 6, net_up() ? C_GOOD : C_WARN);
        ui_text(r.x + 38, r.y + 38, net_up() ? "Connected" : "Not connected", C_TEXT, 1);
        if(net_up()){
            u32 ip = 0, gw = 0; u8 mac[6];
            char s[24];
            net_info(&ip, &gw, mac);
            ui_ip(s, ip);
            ui_text(r.x + 18, r.y + 66, s, C_MUTED, 1);
        }
    } else if(w == PHW_NOTES){
        notes_read();
        ui_text(r.x + 18, r.y + 12, "Notes", ui_accent(), 1);
        const char *p = note;
        u32 fit = (r.w - 36) / 8;
        int line = 0;
        while(*p && line < 3){
            while(*p == '#' || *p == '*' || *p == ' ' || *p == '\n' || *p == '\r') p++;
            char s[48]; u32 n = 0;
            while(*p && *p != '\n'){ if(*p != '\r' && n < fit && n + 1 < sizeof s) s[n++] = *p; p++; }
            s[n] = 0;
            if(n){ ui_text(r.x + 18, r.y + 34 + (u32)line * 20, s, line ? C_MUTED : C_TEXT, 1); line++; }
        }
        if(!line) ui_text(r.x + 18, r.y + 42, "Nothing written yet", C_MUTED, 1);
    }
}

u32 phw_sig(void){
    load();
    char c[8];
    ui_clock(c);
    u32 s = (u32)version * 131u + mask * 7u + (u32)c[4] + ((u32)c[3] << 8) + ((u32)c[1] << 16) + (u32)net_up() * 977u;
    if(mask & (1u << PHW_SYSTEM)) s += (u32)(timer_ticks() / 200) * 31u;
    if(mask & (1u << PHW_NOTES)) s += (u32)(timer_ticks() / 3000) * 13u;
    return s;
}
