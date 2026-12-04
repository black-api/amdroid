/* Device facts for the About screens (include/amdroid/devinfo.h). */
#include "amdroid/devinfo.h"
#include "amdroid/ui.h"
#include "amdroid/fb.h"
#include "amdroid/blk.h"
#include "amdroid/pmm.h"
#include "amdroid/net.h"
#include "amdroid/sha256.h"
#include "string.h"

static void cpuid(u32 leaf, u32 r[4]){
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

const char *dev_cpu(void){
    static char name[49];
    if(name[0]) return name;
    u32 r[4];
    cpuid(0x80000000u, r);
    if(r[0] >= 0x80000004u){
        char raw[49];
        for(u32 i = 0; i < 3; i++){
            cpuid(0x80000002u + i, r);
            memcpy(raw + i * 16, r, 16);
        }
        raw[48] = 0;
        const char *p = raw;
        while(*p == ' ') p++;
        u32 n = 0;
        for(; *p && n < 48; p++) if(*p != ' ' || (p[1] && p[1] != ' ')) name[n++] = *p;
        name[n] = 0;
    }
    if(!name[0]) ui_copy(name, "x86-64 processor", sizeof name);
    return name;
}

/* "<mb> MB" or, from about a gigabyte up, "<gb> GB" */
static void size_text(u64 mb, char *out, u32 max){
    char n[12];
    if(mb >= 900){ ui_num((u32)((mb + 512) / 1024), n); ui_copy(out, n, max); ui_cat(out, " GB"); }
    else { ui_num((u32)mb, n); ui_copy(out, n, max); ui_cat(out, " MB"); }
}

const char *dev_memory(void){
    static char s[16];
    size_text((pmm_total_pages() * 4096) >> 20, s, sizeof s);
    return s;
}

const char *dev_storage(void){
    static char s[16];
    u64 sectors = 0;
    for(int i = 0; i < blk_count(); i++){ blkdev_t *d = blk_get(i); if(d) sectors += d->sectors; }
    if(!sectors) return "No disk";
    size_text(sectors >> 11, s, sizeof s);
    return s;
}

const char *dev_screen(void){
    static char s[24];
    char n[12];
    ui_num(fb_width(), n); ui_copy(s, n, sizeof s);
    ui_cat(s, " x ");
    ui_num(fb_height(), n); ui_cat(s, n);
    return s;
}

const char *dev_id(void){
    static char id[16];
    if(id[0]) return id;
    u8 mac[6] = { 0 }, h[32];
    u32 ip, gw;
    net_info(&ip, &gw, mac);
    int has = 0;
    for(int i = 0; i < 6; i++) has |= mac[i];
    char seed[80] = "am-droid device ";
    u32 n = (u32)strlen(seed);
    if(has){ memcpy(seed + n, mac, 6); n += 6; }
    else { const char *c = dev_cpu(); u32 l = (u32)strlen(c); if(l > 48) l = 48; memcpy(seed + n, c, l); n += l; }
    sha256(seed, n, h);
    static const char hx[] = "0123456789ABCDEF";
    u32 k = 0;
    for(int i = 0; i < 6; i++){
        id[k++] = hx[h[i] >> 4];
        id[k++] = hx[h[i] & 15];
        if(i == 1 || i == 3) id[k++] = '-';
    }
    id[k] = 0;
    return id;
}
