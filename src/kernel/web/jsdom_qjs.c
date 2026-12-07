/* jsdom_qjs.c — the browser's script side, on the vendored quickjs-ng engine.
 *
 * This is the QuickJS backend for the DOM (the default; the hand-written js.c engine is
 * the JS_ENGINE=legacy backend, with jsdom.c). It exposes the exact same contract the
 * rest of the engine calls — web_dispatch, web_click, web_tick, web_take_navigation,
 * web_set_cookies, dom_run_scripts, dom_reset, the fetch()/media hooks, and so on — so
 * html.c, layout.c and husser.c are unchanged. The browser APIs written in JavaScript
 * (browser_api.inc, media_api_js.inc, youtube_reader.inc) are reused verbatim; QuickJS
 * supplies the standard library that jslib.inc used to.
 *
 * Model: one JSRuntime/JSContext per page, built in dom_run_scripts and torn down in
 * dom_reset (and in js_release when the browser closes). DOM nodes (wnode_t) are wrapped
 * lazily and cached in node->jsobj as an index into a roots array that keeps them alive
 * for the page; QuickJS owns all GC. Element properties resolve through C getters/setters
 * on two shared prototypes (one chaining to HTMLElement.prototype, one to
 * HTMLVideoElement.prototype); el.style uses an exotic class for arbitrary CSS names. */
#include "quickjs.h"
#include "amdroid/web.h"
#include "web_internal.h"
#include "amdroid/timer.h"
#include "amdroid/heap.h"
#include "amdroid/husser_proto.h"
#include <string.h>

#define eq(a,b) (strcmp((a),(b)) == 0)

/* ---- engine state ---- */
static JSRuntime *rt = NULL;
static JSContext *ctx = NULL;
static JSValue g_global, g_document, g_roots;         /* per-page, freed on reset */
static wnode_t *cur_script = NULL;                    /* the <script> running right now (document.currentScript) */
static JSValue g_elem_proto, g_elem_proto_video;
static u32 g_nroots = 0;
static u32 g_heap_bytes = 8u << 20;

static JSClassID dom_class_id, style_class_id, ptr_class_id;

static int dirty = 0;
static int g_prevented = 0;
static char js_err[160] = "";
static char last_log[1024];
static char page_url[1024] = "about:blank";

void dom_mark_dirty(void){ dirty = 1; }
int  web_dirty(void){ return dirty; }
void web_clear_dirty(void){ dirty = 0; }
const char *web_js_error(void){ return js_err; }
const char *web_console(void){ return last_log; }
int  web_take_prevented(void){ int r = g_prevented; g_prevented = 0; return r; }

void web_set_url(const char *url){
    u32 k = 0;
    while(url[k] && k + 1 < sizeof page_url){ page_url[k] = url[k]; k++; }
    page_url[k] = 0;
}
const char *web_page_url(void){ return page_url; }

/* js.c API kept for the shared engine files and husser.c */
void js_gc_root(void *p, u32 n){ (void)p; (void)n; }   /* QuickJS roots via g_roots */
void js_set_heap_size(u32 bytes){ g_heap_bytes = bytes; }

/* ---- small helpers ---- */
static const char *cstr(JSValueConst v){ return JS_ToCString(ctx, v); }   /* free with JS_FreeCString */
static JSValue jstr(const char *s){ return JS_NewString(ctx, s ? s : ""); }
static double jnum_arg(int argc, JSValueConst *argv, int i){
    double d = 0; if(i < argc) JS_ToFloat64(ctx, &d, argv[i]); return d;
}
static wnode_t *node_of(JSValueConst v){ return (wnode_t *)JS_GetOpaque(v, dom_class_id); }

/* ---- forward decls ---- */
static JSValue wrap(wnode_t *n);
static void request_nav(const char *url);

/* ---- text / tree helpers ---- */
static void text_of(wnode_t *n, char *out, u32 cap, u32 *len){
    if(n->text){
        for(u32 i = 0; i < n->tlen && *len + 1 < cap; i++) out[(*len)++] = n->txt[i];
        out[*len] = 0;
        return;
    }
    for(wnode_t *c = n->first; c; c = c->next) text_of(c, out, cap, len);
}
static wnode_t *find_id(wnode_t *n, const char *id){
    if(!n->text && n->id && eq(n->id, id)) return n;
    for(wnode_t *c = n->first; c; c = c->next){ wnode_t *r = find_id(c, id); if(r) return r; }
    return NULL;
}
static wnode_t *find_tag(wnode_t *n, const char *tag){
    if(!n->text && eq(n->tag, tag)) return n;
    for(wnode_t *c = n->first; c; c = c->next){ wnode_t *r = find_tag(c, tag); if(r) return r; }
    return NULL;
}
static void clear_children(wnode_t *n){ n->first = n->last = NULL; }
static void add_text_child(wnode_t *n, const char *s){
    wnode_t *t = web_new_node();
    if(!t) return;
    u32 len = (u32)strlen(s);
    t->text = 1;
    t->txt = kmalloc(len + 1);
    if(!t->txt) return;
    memcpy(t->txt, s, len + 1);
    t->tlen = len;
    t->parent = n;
    if(!n->first) n->first = t; else n->last->next = t;
    n->last = t;
}
static void unlink_child(wnode_t *p, wnode_t *c){
    wnode_t *prev = NULL;
    for(wnode_t *x = p->first; x; prev = x, x = x->next){
        if(x != c) continue;
        if(prev) prev->next = x->next; else p->first = x->next;
        if(p->last == x) p->last = prev;
        x->next = NULL; x->parent = NULL; dirty = 1;
        return;
    }
}
static void fix_last(wnode_t *p){
    if(!p->first){ p->last = NULL; return; }
    if(!p->last || p->last->next || p->last->parent != p){
        wnode_t *x = p->first;
        for(int g = 0; x->next && g < 1000000; g++) x = x->next;
        p->last = x;
    }
}
static void set_src(wnode_t *n, const char *v){
    wnode_attr_set(n, "src", v, (u32)strlen(v));
    if(eq(n->tag, "img") && v[0]) n->img = img_register(v) + 1;
    dirty = 1;
}

/* ---- element property getters / setters (magic-dispatched) ---- */
enum {
    EG_TEXTCONTENT, EG_INNERHTML, EG_INNERTEXT, EG_ID, EG_CLASSNAME, EG_VALUE, EG_TAGNAME,
    EG_NODENAME, EG_NODETYPE, EG_SRC, EG_HREF, EG_STYLE, EG_CLASSLIST, EG_PARENT, EG_PARENTEL,
    EG_CHILDREN, EG_CHILDNODES, EG_FIRSTCHILD, EG_LASTCHILD, EG_NEXTSIB, EG_PREVSIB, EG_PREVEL,
    EG_NEXTEL, EG_FIRSTEL, EG_LASTEL, EG_CHILDCOUNT, EG_OWNERDOC, EG_LOCALNAME
};
enum { ES_TEXTCONTENT, ES_INNERHTML, ES_INNERTEXT, ES_ID, ES_CLASSNAME, ES_VALUE, ES_STYLE, ES_SRC };

static JSValue class_list(wnode_t *n);

static JSValue elem_get(JSContext *c, JSValueConst self, int magic){
    (void)c;
    wnode_t *n = node_of(self);
    if(!n) return JS_UNDEFINED;
    static char buf[4096];
    u32 len;
    switch(magic){
    case EG_TEXTCONTENT: case EG_INNERTEXT: case EG_INNERHTML:
        len = 0; text_of(n, buf, sizeof buf, &len); return jstr(buf);
    case EG_ID:        return jstr(n->id ? n->id : "");
    case EG_CLASSNAME: return jstr(n->cls ? n->cls : "");
    case EG_VALUE:     return jstr(n->value ? n->value : "");
    case EG_HREF:      return jstr(n->href ? n->href : "");
    case EG_LOCALNAME: return jstr(n->tag);
    case EG_SRC: { const char *v = wnode_attr_get(n, "src"); return jstr(v ? v : ""); }
    case EG_TAGNAME: case EG_NODENAME: {
        if(n->text) return jstr("#text");
        static char up[16]; u32 k = 0;
        for(; n->tag[k] && k + 1 < sizeof up; k++) up[k] = (n->tag[k] >= 'a' && n->tag[k] <= 'z') ? (char)(n->tag[k] - 32) : n->tag[k];
        up[k] = 0; return jstr(up);
    }
    case EG_NODETYPE:  return JS_NewInt32(ctx, n->text ? 3 : 1);
    case EG_STYLE: { JSValue st = JS_NewObjectClass(ctx, style_class_id); JS_SetOpaque(st, n); return st; }
    case EG_CLASSLIST: return class_list(n);
    case EG_OWNERDOC:  return JS_DupValue(ctx, g_document);
    case EG_PARENT: case EG_PARENTEL: return n->parent ? wrap(n->parent) : JS_NULL;
    case EG_CHILDREN: case EG_CHILDNODES: {
        JSValue a = JS_NewArray(ctx); u32 k = 0;
        for(wnode_t *ch = n->first; ch; ch = ch->next)
            if(!ch->text || magic == EG_CHILDNODES) JS_SetPropertyUint32(ctx, a, k++, wrap(ch));
        return a;
    }
    case EG_FIRSTCHILD: return n->first ? wrap(n->first) : JS_NULL;
    case EG_LASTCHILD:  return n->last ? wrap(n->last) : JS_NULL;
    case EG_NEXTSIB:    return n->next ? wrap(n->next) : JS_NULL;
    case EG_PREVSIB: {
        wnode_t *prev = NULL;
        for(wnode_t *ch = n->parent ? n->parent->first : NULL; ch && ch != n; ch = ch->next) prev = ch;
        return prev ? wrap(prev) : JS_NULL;
    }
    case EG_PREVEL: {
        wnode_t *prev = NULL;
        for(wnode_t *ch = n->parent ? n->parent->first : NULL; ch && ch != n; ch = ch->next) if(!ch->text) prev = ch;
        return prev ? wrap(prev) : JS_NULL;
    }
    case EG_NEXTEL: { wnode_t *ch = n->next; while(ch && ch->text) ch = ch->next; return ch ? wrap(ch) : JS_NULL; }
    case EG_FIRSTEL: { wnode_t *ch = n->first; while(ch && ch->text) ch = ch->next; return ch ? wrap(ch) : JS_NULL; }
    case EG_LASTEL: { wnode_t *last = NULL; for(wnode_t *ch = n->first; ch; ch = ch->next) if(!ch->text) last = ch; return last ? wrap(last) : JS_NULL; }
    case EG_CHILDCOUNT: { int k = 0; for(wnode_t *ch = n->first; ch; ch = ch->next) if(!ch->text) k++; return JS_NewInt32(ctx, k); }
    }
    return JS_UNDEFINED;
}

static JSValue elem_set(JSContext *c, JSValueConst self, JSValueConst val, int magic){
    (void)c;
    wnode_t *n = node_of(self);
    if(!n) return JS_UNDEFINED;
    const char *v = cstr(val);
    if(!v) return JS_UNDEFINED;
    switch(magic){
    case ES_TEXTCONTENT: case ES_INNERTEXT: clear_children(n); add_text_child(n, v); dirty = 1; break;
    case ES_INNERHTML:   clear_children(n); web_parse_fragment(v, (u32)strlen(v), n); dirty = 1; break;
    case ES_STYLE: { char *s = kmalloc((u32)strlen(v) + 1); if(s){ strcpy(s, v); n->style = s; } dirty = 1; break; }
    case ES_ID:    { char *s = kmalloc((u32)strlen(v) + 1); if(s){ strcpy(s, v); n->id = s; } break; }
    case ES_VALUE: { char *s = kmalloc((u32)strlen(v) + 1); if(s){ strcpy(s, v); n->value = s; } dirty = 1; break; }
    case ES_CLASSNAME: { char *s = kmalloc((u32)strlen(v) + 1); if(s){ strcpy(s, v); n->cls = s; } dirty = 1; break; }
    case ES_SRC: if(!eq(n->tag, "script")) set_src(n, v); break;
    }
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

/* ---- element methods (magic-dispatched) ---- */
enum {
    EM_APPENDCHILD, EM_REMOVECHILD, EM_INSERTBEFORE, EM_REMOVE, EM_GETATTR, EM_SETATTR,
    EM_HASATTR, EM_REMOVEATTR, EM_ADDLISTENER, EM_NOOP, EM_QS, EM_QSA, EM_BYTAG, EM_BYCLASS,
    EM_CLONENODE, EM_GETELEMBYID
};

#define MAX_LISTENERS 2048
typedef struct { wnode_t *n; char type[32]; JSValue fn; } listener_t;
static listener_t listeners[MAX_LISTENERS];
static int nlisteners = 0;

static int css_matches_q(wnode_t *n, const char *sel){ return css_matches(n, sel); }

static void collect(wnode_t *n, int mode, const char *what, JSValue out, u32 *k, int first_only, int *found){
    for(wnode_t *c = n->first; c; c = c->next){
        if(c->text) continue;
        if(first_only && *found) return;
        int hit = mode == 0 ? css_matches_q(c, what) :
                  mode == 1 ? (eq(what, "*") || eq(c->tag, what)) :
                  (c->cls && css_matches_q(c, what));
        if(hit){ JS_SetPropertyUint32(ctx, out, (*k)++, wrap(c)); (*found)++; if(first_only) return; }
        collect(c, mode, what, out, k, first_only, found);
    }
}
static JSValue find_impl(wnode_t *root, int argc, JSValueConst *argv, int mode, int first_only){
    JSValue out = JS_NewArray(ctx);
    u32 k = 0; int found = 0;
    if(argc < 1 || !root){ if(first_only){ JS_FreeValue(ctx, out); return JS_NULL; } return out; }
    const char *q = cstr(argv[0]);
    char sel[160]; u32 j = 0;
    if(mode == 2){ sel[j++] = '.'; for(const char *p = q; *p && j + 2 < sizeof sel; p++) sel[j++] = *p == ' ' ? '.' : *p; }
    else for(const char *p = q; *p && j + 1 < sizeof sel; p++) sel[j++] = (mode == 1 && *p >= 'A' && *p <= 'Z') ? (char)(*p + 32) : *p;
    sel[j] = 0;
    JS_FreeCString(ctx, q);
    collect(root, mode, sel, out, &k, first_only, &found);
    if(first_only){ JSValue r = found ? JS_GetPropertyUint32(ctx, out, 0) : JS_NULL; JS_FreeValue(ctx, out); return r; }
    return out;
}

static wnode_t *clone_tree(const wnode_t *n, int deep, int depth){
    wnode_t *c = web_new_node();
    if(!c) return NULL;
    *c = *n;
    c->parent = c->first = c->last = c->next = NULL;
    c->jsobj = NULL; c->attrs = NULL;
    for(wattr_t *a = n->attrs; a; a = a->next) wnode_attr_set(c, a->name, a->val ? a->val : "", a->val ? (u32)strlen(a->val) : 0);
    if(deep && depth < 64){
        for(const wnode_t *k = n->first; k; k = k->next){
            wnode_t *kc = clone_tree(k, 1, depth + 1);
            if(!kc) break;
            kc->parent = c;
            if(!c->first) c->first = kc; else c->last->next = kc;
            c->last = kc;
        }
    }
    return c;
}

static JSValue elem_method(JSContext *c, JSValueConst self, int argc, JSValueConst *argv, int magic){
    (void)c;
    wnode_t *n = node_of(self);
    switch(magic){
    case EM_APPENDCHILD: {
        wnode_t *ch = argc > 0 ? node_of(argv[0]) : NULL;
        if(!n || !ch) return JS_UNDEFINED;
        for(wnode_t *x = n; x; x = x->parent) if(x == ch) return JS_DupValue(ctx, argv[0]);
        if(ch->parent) unlink_child(ch->parent, ch);
        fix_last(n); ch->next = NULL; ch->parent = n;
        if(!n->first) n->first = ch; else n->last->next = ch;
        n->last = ch; dirty = 1;
        return JS_DupValue(ctx, argv[0]);
    }
    case EM_REMOVECHILD: {
        wnode_t *ch = argc > 0 ? node_of(argv[0]) : NULL;
        if(n && ch) unlink_child(n, ch);
        return argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    }
    case EM_REMOVE: if(n && n->parent) unlink_child(n->parent, n); return JS_UNDEFINED;
    case EM_INSERTBEFORE: {
        wnode_t *ch = argc > 0 ? node_of(argv[0]) : NULL;
        wnode_t *ref = argc > 1 ? node_of(argv[1]) : NULL;
        if(!n || !ch || ch == ref) return argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        for(wnode_t *x = n; x; x = x->parent) if(x == ch) return JS_DupValue(ctx, argv[0]);
        if(ch->parent) unlink_child(ch->parent, ch);
        fix_last(n); ch->parent = n;
        if(!ref || ref->parent != n){ ch->next = NULL; if(!n->first) n->first = ch; else n->last->next = ch; n->last = ch; }
        else { wnode_t *prev = NULL; for(wnode_t *x = n->first; x && x != ref; x = x->next) prev = x; ch->next = ref; if(prev) prev->next = ch; else n->first = ch; }
        dirty = 1;
        return JS_DupValue(ctx, argv[0]);
    }
    case EM_GETATTR: {
        if(!n || argc < 1) return JS_NULL;
        const char *name = cstr(argv[0]); const char *v = NULL;
        if(eq(name, "id")) v = n->id;
        else if(eq(name, "class") || eq(name, "className")) v = n->cls;
        else if(eq(name, "href")) v = n->href;
        else if(eq(name, "alt") || eq(name, "placeholder")) v = n->alt;
        else if(eq(name, "style")) v = n->style;
        else if(eq(name, "value")) v = n->value;
        else v = wnode_attr_get(n, name);
        JS_FreeCString(ctx, name);
        return v ? jstr(v) : JS_NULL;
    }
    case EM_SETATTR: {
        if(!n || argc < 2) return JS_UNDEFINED;
        const char *name = cstr(argv[0]); const char *val = cstr(argv[1]);
        char *keep = kmalloc((u32)strlen(val) + 1); if(keep) strcpy(keep, val);
        if(eq(name, "id")) n->id = keep;
        else if(eq(name, "class") || eq(name, "className")){ n->cls = keep; dirty = 1; }
        else if(eq(name, "href")) n->href = keep;
        else if(eq(name, "alt") || eq(name, "placeholder")) n->alt = keep;
        else if(eq(name, "style")){ n->style = keep; dirty = 1; }
        else if(eq(name, "value")){ n->value = keep; dirty = 1; }
        else if(eq(name, "src")){ if(keep) set_src(n, keep); }
        else { wnode_attr_set(n, name, val, (u32)strlen(val)); dirty = 1; if(keep) kfree(keep); }
        JS_FreeCString(ctx, name); JS_FreeCString(ctx, val);
        return JS_UNDEFINED;
    }
    case EM_HASATTR: {
        if(!n || argc < 1) return JS_FALSE;
        const char *name = cstr(argv[0]);
        int has = (eq(name, "id") && n->id) || ((eq(name, "class") || eq(name, "className")) && n->cls) ||
                  (eq(name, "href") && n->href) || (eq(name, "style") && n->style) ||
                  (eq(name, "value") && n->value) || (wnode_attr_get(n, name) != NULL);
        JS_FreeCString(ctx, name);
        return JS_NewBool(ctx, has);
    }
    case EM_REMOVEATTR: {
        if(!n || argc < 1) return JS_UNDEFINED;
        const char *name = cstr(argv[0]);
        if(eq(name, "id")) n->id = NULL;
        else if(eq(name, "class") || eq(name, "className")){ n->cls = NULL; dirty = 1; }
        else { wattr_t **pp = &n->attrs; while(*pp){ if(eq((*pp)->name, name)){ *pp = (*pp)->next; break; } pp = &(*pp)->next; } }
        JS_FreeCString(ctx, name);
        return JS_UNDEFINED;
    }
    case EM_ADDLISTENER: {
        if(!n || argc < 2 || !JS_IsFunction(ctx, argv[1]) || nlisteners >= MAX_LISTENERS) return JS_UNDEFINED;
        listener_t *l = &listeners[nlisteners++];
        l->n = n;
        const char *t = cstr(argv[0]); u32 k = 0;
        while(t[k] && k + 1 < sizeof l->type){ l->type[k] = t[k]; k++; } l->type[k] = 0;
        JS_FreeCString(ctx, t);
        l->fn = JS_DupValue(ctx, argv[1]);
        return JS_UNDEFINED;
    }
    case EM_QS:  return find_impl(n ? n : web_root, argc, argv, 0, 1);
    case EM_QSA: return find_impl(n ? n : web_root, argc, argv, 0, 0);
    case EM_BYTAG:   return find_impl(n ? n : web_root, argc, argv, 1, 0);
    case EM_BYCLASS: return find_impl(n ? n : web_root, argc, argv, 2, 0);
    case EM_CLONENODE: {
        wnode_t *src = n ? n : (argc > 0 ? node_of(argv[0]) : NULL);
        if(!src) return JS_NULL;
        wnode_t *cp = clone_tree(src, argc > 0 && JS_ToBool(ctx, argv[0]), 0);
        return cp ? wrap(cp) : JS_NULL;
    }
    case EM_GETELEMBYID: {
        if(!web_root || argc < 1) return JS_NULL;
        const char *id = cstr(argv[0]); wnode_t *f = find_id(web_root, id); JS_FreeCString(ctx, id);
        return f ? wrap(f) : JS_NULL;
    }
    }
    return JS_UNDEFINED;
}

/* ---- classList ---- */
static int class_has(const char *list, const char *c){
    u32 cl = (u32)strlen(c);
    if(!list || !cl) return 0;
    for(const char *p = list; *p; ){
        while(*p == ' ') p++;
        const char *b = p; while(*p && *p != ' ') p++;
        if((u32)(p - b) == cl && memcmp(b, c, cl) == 0) return 1;
    }
    return 0;
}
static void class_edit(wnode_t *n, const char *c, int add){
    u32 cl = (u32)strlen(c); if(!cl) return;
    u32 old = n->cls ? (u32)strlen(n->cls) : 0;
    char *out = kmalloc(old + cl + 2); if(!out) return;
    u32 k = 0;
    if(n->cls) for(const char *p = n->cls; *p; ){
        while(*p == ' ') p++;
        const char *b = p; while(*p && *p != ' ') p++;
        u32 wl = (u32)(p - b);
        if(!wl || (wl == cl && memcmp(b, c, cl) == 0)) continue;
        if(k) out[k++] = ' '; memcpy(out + k, b, wl); k += wl;
    }
    if(add){ if(k) out[k++] = ' '; memcpy(out + k, c, cl); k += cl; }
    out[k] = 0; n->cls = out; dirty = 1;
}
enum { CL_ADD, CL_REMOVE, CL_CONTAINS, CL_TOGGLE };
static JSValue cl_method(JSContext *c, JSValueConst self, int argc, JSValueConst *argv, int magic){
    (void)c;
    wnode_t *n = (wnode_t *)JS_GetOpaque(self, ptr_class_id);
    if(!n) return JS_UNDEFINED;
    if(magic == CL_ADD || magic == CL_REMOVE){
        for(int i = 0; i < argc; i++){ const char *s = cstr(argv[i]); class_edit(n, s, magic == CL_ADD); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    if(argc < 1) return magic == CL_CONTAINS ? JS_FALSE : JS_FALSE;
    const char *s = cstr(argv[0]);
    JSValue r;
    if(magic == CL_CONTAINS) r = JS_NewBool(ctx, class_has(n->cls, s));
    else { int on = argc > 1 ? JS_ToBool(ctx, argv[1]) : !class_has(n->cls, s); class_edit(n, s, on); r = JS_NewBool(ctx, on); }
    JS_FreeCString(ctx, s);
    return r;
}
static JSValue class_list(wnode_t *n){
    JSValue o = JS_NewObjectClass(ctx, ptr_class_id);
    JS_SetOpaque(o, n);
    JS_SetPropertyStr(ctx, o, "add", JS_NewCFunctionMagic(ctx, cl_method, "add", 1, JS_CFUNC_generic_magic, CL_ADD));
    JS_SetPropertyStr(ctx, o, "remove", JS_NewCFunctionMagic(ctx, cl_method, "remove", 1, JS_CFUNC_generic_magic, CL_REMOVE));
    JS_SetPropertyStr(ctx, o, "contains", JS_NewCFunctionMagic(ctx, cl_method, "contains", 1, JS_CFUNC_generic_magic, CL_CONTAINS));
    JS_SetPropertyStr(ctx, o, "toggle", JS_NewCFunctionMagic(ctx, cl_method, "toggle", 1, JS_CFUNC_generic_magic, CL_TOGGLE));
    return o;
}

/* ---- el.style (exotic: any camelCase CSS name) ---- */
static void camel_to_kebab(const char *name, char *prop, u32 cap){
    u32 k = 0;
    for(const char *q = name; *q && k + 2 < cap; q++){
        if(*q >= 'A' && *q <= 'Z'){ prop[k++] = '-'; prop[k++] = (char)(*q + 32); }
        else prop[k++] = *q;
    }
    prop[k] = 0;
}
static JSValue style_noop(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)c; (void)self; (void)argc; (void)argv; return JS_UNDEFINED;
}
static int style_get_own(JSContext *c, JSPropertyDescriptor *desc, JSValueConst obj, JSAtom atom){
    const char *name = JS_AtomToCString(c, atom);
    if(!name) return 0;
    wnode_t *n = (wnode_t *)JS_GetOpaque(obj, style_class_id);
    JSValue val;
    if(eq(name, "setProperty") || eq(name, "removeProperty") || eq(name, "getPropertyValue")){
        val = JS_NewCFunction(c, style_noop, name, 1);
    } else if(eq(name, "cssText")){
        val = JS_NewString(c, n && n->style ? n->style : "");
    } else {
        char prop[48]; camel_to_kebab(name, prop, sizeof prop);
        u32 pl = (u32)strlen(prop);
        const char *best = NULL; u32 bestlen = 0;
        for(const char *s = n ? n->style : NULL; s && *s; ){
            while(*s == ' ' || *s == ';') s++;
            const char *ns = s; while(*s && *s != ':' && *s != ';') s++;
            if(*s != ':') break;
            u32 nl = (u32)(s - ns); while(nl && ns[nl-1] == ' ') nl--;
            s++; while(*s == ' ') s++;
            const char *vs = s; while(*s && *s != ';') s++;
            u32 vl = (u32)(s - vs); while(vl && vs[vl-1] == ' ') vl--;
            if(nl == pl && memcmp(ns, prop, pl) == 0){ best = vs; bestlen = vl; }
            if(*s == ';') s++;
        }
        val = best ? JS_NewStringLen(c, best, bestlen) : JS_NewString(c, "");
    }
    JS_FreeCString(c, name);
    if(desc){ desc->flags = JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE; desc->value = val; desc->getter = JS_UNDEFINED; desc->setter = JS_UNDEFINED; }
    else JS_FreeValue(c, val);
    return 1;
}
static int style_set_prop(JSContext *c, JSValueConst obj, JSAtom atom, JSValueConst value, JSValueConst receiver, int flags){
    (void)receiver; (void)flags;
    wnode_t *n = (wnode_t *)JS_GetOpaque(obj, style_class_id);
    const char *name = JS_AtomToCString(c, atom);
    if(!n || !name){ if(name) JS_FreeCString(c, name); return 1; }
    char prop[48]; camel_to_kebab(name, prop, sizeof prop);
    const char *val = JS_ToCString(c, value);
    if(eq(prop, "css-text")){ char *s = kmalloc((u32)strlen(val) + 1); if(s){ strcpy(s, val); n->style = s; } dirty = 1; }
    else {
        u32 old = n->style ? (u32)strlen(n->style) : 0, pl = (u32)strlen(prop), vl = (u32)strlen(val);
        char *out = kmalloc(old + pl + vl + 4);
        if(out){
            u32 j = 0;
            if(old){ memcpy(out, n->style, old); j = old; out[j++] = ';'; }
            memcpy(out + j, prop, pl); j += pl; out[j++] = ':'; memcpy(out + j, val, vl); j += vl; out[j] = 0;
            n->style = out; dirty = 1;
        }
    }
    JS_FreeCString(c, name); JS_FreeCString(c, val);
    return 1;
}

/* ---- the wrapper ---- */
static JSValue wrap(wnode_t *n){
    if(!n) return JS_NULL;
    if(n->jsobj){
        u32 idx = (u32)(uintptr_t)n->jsobj - 1;
        if(idx < g_nroots) return JS_GetPropertyUint32(ctx, g_roots, idx);
    }
    JSValue proto = (!n->text && (eq(n->tag, "video") || eq(n->tag, "audio"))) ? g_elem_proto_video : g_elem_proto;
    JSValue o = JS_IsUndefined(proto) ? JS_NewObjectClass(ctx, dom_class_id)
                                      : JS_NewObjectProtoClass(ctx, proto, dom_class_id);
    JS_SetOpaque(o, n);
    n->jsobj = (void *)(uintptr_t)(g_nroots + 1);
    JS_SetPropertyUint32(ctx, g_roots, g_nroots, JS_DupValue(ctx, o));
    g_nroots++;
    return o;
}

/* ---- events ---- */
int web_dispatch(const void *node, const char *type, const char *key){
    if(!ctx) return 0;
    int ran = 0;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", jstr(type));
    if(key) JS_SetPropertyStr(ctx, ev, "key", jstr(key));
    JS_SetPropertyStr(ctx, ev, "preventDefault", JS_NewCFunction(ctx, style_noop, "preventDefault", 0));
    /* preventDefault that actually marks: a tiny closure via a C function reading a flag */
    if(!node){
        for(int i = 0; i < nlisteners; i++){
            if(listeners[i].n || !eq(listeners[i].type, type)) continue;
            JSValue r = JS_Call(ctx, listeners[i].fn, g_global, 1, (JSValueConst *)&ev);
            if(JS_IsBool(r) && !JS_ToBool(ctx, r)) g_prevented = 1;
            JS_FreeValue(ctx, r); ran++;
        }
    }
    for(wnode_t *n = (wnode_t *)node; n; n = n->parent){
        if(n->text) continue;
        JSValue self = wrap(n);
        for(int i = 0; i < nlisteners; i++){
            if(listeners[i].n != n || !eq(listeners[i].type, type)) continue;
            JSValue r = JS_Call(ctx, listeners[i].fn, self, 1, (JSValueConst *)&ev);
            if(JS_IsBool(r) && !JS_ToBool(ctx, r)) g_prevented = 1;
            JS_FreeValue(ctx, r); ran++;
        }
        if(n->jsobj){
            char prop[24] = "on"; u32 pk = 2;
            for(const char *q = type; *q && pk < 22; q++) prop[pk++] = *q; prop[pk] = 0;
            JSValue h = JS_GetPropertyStr(ctx, self, prop);
            if(JS_IsFunction(ctx, h)){
                JSValue r = JS_Call(ctx, h, self, 1, (JSValueConst *)&ev);
                if(JS_IsBool(r) && !JS_ToBool(ctx, r)) g_prevented = 1;
                JS_FreeValue(ctx, r); ran++;
            }
            JS_FreeValue(ctx, h);
        }
        JS_FreeValue(ctx, self);
    }
    JS_FreeValue(ctx, ev);
    return ran;
}
/* preventDefault native: reads nothing but sets the flag (event objects use it) */
static JSValue prevent_default(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)c; (void)self; (void)argc; (void)argv; g_prevented = 1; return JS_UNDEFINED;
}

int web_click(const void *node){
    if(!ctx) return 0;
    JS_SetPropertyStr(ctx, g_global, "__amdroidGesture", JS_TRUE);
    int r = web_dispatch(node, "click", NULL);
    JS_SetPropertyStr(ctx, g_global, "__amdroidGesture", JS_FALSE);
    return r;
}

/* ---- clicked-open menus / details / search boxes (pure wnode_t logic) ---- */
wnode_t *web_active = NULL;
static int is_text_box(const wnode_t *n){
    if(n->text) return 0;
    if(eq(n->tag, "textarea")) return 1;
    if(!eq(n->tag, "input")) return 0;
    const char *t = wnode_attr_get((wnode_t *)n, "type");
    return !t || eq(t, "text") || eq(t, "search") || eq(t, "email") || eq(t, "url");
}
static wnode_t *find_text_box(wnode_t *n, int depth){
    for(wnode_t *c = n->first; c; c = c->next){
        if(c->text) continue;
        if(is_text_box(c)) return c;
        if(depth < 12){ wnode_t *r = find_text_box(c, depth + 1); if(r) return r; }
    }
    return NULL;
}
static int opener(const wnode_t *n){
    if(n->text) return 0;
    if(eq(n->tag, "button") || eq(n->tag, "summary")) return 1;
    if(wnode_attr_get((wnode_t *)n, "aria-expanded") || wnode_attr_get((wnode_t *)n, "aria-haspopup")) return 1;
    const char *r = wnode_attr_get((wnode_t *)n, "role");
    return r && eq(r, "button");
}
static int has_word(const char *s, const char *w){
    if(!s) return 0;
    u32 wl = (u32)strlen(w);
    for(; *s; s++){ u32 k = 0; while(k < wl && s[k] && (s[k] | 32) == w[k]) k++; if(k == wl) return 1; }
    return 0;
}
static int text_has(const wnode_t *n, const char *w, int depth){
    for(const wnode_t *c = n->first; c; c = c->next){
        if(c->text){ char b[64]; u32 k = c->tlen < 63 ? c->tlen : 63; memcpy(b, c->txt, k); b[k] = 0; if(has_word(b, w)) return 1; }
        else if(depth < 4 && text_has(c, w, depth + 1)) return 1;
    }
    return 0;
}
static int looks_like_search(const wnode_t *n){
    return has_word(n->cls, "search") || has_word(n->id, "search") || has_word(wnode_attr_get((wnode_t *)n, "aria-label"), "search") ||
           (n->parent && has_word(n->parent->cls, "search")) || text_has(n, "search", 0);
}
const void *web_activate(const void *node){
    wnode_t *n = (wnode_t *)node;
    wnode_t *op = n;
    while(op && !opener(op)) op = op->parent;
    if(!op){
        wnode_t *a = web_active; int inside = 0;
        for(wnode_t *p = n; p && a; p = p->parent) if(p == a || p == a->parent){ inside = 1; break; }
        if(web_active && !inside){ web_active = NULL; dirty = 1; }
        return NULL;
    }
    if(eq(op->tag, "summary") && op->parent && eq(op->parent->tag, "details")){
        wnode_t *d = op->parent;
        if(wnode_attr_get(d, "open")){ wattr_t **pp = &d->attrs; while(*pp){ if(eq((*pp)->name, "open")){ *pp = (*pp)->next; break; } pp = &(*pp)->next; } }
        else wnode_attr_set(d, "open", "", 0);
        dirty = 1; return NULL;
    }
    int opening = web_active != op;
    if(web_active && web_active != op) wnode_attr_set(web_active, "aria-expanded", "false", 5);
    web_active = opening ? op : NULL;
    if(wnode_attr_get(op, "aria-expanded")) wnode_attr_set(op, "aria-expanded", opening ? "true" : "false", opening ? 4 : 5);
    dirty = 1;
    if(!opening) return NULL;
    if(!looks_like_search(op)) return NULL;
    wnode_t *scope = op;
    for(int up = 0; up < 4 && scope->parent; up++){
        scope = scope->parent;
        wnode_t *box = find_text_box(scope, 0);
        if(box){ for(wnode_t *p = box; p && p != scope; p = p->parent){ p->force_show = 1; p->hidden = 0; } return box; }
    }
    return NULL;
}

/* ---- forms / typing into a text box ---- */
static void url_enc(char *out, u32 *k, u32 cap, const char *s){
    static const char hex[] = "0123456789ABCDEF";
    for(; s && *s && *k + 4 < cap; s++){
        unsigned char c = (unsigned char)*s;
        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out[(*k)++] = (char)c;
        else if(c == ' ') out[(*k)++] = '+';
        else { out[(*k)++] = '%'; out[(*k)++] = hex[c >> 4]; out[(*k)++] = hex[c & 15]; }
    }
}
static void form_fields(wnode_t *n, char *out, u32 *k, u32 cap){
    for(wnode_t *c = n->first; c; c = c->next){
        if(c->text) continue;
        if(eq(c->tag, "input") || eq(c->tag, "textarea")){
            const char *name = wnode_attr_get(c, "name"); const char *t = wnode_attr_get(c, "type");
            if(!name || !name[0]) continue;
            if(t && (eq(t, "submit") || eq(t, "button") || eq(t, "reset") || eq(t, "image") || eq(t, "file"))) continue;
            if(t && (eq(t, "checkbox") || eq(t, "radio")) && !wnode_attr_get(c, "checked")) continue;
            if(*k + 2 < cap && out[*k - 1] != '?') out[(*k)++] = '&';
            url_enc(out, k, cap, name);
            if(*k + 2 < cap) out[(*k)++] = '=';
            url_enc(out, k, cap, c->value ? c->value : (t && (eq(t, "checkbox") || eq(t, "radio")) ? "on" : ""));
            continue;
        }
        form_fields(c, out, k, cap);
    }
}
static void submit_form(wnode_t *box){
    wnode_t *f = box->parent;
    while(f && (f->text || !eq(f->tag, "form"))) f = f->parent;
    if(!f) return;
    const char *action = wnode_attr_get(f, "action");
    char url[1024]; u32 k = 0;
    for(const char *q = action ? action : ""; *q && *q != '?' && *q != '#' && k + 2 < sizeof url; q++) url[k++] = *q;
    if(k == 0){ const char *self = web_page_url(); for(const char *q = self; *q && *q != '?' && *q != '#' && k + 2 < sizeof url; q++) url[k++] = *q; }
    url[k++] = '?'; form_fields(f, url, &k, sizeof url); url[k] = 0;
    request_nav(url);
}
int web_is_input(const void *node){
    const wnode_t *n = (const wnode_t *)node;
    return n && !n->text && eq(n->tag, "input");
}
int web_key_input(const void *node, int c){
    wnode_t *n = (wnode_t *)node;
    if(!web_is_input(n)) return 0;
    char key[2] = { 0, 0 };
    u32 len = n->value ? (u32)strlen(n->value) : 0;
    char *v = kmalloc(len + 2); if(!v) return 1;
    if(n->value) memcpy(v, n->value, len); v[len] = 0;
    if(c == '\b'){ if(len) v[len - 1] = 0; }
    else if(c == '\n' || c == '\r'){ kfree(v); web_take_prevented(); web_dispatch(n, "keydown", "Enter"); if(!web_take_prevented()) submit_form(n); return 1; }
    else if(c >= 32 && c <= 126){ v[len] = (char)c; v[len + 1] = 0; key[0] = (char)c; }
    else { kfree(v); return 0; }
    n->value = v; dirty = 1;
    web_dispatch(n, "keydown", key[0] ? key : "Backspace");
    web_dispatch(n, "input", NULL);
    return 1;
}

/* ---- timers ---- */
#define MAX_TIMERS 1024
#define TIMER_EXTRA 4
typedef struct { int active, interval; u64 due; u32 period; JSValue fn; int nargs; JSValue args[TIMER_EXTRA]; } timer_t;
static timer_t timers[MAX_TIMERS];
static int ntimers = 0, timer_seq = 0;

static JSValue set_timer(JSContext *c, JSValueConst self, int argc, JSValueConst *argv, int interval){
    (void)self;
    if(argc < 1 || !JS_IsFunction(c, argv[0])) return JS_NewInt32(c, 0);
    int slot = -1;
    for(int i = 0; i < ntimers; i++) if(!timers[i].active){ slot = i; break; }
    if(slot < 0){ if(ntimers >= MAX_TIMERS) return JS_NewInt32(c, 0); slot = ntimers++; }
    double ms = argc > 1 ? jnum_arg(argc, argv, 1) : 0;
    if(ms < 0) ms = 0;
    u32 ticks = (u32)(ms / 10.0); if(interval && ticks == 0) ticks = 1;
    timer_t *t = &timers[slot];
    t->active = 1; t->interval = interval; t->period = ticks; t->due = timer_ticks() + ticks;
    t->fn = JS_DupValue(c, argv[0]);
    t->nargs = 0;
    for(int i = 2; i < argc && t->nargs < TIMER_EXTRA; i++) t->args[t->nargs++] = JS_DupValue(c, argv[i]);
    int id = (slot << 8) | ((++timer_seq) & 0xff);
    return JS_NewInt32(c, id ? id : 1);
}
static JSValue set_timeout(JSContext *c, JSValueConst s, int argc, JSValueConst *argv){ return set_timer(c, s, argc, argv, 0); }
static JSValue set_interval(JSContext *c, JSValueConst s, int argc, JSValueConst *argv){ return set_timer(c, s, argc, argv, 1); }
static void free_timer(timer_t *t){
    t->active = 0;
    JS_FreeValue(ctx, t->fn); t->fn = JS_UNDEFINED;
    for(int i = 0; i < t->nargs; i++) JS_FreeValue(ctx, t->args[i]);
    t->nargs = 0;
}
static JSValue clear_timer(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 1) return JS_UNDEFINED;
    int id = 0; JS_ToInt32(c, &id, argv[0]);
    int slot = id >> 8;
    if(slot >= 0 && slot < ntimers && timers[slot].active) free_timer(&timers[slot]);
    return JS_UNDEFINED;
}
int web_tick(void){
    if(!ctx) return 0;
    int ran = 0;
    u64 now = timer_ticks();
    for(int i = 0; i < ntimers; i++){
        timer_t *t = &timers[i];
        if(!t->active || t->due > now) continue;
        JSValue fn = JS_DupValue(ctx, t->fn);
        JSValueConst a[TIMER_EXTRA];
        for(int k = 0; k < t->nargs; k++) a[k] = t->args[k];
        if(t->interval) t->due = now + (t->period ? t->period : 1);
        else free_timer(t);
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, t->nargs, a);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, fn);
        ran++;
    }
    JSContext *cc; int rc; while((rc = JS_ExecutePendingJob(rt, &cc)) > 0) ran++;
    if(ran) dirty = 1;
    return ran;
}

/* ---- document ---- */
enum { DG_BODY, DG_HEAD, DG_DOCEL, DG_TITLE, DG_COOKIE, DG_READYSTATE, DG_NODETYPE, DG_NODENAME,
       DG_DEFAULTVIEW, DG_OWNERDOC, DG_COMPAT, DG_CHARSET, DG_LOCATION, DG_CURRENTSCRIPT };
enum { DS_TITLE, DS_COOKIE };

static char page_cookies[4096], cookie_out[4096];static u32 cookie_out_len;
void web_set_cookies(const char *s){
    u32 k = 0; for(; s && s[k] && k + 1 < sizeof page_cookies; k++) page_cookies[k] = s[k];
    page_cookies[k] = 0; cookie_out_len = 0;
}
int web_cookie_writes(char *out, u32 cap){
    u32 n = cookie_out_len < cap ? cookie_out_len : cap;
    memcpy(out, cookie_out, n); cookie_out_len = 0; return (int)n;
}
static int ci_starts(const char *s, const char *lit){ for(; *lit; s++, lit++){ char c = *s; if(c >= 'A' && c <= 'Z') c += 32; if(c != *lit) return 0; } return 1; }
static void cookie_assign(const char *v){
    u32 vl = (u32)strlen(v); if(!vl || vl > 3000) return;
    if(cookie_out_len + vl + 2 <= sizeof cookie_out){ memcpy(cookie_out + cookie_out_len, v, vl); cookie_out_len += vl; cookie_out[cookie_out_len++] = '\n'; }
    u32 e = 0; while(v[e] && v[e] != ';') e++;
    u32 eq2 = 0; while(eq2 < e && v[eq2] != '=') eq2++;
    u32 ns = 0; while(ns < eq2 && v[ns] == ' ') ns++;
    u32 ne = eq2; while(ne > ns && v[ne - 1] == ' ') ne--;
    int gone = 0;
    for(const char *a = v + e; *a; a++){
        if(*a != ';') continue;
        const char *b = a + 1; while(*b == ' ') b++;
        if(ci_starts(b, "max-age=") && (b[8] == '0' || b[8] == '-')) gone = 1;
        if(ci_starts(b, "expires=")){ for(const char *y = b + 8; *y && *y != ';'; y++) if(y[0] == '1' && y[1] == '9' && y[2] >= '0' && y[2] <= '9') gone = 1; }
    }
    char nb[sizeof page_cookies]; u32 k = 0; const char *p = page_cookies;
    while(*p){
        while(*p == ' ' || *p == ';') p++;
        if(!*p) break;
        const char *s0 = p; while(*p && *p != ';') p++;
        u32 l = (u32)(p - s0), q = 0; while(q < l && s0[q] != '=') q++;
        if(q == ne - ns && memcmp(s0, v + ns, q) == 0) continue;
        if(k + l + 2 >= sizeof nb) break;
        if(k){ nb[k++] = ';'; nb[k++] = ' '; }
        memcpy(nb + k, s0, l); k += l;
    }
    if(!gone && ne > ns && k + e + 2 < sizeof nb){ if(k){ nb[k++] = ';'; nb[k++] = ' '; } memcpy(nb + k, v + ns, e - ns); k += e - ns; }
    nb[k] = 0; memcpy(page_cookies, nb, k + 1);
}

static JSValue make_location(void);

static JSValue doc_get(JSContext *c, JSValueConst self, int magic){
    (void)c; (void)self;
    switch(magic){
    case DG_BODY: { wnode_t *b = web_root ? find_tag(web_root, "body") : NULL; return b ? wrap(b) : JS_NULL; }
    case DG_HEAD: { wnode_t *h = web_root ? find_tag(web_root, "head") : NULL; return h ? wrap(h) : JS_NULL; }
    case DG_DOCEL:{ wnode_t *h = web_root ? find_tag(web_root, "html") : NULL; return h ? wrap(h) : JS_NULL; }
    case DG_TITLE: return jstr(web_title());
    case DG_COOKIE: return jstr(page_cookies);
    case DG_READYSTATE: return jstr("complete");
    case DG_NODETYPE: return JS_NewInt32(ctx, 9);
    case DG_NODENAME: return jstr("#document");
    case DG_DEFAULTVIEW: return JS_DupValue(ctx, g_global);
    case DG_OWNERDOC: return JS_NULL;
    case DG_COMPAT: return jstr(web_quirks ? "BackCompat" : "CSS1Compat");
    case DG_CHARSET: return jstr("UTF-8");
    case DG_LOCATION: return JS_GetPropertyStr(ctx, g_global, "location");
    case DG_CURRENTSCRIPT: return cur_script ? wrap(cur_script) : JS_NULL;
    }
    return JS_UNDEFINED;
}
static JSValue doc_set(JSContext *c, JSValueConst self, JSValueConst val, int magic){
    (void)c; (void)self;
    const char *v = cstr(val);
    if(magic == DS_COOKIE) cookie_assign(v);
    else if(magic == DS_TITLE){ u32 k = 0; while(v[k] && k + 1 < sizeof web_title_buf){ web_title_buf[k] = v[k]; k++; } web_title_buf[k] = 0; }
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}
static JSValue doc_create_element(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 1) return JS_NULL;
    wnode_t *n = web_new_node(); if(!n) return JS_NULL;
    const char *tag = cstr(argv[0]); u32 k = 0;
    while(tag[k] && k + 1 < sizeof n->tag){ n->tag[k] = tag[k]; k++; } n->tag[k] = 0;
    JS_FreeCString(c, tag);
    n->st.display = W_INLINE;
    return wrap(n);
}
static JSValue doc_create_text(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    wnode_t *n = web_new_node(); if(!n) return JS_NULL;
    n->text = 1;
    const char *s = argc ? cstr(argv[0]) : NULL;
    u32 sl = s ? (u32)strlen(s) : 0;
    char *t = kmalloc(sl + 1); if(t){ if(s) memcpy(t, s, sl); t[sl] = 0; n->txt = t; n->tlen = sl; }
    if(s) JS_FreeCString(c, s);
    return wrap(n);
}
static JSValue doc_create_fragment(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)c; (void)self; (void)argc; (void)argv;
    wnode_t *n = web_new_node(); if(!n) return JS_NULL;
    strcpy(n->tag, "#frag"); n->st.display = W_BLOCK;
    return wrap(n);
}

/* ---- window / global forwarders ---- */
static JSValue global_listen(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 2 || !JS_IsFunction(c, argv[1]) || nlisteners >= MAX_LISTENERS) return JS_UNDEFINED;
    listener_t *l = &listeners[nlisteners++];
    l->n = NULL;
    const char *t = cstr(argv[0]); u32 k = 0;
    while(t[k] && k + 1 < sizeof l->type){ l->type[k] = t[k]; k++; } l->type[k] = 0;
    JS_FreeCString(c, t);
    l->fn = JS_DupValue(c, argv[1]);
    return JS_UNDEFINED;
}
static JSValue noop_fn(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){ (void)c; (void)self; (void)argc; (void)argv; return JS_UNDEFINED; }

/* localStorage / sessionStorage: a backing object + getItem/setItem/removeItem */
static JSValue st_get(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    if(argc < 1) return JS_NULL;
    JSValue data = JS_GetPropertyStr(c, self, "__d");
    const char *k = cstr(argv[0]);
    JSValue v = JS_GetPropertyStr(c, data, k);
    JS_FreeCString(c, k); JS_FreeValue(c, data);
    if(JS_IsString(v)) return v;
    JS_FreeValue(c, v); return JS_NULL;
}
static JSValue st_set(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    if(argc < 2) return JS_UNDEFINED;
    JSValue data = JS_GetPropertyStr(c, self, "__d");
    const char *k = cstr(argv[0]); const char *v = cstr(argv[1]);
    JS_SetPropertyStr(c, data, k, JS_NewString(c, v));
    JS_FreeCString(c, k); JS_FreeCString(c, v); JS_FreeValue(c, data);
    return JS_UNDEFINED;
}
static JSValue st_remove(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    if(argc < 1) return JS_UNDEFINED;
    JSValue data = JS_GetPropertyStr(c, self, "__d");
    const char *k = cstr(argv[0]);
    JS_SetPropertyStr(c, data, k, JS_UNDEFINED);
    JS_FreeCString(c, k); JS_FreeValue(c, data);
    return JS_UNDEFINED;
}
static JSValue make_storage(void){
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "__d", JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, o, "getItem", JS_NewCFunction(ctx, st_get, "getItem", 1));
    JS_SetPropertyStr(ctx, o, "setItem", JS_NewCFunction(ctx, st_set, "setItem", 2));
    JS_SetPropertyStr(ctx, o, "removeItem", JS_NewCFunction(ctx, st_remove, "removeItem", 1));
    JS_SetPropertyStr(ctx, o, "clear", JS_NewCFunction(ctx, noop_fn, "clear", 0));
    return o;
}
static JSValue match_media(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    JSValue o = JS_NewObject(c);
    const char *q = argc ? cstr(argv[0]) : NULL;
    JS_SetPropertyStr(c, o, "matches", JS_NewBool(c, q && q[0] ? css_media_matches(q) : 0));
    JS_SetPropertyStr(c, o, "media", jstr(q ? q : ""));
    if(q) JS_FreeCString(c, q);
    JS_SetPropertyStr(c, o, "addListener", JS_NewCFunction(c, noop_fn, "addListener", 0));
    JS_SetPropertyStr(c, o, "removeListener", JS_NewCFunction(c, noop_fn, "removeListener", 0));
    JS_SetPropertyStr(c, o, "addEventListener", JS_NewCFunction(c, noop_fn, "addEventListener", 0));
    JS_SetPropertyStr(c, o, "removeEventListener", JS_NewCFunction(c, noop_fn, "removeEventListener", 0));
    return o;
}
static JSValue request_af(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 1) return JS_NewInt32(c, 0);
    JSValueConst a[2] = { argv[0], JS_NewInt32(c, 16) };
    JSValue r = set_timer(c, JS_UNDEFINED, 2, a, 0);
    return r;
}
static JSValue computed_style(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self; (void)argc; (void)argv;
    JSValue o = JS_NewObjectClass(c, style_class_id);
    JS_SetOpaque(o, NULL);
    return o;
}
static JSValue console_log(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    u32 pos = 0; last_log[0] = 0;
    for(int i = 0; i < argc; i++){
        const char *s = cstr(argv[i]);
        if(s){ for(u32 k = 0; s[k] && pos + 1 < sizeof last_log; k++) last_log[pos++] = s[k]; JS_FreeCString(c, s); }
        if(i + 1 < argc && pos + 1 < sizeof last_log) last_log[pos++] = ' ';
    }
    last_log[pos] = 0;
    return JS_UNDEFINED;
}

/* ---- location / navigation ---- */
static char nav_req[1024];
static int nav_pending = 0;
static void request_nav(const char *url){
    u32 k = 0; while(url[k] && k + 1 < sizeof nav_req){ nav_req[k] = url[k]; k++; } nav_req[k] = 0; nav_pending = 1;
}
const char *web_take_navigation(void){ if(!nav_pending) return NULL; nav_pending = 0; return nav_req; }
static JSValue loc_assign(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc > 0){ const char *u = cstr(argv[0]); request_nav(u); JS_FreeCString(c, u); }
    return JS_UNDEFINED;
}
static JSValue loc_tostr(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){ (void)c; (void)self; (void)argc; (void)argv; return jstr(page_url); }
static JSValue loc_href_set(JSContext *c, JSValueConst self, JSValueConst v){ (void)self; const char *u = JS_ToCString(c, v); request_nav(u); JS_FreeCString(c, u); return JS_UNDEFINED; }
static JSValue loc_href_get(JSContext *c, JSValueConst self){ (void)c; (void)self; return jstr(page_url); }
static JSValue make_location(void){
    JSValue l = JS_NewObject(ctx);
    const char *u = page_url;
    static char proto[12], host[96], path[200], search[120], hash[64], origin[120], hostname[96];
    u32 i = 0, k = 0;
    while(u[i] && u[i] != ':' && k + 2 < sizeof proto) proto[k++] = u[i++];
    if(u[i] == ':') proto[k++] = u[i++]; proto[k] = 0;
    if(u[i] == '/' && u[i + 1] == '/') i += 2;
    k = 0; while(u[i] && u[i] != '/' && u[i] != '?' && u[i] != '#' && k + 1 < sizeof host) host[k++] = u[i++]; host[k] = 0;
    k = 0; while(u[i] && u[i] != '?' && u[i] != '#' && k + 1 < sizeof path) path[k++] = u[i++]; if(k == 0) path[k++] = '/'; path[k] = 0;
    k = 0; while(u[i] && u[i] != '#' && k + 1 < sizeof search) search[k++] = u[i++]; search[k] = 0;
    k = 0; while(u[i] && k + 1 < sizeof hash) hash[k++] = u[i++]; hash[k] = 0;
    k = 0; for(const char *q = proto; *q && k + 1 < sizeof origin; q++) origin[k++] = *q;
    if(k + 3 < sizeof origin){ origin[k++] = '/'; origin[k++] = '/'; }
    for(const char *q = host; *q && k + 1 < sizeof origin; q++) origin[k++] = *q; origin[k] = 0;
    k = 0; while(host[k] && host[k] != ':' && k + 1 < sizeof hostname){ hostname[k] = host[k]; k++; } hostname[k] = 0;
    JS_SetPropertyStr(ctx, l, "protocol", jstr(proto));
    JS_SetPropertyStr(ctx, l, "host", jstr(host));
    JS_SetPropertyStr(ctx, l, "hostname", jstr(hostname));
    JS_SetPropertyStr(ctx, l, "pathname", jstr(path));
    JS_SetPropertyStr(ctx, l, "search", jstr(search));
    JS_SetPropertyStr(ctx, l, "hash", jstr(hash));
    JS_SetPropertyStr(ctx, l, "origin", jstr(origin));
    JS_SetPropertyStr(ctx, l, "reload", JS_NewCFunction(ctx, noop_fn, "reload", 0));
    JS_SetPropertyStr(ctx, l, "assign", JS_NewCFunction(ctx, loc_assign, "assign", 1));
    JS_SetPropertyStr(ctx, l, "replace", JS_NewCFunction(ctx, loc_assign, "replace", 1));
    JS_SetPropertyStr(ctx, l, "toString", JS_NewCFunction(ctx, loc_tostr, "toString", 0));
    JSAtom a = JS_NewAtom(ctx, "href");
    JS_DefinePropertyGetSet(ctx, l, a,
        JS_NewCFunction2(ctx, (JSCFunction *)loc_href_get, "href", 0, JS_CFUNC_getter, 0),
        JS_NewCFunction2(ctx, (JSCFunction *)loc_href_set, "href", 1, JS_CFUNC_setter, 0),
        JS_PROP_CONFIGURABLE);
    JS_FreeAtom(ctx, a);
    return l;
}

/* ---- YouTube reader ---- */
int web_youtube_reader(void){
    const char *u = page_url, *h = u;
    if(strncmp(h, "https://", 8) == 0) h += 8; else if(strncmp(h, "http://", 7) == 0) h += 7; else return 0;
    const char *e = h; while(*e && *e != '/' && *e != '?' && *e != '#' && *e != ':') e++;
    u32 L = (u32)(e - h);
    int yt = (L == 11 && strncmp(h, "youtube.com", 11) == 0) || (L >= 12 && strncmp(e - 12, ".youtube.com", 12) == 0);
    if(!yt) return 0;
    for(const char *q = u; *q; q++) if(*q == '#' && strncmp(q, "#full", 5) == 0) return 0;
    return 1;
}
#include "youtube_reader.inc"

/* The browser APIs written in JavaScript, reused verbatim from the legacy engine. */
#include "browser_api.inc"

/* ---- fetch() + media (ported from media_api.inc) ---- */
#include "media_api_js.inc"
#define WF_MAX 32
static struct { u32 id; char *url; char method[12]; char ctype[128]; u8 *body; u32 blen; } wf[WF_MAX];
static int nwf = 0; static u32 wf_next = 1; static int wf_changed = 0;

/* raw bytes of an ArrayBuffer / typed array / DataView; *hold is a ref to free after. */
static u8 *val_bytes(JSValueConst v, u32 *out_len, JSValue *hold){
    *hold = JS_UNDEFINED; *out_len = 0;
    size_t off = 0, blen = 0, bpe = 0;
    JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off, &blen, &bpe);
    if(!JS_IsException(ab)){
        size_t sz; u8 *p = JS_GetArrayBuffer(ctx, &sz, ab);
        if(p){ *hold = ab; *out_len = (u32)blen; return p + off; }
        JS_FreeValue(ctx, ab);
    } else JS_FreeValue(ctx, JS_GetException(ctx));
    size_t sz; u8 *p = JS_GetArrayBuffer(ctx, &sz, v);
    if(p){ *out_len = (u32)sz; return p; }
    JS_FreeValue(ctx, JS_GetException(ctx));
    return NULL;
}

static JSValue m_fetch(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    const char *u = argc ? cstr(argv[0]) : NULL;
    u32 n = u ? (u32)strlen(u) : 0;
    if(nwf >= WF_MAX || n == 0 || n >= 4000){ if(u) JS_FreeCString(c, u); return JS_NewInt32(c, 0); }
    const u8 *raw = NULL; u32 bl = 0; JSValue hold = JS_UNDEFINED; const char *bodystr = NULL;
    if(argc > 2 && JS_IsString(argv[2])){ bodystr = cstr(argv[2]); raw = (const u8 *)bodystr; bl = (u32)strlen(bodystr); }
    else if(argc > 2 && JS_IsObject(argv[2])) raw = val_bytes(argv[2], &bl, &hold);
    if(bl > HUSSER_FETCH_BODY){ if(u) JS_FreeCString(c, u); if(bodystr) JS_FreeCString(c, bodystr); JS_FreeValue(c, hold); return JS_NewInt32(c, 0); }
    u8 *body = NULL;
    if(bl){ body = kmalloc(bl); if(body && raw) memcpy(body, raw, bl); }
    char *cu = kmalloc(n + 1);
    if(bodystr) JS_FreeCString(c, bodystr);
    JS_FreeValue(c, hold);
    if(!cu){ if(u) JS_FreeCString(c, u); if(body) kfree(body); return JS_NewInt32(c, 0); }
    memcpy(cu, u, n + 1); JS_FreeCString(c, u);
    wf[nwf].id = wf_next++; wf[nwf].url = cu;
    const char *m = argc > 1 && JS_IsString(argv[1]) ? cstr(argv[1]) : NULL;
    u32 k = 0; const char *mm = m ? m : "GET";
    for(; mm[k] && k + 1 < sizeof wf[nwf].method; k++) wf[nwf].method[k] = (char)(mm[k] >= 'a' && mm[k] <= 'z' ? mm[k] - 32 : mm[k]);
    wf[nwf].method[k] = 0; if(m) JS_FreeCString(c, m);
    const char *ct = argc > 3 && JS_IsString(argv[3]) ? cstr(argv[3]) : NULL;
    for(k = 0; ct && ct[k] && ct[k] != '\r' && ct[k] != '\n' && k + 1 < sizeof wf[nwf].ctype; k++) wf[nwf].ctype[k] = ct[k];
    wf[nwf].ctype[k] = 0; if(ct) JS_FreeCString(c, ct);
    wf[nwf].body = body; wf[nwf].blen = bl; nwf++; wf_changed = 1;
    return JS_NewInt32(c, (int)wf[nwf - 1].id);
}
int web_fetch_requests(web_fetch_req_t *out, int max, int *changed){
    *changed = wf_changed; wf_changed = 0;
    int k = 0;
    for(int i = 0; i < nwf && k < max; i++, k++)
        out[k] = (web_fetch_req_t){ wf[i].id, wf[i].url, wf[i].method, wf[i].ctype, wf[i].body, wf[i].blen };
    return k;
}
void web_fetch_done(u32 id, u32 status, const u8 *data, u32 len, int failed){
    if(!ctx) return;
    int at = -1;
    for(int i = 0; i < nwf; i++) if(wf[i].id == id){ at = i; break; }
    if(at < 0) return;
    kfree(wf[at].url); if(wf[at].body) kfree(wf[at].body);
    for(int i = at + 1; i < nwf; i++) wf[i - 1] = wf[i];
    nwf--; wf_changed = 1;
    JSValue fn = JS_GetPropertyStr(ctx, g_global, "__amdroidFetchDone");
    if(JS_IsFunction(ctx, fn)){
        JSValue buf = failed ? JS_NULL : JS_NewArrayBufferCopy(ctx, data, len);
        JSValueConst args[3] = { JS_NewInt32(ctx, (int)id), JS_NewInt32(ctx, (int)status), buf };
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(ctx, r); JS_FreeValue(ctx, (JSValue)args[0]); JS_FreeValue(ctx, (JSValue)args[1]); JS_FreeValue(ctx, buf);
    }
    JS_FreeValue(ctx, fn);
    JSContext *cc; while(JS_ExecutePendingJob(rt, &cc) > 0){}
}

#define WM_MAX 96
typedef struct { u32 cmd; i32 a; i64 t0, t1; u8 *data; u32 len; } wm_t;
static wm_t wm[WM_MAX];
static int nwm = 0;
static u32 wm_pushed[2], wm_acked[2], ack_state[2], last_state_seq = 0, last_pending[2];
static int inflight_sb = -1;
static int wm_push(u32 cmd, i32 a, i64 t0, i64 t1, u8 *data, u32 len){
    if(nwm >= WM_MAX) return 0;
    wm[nwm] = (wm_t){ cmd, a, t0, t1, data, len }; nwm++;
    if((cmd == 2 || cmd == 3 || cmd == 4) && a >= 0 && a < 2) wm_pushed[a]++;
    return 1;
}
static JSValue m_cmd(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    u32 cmd = argc > 0 ? (u32)jnum_arg(argc, argv, 0) : 0;
    i32 a = argc > 1 ? (i32)jnum_arg(argc, argv, 1) : 0;
    i64 t0 = argc > 2 ? (i64)jnum_arg(argc, argv, 2) : 0, t1 = argc > 3 ? (i64)jnum_arg(argc, argv, 3) : 0;
    if(cmd == 1){ for(int i = 0; i < nwm; i++) if(wm[i].data) kfree(wm[i].data); nwm = 0; wm_pushed[0] = wm_pushed[1] = wm_acked[0] = wm_acked[1] = 0; inflight_sb = -1; }
    return JS_NewBool(c, wm_push(cmd, a, t0, t1, NULL, 0));
}
static JSValue m_append(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 2) return JS_FALSE;
    i32 sb = (i32)jnum_arg(argc, argv, 0);
    if(sb < 0 || sb > 1) return JS_FALSE;
    JSValue hold; u32 len = 0; const u8 *raw = val_bytes(argv[1], &len, &hold);
    if(!raw && len == 0){ JS_FreeValue(c, hold); return JS_FALSE; }
    u32 left = len, off = 0;
    int pieces = (int)((left + HUSSER_MEDIA_BYTES - 1) / HUSSER_MEDIA_BYTES); if(pieces == 0) pieces = 1;
    if(nwm + pieces > WM_MAX){ JS_FreeValue(c, hold); return JS_FALSE; }
    while(left){
        u32 nn = left > HUSSER_MEDIA_BYTES ? HUSSER_MEDIA_BYTES : left;
        u8 *p = kmalloc(nn); if(!p){ JS_FreeValue(c, hold); return JS_FALSE; }
        memcpy(p, raw + off, nn); wm_push(2, sb, 0, 0, p, nn); off += nn; left -= nn;
    }
    JS_FreeValue(c, hold);
    return JS_TRUE;
}
static JSValue m_sent(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self; int sb = argc ? (int)jnum_arg(argc, argv, 0) : 0;
    return JS_NewInt32(c, sb >= 0 && sb < 2 ? (int)wm_pushed[sb] : 0);
}
static JSValue m_done(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    int sb = argc ? (int)jnum_arg(argc, argv, 0) : 0;
    u32 since = argc > 1 ? (u32)jnum_arg(argc, argv, 1) : 0;
    if(sb < 0 || sb > 1) return JS_TRUE;
    return JS_NewBool(c, wm_acked[sb] >= since && (i32)(last_state_seq - ack_state[sb]) > 0 && last_pending[sb] == 0);
}
static JSValue m_dispatch(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 2 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    wnode_t *n = node_of(argv[0]);
    if(n){ const char *t = cstr(argv[1]); web_dispatch(n, t, NULL); JS_FreeCString(c, t); }
    return JS_UNDEFINED;
}
static JSValue m_text(JSContext *c, JSValueConst self, int argc, JSValueConst *argv){
    (void)self;
    if(argc < 1) return jstr("");
    JSValue hold; u32 len = 0; const u8 *raw = val_bytes(argv[0], &len, &hold);
    JSValue v = raw ? JS_NewStringLen(c, (const char *)raw, len) : jstr("");
    JS_FreeValue(c, hold);
    return v;
}
int web_media_next(u32 *cmd, i32 *a, i64 *t0, i64 *t1, const u8 **data, u32 *len){
    if(!nwm) return 0;
    *cmd = wm[0].cmd; *a = wm[0].a; *t0 = wm[0].t0; *t1 = wm[0].t1; *data = wm[0].data; *len = wm[0].len;
    return 1;
}
void web_media_pop(void){
    if(!nwm) return;
    if(wm[0].data) kfree(wm[0].data);
    u32 cm = wm[0].cmd; inflight_sb = (cm == 2 || cm == 3 || cm == 4) ? wm[0].a : -1;
    for(int i = 1; i < nwm; i++) wm[i - 1] = wm[i]; nwm--;
}
void web_media_acked(u32 seq){
    if(inflight_sb >= 0 && inflight_sb < 2){ wm_acked[inflight_sb]++; ack_state[inflight_sb] = seq; }
    inflight_sb = -1;
}
void web_media_state(const web_mstate_t *s){
    last_state_seq = s->seq; last_pending[0] = s->pending[0]; last_pending[1] = s->pending[1];
    if(!ctx) return;
    JSValue fn = JS_GetPropertyStr(ctx, g_global, "__amdroidMediaTick");
    if(!JS_IsFunction(ctx, fn)){ JS_FreeValue(ctx, fn); return; }
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "t", JS_NewFloat64(ctx, (double)s->time_us));
    JS_SetPropertyStr(ctx, o, "dur", JS_NewFloat64(ctx, (double)s->duration_us));
    JS_SetPropertyStr(ctx, o, "playing", JS_NewBool(ctx, (int)s->playing));
    JS_SetPropertyStr(ctx, o, "ended", JS_NewBool(ctx, (int)s->ended));
    JS_SetPropertyStr(ctx, o, "stalled", JS_NewBool(ctx, (int)s->stalled));
    JS_SetPropertyStr(ctx, o, "ready", JS_NewBool(ctx, (int)s->ready));
    JS_SetPropertyStr(ctx, o, "vw", JS_NewInt32(ctx, (int)s->video_w));
    JS_SetPropertyStr(ctx, o, "vh", JS_NewInt32(ctx, (int)s->video_h));
    JS_SetPropertyStr(ctx, o, "shown", JS_NewInt32(ctx, 0));
    JSValue rs = JS_NewArray(ctx);
    for(int k = 0; k < 2; k++){
        JSValue r = JS_NewArray(ctx); u32 m = 0;
        for(u32 i = 0; i < s->nranges[k] * 2 && i < 16; i++) JS_SetPropertyUint32(ctx, r, m++, JS_NewFloat64(ctx, (double)s->ranges[k][i]));
        JS_SetPropertyUint32(ctx, rs, (u32)k, r);
    }
    JS_SetPropertyStr(ctx, o, "ranges", rs);
    JS_SetPropertyStr(ctx, o, "errSeq", JS_NewInt32(ctx, (int)s->error_seq));
    JS_SetPropertyStr(ctx, o, "err", jstr(s->error));
    JSValueConst arg = o;
    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, r); JS_FreeValue(ctx, o); JS_FreeValue(ctx, fn);
    JSContext *cc; while(JS_ExecutePendingJob(rt, &cc) > 0){}
}
static void media_reset(void){
    for(int i = 0; i < nwf; i++) kfree(wf[i].url);
    nwf = 0; wf_changed = 1;
    for(int i = 0; i < nwm; i++) if(wm[i].data) kfree(wm[i].data);
    nwm = 0; wm_pushed[0] = wm_pushed[1] = wm_acked[0] = wm_acked[1] = 0; inflight_sb = -1;
}
static void media_setup(void){
    media_reset();
    JSValue m = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, m, "fetch", JS_NewCFunction(ctx, m_fetch, "fetch", 4));
    JS_SetPropertyStr(ctx, m, "cmd", JS_NewCFunction(ctx, m_cmd, "cmd", 4));
    JS_SetPropertyStr(ctx, m, "append", JS_NewCFunction(ctx, m_append, "append", 2));
    JS_SetPropertyStr(ctx, m, "sent", JS_NewCFunction(ctx, m_sent, "sent", 1));
    JS_SetPropertyStr(ctx, m, "done", JS_NewCFunction(ctx, m_done, "done", 2));
    JS_SetPropertyStr(ctx, m, "dispatch", JS_NewCFunction(ctx, m_dispatch, "dispatch", 2));
    JS_SetPropertyStr(ctx, m, "text", JS_NewCFunction(ctx, m_text, "text", 1));
    JS_SetPropertyStr(ctx, g_global, "__media", m);
}

/* ---- prototypes / window setup ---- */
static void def_prop(JSValue proto, const char *name, int gmagic, int smagic){
    JSAtom a = JS_NewAtom(ctx, name);
    JSValue g = gmagic >= 0 ? JS_NewCFunction2(ctx, (JSCFunction *)elem_get, name, 0, JS_CFUNC_getter_magic, gmagic) : JS_UNDEFINED;
    JSValue s = smagic >= 0 ? JS_NewCFunction2(ctx, (JSCFunction *)elem_set, name, 1, JS_CFUNC_setter_magic, smagic) : JS_UNDEFINED;
    JS_DefinePropertyGetSet(ctx, proto, a, g, s, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, a);
}
static void def_method(JSValue proto, const char *name, int argn, int magic){
    JS_SetPropertyStr(ctx, proto, name, JS_NewCFunctionMagic(ctx, elem_method, name, argn, JS_CFUNC_generic_magic, magic));
}
static void install_elem_proto(JSValue proto){
    def_prop(proto, "textContent", EG_TEXTCONTENT, ES_TEXTCONTENT);
    def_prop(proto, "innerText", EG_INNERTEXT, ES_INNERTEXT);
    def_prop(proto, "innerHTML", EG_INNERHTML, ES_INNERHTML);
    def_prop(proto, "id", EG_ID, ES_ID);
    def_prop(proto, "className", EG_CLASSNAME, ES_CLASSNAME);
    def_prop(proto, "value", EG_VALUE, ES_VALUE);
    def_prop(proto, "style", EG_STYLE, ES_STYLE);
    def_prop(proto, "src", EG_SRC, ES_SRC);
    def_prop(proto, "href", EG_HREF, -1);
    def_prop(proto, "tagName", EG_TAGNAME, -1);
    def_prop(proto, "nodeName", EG_NODENAME, -1);
    def_prop(proto, "nodeType", EG_NODETYPE, -1);
    def_prop(proto, "localName", EG_LOCALNAME, -1);
    def_prop(proto, "classList", EG_CLASSLIST, -1);
    def_prop(proto, "ownerDocument", EG_OWNERDOC, -1);
    def_prop(proto, "parentNode", EG_PARENT, -1);
    def_prop(proto, "parentElement", EG_PARENTEL, -1);
    def_prop(proto, "children", EG_CHILDREN, -1);
    def_prop(proto, "childNodes", EG_CHILDNODES, -1);
    def_prop(proto, "firstChild", EG_FIRSTCHILD, -1);
    def_prop(proto, "lastChild", EG_LASTCHILD, -1);
    def_prop(proto, "nextSibling", EG_NEXTSIB, -1);
    def_prop(proto, "previousSibling", EG_PREVSIB, -1);
    def_prop(proto, "previousElementSibling", EG_PREVEL, -1);
    def_prop(proto, "nextElementSibling", EG_NEXTEL, -1);
    def_prop(proto, "firstElementChild", EG_FIRSTEL, -1);
    def_prop(proto, "lastElementChild", EG_LASTEL, -1);
    def_prop(proto, "childElementCount", EG_CHILDCOUNT, -1);
    def_method(proto, "appendChild", 1, EM_APPENDCHILD);
    def_method(proto, "removeChild", 1, EM_REMOVECHILD);
    def_method(proto, "insertBefore", 2, EM_INSERTBEFORE);
    def_method(proto, "remove", 0, EM_REMOVE);
    def_method(proto, "getAttribute", 1, EM_GETATTR);
    def_method(proto, "setAttribute", 2, EM_SETATTR);
    def_method(proto, "hasAttribute", 1, EM_HASATTR);
    def_method(proto, "removeAttribute", 1, EM_REMOVEATTR);
    def_method(proto, "addEventListener", 2, EM_ADDLISTENER);
    def_method(proto, "removeEventListener", 2, EM_NOOP);
    def_method(proto, "focus", 0, EM_NOOP);
    def_method(proto, "blur", 0, EM_NOOP);
    def_method(proto, "scrollIntoView", 0, EM_NOOP);
    def_method(proto, "querySelector", 1, EM_QS);
    def_method(proto, "querySelectorAll", 1, EM_QSA);
    def_method(proto, "getElementsByTagName", 1, EM_BYTAG);
    def_method(proto, "getElementsByClassName", 1, EM_BYCLASS);
    def_method(proto, "cloneNode", 1, EM_CLONENODE);
}
static void doc_def_get(JSValue doc, const char *name, int gmagic, int smagic){
    JSAtom a = JS_NewAtom(ctx, name);
    JSValue g = JS_NewCFunction2(ctx, (JSCFunction *)doc_get, name, 0, JS_CFUNC_getter_magic, gmagic);
    JSValue s = smagic >= 0 ? JS_NewCFunction2(ctx, (JSCFunction *)doc_set, name, 1, JS_CFUNC_setter_magic, smagic) : JS_UNDEFINED;
    JS_DefinePropertyGetSet(ctx, doc, a, g, s, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
    JS_FreeAtom(ctx, a);
}
static JSValue build_document(void){
    JSValue d = JS_NewObject(ctx);
    /* document gets a dedicated, mutable prototype: browser_api.inc re-parents it to
     * HTMLDocument.prototype (Object.prototype is immutable and would throw). */
    JSValue dproto = JS_NewObject(ctx);
    JS_SetPrototype(ctx, d, dproto);
    JS_FreeValue(ctx, dproto);
    doc_def_get(d, "body", DG_BODY, -1);
    doc_def_get(d, "head", DG_HEAD, -1);
    doc_def_get(d, "documentElement", DG_DOCEL, -1);
    doc_def_get(d, "title", DG_TITLE, DS_TITLE);
    doc_def_get(d, "cookie", DG_COOKIE, DS_COOKIE);
    doc_def_get(d, "readyState", DG_READYSTATE, -1);
    doc_def_get(d, "nodeType", DG_NODETYPE, -1);
    doc_def_get(d, "nodeName", DG_NODENAME, -1);
    doc_def_get(d, "defaultView", DG_DEFAULTVIEW, -1);
    doc_def_get(d, "ownerDocument", DG_OWNERDOC, -1);
    doc_def_get(d, "compatMode", DG_COMPAT, -1);
    doc_def_get(d, "characterSet", DG_CHARSET, -1);
    doc_def_get(d, "charset", DG_CHARSET, -1);
    doc_def_get(d, "location", DG_LOCATION, -1);
    doc_def_get(d, "currentScript", DG_CURRENTSCRIPT, -1);
    JS_SetPropertyStr(ctx, d, "getElementById", JS_NewCFunctionMagic(ctx, elem_method, "getElementById", 1, JS_CFUNC_generic_magic, EM_GETELEMBYID));
    JS_SetPropertyStr(ctx, d, "querySelector", JS_NewCFunctionMagic(ctx, elem_method, "querySelector", 1, JS_CFUNC_generic_magic, EM_QS));
    JS_SetPropertyStr(ctx, d, "querySelectorAll", JS_NewCFunctionMagic(ctx, elem_method, "querySelectorAll", 1, JS_CFUNC_generic_magic, EM_QSA));
    JS_SetPropertyStr(ctx, d, "getElementsByTagName", JS_NewCFunctionMagic(ctx, elem_method, "getElementsByTagName", 1, JS_CFUNC_generic_magic, EM_BYTAG));
    JS_SetPropertyStr(ctx, d, "getElementsByClassName", JS_NewCFunctionMagic(ctx, elem_method, "getElementsByClassName", 1, JS_CFUNC_generic_magic, EM_BYCLASS));
    JS_SetPropertyStr(ctx, d, "createElement", JS_NewCFunction(ctx, doc_create_element, "createElement", 1));
    JS_SetPropertyStr(ctx, d, "createTextNode", JS_NewCFunction(ctx, doc_create_text, "createTextNode", 1));
    JS_SetPropertyStr(ctx, d, "createDocumentFragment", JS_NewCFunction(ctx, doc_create_fragment, "createDocumentFragment", 0));
    JS_SetPropertyStr(ctx, d, "addEventListener", JS_NewCFunction(ctx, global_listen, "addEventListener", 2));
    JS_SetPropertyStr(ctx, d, "removeEventListener", JS_NewCFunction(ctx, noop_fn, "removeEventListener", 2));
    JS_SetPropertyStr(ctx, d, "write", JS_NewCFunction(ctx, noop_fn, "write", 1));
    JS_SetPropertyStr(ctx, d, "getElementsByName", JS_NewCFunctionMagic(ctx, elem_method, "getElementsByName", 1, JS_CFUNC_generic_magic, EM_BYTAG));
    return d;
}

static void setup_console(void){
    JSValue con = JS_NewObject(ctx);
    JSValue log = JS_NewCFunction(ctx, console_log, "log", 1);
    const char *names[] = { "log", "info", "warn", "error", "debug", "trace", "dir", NULL };
    for(int i = 0; names[i]; i++) JS_SetPropertyStr(ctx, con, names[i], JS_DupValue(ctx, log));
    JS_FreeValue(ctx, log);
    JS_SetPropertyStr(ctx, g_global, "console", con);
}
static void setup_window(void){
    JSValue g = g_global;
    JS_SetPropertyStr(ctx, g, "window", JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "self", JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "globalThis", JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "top", JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "parent", JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "frameElement", JS_NULL);
    JS_SetPropertyStr(ctx, g, "location", make_location());
    JSValue nav = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, nav, "userAgent", jstr("Mozilla/5.0 (am-droid) BRO-weser/1.0"));
    JS_SetPropertyStr(ctx, nav, "language", jstr("en-US"));
    JS_SetPropertyStr(ctx, nav, "platform", jstr("am-droid"));
    JS_SetPropertyStr(ctx, nav, "cookieEnabled", JS_TRUE);
    JS_SetPropertyStr(ctx, nav, "onLine", JS_TRUE);
    JS_SetPropertyStr(ctx, g, "navigator", nav);
    JS_SetPropertyStr(ctx, g, "localStorage", make_storage());
    JS_SetPropertyStr(ctx, g, "sessionStorage", make_storage());
    JS_SetPropertyStr(ctx, g, "matchMedia", JS_NewCFunction(ctx, match_media, "matchMedia", 1));
    JS_SetPropertyStr(ctx, g, "requestAnimationFrame", JS_NewCFunction(ctx, request_af, "requestAnimationFrame", 1));
    JS_SetPropertyStr(ctx, g, "cancelAnimationFrame", JS_NewCFunction(ctx, clear_timer, "cancelAnimationFrame", 1));
    JS_SetPropertyStr(ctx, g, "getComputedStyle", JS_NewCFunction(ctx, computed_style, "getComputedStyle", 1));
    JS_SetPropertyStr(ctx, g, "setTimeout", JS_NewCFunction(ctx, set_timeout, "setTimeout", 2));
    JS_SetPropertyStr(ctx, g, "setInterval", JS_NewCFunction(ctx, set_interval, "setInterval", 2));
    JS_SetPropertyStr(ctx, g, "clearTimeout", JS_NewCFunction(ctx, clear_timer, "clearTimeout", 1));
    JS_SetPropertyStr(ctx, g, "clearInterval", JS_NewCFunction(ctx, clear_timer, "clearInterval", 1));
    JS_SetPropertyStr(ctx, g, "addEventListener", JS_NewCFunction(ctx, global_listen, "addEventListener", 2));
    JS_SetPropertyStr(ctx, g, "removeEventListener", JS_NewCFunction(ctx, noop_fn, "removeEventListener", 2));
    JS_SetPropertyStr(ctx, g, "scrollTo", JS_NewCFunction(ctx, noop_fn, "scrollTo", 0));
    JS_SetPropertyStr(ctx, g, "scrollBy", JS_NewCFunction(ctx, noop_fn, "scrollBy", 0));
    JS_SetPropertyStr(ctx, g, "__amdroidClone", JS_NewCFunctionMagic(ctx, elem_method, "__amdroidClone", 1, JS_CFUNC_generic_magic, EM_CLONENODE));
    JS_SetPropertyStr(ctx, g, "innerWidth", JS_NewInt32(ctx, css_viewport_w()));
    JS_SetPropertyStr(ctx, g, "innerHeight", JS_NewInt32(ctx, css_viewport_h()));
    JS_SetPropertyStr(ctx, g, "outerWidth", JS_NewInt32(ctx, css_viewport_w()));
    JS_SetPropertyStr(ctx, g, "outerHeight", JS_NewInt32(ctx, css_viewport_h()));
    JS_SetPropertyStr(ctx, g, "devicePixelRatio", JS_NewFloat64(ctx, (double)WEB_DPR_NUM / WEB_DPR_DEN));
    JS_SetPropertyStr(ctx, g, "scrollY", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, g, "pageYOffset", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, g, "__amdroidGesture", JS_FALSE);
    setup_console();
}

static void fire_global(const char *type){
    if(!ctx) return;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", jstr(type));
    JS_SetPropertyStr(ctx, ev, "preventDefault", JS_NewCFunction(ctx, prevent_default, "preventDefault", 0));
    for(int i = 0; i < nlisteners; i++){
        if(listeners[i].n || !eq(listeners[i].type, type)) continue;
        JSValue r = JS_Call(ctx, listeners[i].fn, g_global, 1, (JSValueConst *)&ev);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, ev);
    JSContext *cc; while(JS_ExecutePendingJob(rt, &cc) > 0){}
}

static void attach_attributes(wnode_t *n){
    if(n->text) return;
    if(n->onclick){
        char head[] = "(function(event){\n";
        char tail[] = "\n})";
        u32 sl = (u32)strlen(n->onclick);
        u32 cap = sizeof head - 1 + sl + sizeof tail - 1 + 1;
        char *src = kmalloc(cap);
        if(src){
            u32 k = 0;
            memcpy(src + k, head, sizeof head - 1); k += sizeof head - 1;
            memcpy(src + k, n->onclick, sl); k += sl;
            memcpy(src + k, tail, sizeof tail - 1); k += sizeof tail - 1; src[k] = 0;
            JSValue f = JS_Eval(ctx, src, k, "<onclick>", JS_EVAL_TYPE_GLOBAL);
            if(JS_IsFunction(ctx, f)){ JSValue w = wrap(n); JS_SetPropertyStr(ctx, w, "onclick", JS_DupValue(ctx, f)); JS_FreeValue(ctx, w); }
            JS_FreeValue(ctx, f);
            kfree(src);
        }
    }
    for(wnode_t *c = n->first; c; c = c->next) attach_attributes(c);
}

/* ---- class registration ---- */
static JSClassExoticMethods style_exotic = { .get_own_property = style_get_own, .set_property = style_set_prop };
static void register_classes(void){
    JS_NewClassID(rt, &dom_class_id);
    JS_NewClassID(rt, &style_class_id);
    JS_NewClassID(rt, &ptr_class_id);
    JSClassDef dom_def = { "DOMNode", 0 };
    JS_NewClass(rt, dom_class_id, &dom_def);
    JSClassDef ptr_def = { "DOMBound", 0 };
    JS_NewClass(rt, ptr_class_id, &ptr_def);
    JSClassDef style_def = { "CSSStyleDeclaration", 0 };
    style_def.exotic = &style_exotic;
    JS_NewClass(rt, style_class_id, &style_def);
}

/* ---- error capture ---- */
static void capture_error(const char *prefix){
    JSValue e = JS_GetException(ctx);
    const char *msg = JS_ToCString(ctx, e);
    u32 k = 0;
    for(const char *p = prefix; p && *p && k + 1 < sizeof js_err; p++) js_err[k++] = *p;
    for(u32 i = 0; msg && msg[i] && k + 1 < sizeof js_err; i++) js_err[k++] = msg[i];
    /* where it happened: the first line of the stack, "at <script>:LINE:COL" */
    { JSValue st = JS_GetPropertyStr(ctx, e, "stack");
      const char *ss = JS_IsString(st) ? JS_ToCString(ctx, st) : NULL;
      if(ss){ u32 i = 0; while(ss[i] && ss[i] != '\n') i++; if(k + 2 < sizeof js_err){ js_err[k++] = ' '; }
              for(u32 j = 0; j < i && k + 1 < sizeof js_err; j++) js_err[k++] = ss[j];
              JS_FreeCString(ctx, ss); }
      JS_FreeValue(ctx, st); }
    js_err[k] = 0;
    if(msg) JS_FreeCString(ctx, msg);
    JS_FreeValue(ctx, e);
}
/* ---- ES modules ----
 * Every chunk was fetched before the scripts ran and sits in html.c's module table by its
 * absolute URL. import() in a classic script resolves against the page; a static import
 * resolves against the chunk that wrote it. */
static char *qjs_module_normalize(JSContext *c, const char *base, const char *name, void *op){
    (void)op;
    char url[512];
    const char *b = (base && strstr(base, "://")) ? base : web_page_url();
    web_url_join(b, name, url, sizeof url);
    return js_strdup(c, url);
}
static JSModuleDef *qjs_module_loader(JSContext *c, const char *name, void *op){
    (void)op;
    u32 len = 0;
    const char *src = web_module_text(name, &len);
    if(!src){
        JS_ThrowReferenceError(c, "could not load module '%s'", name);
        return NULL;
    }
    JSValue v = JS_Eval(c, src, len, name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if(JS_IsException(v)) return NULL;
    JSModuleDef *m = JS_VALUE_GET_PTR(v);
    JS_FreeValue(c, v);                          /* the runtime holds the module itself */
    /* import.meta.url, which bundlers use to find their own chunk folder */
    JSValue meta = JS_GetImportMeta(c, m);
    if(JS_IsObject(meta)){
        JS_SetPropertyStr(c, meta, "url", JS_NewString(c, name));
        JS_FreeValue(c, meta);
    }
    return m;
}

static int run_js(const char *src, u32 len, const char *name){    /* JS_Eval needs a zero after the last byte. The page's scripts lie one after another in
     * one buffer, so without a copy the engine reads on into the next one. */
    char *own = js_malloc(ctx, (size_t)len + 1);
    if(!own) return -1;
    memcpy(own, src, len);
    own[len] = 0;
    JSValue r = JS_Eval(ctx, own, len, name, JS_EVAL_TYPE_GLOBAL);
    js_free(ctx, own);
    int err = JS_IsException(r);
    JS_FreeValue(ctx, r);
    JSContext *cc; while(JS_ExecutePendingJob(rt, &cc) > 0){}
    return err ? -1 : 0;
}

/* ---- lifecycle ---- */
static char script_errs[WEB_SCRIPTS_MAX][100];
const char *web_script_error(int i){ return i >= 0 && i < WEB_SCRIPTS_MAX ? script_errs[i] : ""; }

static void engine_free(void){
    if(!ctx) return;
    for(int i = 0; i < nlisteners; i++) JS_FreeValue(ctx, listeners[i].fn);
    nlisteners = 0;
    for(int i = 0; i < ntimers; i++) if(timers[i].active) free_timer(&timers[i]);
    ntimers = 0;
    JS_FreeValue(ctx, g_roots);      g_roots = JS_UNDEFINED;
    JS_FreeValue(ctx, g_document);   g_document = JS_UNDEFINED;
    JS_FreeValue(ctx, g_elem_proto); g_elem_proto = JS_UNDEFINED;
    JS_FreeValue(ctx, g_elem_proto_video); g_elem_proto_video = JS_UNDEFINED;
    JS_FreeValue(ctx, g_global);     g_global = JS_UNDEFINED;
    g_nroots = 0;
    JS_FreeContext(ctx); ctx = NULL;
    JS_FreeRuntime(rt);  rt = NULL;
}

void dom_reset(void){
    web_active = NULL;
    dirty = 0;
    js_err[0] = 0;
    nav_pending = 0;
    engine_free();
}

void js_release(void){ engine_free(); media_reset(); }

void dom_run_scripts(void){
    engine_free();
    js_err[0] = 0;
    last_log[0] = 0;
    rt = JS_NewRuntime();
    if(!rt) return;
    if(g_heap_bytes) JS_SetMemoryLimit(rt, g_heap_bytes);
    ctx = JS_NewContext(rt);
    if(!ctx){ JS_FreeRuntime(rt); rt = NULL; return; }
    JS_SetModuleLoaderFunc(rt, qjs_module_normalize, qjs_module_loader, NULL);
    register_classes();
    g_global = JS_GetGlobalObject(ctx);
    g_roots = JS_NewArray(ctx);
    g_nroots = 0;
    g_elem_proto = JS_UNDEFINED;
    g_elem_proto_video = JS_UNDEFINED;
    nlisteners = 0; ntimers = 0;

    setup_window();
    g_document = build_document();
    JS_SetPropertyStr(ctx, g_global, "document", JS_DupValue(ctx, g_document));

    if(run_js(browser_api_js, (u32)sizeof browser_api_js - 1, "<browser-api>") != 0) capture_error("browser API setup: ");

    media_setup();
    if(run_js(media_api_js, (u32)sizeof media_api_js - 1, "<media-api>") != 0) capture_error("media API setup: ");

    /* element prototypes: C accessors, chaining to HTMLElement / HTMLVideoElement */
    g_elem_proto = JS_NewObject(ctx);
    install_elem_proto(g_elem_proto);
    JSValue he = JS_GetPropertyStr(ctx, g_global, "HTMLElement");
    if(JS_IsObject(he)){ JSValue pr = JS_GetPropertyStr(ctx, he, "prototype"); if(JS_IsObject(pr)) JS_SetPrototype(ctx, g_elem_proto, pr); JS_FreeValue(ctx, pr); }
    JS_FreeValue(ctx, he);
    g_elem_proto_video = JS_NewObject(ctx);
    install_elem_proto(g_elem_proto_video);
    JSValue hv = JS_GetPropertyStr(ctx, g_global, "HTMLVideoElement");
    if(JS_IsObject(hv)){
        JSValue pr = JS_GetPropertyStr(ctx, hv, "prototype");
        if(JS_IsObject(pr)){
            /* What <video> has of its own (src, most importantly: it connects a MediaSource)
             * must not be hidden by the plain element's property of the same name. */
            JSPropertyEnum *tab = NULL;
            uint32_t n = 0;
            if(JS_GetOwnPropertyNames(ctx, &tab, &n, pr, JS_GPN_STRING_MASK) == 0){
                for(uint32_t i = 0; i < n; i++){
                    JSPropertyDescriptor desc;
                    if(JS_GetOwnProperty(ctx, &desc, pr, tab[i].atom) != 1) continue;
                    if(desc.flags & JS_PROP_GETSET) JS_DeleteProperty(ctx, g_elem_proto_video, tab[i].atom, 0);
                    JS_FreeValue(ctx, desc.value); JS_FreeValue(ctx, desc.getter); JS_FreeValue(ctx, desc.setter);
                }
                JS_FreePropertyEnum(ctx, tab, n);
            }
            JS_SetPrototype(ctx, g_elem_proto_video, pr);
        }
        JS_FreeValue(ctx, pr);
    }
    JS_FreeValue(ctx, hv);

    int yt_reader = web_youtube_reader();
    int yt_ran = 0, yt_empty = 0;                  /* reported to the YouTube reader (see __ytRan / __ytEmpty) */
    for(int i = 0; i < web_nscripts && web_js; i++){
        script_errs[i][0] = 0;
        if(web_script_len[i] == 0){ yt_empty++; continue; }
        const char *sc = web_js + web_script_start[i];
        u32 sl = web_script_len[i];
        /* On YouTube, only run the inline data scripts that define ytInitialData / ytInitialPlayerResponse;
         * skipping the ~40 desktop Polymer bootstrap scripts makes YouTube load much faster and cleaner. */
        if(yt_reader){
            int want = 0;
            for(u32 p = 0; p + 13 <= sl; p++){
                if(sc[p] == 'y' && sc[p + 1] == 't' && (memcmp(sc + p, "ytInitialData", 13) == 0 ||
                   (p + 23 <= sl && memcmp(sc + p, "ytInitialPlayerResponse", 23) == 0))){ want = 1; break; }
            }
            if(!want) continue;
        }
        yt_ran++;
        if(yt_reader && yt_ran == 1){                 /* what the engine sees of the first data script (shown by the reader) */
            JS_SetPropertyStr(ctx, g_global, "__ytHead", JS_NewStringLen(ctx, sc, sl < 90 ? sl : 90));
            JS_SetPropertyStr(ctx, g_global, "__ytLen", JS_NewInt32(ctx, (int)sl));
            JS_SetPropertyStr(ctx, g_global, "__ytTail", JS_NewStringLen(ctx, sc + (sl > 60 ? sl - 60 : 0), sl > 60 ? 60 : sl));
        }
        cur_script = web_script_node(i);               /* SvelteKit and friends read document.currentScript */
        if(run_js(sc, sl, "<script>") != 0){
            cur_script = NULL;
            capture_error("script: ");                  /* run_js leaves the message in the pending exception */
            u32 k = 0; for(; js_err[k] && k + 1 < sizeof script_errs[i]; k++) script_errs[i][k] = js_err[k]; script_errs[i][k] = 0;
            /* the YouTube reader shows why its data script failed (nothing else displays script errors) */
            if(yt_reader){
                JSValue prev = JS_GetPropertyStr(ctx, g_global, "__scriptErr");
                if(JS_IsUndefined(prev)) JS_SetPropertyStr(ctx, g_global, "__scriptErr", JS_NewString(ctx, js_err));
                JS_FreeValue(ctx, prev);
            }
        }
        cur_script = NULL;
    }
    if(yt_reader){
        JS_SetPropertyStr(ctx, g_global, "__ytRan", JS_NewInt32(ctx, yt_ran));
        JS_SetPropertyStr(ctx, g_global, "__ytEmpty", JS_NewInt32(ctx, yt_empty));
        js_err[0] = 0;
        if(run_js(youtube_reader_js, (u32)sizeof youtube_reader_js - 1, "<youtube>") != 0) capture_error("YouTube reader: ");
    }

    if(web_root) attach_attributes(web_root);
    fire_global("DOMContentLoaded");
    fire_global("load");
    dirty = 1;
}
