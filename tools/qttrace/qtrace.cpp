// qtrace: LD_PRELOAD interposer for Qt6 runtime extraction.
// Hooks QMetaObject::connect, QWidget::setGeometry(QRect),
// QWidget::setWindowTitle, and text setters on buttons/labels/lineedits.
// Logs CONNECT/GEOMETRY/TITLE/TEXT lines to $AM_QTRACE.
#include <QWidget>
#include <QMetaObject>
#include <QMetaMethod>
#include <QAccessible>
#include <QTimer>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QApplication>
#include <QWindow>
#include <functional>
#include <QString>
#include <QRect>
#include <QAbstractButton>
#include <QLabel>
#include <QLineEdit>
#include <QComboBox>
#include <QMenu>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <mutex>

static FILE *g_logf = nullptr;
static long nlines = 0;
static const long MAXLINES = 400000;
static std::mutex mtx;
static std::map<void *, std::array<int, 4>> seen_geo;

static void open_log() {
    if (g_logf) return;
    const char *p = getenv("AM_QTRACE");
    if (!p) return;
    g_logf = fopen(p, "a");
    if (g_logf) setvbuf(g_logf, nullptr, _IOLBF, 0);
}

static void log_geometry(void *ptr, const char *type, int x, int y, int w, int h) {
    std::lock_guard<std::mutex> lk(mtx);
    open_log();
    if (!g_logf || nlines++ > MAXLINES) return;
    auto &s = seen_geo[ptr];
    if (s[0] == x && s[1] == y && s[2] == w && s[3] == h) return;
    s = {x, y, w, h};
    fprintf(g_logf, "GEOMETRY ptr=%p type=%s x=%d y=%d w=%d h=%d\n",
            ptr, type, x, y, w, h);
    fflush(g_logf);
}

static void log_line(const char *fmt, ...) {
    std::lock_guard<std::mutex> lk(mtx);
    open_log();
    if (!g_logf || nlines++ > MAXLINES) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logf, fmt, ap);
    va_end(ap);
    fputc('\n', g_logf);
    fflush(g_logf);
}

static QByteArray sig_bytes(const QMetaObject *mo, int idx) {
    if (!mo || idx < 0 || idx >= mo->methodCount()) return QByteArray();
    return mo->method(idx).methodSignature();
}

// ---- QMetaObject::connect(const QObject*, int, const QObject*, int, int, int*) ----
// NOTE: returns QMetaObject::Connection (non-trivial -> hidden sret
// pointer); declaring bool here would shift every argument and crash.
typedef QMetaObject::Connection (*ConnectFn)(const QObject *, int,
                                             const QObject *, int, int, int *);
extern "C" QMetaObject::Connection qtrace_meta_connect(const QObject *sender,
                                                       int signal_index,
                                                       const QObject *receiver,
                                                       int method_index,
                                                       int type, int *slot)
    asm("_ZN11QMetaObject7connectEPK7QObjectiS2_iiPi");
QMetaObject::Connection qtrace_meta_connect(const QObject *sender,
                                            int signal_index,
                                            const QObject *receiver,
                                            int method_index,
                                            int type, int *slot) {
    static ConnectFn real = nullptr;
    if (!real)
        real = (ConnectFn)dlsym(RTLD_NEXT,
                                "_ZN11QMetaObject7connectEPK7QObjectiS2_iiPi");
    QMetaObject::Connection r = real(sender, signal_index, receiver,
                                     method_index, type, slot);
    if (sender && receiver) {
        QByteArray sig = sig_bytes(sender->metaObject(), signal_index);
        QByteArray slt = sig_bytes(receiver->metaObject(), method_index);
        log_line("CONNECT sender=%p stype=%s signal=%s receiver=%p rtype=%s slot=%s",
                 (const void *)sender, sender->metaObject()->className(),
                 sig.constData(), (const void *)receiver,
                 receiver->metaObject()->className(), slt.constData());
    }
    return r;
}



// ---- QObject::connectImpl: funnel for ALL PMF connects (templates
// in the app binary call this via PLT; found by disassembling qb's
// PMF instantiations). Receiver is an explicit argument, so this
// resolves receivers the QMetaObject::connect hook could not reach.
typedef QMetaObject::Connection (*ConnectImplFn)(
    const QObject *, void **, const QObject *, void **, void *,
    Qt::ConnectionType, const int *, const QMetaObject *);
extern "C" QMetaObject::Connection qtrace_connect_impl(
    const QObject *sender, void **signal, const QObject *receiver,
    void **method, void *slotObj, Qt::ConnectionType type,
    const int *slotType, const QMetaObject *senderMeta)
    asm("_ZN7QObject11connectImplEPKS_PPvS1_S3_PN9QtPrivate15QSlotObjectBaseEN2Qt14ConnectionTypeEPKiPK11QMetaObject");
QMetaObject::Connection qtrace_connect_impl(
    const QObject *sender, void **signal, const QObject *receiver,
    void **method, void *slotObj, Qt::ConnectionType type,
    const int *slotType, const QMetaObject *senderMeta) {
    static ConnectImplFn real = nullptr;
    if (!real)
        real = (ConnectImplFn)dlsym(RTLD_NEXT, "_ZN7QObject11connectImplEPKS_PPvS1_S3_PN9QtPrivate15QSlotObjectBaseEN2Qt14ConnectionTypeEPKiPK11QMetaObject");
    QMetaObject::Connection r = real(sender, signal, receiver, method,
                                     slotObj, type, slotType, senderMeta);
    if (sender && receiver) {
        const char *st = senderMeta ? senderMeta->className() : "?";
        const char *rt = receiver->metaObject()->className();
        void *sigpmf = signal ? signal[0] : nullptr;  // PMF func ptr/offset
        log_line("CONNECTIMPL sender=%p stype=%s receiver=%p rtype=%s sigpmf=%p slotobj=%p",
                 (const void *)sender, st, (const void *)receiver, rt,
                 sigpmf, slotObj);
    }
    return r;
}

// ---- QMetaObject::activate: signal EMISSIONS (cross-DSO calls from
// the app binary reach us via PLT even when connect() was intra-DSO).
// Receiver is not exposed by this API; we log sender+signal (deduped
// per sender-class/signature) as conf-0.5 partial connections.
static std::set<std::string> seen_activate;

static void log_activate(const QObject *sender, const QMetaObject *mo,
                         int abs_index) {
    if (!sender || !mo) return;
    QByteArray sig = sig_bytes(mo, abs_index);
    std::string key = std::string(mo->className()) + ":" + sig.constData();
    {
        std::lock_guard<std::mutex> lk(mtx);
        if (!seen_activate.insert(key).second) return;
    }
    log_line("ACTIVATE sender=%p stype=%s signal=%s",
             (const void *)sender, mo->className(),
             sig.isEmpty() ? "?" : sig.constData());
}

typedef void (*Act3Fn)(QObject *, const QMetaObject *, int, void **);
extern "C" void qtrace_activate_mo(QObject *sender, const QMetaObject *mo,
                                   int localSignalIndex, void **argv)
    asm("_ZN11QMetaObject8activateEP7QObjectPKS_iPPv");
void qtrace_activate_mo(QObject *sender, const QMetaObject *mo,
                        int localSignalIndex, void **argv) {
    static Act3Fn real = nullptr;
    if (!real)
        real = (Act3Fn)dlsym(RTLD_NEXT, "_ZN11QMetaObject8activateEP7QObjectPKS_iPPv");
    if (sender && mo)
        log_activate(sender, mo, mo->methodOffset() + localSignalIndex);
    real(sender, mo, localSignalIndex, argv);
}

typedef void (*Act2Fn)(QObject *, int, int, void **);
extern "C" void qtrace_activate_idx(QObject *sender, int signalOffset,
                                    int localSignalIndex, void **argv)
    asm("_ZN11QMetaObject8activateEP7QObjectiiPPv");
void qtrace_activate_idx(QObject *sender, int signalOffset,
                         int localSignalIndex, void **argv) {
    static Act2Fn real = nullptr;
    if (!real)
        real = (Act2Fn)dlsym(RTLD_NEXT, "_ZN11QMetaObject8activateEP7QObjectiiPPv");
    // NOTE: no logging here -- sender->metaObject() is a virtual call
    // and this overload fires during QObject construction, before the
    // vtable is installed (segfault). The QMetaObject* overload above
    // carries the metaobject explicitly and is safe.
    (void)sender; (void)signalOffset; (void)localSignalIndex;
    real(sender, signalOffset, localSignalIndex, argv);
}

// ---- QWidget::setGeometry(const QRect&) ----
extern "C" void qtrace_setgeo_rect(QWidget *self, const QRect &r)
    asm("_ZN7QWidget11setGeometryERK5QRect");
void qtrace_setgeo_rect(QWidget *self, const QRect &r) {
    typedef void (*Fn)(QWidget *, const QRect &);
    static Fn real = nullptr;
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT, "_ZN7QWidget11setGeometryERK5QRect");
    real(self, r);
    log_geometry(self, self->metaObject()->className(),
                 r.x(), r.y(), r.width(), r.height());
}

// ---- xcb window geometry (QPA calls cross into libxcb via PLT) ----
typedef uint32_t (*XcbConfigureFn)(void *, uint32_t, uint32_t, const uint32_t *);
extern "C" uint32_t qtrace_xcb_configure(void *c, uint32_t win,
                                         uint32_t mask, const uint32_t *vals)
    asm("xcb_configure_window");
uint32_t qtrace_xcb_configure(void *c, uint32_t win, uint32_t mask,
                              const uint32_t *vals) {
    typedef uint32_t (*Fn)(void *, uint32_t, uint32_t, const uint32_t *);
    static Fn real = nullptr;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "xcb_configure_window");
    uint32_t cookie = real(c, win, mask, vals);
    static std::map<uint32_t, std::array<int, 5>> st;
    std::lock_guard<std::mutex> lk(mtx);
    auto &s = st[win];
    const uint32_t *v = vals;
    for (int bit = 0; bit < 7; bit++) {
        if (mask & (1u << bit)) {
            if (bit < 5) s[bit] = (int)*v;
            v++;
        }
    }
    open_log();
    if (g_logf && nlines++ <= MAXLINES) {
        fprintf(g_logf, "GEOMETRY_XCB id=%u x=%d y=%d w=%d h=%d border=%d\n",
                win, s[0], s[1], s[2], s[3], s[4]);
        fflush(g_logf);
    }
    return cookie;
}

typedef uint32_t (*XcbCreateFn)(void *, uint8_t, uint32_t, uint32_t, int16_t,
                                int16_t, uint16_t, uint16_t, uint32_t,
                                uint32_t, uint32_t, const void *);
extern "C" uint32_t qtrace_xcb_create(void *c, uint8_t depth, uint32_t win,
                                      uint32_t parent, int16_t x, int16_t y,
                                      uint16_t w, uint16_t h, uint32_t border,
                                      uint32_t clazz, uint32_t visual,
                                      uint32_t mask, const void *attrs)
    asm("xcb_create_window");
uint32_t qtrace_xcb_create(void *c, uint8_t depth, uint32_t win,
                           uint32_t parent, int16_t x, int16_t y,
                           uint16_t w, uint16_t h, uint32_t border,
                           uint32_t clazz, uint32_t visual, uint32_t mask,
                           const void *attrs) {
    typedef uint32_t (*Fn)(void *, uint8_t, uint32_t, uint32_t, int16_t,
                           int16_t, uint16_t, uint16_t, uint32_t, uint32_t,
                           uint32_t, uint32_t, const void *);
    static Fn real = nullptr;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "xcb_create_window");
    uint32_t cookie = real(c, depth, win, parent, x, y, w, h, border,
                            clazz, visual, mask, attrs);
    open_log();
    if (g_logf && nlines++ <= MAXLINES) {
        fprintf(g_logf, "CREATE_XCB id=%u parent=%u x=%d y=%d w=%d h=%d border=%d\n",
                win, parent, x, y, w, h, (int)border);
        fflush(g_logf);
    }
    return cookie;
}

// ---- QAccessible dump (in-process; Qt widgets' geometry over
// accessible interfaces, scheduled from exec) ----
static QString widget_text(QWidget *w) {
    if (auto *lab = qobject_cast<QLabel *>(w)) return lab->text();
    if (auto *btn = qobject_cast<QAbstractButton *>(w)) return btn->text();
    if (auto *le = qobject_cast<QLineEdit *>(w)) return le->text();
    if (auto *cb = qobject_cast<QComboBox *>(w)) return cb->currentText();
    return w->windowTitle();
}

static void dump_accessible_rec(QWidget *w, QWidget *top,
                                const std::string &path,
                                const QPoint &origin) {
    if (!w) return;
    QRect r = w->geometry();
    QPoint g = w->mapToGlobal(QPoint(0, 0));
    QString nm = widget_text(w);
    std::string clean;
    for (auto ch : nm.toUtf8()) {
        clean += (ch == '"' || ch == '\n') ? ' ' : ch;
    }
    // vis must mean visible *to the top-level window*: a widget on an
    // inactive QTabWidget page reports isVisible()=true (its immediate
    // page is shown by the stack) yet is not visible to the top, so
    // isVisibleTo(top) is what marks Trackers/Peers/Content widgets
    // hidden while another tab is current. ptr= lets the extractor
    // correlate CONNECTIMPL sender/receiver QObject* with this widget.
    int vis = (w->isVisible() && (!top || w->isVisibleTo(top))) ? 1 : 0;
    log_line("AGEOMETRY path=%s ptr=%p type=%s vis=%d ox=%d oy=%d name=\"%s\" x=%d y=%d w=%d h=%d",
             path.c_str(), (const void *)w, w->metaObject()->className(),
             vis, origin.x(), origin.y(), clean.c_str(),
             g.x() - origin.x(), g.y() - origin.y(), r.width(), r.height());
    auto kids = w->children();
    int idx = 0;
    for (QObject *o : kids) {
        if (auto *cw = qobject_cast<QWidget *>(o)) {
            dump_accessible_rec(cw, top, path + "/" + std::to_string(idx), origin);
            idx++;
        }
    }
}

static void dump_accessible() {
    // Direct QWidget-tree walk (QAccessible activation needs a working
    // AT-SPI bridge, which sandboxes don't reliably provide; the widget
    // tree + mapToGlobal gives the same post-layout geometry).
    // Per-top-level prefix keyed by class+counter (stable across the
    // 3s/10s dumps even if top order changes when a dialog closes):
    // several tops would otherwise collide on path="". QMenu tops are
    // popup menus whose geometry is not layout geometry -- skip them.
    log_line("ADUMP");
    std::map<std::string, int> counters;
    for (QWidget *win : QApplication::topLevelWidgets()) {
        if (qobject_cast<QMenu *>(win)) continue;
        std::string cls = win->metaObject()->className();
        std::string pfx = "/t" + cls + std::to_string(counters[cls]++);
        dump_accessible_rec(win, win, pfx, win->mapToGlobal(QPoint(0, 0)));
    }
}

extern "C" int qtrace_exec() asm("_ZN16QCoreApplication4execEv");
int qtrace_exec() {
    typedef int (*ExecFn)();
    static ExecFn real = nullptr;
    if (!real) real = (ExecFn)dlsym(RTLD_NEXT, "_ZN16QCoreApplication4execEv");
    QAccessible::setActive(true);
    // Periodic dumps every 2s (ADUMP-delimited): the Qt crawler
    // snapshots between clicks by waiting for the next ADUMP block.
    static std::function<void()> again = []() {
        dump_accessible();
        QTimer::singleShot(2000, again);
    };
    QTimer::singleShot(2000, again);
    return real();
}

// ---- QWidget::setWindowTitle(const QString&) ----
extern "C" void qtrace_set_title(QWidget *self, const QString &t)
    asm("_ZN7QWidget14setWindowTitleERK7QString");
void qtrace_set_title(QWidget *self, const QString &t) {
    typedef void (*Fn)(QWidget *, const QString &);
    static Fn real = nullptr;
    if (!real)
        real = (Fn)dlsym(RTLD_NEXT, "_ZN7QWidget14setWindowTitleERK7QString");
    real(self, t);
    log_line("TITLE ptr=%p type=%s title=\"%s\"", (const void *)self,
             self->metaObject()->className(),
             t.toUtf8().constData());
}

// ---- text setters ----
template <typename T, typename F>
static void text_hook(F real_fn, T *self, const QString &t) {
    real_fn(self, t);
    log_line("TEXT ptr=%p type=%s text=\"%s\"", (const void *)self,
             self->metaObject()->className(), t.toUtf8().constData());
}

extern "C" void qtrace_abstract_set_text(QAbstractButton *self, const QString &t)
    asm("_ZN15QAbstractButton7setTextERK7QString");
void qtrace_abstract_set_text(QAbstractButton *self, const QString &t) {
    typedef void (*Fn)(QAbstractButton *, const QString &);
    static Fn real = nullptr;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN15QAbstractButton7setTextERK7QString");
    text_hook(real, self, t);
}

extern "C" void qtrace_label_set_text(QLabel *self, const QString &t)
    asm("_ZN6QLabel7setTextERK7QString");
void qtrace_label_set_text(QLabel *self, const QString &t) {
    typedef void (*Fn)(QLabel *, const QString &);
    static Fn real = nullptr;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN6QLabel7setTextERK7QString");
    text_hook(real, self, t);
}

extern "C" void qtrace_lineedit_set_text(QLineEdit *self, const QString &t)
    asm("_ZN9QLineEdit7setTextERK7QString");
void qtrace_lineedit_set_text(QLineEdit *self, const QString &t) {
    typedef void (*Fn)(QLineEdit *, const QString &);
    static Fn real = nullptr;
    if (!real) real = (Fn)dlsym(RTLD_NEXT, "_ZN9QLineEdit7setTextERK7QString");
    text_hook(real, self, t);
}
