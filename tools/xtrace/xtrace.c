/* xtrace: LD_PRELOAD interposer for Xlib window lifecycle.
 * Logs CREATE/CONFIGURE/MAP/UNMAP/DESTROY/NAME events (with full
 * current geometry per window) to the file named by AM_XTRACE.
 * Hooks: XCreateWindow, XCreateSimpleWindow, XConfigureWindow,
 * XMoveResizeWindow, XMoveWindow, XResizeWindow, XMapWindow,
 * XUnmapWindow, XDestroyWindow, XStoreName, XSetWMName.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

typedef struct {
    Window id;
    Window parent;
    int x, y, w, h, border;
    int seen;
} WinState;

static WinState wins[16384];
static int nwins;
static FILE *logf;

static void open_log(void) {
    if (logf) return;
    const char *p = getenv("AM_XTRACE");
    if (!p) return;
    logf = fopen(p, "a");
    if (logf) setvbuf(logf, NULL, _IOLBF, 0);
}

static WinState *state_for(Window id, int create) {
    for (int i = 0; i < nwins; i++)
        if (wins[i].id == id) return &wins[i];
    if (!create || nwins >= 16384) return NULL;
    WinState *s = &wins[nwins++];
    memset(s, 0, sizeof(*s));
    s->id = id;
    return s;
}

static void log_state(const char *ev, WinState *s) {
    if (!logf || !s) return;
    fprintf(logf, "%s id=%lu parent=%lu x=%d y=%d w=%d h=%d border=%d\n",
            ev, (unsigned long)s->id, (unsigned long)s->parent,
            s->x, s->y, s->w, s->h, s->border);
    fflush(logf);
}

/* ---- XCreateWindow ---- */
typedef Window (*CreateWindowFn)(Display *, Window, int, int, unsigned int,
                                 unsigned int, unsigned int, int, unsigned int,
                                 Visual *, unsigned long,
                                 XSetWindowAttributes *);
Window XCreateWindow(Display *d, Window parent, int x, int y,
                     unsigned int w, unsigned int h, unsigned int border,
                     int depth, unsigned int clazz, Visual *vis,
                     unsigned long mask, XSetWindowAttributes *attrs) {
    static CreateWindowFn real;
    if (!real) real = (CreateWindowFn)dlsym(RTLD_NEXT, "XCreateWindow");
    Window id = real(d, parent, x, y, w, h, border, depth, clazz, vis, mask, attrs);
    open_log();
    WinState *s = state_for(id, 1);
    if (s) {
        s->parent = parent; s->x = x; s->y = y;
        s->w = (int)w; s->h = (int)h; s->border = (int)border; s->seen = 1;
        log_state("CREATE", s);
    }
    return id;
}

/* ---- XCreateSimpleWindow ---- */
typedef Window (*CreateSimpleFn)(Display *, Window, int, int, unsigned int,
                                 unsigned int, unsigned long, unsigned long,
                                 unsigned long);
Window XCreateSimpleWindow(Display *d, Window parent, int x, int y,
                           unsigned int w, unsigned int h,
                           unsigned int border, unsigned long bpix,
                           unsigned long bgpix) {
    static CreateSimpleFn real;
    if (!real) real = (CreateSimpleFn)dlsym(RTLD_NEXT, "XCreateSimpleWindow");
    Window id = real(d, parent, x, y, w, h, border, bpix, bgpix);
    open_log();
    WinState *s = state_for(id, 1);
    if (s) {
        s->parent = parent; s->x = x; s->y = y;
        s->w = (int)w; s->h = (int)h; s->border = (int)border; s->seen = 1;
        log_state("CREATE", s);
    }
    return id;
}

/* ---- XConfigureWindow ---- */
typedef int (*ConfigureFn)(Display *, Window, unsigned int, XWindowChanges *);
int XConfigureWindow(Display *d, Window w, unsigned int mask,
                     XWindowChanges *ch) {
    static ConfigureFn real;
    if (!real) real = (ConfigureFn)dlsym(RTLD_NEXT, "XConfigureWindow");
    int r = real(d, w, mask, ch);
    open_log();
    WinState *s = state_for(w, 0);
    if (s) {
        if (mask & CWX) s->x = ch->x;
        if (mask & CWY) s->y = ch->y;
        if (mask & CWWidth) s->w = ch->width;
        if (mask & CWHeight) s->h = ch->height;
        if (mask & CWBorderWidth) s->border = ch->border_width;
        log_state("CONFIGURE", s);
    }
    return r;
}

/* ---- XMoveResizeWindow / XMoveWindow / XResizeWindow ---- */
typedef int (*MoveResizeFn)(Display *, Window, int, int, unsigned int, unsigned int);
int XMoveResizeWindow(Display *d, Window w, int x, int y,
                      unsigned int width, unsigned int height) {
    static MoveResizeFn real;
    if (!real) real = (MoveResizeFn)dlsym(RTLD_NEXT, "XMoveResizeWindow");
    int r = real(d, w, x, y, width, height);
    open_log();
    WinState *s = state_for(w, 0);
    if (s) { s->x = x; s->y = y; s->w = (int)width; s->h = (int)height;
             log_state("CONFIGURE", s); }
    return r;
}

typedef int (*MoveFn)(Display *, Window, int, int);
int XMoveWindow(Display *d, Window w, int x, int y) {
    static MoveFn real;
    if (!real) real = (MoveFn)dlsym(RTLD_NEXT, "XMoveWindow");
    int r = real(d, w, x, y);
    open_log();
    WinState *s = state_for(w, 0);
    if (s) { s->x = x; s->y = y; log_state("CONFIGURE", s); }
    return r;
}

typedef int (*ResizeFn)(Display *, Window, unsigned int, unsigned int);
int XResizeWindow(Display *d, Window w, unsigned int width, unsigned int height) {
    static ResizeFn real;
    if (!real) real = (ResizeFn)dlsym(RTLD_NEXT, "XResizeWindow");
    int r = real(d, w, width, height);
    open_log();
    WinState *s = state_for(w, 0);
    if (s) { s->w = (int)width; s->h = (int)height; log_state("CONFIGURE", s); }
    return r;
}

/* ---- map/unmap/destroy ---- */
typedef int (*WinFn)(Display *, Window);
static int log_simple(const char *name, Display *d, Window w) {
    WinFn real = (WinFn)dlsym(RTLD_NEXT, name);
    int r = real ? real(d, w) : 0;
    open_log();
    if (logf) {
        fprintf(logf, "%s id=%lu\n", name, (unsigned long)w);
        fflush(logf);
    }
    return r;
}
int XMapWindow(Display *d, Window w) { return log_simple("XMapWindow", d, w); }
int XUnmapWindow(Display *d, Window w) { return log_simple("XUnmapWindow", d, w); }
int XDestroyWindow(Display *d, Window w) {
    int r = log_simple("XDestroyWindow", d, w);
    WinState *s = state_for(w, 0);
    if (s) s->seen = 0;
    return r;
}

/* ---- names ---- */
typedef int (*StoreNameFn)(Display *, Window, const char *);
int XStoreName(Display *d, Window w, const char *name) {
    static StoreNameFn real;
    if (!real) real = (StoreNameFn)dlsym(RTLD_NEXT, "XStoreName");
    int r = real(d, w, name);
    open_log();
    if (logf && name) {
        fprintf(logf, "NAME id=%lu \"%s\"\n", (unsigned long)w, name);
        fflush(logf);
    }
    return r;
}

typedef void (*SetWMNameFn)(Display *, Window, XTextProperty *);
void XSetWMName(Display *d, Window w, XTextProperty *prop) {
    static SetWMNameFn real;
    if (!real) real = (SetWMNameFn)dlsym(RTLD_NEXT, "XSetWMName");
    real(d, w, prop);
    open_log();
    if (logf && prop && prop->value && prop->format == 8) {
        fprintf(logf, "NAME id=%lu \"%.*s\"\n", (unsigned long)w,
                (int)prop->nitems, prop->value);
        fflush(logf);
    }
}
