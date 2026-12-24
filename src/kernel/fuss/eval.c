/* eval.c — tree-walking evaluator for Fuss values, expressions and statements. */
#include "fuss_int.h"
#include "amdroid/console.h"
#include "amdroid/kmath.h"
#include <string.h>

enum { X_NORMAL, X_BREAK, X_CONT, X_RET };
static Val fz_retval;

/* ---------- string builder ---------- */
void fz_sb_addn(Sb *sb, const char *s, int n){
    if(sb->len + n + 1 > sb->cap){
        int nc = (sb->len + n + 1) * 2;
        if(nc < 64) nc = 64;
        sb->b = fz_realloc_copy(sb->b, (size_t)sb->len, (size_t)nc);
        sb->cap = nc;
    }
    memcpy(sb->b + sb->len, s, (size_t)n);
    sb->len += n;
    sb->b[sb->len] = 0;
}
void fz_sb_adds(Sb *sb, const char *s){ fz_sb_addn(sb, s, (int)strlen(s)); }
void fz_sb_addc(Sb *sb, char c){ fz_sb_addn(sb, &c, 1); }
char *fz_sb_done(Sb *sb){
    if(!sb->b){ sb->b = fz_alloc(1); sb->cap = 1; }
    return sb->b;
}

/* ---------- arrays ---------- */
Arr *fz_arr_new(void){
    return fz_alloc(sizeof(Arr));
}
void fz_arr_push(Arr *a, Val v){
    if(a->len == a->cap){
        a->cap = a->cap ? a->cap * 2 : 4;
        a->items = fz_realloc_copy(a->items, sizeof(Val) * (size_t)a->len, sizeof(Val) * (size_t)a->cap);
    }
    a->items[a->len++] = v;
}

/* ---------- conversions ---------- */
int fz_truthy(Val v){
    switch(v.t){
        case V_STR: return v.s[0] && strcmp(v.s, "false") != 0 && strcmp(v.s, "0") != 0;
        case V_ARR: return v.a->len > 0;
        case V_BYTES: return v.by->len > 0;
        case V_DICT: return v.d->n > 0;
        case V_STRUCT: return 1;
        default: return v.n != 0;
    }
}

double fz_numof(Val v){
    if(v.t == V_STR){
        double d; const char *end;
        if(!kstrtod(v.s, &d, &end)) fz_die("not a number");
        return d;
    }
    if(v.t == V_STRUCT) fz_die("a struct is not a number");
    if(v.t == V_ARR) fz_die("an array is not a number");
    if(v.t == V_BYTES) fz_die("a bytes value is not a number");
    if(v.t == V_DICT) fz_die("a dict is not a number");
    return v.n;
}

void fz_emit(Sb *sb, Val v, int depth){
    if(depth > 6){ fz_sb_adds(sb, "..."); return; }
    char nb[40];
    switch(v.t){
        case V_NUM: {
            int n = kfmt_double(nb, sizeof nb, v.n);
            fz_sb_addn(sb, nb, n);
            break;
        }
        case V_STR: fz_sb_adds(sb, v.s); break;
        case V_BOOL: fz_sb_adds(sb, v.n ? "true" : "false"); break;
        case V_ARR:
            fz_sb_addc(sb, '[');
            for(int i = 0; i < v.a->len; i++){
                if(i) fz_sb_adds(sb, ", ");
                fz_emit(sb, v.a->items[i], depth + 1);
            }
            fz_sb_addc(sb, ']');
            break;
        case V_BYTES:
            fz_sb_addc(sb, '[');
            for(int i = 0; i < v.by->len; i++){
                if(i) fz_sb_adds(sb, ", ");
                int n = kfmt_double(nb, sizeof nb, (double)v.by->data[i]);
                fz_sb_addn(sb, nb, n);
            }
            fz_sb_addc(sb, ']');
            break;
        case V_DICT:
            fz_sb_addc(sb, '{');
            for(int i = 0; i < v.d->n; i++){
                if(i) fz_sb_adds(sb, ", ");
                fz_sb_adds(sb, v.d->keys[i]);
                fz_sb_adds(sb, ": ");
                fz_emit(sb, v.d->vals[i], depth + 1);
            }
            fz_sb_addc(sb, '}');
            break;
        case V_STRUCT:
            fz_sb_adds(sb, v.o->type);
            fz_sb_addc(sb, '{');
            for(int i = 0; i < v.o->n; i++){
                if(i) fz_sb_adds(sb, ", ");
                fz_sb_adds(sb, v.o->keys[i]);
                fz_sb_adds(sb, ": ");
                fz_emit(sb, v.o->vals[i], depth + 1);
            }
            fz_sb_addc(sb, '}');
            break;
    }
}

char *fz_tostr(Val v){
    Sb sb = { NULL, 0, 0 };
    fz_emit(&sb, v, 0);
    return fz_sb_done(&sb);
}

/* ---------- operators ---------- */
static int cmp3(Val a, Val b){
    if(a.t == V_DICT || b.t == V_DICT){
        if(a.d == b.d) return 0;
        return ((char*)a.d < (char*)b.d) ? -1 : 1;
    }
    if(a.t == V_BYTES || b.t == V_BYTES){
        if(a.by == b.by) return 0;
        return ((char*)a.by < (char*)b.by) ? -1 : 1;
    }
    if(a.t == V_ARR || b.t == V_ARR){
        if(a.a == b.a) return 0;
        return ((char*)a.a < (char*)b.a) ? -1 : 1;
    }
    if(a.t == V_STRUCT || b.t == V_STRUCT){
        if(a.o == b.o) return 0;
        return ((char*)a.o < (char*)b.o) ? -1 : 1;
    }
    if(a.t == V_STR && b.t == V_STR) return strcmp(a.s, b.s);
    if(a.t == V_STR || b.t == V_STR) return strcmp(fz_tostr(a), fz_tostr(b));
    if(a.n < b.n) return -1;
    if(a.n > b.n) return 1;
    return 0;
}

static Val concat2(const char *x, const char *y){
    /* one exact-size allocation (fz_alloc zeroes it, so the terminator is
     * free): building through Sb instead allocated doubling buffers per
     * append, and in a s = s + "x" loop that garbage churn plus the GC
     * collections it triggers dominated (20k appends took ~13 s) */
    size_t lx = strlen(x), ly = strlen(y);
    char *s = fz_alloc(lx + ly + 1);
    memcpy(s, x, lx);
    memcpy(s + lx, y, ly);
    return fz_strv(s);
}

static Val binop(int op, Val a, Val b){
    switch(op){
        case OP_ADD:
            if(a.t == V_STR && b.t == V_STR) return concat2(a.s, b.s);
            if(a.t == V_STR || b.t == V_STR || a.t >= V_ARR || b.t >= V_ARR)
                return concat2(fz_tostr(a), fz_tostr(b));
            return fz_num(fz_numval(a) + fz_numval(b));
        case OP_SUB: return fz_num(fz_numval(a) - fz_numval(b));
        case OP_MUL: return fz_num(fz_numval(a) * fz_numval(b));
        case OP_DIV:
            if(fz_numval(b) == 0) fz_die("division by zero");
            return fz_num(fz_numval(a) / fz_numval(b));
        case OP_MOD:
            if(fz_numval(b) == 0) fz_die("modulo by zero");
            return fz_num(kfmod(fz_numval(a), fz_numval(b)));
        case OP_LT: return fz_bool(cmp3(a, b) < 0);
        case OP_LE: return fz_bool(cmp3(a, b) <= 0);
        case OP_GT: return fz_bool(cmp3(a, b) > 0);
        case OP_GE: return fz_bool(cmp3(a, b) >= 0);
        case OP_EQ: return fz_bool(cmp3(a, b) == 0);
        case OP_NE: return fz_bool(cmp3(a, b) != 0);
    }
    fz_die("internal: bad operator");
    return fz_num(0);
}

/* ---------- indexing, fields ---------- */
/* Dicts are hash-indexed (FNV-1a buckets chaining slot indices through
 * d->next) over insertion-ordered keys/vals arrays, so keys() order and
 * overwrite-in-place semantics are unchanged but lookups are O(1)-ish
 * instead of the old linear scan (100k inserts took ~22s on the host). */
static unsigned dict_hash(const char *k){
    unsigned h = 2166136261u;
    while(*k){ h ^= (unsigned char)*k++; h *= 16777619u; }
    return h;
}
int fz_dict_find(Dict *d, const char *key){
    if(!d->buckets){
        for(int i = 0; i < d->n; i++) if(!strcmp(d->keys[i], key)) return i;
        return -1;
    }
    for(int i = d->buckets[dict_hash(key) % (unsigned)d->nbuckets] - 1; i >= 0; i = d->next[i])
        if(!strcmp(d->keys[i], key)) return i;
    return -1;
}
static void dict_rehash(Dict *d){
    int nb = d->nbuckets ? d->nbuckets * 2 : 64;
    d->buckets = fz_alloc(sizeof(int) * (size_t)nb);   /* zeroed: empty slot = 0 */
    d->nbuckets = nb;
    for(int i = 0; i < d->n; i++){
        unsigned h = dict_hash(d->keys[i]) % (unsigned)nb;
        d->next[i] = d->buckets[h] - 1;
        d->buckets[h] = i + 1;
    }
}
static void dict_set(Val dv, const char *key, Val v){
    Dict *d = dv.d;
    int i = fz_dict_find(d, key);
    if(i >= 0){ d->vals[i] = v; return; }
    if(d->n == d->cap){
        d->cap = d->cap ? d->cap * 2 : 4;
        d->keys = fz_realloc_copy((void*)d->keys, sizeof(char*) * (size_t)d->n, sizeof(char*) * (size_t)d->cap);
        d->vals = fz_realloc_copy(d->vals, sizeof(Val) * (size_t)d->n, sizeof(Val) * (size_t)d->cap);
        d->next = fz_realloc_copy(d->next, sizeof(int) * (size_t)d->n, sizeof(int) * (size_t)d->cap);
    }
    if(!d->buckets || (d->n + 1) * 2 > d->nbuckets) dict_rehash(d);
    unsigned h = dict_hash(key) % (unsigned)d->nbuckets;
    d->keys[d->n] = fz_strdup(key);
    d->vals[d->n] = v;
    d->next[d->n] = d->buckets[h] - 1;
    d->buckets[h] = d->n + 1;
    d->n++;
}
static Val dict_get(Val dv, const char *key){
    int i = fz_dict_find(dv.d, key);
    if(i < 0) fz_die("dict has no key '%s'", key);
    return dv.d->vals[i];
}
static Val index_get(Val o, Val i){
    if(o.t == V_DICT){
        if(i.t != V_STR) fz_die("dict key must be a string");
        return dict_get(o, i.s);
    }
    int idx = (int)fz_numof(i);
    if(o.t == V_ARR){
        if(idx < 0 || idx >= o.a->len) fz_die("array index out of bounds");
        return o.a->items[idx];
    }
    if(o.t == V_STR){
        int n = (int)strlen(o.s);
        if(idx < 0 || idx >= n) fz_die("string index out of bounds");
        char b[2] = { o.s[idx], 0 };
        return fz_strv(fz_strdup(b));
    }
    if(o.t == V_BYTES){
        if(idx < 0 || idx >= o.by->len) fz_die("bytes index out of bounds");
        return fz_num(o.by->data[idx]);
    }
    fz_die("only arrays, strings, bytes and dicts can be indexed");
    return fz_num(0);
}

static void index_set(Val o, Val i, Val v){
    if(o.t == V_DICT){
        if(i.t != V_STR) fz_die("dict key must be a string");
        dict_set(o, i.s, v);
        return;
    }
    int idx = (int)fz_numof(i);
    if(o.t == V_BYTES){
        if(idx < 0 || idx >= o.by->len) fz_die("bytes index out of bounds");
        o.by->data[idx] = (unsigned char)(int)fz_numof(v);
        return;
    }
    if(o.t == V_STR){
        int slen = (int)strlen(o.s);
        if(idx < 0 || idx >= slen) fz_die("string index out of bounds");
        char nc = v.t == V_STR ? (v.s[0] ? v.s[0] : 0) : (char)(int)fz_numof(v);
        if(!nc) fz_die("string index assignment needs a character");
        ((char*)o.s)[idx] = nc;   /* arena strings are mutable */
        return;
    }
    if(o.t != V_ARR) fz_die("only arrays and bytes can be index-assigned");
    if(idx < 0 || idx >= o.a->len) fz_die("array index out of bounds (use push() to grow)");
    o.a->items[idx] = v;
}

static int field_index(Val o, const char *name){
    for(int i = 0; i < o.o->n; i++) if(!strcmp(o.o->keys[i], name)) return i;
    fz_die("struct %s has no field '%s'", o.o->type, name);
    return -1;
}

static Val field_get(Val o, const char *name){
    if(o.t != V_STRUCT) fz_die("field access on a non-struct");
    return o.o->vals[field_index(o, name)];
}

static void field_set(Val o, const char *name, Val v){
    if(o.t != V_STRUCT) fz_die("field assignment on a non-struct");
    o.o->vals[field_index(o, name)] = v;
}

/* ---------- variables ---------- */
static Val var_get(Node *n, Val *loc){
    return n->local ? loc[n->slot] : fz_glob[n->slot];
}
static void var_set(Node *n, Val *loc, Val v){
    if(n->local) loc[n->slot] = v;
    else fz_glob[n->slot] = v;
}

/* ---------- evaluation ---------- */
static int exec(Node *n, Val *loc);

static Val fz_eval_node(Node *n, Val *loc);

/* Call frames live on a fixed value stack, so calls do not allocate. */
#define FZ_STACK_VALS (1 << 18)
#define FZ_MAX_DEPTH 500
static Val fz_stack_main[FZ_STACK_VALS];
static Val *fz_stack = fz_stack_main;        /* a windowed program has a smaller one of its own */
static int fz_stack_cap = FZ_STACK_VALS, fz_max_depth = FZ_MAX_DEPTH;
static int fz_sp, fz_depth;
static char *fz_cstack_top;                  /* a windowed program's own C stack, or NULL */

#ifdef FZ_HOST_TEST
extern void *__libc_stack_end;       /* host test build: the real stack top */
#define FZ_STACK_TOP (fz_cstack_top ? fz_cstack_top : (char*)__libc_stack_end)
#else
extern char stack_top[];             /* top of the kernel stack (boot.asm) */
#define FZ_STACK_TOP (fz_cstack_top ? fz_cstack_top : stack_top)
#endif

void fz_eval_swap(fz_state_t *st, int save){
#define SW(field, var) do { if(save) st->field = var; else var = st->field; } while(0)
    SW(retval, fz_retval); SW(stack, fz_stack); SW(stack_cap, fz_stack_cap); SW(sp, fz_sp);
    SW(depth, fz_depth); SW(max_depth, fz_max_depth); SW(cstack_top, fz_cstack_top);
#undef SW
}

/* Collects garbage. Roots: live call frames, the globals, and the C stack
   (which holds temporaries). The marker and the spilled registers sit in
   this frame, so scanning from it covers everything the caller holds. */
void fz_gc_collect(void){
    volatile char marker = 0;
    __builtin_unwind_init();
    fz_gc_begin();
    fz_gc_mark_range(fz_stack, &fz_stack[fz_sp]);
    fz_gc_mark_range(fz_glob, fz_glob + fz_nglobals);
    fz_gc_mark_range((const void*)&marker, FZ_STACK_TOP);
    fz_gc_drain();
    fz_gc_sweep();
}

void fz_eval_reset(void){ fz_sp = 0; fz_depth = 0; }

/* Calls a user function. Arguments are evaluated in the caller's frame and
   stored in the first slots of the new frame (parameters come first). */
static Val call_user_ex(Node *call, Node *fn, Val *loc, Val first, int has_first){
    int nl = fn->nlocals > 0 ? fn->nlocals : 1;
    if(fz_depth >= fz_max_depth) fz_die("recursion too deep (more than %d calls)", fz_max_depth);
    if(fz_sp + nl > fz_stack_cap) fz_die("out of value stack");
    FZ_TICK();
    Val *frame = &fz_stack[fz_sp];
    fz_sp += nl;
    fz_depth++;
    for(int j = 0; j < nl; j++) frame[j] = fz_num(0);
    int slot = 0;
    if(has_first) frame[slot++] = first;
    for(int i = 0; i < call->nkids; i++)
        frame[slot++] = fz_eval_node(call->kids[i], loc);
    int c = exec(fn->l, frame);
    fz_sp -= nl;
    fz_depth--;
    if(c == X_RET) return fz_retval;
    return fz_num(0);
}
static Val call_user(Node *call, Node *fn, Val *loc){
    return call_user_ex(call, fn, loc, fz_num(0), 0);
}
static const char *type_name(Val v){
    switch(v.t){
        case V_NUM: return "num";
        case V_STR: return "str";
        case V_BOOL: return "bool";
        case V_ARR: return "arr";
        case V_STRUCT: return v.o->type;
        case V_BYTES: return "bytes";
        case V_DICT: return "dict";
        default: return "num";
    }
}

static Val fz_eval_node(Node *n, Val *loc);

/* Leaves (numbers and variables) are read inline, saving a call per node. */
#define EVAL(n, loc) (((n)->t == N_NUM) ? fz_num((n)->num) : \
                      ((n)->t == N_IDENT) ? var_get((n), (loc)) : fz_eval_node((n), (loc)))

static Val fz_eval_node(Node *n, Val *loc){
    if(!n) return fz_num(0);
    switch(n->t){
        case N_NUM: return fz_num(n->num);
        case N_STR: return fz_strv(n->sval);
        case N_BOOL: return fz_bool(n->bval);
        case N_IDENT: return var_get(n, loc);
        case N_BIN: {
            if(n->op == OP_AND){
                Val a = fz_eval_node(n->l, loc);
                if(!fz_truthy(a)) return fz_bool(0);
                Val b = fz_eval_node(n->r, loc);
                return fz_bool(fz_truthy(b));
            }
            if(n->op == OP_OR){
                Val a = fz_eval_node(n->l, loc);
                if(fz_truthy(a)) return fz_bool(1);
                Val b = fz_eval_node(n->r, loc);
                return fz_bool(fz_truthy(b));
            }
            Val a = EVAL(n->l, loc);
            Val b = EVAL(n->r, loc);
            if(a.t == V_NUM && b.t == V_NUM){
                /* fast path: plain numbers */
                switch(n->op){
                    case OP_ADD: return fz_num(a.n + b.n);
                    case OP_SUB: return fz_num(a.n - b.n);
                    case OP_MUL: return fz_num(a.n * b.n);
                    case OP_LT: return fz_bool(a.n < b.n);
                    case OP_LE: return fz_bool(a.n <= b.n);
                    case OP_GT: return fz_bool(a.n > b.n);
                    case OP_GE: return fz_bool(a.n >= b.n);
                    case OP_EQ: return fz_bool(a.n == b.n);
                    case OP_NE: return fz_bool(a.n != b.n);
                    case OP_DIV: if(b.n != 0) return fz_num(a.n / b.n); break;
                    case OP_MOD: if(b.n != 0) return fz_num(kfmod(a.n, b.n)); break;
                    default: break;
                }
            }
            return binop(n->op, a, b);
        }
        case N_UN: {
            Val a = fz_eval_node(n->l, loc);
            if(n->op == OP_NEG) return fz_num(-fz_numval(a));
            return fz_bool(!fz_truthy(a));
        }
        case N_TERNARY: {
            Val c = fz_eval_node(n->l, loc);
            return fz_eval_node(fz_truthy(c) ? n->r : n->els, loc);
        }
        case N_ARRAYLIT: {
            Arr *a = fz_arr_new();
            for(int i = 0; i < n->nkids; i++){
                Val v = fz_eval_node(n->kids[i], loc);
                fz_arr_push(a, v);
            }
            return fz_arrv(a);
        }
        case N_INDEX: {
            Val o = fz_eval_node(n->l, loc);
            Val i = fz_eval_node(n->r, loc);
            return index_get(o, i);
        }
        case N_FIELD: {
            Val o = fz_eval_node(n->l, loc);
            return field_get(o, n->sval);
        }
        case N_STRUCTLIT: {
            StructDef *sd = &fz_structs[n->structidx];
            Obj *o = fz_alloc(sizeof(Obj));
            o->type = sd->name;
            o->keys = sd->keys;
            o->n = sd->n;
            o->vals = fz_alloc(sizeof(Val) * (size_t)(sd->n ? sd->n : 1));
            for(int i = 0; i < n->nkids; i++){
                Val v = fz_eval_node(n->kids[i], loc);
                o->vals[i] = v;
            }
            return fz_objv(o);
        }
        case N_CALL: {
            if(n->builtin){
                Val args[FZ_MAX_ARGS];
                int na = n->nkids;
                for(int i = 0; i < na; i++) args[i] = fz_eval_node(n->kids[i], loc);
                return fz_builtin_call(n->builtin - 1, args, na);
            }
            return call_user(n, n->fn, loc);
        }
        case N_METHOD: {
            /* dispatch on receiver type name to fn <Type>_<method>(recv, args...) */
            Val recv = fz_eval_node(n->l, loc);
            const char *tn = type_name(recv);
            char fname[128];
            int m = 0;
            for(const char *p = tn; *p && m < 100; p++) fname[m++] = *p;
            fname[m++] = '_';
            for(const char *p = n->sval; *p && m < 126; p++) fname[m++] = *p;
            fname[m] = 0;
            Node *fn = fz_fn_find(fname);
            if(!fn) fz_die("no method '%s' on type '%s'", n->sval, tn);
            if(fn->nparams != n->nkids + 1)
                fz_die("function '%s' takes %d argument(s), got %d", fname, fn->nparams, n->nkids + 1);
            return call_user_ex(n, fn, loc, recv, 1);
        }
        case N_DICTLIT: {
            Dict *d = fz_alloc(sizeof(Dict));
            Val dv = fz_dictv(d);
            for(int i = 0; i + 1 < n->nkids; i += 2){
                Val k = fz_eval_node(n->kids[i], loc);
                if(k.t != V_STR) fz_die("dict key must be a string");
                Val v = fz_eval_node(n->kids[i + 1], loc);
                dict_set(dv, k.s, v);
            }
            return dv;
        }
        case N_ASSIGN: {   /* assignment as an expression (++ in expressions) */
            Val v = fz_eval_node(n->l, loc);
            var_set(n, loc, v);
            return v;
        }
        case N_SETINDEX: {
            Val o = fz_eval_node(n->l, loc);
            Val i = fz_eval_node(n->r, loc);
            Val v = fz_eval_node(n->els, loc);
            index_set(o, i, v);
            return v;
        }
        case N_SETFIELD: {
            Val o = fz_eval_node(n->l, loc);
            Val v = fz_eval_node(n->r, loc);
            field_set(o, n->sval, v);
            return v;
        }
        default:
            fz_die("internal: bad expression");
    }
    return fz_num(0);
}

static void print_line(Node *n, Val *loc){
    Sb sb = { NULL, 0, 0 };
    for(int i = 0; i < n->nkids; i++){
        if(i) fz_sb_addc(&sb, ' ');
        Val v = fz_eval_node(n->kids[i], loc);
        fz_emit(&sb, v, 0);
    }
    fz_sb_addc(&sb, '\n');
    console_puts(fz_sb_done(&sb));
}

static int exec(Node *n, Val *loc){
    if(!n) return X_NORMAL;
    fz_file = n->file;
    fz_line = n->line;
    switch(n->t){
        case N_EXPRSTMT:
            if(n->l) (void)fz_eval_node(n->l, loc);
            return X_NORMAL;
        case N_GLOBAL:
            return X_NORMAL;   /* scope declaration only */
        case N_ASSIGN: {
            Val v = EVAL(n->l, loc);
            var_set(n, loc, v);
            return X_NORMAL;
        }
        case N_SETINDEX: {
            Val o = fz_eval_node(n->l, loc);
            Val i = fz_eval_node(n->r, loc);
            Val v = EVAL(n->els, loc);
            index_set(o, i, v);
            return X_NORMAL;
        }
        case N_SETFIELD: {
            Val o = fz_eval_node(n->l, loc);
            Val v = fz_eval_node(n->r, loc);
            field_set(o, n->sval, v);
            return X_NORMAL;
        }
        case N_PRINT:
            print_line(n, loc);
            return X_NORMAL;
        case N_IF: {
            Val c = EVAL(n->l, loc);
            if(fz_truthy(c)) return exec(n->r, loc);
            if(n->els) return exec(n->els, loc);
            return X_NORMAL;
        }
        case N_SWITCH: {
            Val v = EVAL(n->l, loc);
            for(int i = 0; i < n->nkids; i++){
                Node *c = n->kids[i];
                int match;
                if(c->bval){
                    match = 1;
                    /* default only reaches here if no earlier case matched:
                       earlier cases were already checked in order, but a
                       later case could still match — handled by scanning
                       non-default cases first below. To keep simple source
                       order semantics, treat default as last-resort. */
                    continue;
                }
                Val cv = fz_eval_node(c->l, loc);
                match = (cmp3(v, cv) == 0);
                if(match){
                    int r = exec(c->r, loc);
                    if(r == X_RET) return r;
                    if(r == X_CONT) return r;
                    return X_NORMAL;   /* case body ran; break/normal ends switch */
                }
            }
            for(int i = 0; i < n->nkids; i++){
                Node *c = n->kids[i];
                if(c->bval){
                    int r = exec(c->r, loc);
                    if(r == X_RET) return r;
                    if(r == X_CONT) return r;
                    return X_NORMAL;
                }
            }
            return X_NORMAL;
        }
        case N_WHILE:
            while(1){
                FZ_TICK();
                Val c = EVAL(n->l, loc);
                if(!fz_truthy(c)) break;
                int r = exec(n->r, loc);
                if(r == X_BREAK) break;
                if(r == X_RET) return r;
            }
            return X_NORMAL;
        case N_FOR:
            if(n->bval){
                double lo = kfloor(fz_numof(fz_eval_node(n->kids[0], loc)));
                double hi = kfloor(fz_numof(fz_eval_node(n->kids[1], loc)));
                for(double i = lo; i < hi; i += 1){
                    FZ_TICK();
                    var_set(n, loc, fz_num(i));
                    int r = exec(n->r, loc);
                    if(r == X_BREAK) break;
                    if(r == X_RET) return r;
                }
            } else {
                Val a = fz_eval_node(n->l, loc);
                if(a.t != V_ARR) fz_die("for..in expects an array (or range())");
                for(int i = 0; i < a.a->len; i++){
                    FZ_TICK();
                    var_set(n, loc, a.a->items[i]);
                    int r = exec(n->r, loc);
                    if(r == X_BREAK) break;
                    if(r == X_RET) return r;
                }
            }
            return X_NORMAL;
        case N_BLOCK:
            for(int i = 0; i < n->nkids; i++){
                int r = exec(n->kids[i], loc);
                if(r != X_NORMAL) return r;
            }
            return X_NORMAL;
        case N_RET:
            fz_retval = n->l ? fz_eval_node(n->l, loc) : fz_num(0);
            return X_RET;
        case N_BREAK: return X_BREAK;
        case N_CONTINUE: return X_CONT;
        case N_EXIT:
            fz_finish(0);
        default:
            return X_NORMAL;
    }
}

int fz_run_program(void){
    for(int i = 0; i < fz_program->nkids; i++){
        int r = exec(fz_program->kids[i], NULL);
        if(r == X_RET) break;   /* a top-level 'ret' ends the program */
    }
    return 0;
}
