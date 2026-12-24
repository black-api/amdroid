/* gtrace: LD_PRELOAD interposer for GTK3 runtime extraction.
 * Hooks: g_signal_connect_data, gtk_widget_size_allocate,
 * gtk_widget_set_sensitive, gtk_window_set_title,
 * gtk_button_set_label, gtk_label_set_text, gtk_entry_set_text.
 * Logs SIGNAL/ALLOC/SENSITIVE/TITLE/TEXT events to $AM_GTRACE.
 * ALLOC lines are emitted only when a widget's allocation changes.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <gtk/gtk.h>

typedef struct {
    gpointer inst;
    int x, y, w, h;
} SeenAlloc;

static SeenAlloc seen[32768];
static int nseen;
static long nlines;
static FILE *logf;

#define MAXLINES 400000

static void open_log(void) {
    if (logf) return;
    const char *p = getenv("AM_GTRACE");
    if (!p) return;
    logf = fopen(p, "a");
    if (logf) setvbuf(logf, NULL, _IOLBF, 0);
}

static const char *type_name(gpointer inst) {
    if (!inst || !G_IS_OBJECT(inst)) return "?";
    return g_type_name(G_OBJECT_TYPE(inst));
}

static void logline(const char *fmt, ...) {
    if (!logf || nlines++ > MAXLINES) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fputc('\n', logf);
    fflush(logf);
}

/* ---- g_signal_connect_data ---- */
typedef gulong (*ConnectFn)(gpointer, const gchar *, GCallback, gpointer,
                            GClosureNotify, GConnectFlags);
static ConnectFn real_connect_fn;

static void log_text_at_alloc(GtkWidget *w);

static void on_size_allocate(GtkWidget *widget, GtkAllocation *allocation,
                             gpointer data) {
    (void)data;
    open_log();
    if (!logf || !allocation) return;
    SeenAlloc *s = NULL;
    for (int i = 0; i < nseen; i++)
        if (seen[i].inst == widget) { s = &seen[i]; break; }
    if (!s) {
        if (nseen >= 32768) return;
        s = &seen[nseen++];
        s->inst = widget;
        s->x = s->y = s->w = s->h = -999999;
        log_text_at_alloc(widget);
    }
    if (s->x != allocation->x || s->y != allocation->y ||
        s->w != allocation->width || s->h != allocation->height) {
        s->x = allocation->x; s->y = allocation->y;
        s->w = allocation->width; s->h = allocation->height;
        logline("ALLOC inst=%p type=%s x=%d y=%d w=%d h=%d", widget,
                type_name(widget), allocation->x, allocation->y,
                allocation->width, allocation->height);
    }
}

static void log_text_at_alloc(GtkWidget *w) {
    const gchar *t = NULL;
    if (GTK_IS_LABEL(w)) t = gtk_label_get_text(GTK_LABEL(w));
    else if (GTK_IS_BUTTON(w)) t = gtk_button_get_label(GTK_BUTTON(w));
    else if (GTK_IS_ENTRY(w)) t = gtk_entry_get_text(GTK_ENTRY(w));
    if (t && *t) {
        char buf[1024];
        size_t j = 0;
        for (size_t i = 0; t[i] && j < sizeof(buf) - 2; i++)
            buf[j++] = (t[i] == '"' || t[i] == '\n') ? ' ' : t[i];
        buf[j] = 0;
        logline("TEXT inst=%p type=%s text=\"%s\"", w, type_name(w), buf);
    }
}

static void hook_widget(GtkWidget *w) {
    if (!real_connect_fn || !w || !GTK_IS_WIDGET(w)) return;
    real_connect_fn(w, "size-allocate",
                    G_CALLBACK(on_size_allocate), NULL, NULL, 0);
}

gulong g_signal_connect_data(gpointer instance, const gchar *detailed_signal,
                             GCallback c_handler, gpointer data,
                             GClosureNotify destroy_data,
                             GConnectFlags connect_flags) {
    if (!real_connect_fn)
        real_connect_fn = (ConnectFn)dlsym(RTLD_NEXT, "g_signal_connect_data");
    gulong id = real_connect_fn(instance, detailed_signal, c_handler, data,
                                destroy_data, connect_flags);
    open_log();
    logline("SIGNAL inst=%p type=%s signal=%s handler=%p",
            instance, type_name(instance), detailed_signal ? detailed_signal : "?",
            (void *)c_handler);
    if (instance && G_IS_OBJECT(instance) && GTK_IS_WIDGET((GtkWidget *)instance))
        hook_widget((GtkWidget *)instance);
    return id;
}

/* ---- gtk_widget_show_all: hook the shown widget too ---- */
void gtk_widget_show_all(GtkWidget *widget) {
    static void (*real)(GtkWidget *);
    if (!real)
        real = (void (*)(GtkWidget *))dlsym(RTLD_NEXT, "gtk_widget_show_all");
    if (!real_connect_fn)
        real_connect_fn = (ConnectFn)dlsym(RTLD_NEXT, "g_signal_connect_data");
    open_log();
    hook_widget(widget);
    real(widget);
}

/* ---- gtk_widget_size_allocate ---- */
void gtk_widget_size_allocate(GtkWidget *widget, GtkAllocation *allocation) {
    static void (*real)(GtkWidget *, GtkAllocation *);
    if (!real)
        real = (void (*)(GtkWidget *, GtkAllocation *))
            dlsym(RTLD_NEXT, "gtk_widget_size_allocate");
    real(widget, allocation);
    open_log();
    if (!logf || !allocation) return;
    SeenAlloc *s = NULL;
    for (int i = 0; i < nseen; i++)
        if (seen[i].inst == widget) { s = &seen[i]; break; }
    if (!s) {
        if (nseen >= 32768) return;
        s = &seen[nseen++];
        s->inst = widget;
        s->x = s->y = s->w = s->h = -999999;
    }
    if (s->x != allocation->x || s->y != allocation->y ||
        s->w != allocation->width || s->h != allocation->height) {
        s->x = allocation->x; s->y = allocation->y;
        s->w = allocation->width; s->h = allocation->height;
        logline("ALLOC inst=%p type=%s x=%d y=%d w=%d h=%d", widget,
                type_name(widget), allocation->x, allocation->y,
                allocation->width, allocation->height);
    }
}

/* ---- gdk_window_move_resize: input widgets own a GdkWindow whose
 * geometry tracks their allocation (called cross-library from GTK) ---- */
void gdk_window_move_resize(GdkWindow *window, gint x, gint y,
                            gint width, gint height) {
    static void (*real)(GdkWindow *, gint, gint, gint, gint);
    if (!real)
        real = (void (*)(GdkWindow *, gint, gint, gint, gint))
            dlsym(RTLD_NEXT, "gdk_window_move_resize");
    real(window, x, y, width, height);
    open_log();
    if (!logf || !window) return;
    gpointer ud = gdk_window_get_user_data(window);
    if (!ud || !GTK_IS_WIDGET((GtkWidget *)ud)) return;
    GtkWidget *w = (GtkWidget *)ud;
    SeenAlloc *s = NULL;
    for (int i = 0; i < nseen; i++)
        if (seen[i].inst == w) { s = &seen[i]; break; }
    if (!s) {
        if (nseen >= 32768) return;
        s = &seen[nseen++];
        s->inst = w;
        s->x = s->y = s->w = s->h = -999999;
        log_text_at_alloc(w);
    }
    if (s->x != x || s->y != y || s->w != width || s->h != height) {
        s->x = x; s->y = y; s->w = width; s->h = height;
        logline("ALLOC inst=%p type=%s x=%d y=%d w=%d h=%d", w,
                type_name(w), x, y, width, height);
    }
}

/* ---- gtk_widget_set_sensitive ---- */
void gtk_widget_set_sensitive(GtkWidget *widget, gboolean sensitive) {
    static void (*real)(GtkWidget *, gboolean);
    if (!real)
        real = (void (*)(GtkWidget *, gboolean))
            dlsym(RTLD_NEXT, "gtk_widget_set_sensitive");
    real(widget, sensitive);
    open_log();
    logline("SENSITIVE inst=%p type=%s sensitive=%d", widget,
            type_name(widget), sensitive ? 1 : 0);
}

/* ---- gtk_window_set_title ---- */
void gtk_window_set_title(GtkWindow *window, const gchar *title) {
    static void (*real)(GtkWindow *, const gchar *);
    if (!real)
        real = (void (*)(GtkWindow *, const gchar *))
            dlsym(RTLD_NEXT, "gtk_window_set_title");
    real(window, title);
    open_log();
    logline("TITLE inst=%p type=%s title=\"%s\"", window, type_name(window),
            title ? title : "");
}

/* ---- text setters ---- */
static void log_text(gpointer inst, const gchar *text) {
    if (!logf || !text) return;
    /* escape quotes/newlines crudely for parsing */
    char buf[1024];
    size_t j = 0;
    for (size_t i = 0; text[i] && j < sizeof(buf) - 2; i++) {
        if (text[i] == '"' || text[i] == '\n') buf[j++] = ' ';
        else buf[j++] = text[i];
    }
    buf[j] = 0;
    logline("TEXT inst=%p type=%s text=\"%s\"", inst, type_name(inst), buf);
}

void gtk_button_set_label(GtkButton *button, const gchar *label) {
    static void (*real)(GtkButton *, const gchar *);
    if (!real)
        real = (void (*)(GtkButton *, const gchar *))
            dlsym(RTLD_NEXT, "gtk_button_set_label");
    real(button, label);
    open_log();
    log_text(button, label);
}

void gtk_label_set_text(GtkLabel *label, const gchar *str) {
    static void (*real)(GtkLabel *, const gchar *);
    if (!real)
        real = (void (*)(GtkLabel *, const gchar *))
            dlsym(RTLD_NEXT, "gtk_label_set_text");
    real(label, str);
    open_log();
    log_text(label, str);
}

void gtk_entry_set_text(GtkEntry *entry, const gchar *text) {
    static void (*real)(GtkEntry *, const gchar *);
    if (!real)
        real = (void (*)(GtkEntry *, const gchar *))
            dlsym(RTLD_NEXT, "gtk_entry_set_text");
    real(entry, text);
    open_log();
    log_text(entry, text);
}
