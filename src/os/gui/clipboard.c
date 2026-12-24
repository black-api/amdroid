/* The clipboard (see include/amdroid/clipboard.h). Held in memory only: a restart empties it,
 * on purpose, because people copy passwords and recovery codes. */
#include "amdroid/clipboard.h"
#include "string.h"

static char items[CLIP_KEEP][CLIP_MAX + 1];
static int n_items = 0;

int clip_count(void){ return n_items; }
const char *clip_get(int i){ return i >= 0 && i < n_items ? items[i] : ""; }

void clip_remove(int i){
    if(i < 0 || i >= n_items) return;
    for(int k = i; k + 1 < n_items; k++) memcpy(items[k], items[k + 1], CLIP_MAX + 1);
    n_items--;
    items[n_items][0] = 0;
}

void clip_use(int i){
    if(i <= 0 || i >= n_items) return;
    static char t[CLIP_MAX + 1];
    memcpy(t, items[i], CLIP_MAX + 1);
    for(int k = i; k > 0; k--) memcpy(items[k], items[k - 1], CLIP_MAX + 1);
    memcpy(items[0], t, CLIP_MAX + 1);
}

void clip_set(const char *text, u32 len){
    if(!text) return;
    static char t[CLIP_MAX + 1];
    u32 n = 0;
    for(u32 i = 0; i < len && text[i] && n < CLIP_MAX; i++){
        char c = text[i];
        if(c == '\r') continue;
        if(c == '\n' || (c >= 32 && c < 127)) t[n++] = c;
    }
    t[n] = 0;
    if(!n) return;
    for(int i = 0; i < n_items; i++) if(!strcmp(items[i], t)){ clip_use(i); return; }
    if(n_items == CLIP_KEEP) n_items--;
    for(int k = n_items; k > 0; k--) memcpy(items[k], items[k - 1], CLIP_MAX + 1);
    memcpy(items[0], t, n + 1);
    n_items++;
}

void clip_clear(void){
    for(int i = 0; i < CLIP_KEEP; i++) items[i][0] = 0;
    n_items = 0;
}
