/* fuss_int.h — internal types for the in-kernel Fuss interpreter.
 * Language semantics follow the host compiler (fussc) in ~/py/fuss. */
#ifndef AMDROID_FUSS_INT_H
#define AMDROID_FUSS_INT_H
#include "amdroid/types.h"

/* ---------- values ---------- */
enum { V_NUM, V_STR, V_BOOL, V_ARR, V_STRUCT, V_BYTES, V_DICT };

typedef struct Val Val;
typedef struct Arr { Val *items; int len, cap; } Arr;
typedef struct Obj { const char *type; const char **keys; Val *vals; int n; } Obj;
typedef struct Bytes { unsigned char *data; int len, cap; } Bytes;
typedef struct Dict { const char **keys; Val *vals; int n, cap; int *buckets; int *next; int nbuckets; } Dict;   /* buckets/next: hash index into the insertion-ordered keys/vals */
struct Val { u8 t; union { double n; const char *s; Arr *a; Obj *o; Bytes *by; Dict *d; }; };  /* 16 bytes */

static inline Val fz_num(double d){ Val v; v.t = V_NUM; v.n = d; return v; }
static inline Val fz_bool(int b){ Val v; v.t = V_BOOL; v.n = b ? 1 : 0; return v; }
static inline Val fz_strv(const char *s){ Val v; v.t = V_STR; v.s = s; return v; }
static inline Val fz_arrv(Arr *a){ Val v; v.t = V_ARR; v.a = a; return v; }
static inline Val fz_objv(Obj *o){ Val v; v.t = V_STRUCT; v.o = o; return v; }
static inline Val fz_bytesv(Bytes *b){ Val v; v.t = V_BYTES; v.by = b; return v; }
static inline Val fz_dictv(Dict *d){ Val v; v.t = V_DICT; v.d = d; return v; }
/* numeric value for arithmetic: strings, arrays and structs count as 0 */
static inline double fz_numval(Val v){ return (v.t == V_NUM || v.t == V_BOOL) ? v.n : 0.0; }

/* ---------- AST ---------- */
typedef enum {
    N_NUM, N_STR, N_BOOL, N_IDENT, N_BIN, N_UN, N_ARRAYLIT, N_INDEX, N_SETINDEX,
    N_FIELD, N_SETFIELD, N_ASSIGN, N_PRINT, N_IF, N_WHILE, N_FOR, N_BLOCK,
    N_CALL, N_FN, N_RET, N_EXPRSTMT, N_STRUCTDEF, N_STRUCTLIT, N_BREAK, N_CONTINUE, N_EXIT,
    N_DICTLIT,   /* kids: key,value,key,value... (keys are N_STR) */
    N_METHOD,    /* sval: method name; l: receiver; kids: args */
    N_TERNARY,   /* l: cond, r: then, els: else */
    N_SWITCH,    /* l: scrutinee, kids: N_CASE (l: value or NULL, r: block, bval: 1=default) */
    N_CASE,
    N_GLOBAL     /* kids: N_IDENT names declared global in this fn */
} NodeType;

enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_LT, OP_LE, OP_GT, OP_GE,
       OP_EQ, OP_NE, OP_AND, OP_OR, OP_NEG, OP_NOT };

typedef struct Node Node;
struct Node {
    NodeType t;
    double num;
    const char *sval;
    int bval;                 /* N_BOOL value; N_FOR: 1 for range(lo, hi) form */
    int op;                   /* N_BIN / N_UN operator */
    Node *l, *r, *els;
    Node **kids;
    int nkids, cap;
    int line;
    const char *file;
    int local, slot;         /* resolved storage for N_IDENT / N_ASSIGN / N_FOR */
    Node *fn;                 /* N_CALL: target user function (an N_FN node) */
    int builtin;              /* N_CALL: builtin index + 1, or 0 */
    int structidx;            /* N_STRUCTLIT: index into fz_structs */
    /* N_FN only: frame layout. Parameters come first, then locals. */
    int nparams, nlocals, lcap;
    const char **lnames;
};

typedef struct { const char *name; const char **keys; int n; } StructDef;
#define FZ_MAX_STRUCTS 64
#define FZ_MAX_ARGS 12

/* string builder */
typedef struct { char *b; int len, cap; } Sb;
void fz_sb_addn(Sb *sb, const char *s, int n);
void fz_sb_adds(Sb *sb, const char *s);
void fz_sb_addc(Sb *sb, char c);
char *fz_sb_done(Sb *sb);

/* ---------- global state (front.c / run.c) ---------- */
extern Node *fz_program;
extern int fz_nglobals;
extern Val *fz_glob;
extern StructDef fz_structs[FZ_MAX_STRUCTS];
extern int fz_nstructs;
extern const char *fz_file;
extern int fz_line;

/* ---------- errors (run.c) ---------- */
void fz_die(const char *fmt, ...) __attribute__((noreturn)); /* report at fz_file:fz_line and stop */
void fz_finish(int code) __attribute__((noreturn));
void fz_report(const char *file, int line, const char *fmt, ...); /* records a compile error and continues */
extern int fz_error_count;

/* ---------- front end (front.c) ---------- */
void fz_reset(void);
void fz_eval_reset(void);
void fz_compile_main(const char *name, const char *text);
void fz_resolve(void);
int  fz_canon_path(const char *in, char *out, int cap);  /* "DIR/NAME.EXT" upper-case, or 0 */

/* ---------- runtime memory (gc.c) ---------- */
void *fz_alloc(size_t n);                    /* zeroed; may collect garbage */
void *fz_realloc_copy(void *old, size_t oldn, size_t newn);
char *fz_strdup(const char *s);
char *fz_strndup(const char *s, size_t n);
void fz_gc_collect(void);                    /* eval.c: scans the roots */
void fz_gc_begin(void);
void fz_gc_mark_range(const void *lo, const void *hi);
void fz_gc_drain(void);
void fz_gc_sweep(void);

/* ---------- files (run.c) ---------- */
int fz_read_fat(const char *name, char **text, u32 *len);

/* ---------- evaluation (eval.c) ---------- */
int   fz_run_program(void);
double fz_numof(Val v);
int   fz_truthy(Val v);
char *fz_tostr(Val v);
void  fz_emit(Sb *sb, Val v, int depth);
void  fz_arr_push(Arr *a, Val v);
Arr  *fz_arr_new(void);
Node *fz_fn_find(const char *name);   /* front.c: user function by name, or NULL */
int   fz_dict_find(Dict *d, const char *key);   /* eval.c: index or -1 */

/* ---------- one program's interpreter state ----------
 * Everything the interpreter keeps in globals, so a program running in a window can be
 * switched out (fz_state_save) while another runs, then switched back in (fz_state_load). */
typedef struct {
    /* front.c */
    Node *program; int nglobals; Val *glob; StructDef structs[FZ_MAX_STRUCTS]; int nstructs;
    const char **declared; int ndeclared, capdeclared;
    const char **visited; int nvisited, capvisited;
    Node **fns; int nfns, capfns;
    const char **gnames; int ngnames, capgnames;
    void *parser; void **cur_rec; int errdepth;
    /* eval.c */
    Val retval; Val *stack; int stack_cap, sp, depth, max_depth; char *cstack_top;
    /* run.c */
    const char *file; int line, error_count; void *jb[5]; int run_status;
    /* lib.c */
    u64 rng_state; int rng_seeded; Arr *files_acc;
    /* gc.c */
    unsigned char *arena_mem, *arena_lo, *arena_hi; void *freelist; void *blkindex; size_t nblk, blkcap;
    void *mstack; size_t nmstack, capmstack; u32 arena_want;
} fz_state_t;
void fz_state_save(fz_state_t *s);
void fz_state_load(const fz_state_t *s);
void fz_front_swap(fz_state_t *s, int save);
void fz_eval_swap(fz_state_t *s, int save);
void fz_run_swap(fz_state_t *s, int save);
void fz_lib_swap(fz_state_t *s, int save);
void fz_gc_swap(fz_state_t *s, int save);
void fz_gc_release(fz_state_t *s);           /* frees a saved state's heap */
void fz_gc_arena_want(u32 want);             /* gc.c: arena size for the next arena_init */

/* ---------- programs running in windows (task.c) ---------- */
struct fz_task;
extern struct fz_task *fz_task_cur;          /* the windowed program running now, or NULL */
extern int fz_task_steps;
void fz_task_check(void);                    /* every so many steps: maybe give the CPU back */
#define FZ_TICK() do { if(fz_task_cur && ++fz_task_steps >= 512) fz_task_check(); } while(0)
void fz_task_present(void);                  /* fb_present: a frame is ready */
void fz_task_sleep(u32 ms);
void fz_task_wait(void);                     /* nothing to do until the next tick */
int  fz_task_key(void);                      /* -1 when none */
void fz_task_key_unget(int c);               /* put one key back for poll_key() */
int  fz_task_key_down(int c);                /* 1 while that key is held down */
int  fz_task_click(void);                    /* 1 when the window was clicked */
int  fz_task_click_x(void);
int  fz_task_click_y(void);
void fz_task_mouse_state(int *x, int *y, int *down);
const char *fz_task_prog_path(void);   /* the running program's path, or "" */
void fz_cons_mouse_note(int x, int y, int down, int pressed);  /* lib.c: ui.c shares its console pointer here */
void fz_task_set_hide_cursor(int on);
void fz_task_error(const char *msg);

/* ---------- builtins (lib.c, r3d.c) ---------- */
typedef Val (*bfn_t)(Val *a, int n);
typedef struct { const char *name; int argc; bfn_t fn; } BDef;
extern const BDef r3d_defs[];            /* r3d.c: textures, the 3D view, sprites */
extern const int r3d_ndefs;
extern const BDef fnet_defs[];           /* fnet.c: UDP networking */
extern const int fnet_ndefs;
void fnet_release(void *owner);
void fz_release_resources(void *owner);  /* a program ended: textures, picture, sounds, sockets */
extern const BDef snd_defs[];            /* snd.c: sound effects and a mixer */
extern const int snd_ndefs;
void snd_release(void *owner);
extern const BDef ui_defs[];             /* ui.c: immediate-mode widgets (mui painters) */
extern const int ui_ndefs;
void ui_release(void *owner);
extern const BDef m3d_defs[];            /* m3d.c: real 3D boxes/wedges, a perspective camera */
extern const int m3d_ndefs;
extern const BDef mesh_defs[];           /* mesh.c: .obj/.gltf/.glb/.fbx loading for editors */
extern const int mesh_ndefs;
void mesh_release(void *owner);
extern const BDef aw_defs[];             /* aw.c: AW (Any Widget) declarative layout GUI */
extern const int aw_ndefs;
void aw_release(void *owner);
void m3d_release(void *owner);
void snd_pump(void);
void r3d_release(void *owner);           /* a program ended: give back its textures and picture */
int  fz_builtin_find(const char *name);
int  fz_builtin_argc(int id);     /* -1 = any count */
Val  fz_builtin_call(int id, Val *args, int nargs);

#endif
