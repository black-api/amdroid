/* Network: the address details of the network card, and a ping test to the gateway. */
#include "amdroid/ui.h"
#include "amdroid/net.h"
#include "amdroid/nic.h"
#include "amdroid/wireless.h"
#include "amdroid/wifidrv.h"
#include "amdroid/wifi.h"

static char ping_result[48] = "";
static int ping_ok = 0;

static rect_t ping_btn(rect_t b){ return (rect_t){ b.x, b.y + 5 * 40 + 20, 260, 44 }; }

/* Wi-Fi and Bluetooth: what was found, and whether there is a driver for it */
static void wireless_rows(rect_t b, u32 y){
    const char *w = wireless_wifi(), *t = wireless_bt();
    char line[160], state[200];                                       /* the summary is under 160 characters, so there is room for the tail */
    ui_text(b.x, y, "Wi-Fi", C_MUTED, UI_SCALE);
    int ws = wifidrv_state();
    state[0] = 0;
    if(w[0]){
        /* "Intel Centrino Ultimate-N 6300 (8086:422b): driver ready": the chip on one line, how it is on the next (the window is narrow) */
        ui_copy(line, wifidrv_summary(), sizeof line);
        for(int i = 0; line[i]; i++)
            if(line[i] == ':' && line[i + 1] == ' '){ line[i] = 0; ui_copy(state, line + i + 2, sizeof state); break; }
        if(ws >= WD_READY) ui_cat(state, ws >= WD_RUNNING ? " - on (Settings > Network)" : " - off (Settings > Network)");
    }
    else ui_copy(line, "No Wi-Fi card found", sizeof line);
    u32 col = w[0] ? (ws >= WD_READY ? C_DIM : C_WARN) : C_DIM;
    ui_text(b.x + 200, y, line, col, 1);
    if(state[0]) ui_text(b.x + 200, y + 16, state, col, 1);
    y += 40;
    ui_text(b.x, y, "Bluetooth", C_MUTED, UI_SCALE);
    if(t[0]){ ui_copy(line, t, sizeof line); ui_cat(line, " - no driver yet"); }
    else ui_copy(line, "No Bluetooth adapter found", sizeof line);
    ui_text(b.x + 200, y, line, t[0] ? C_WARN : C_DIM, 1);
}

static void ping_gateway(void){
    u32 ip = 0, gw = 0; u8 mac[6];
    if(!net_up()){
        ui_copy(ping_result, "Network is down", sizeof ping_result);
        ping_ok = 0;
        return;
    }
    net_info(&ip, &gw, mac);
    u32 rtt = 0;
    if(net_ping(gw, 1000, &rtt) == 0){
        char n[12] = "", m[48] = "Reply in ";
        ui_num(rtt, n);
        ui_cat(m, n); ui_cat(m, " ms");
        ui_copy(ping_result, m, sizeof ping_result);
        ping_ok = 1;
    } else {
        ui_copy(ping_result, "No reply from the gateway", sizeof ping_result);
        ping_ok = 0;
    }
}

static void row(rect_t b, int i, const char *label, const char *value, u32 col){
    u32 y = b.y + (u32)i * 40;
    ui_text(b.x, y, label, C_MUTED, UI_SCALE);
    ui_text(b.x + 200, y, value, col, UI_SCALE);
}

static void n_draw(rect_t b, int focused){
    (void)focused;
    if(!net_up()){
        nic_t *card = nic_get();
        int wst = wifi_state();
        ui_text(b.x, b.y, "Not connected to a network.", C_WARN, UI_SCALE);
        if(wst == WS_UP || wst == WS_JOINING) ui_text(b.x, b.y + 30, "Wi-Fi is connected, waiting for an address from the router...", C_DIM, 1);
        else if(!card && wst < WS_READY) ui_text(b.x, b.y + 30, wst == WS_OFF ? "Switch Wi-Fi on in Settings > Network." : "No network card found.", C_DIM, 1);
        else if(!card) ui_text(b.x, b.y + 30, "Join a Wi-Fi network in Settings > Network.", C_DIM, 1);
        else if(card->link && !card->link()) ui_text(b.x, b.y + 30, wst >= WS_READY ? "Plug in the cable, or join a Wi-Fi network in Settings > Network." : "Plug in the network cable: the address comes by itself.", C_DIM, 1);
        else ui_text(b.x, b.y + 30, "Connected, waiting for an address from the network...", C_DIM, 1);
        wireless_rows(b, b.y + 60);
        return;
    }
    u32 ip = 0, gw = 0; u8 mac[6];
    net_info(&ip, &gw, mac);
    u32 dns = net_dns();

    char a[24], g[24], d[24], m[24] = "";
    ui_ip(a, ip); ui_ip(g, gw); ui_ip(d, dns);
    const char *hex = "0123456789abcdef";
    for(int i = 0; i < 6; i++){
        int p = (int)ui_len(m);
        m[p] = hex[mac[i] >> 4];
        m[p + 1] = hex[mac[i] & 15];
        m[p + 2] = i < 5 ? ':' : 0;
        if(i == 5) m[p + 2] = 0;
    }

    row(b, 0, "Status", "Connected", C_GOOD);
    row(b, 1, "Address", a, C_TEXT);
    row(b, 2, "Gateway", g, C_TEXT);
    row(b, 3, "DNS", d, C_TEXT);
    row(b, 4, "MAC address", m, C_TEXT);

    rect_t pb = ping_btn(b);
    ui_rrect(pb.x, pb.y, pb.w, pb.h, 10, ui_accent());
    ui_text(pb.x + (pb.w - ui_text_w("Ping gateway", UI_SCALE)) / 2, pb.y + (pb.h - UI_CH) / 2, "Ping gateway", C_BAR, UI_SCALE);
    if(ping_result[0])
        ui_text(pb.x + pb.w + 20, pb.y + (pb.h - UI_CH) / 2, ping_result, ping_ok ? C_GOOD : C_WARN, UI_SCALE);
    wireless_rows(b, pb.y + pb.h + 30);
}

static void n_click(rect_t b, int x, int y){
    if(ui_contains(ping_btn(b), x, y)) ping_gateway();
}

const app_t app_network = {
    .name = "Network",
    .home = UI_HOME_HIDDEN,        /* lives inside Settings, not on the home grid */
    .icon = UI_ICO_NET,
    .open = NULL,
    .close = NULL,
    .draw = n_draw,
    .key = NULL,
    .click = n_click,
};
