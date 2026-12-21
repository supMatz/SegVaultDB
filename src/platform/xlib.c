/*
SCOPO: Stessa interfaccia di win32.c ma usa Xlib (Linux/X11).
       Il codice dei widget non cambia NULLA tra i due file.
       Compilato SOLO su Linux (vedi Makefile).

       Testo: Xft + fontconfig (font antialiasing, UTF-8).
       Alpha / angoli arrotondati antialiasing: XRender.
       Appunti: selezione CLIPBOARD (ICCCM).
*/

#include "common.h"
#include "fonts_embed.h"
#include <X11/X.h>
#include <X11/Xlib.h>     // API Xlib
#include <X11/Xutil.h>    // XLookupString, XSizeHints
#include <X11/Xatom.h>    // XA_STRING, XA_ATOM
#include <X11/keysym.h>   // costanti tasti (XK_Return, ecc.)
#include <X11/cursorfont.h>
#include <X11/Xft/Xft.h>  // font antialiasing
#include <X11/extensions/Xrender.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>      // socket della finestra unica (B1)
#include <unistd.h>      // readlink
#include <sys/syscall.h>  // close_range
#include <sys/stat.h>
#include <sys/wait.h>    // waitpid (platform_open_url)
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <locale.h>
#include <math.h>
#include "platform.h"
#include "app_icon.h"      // tools/app_icon.sh

// famiglie di font in ordine di preferenza: fontconfig sceglie la prima installata
// Fira Sans e JetBrains Mono sono inclusi in assets/fonts (stessi font anche su Windows)
#define SV_FONT_UI   "Fira Sans,Inter,Noto Sans,Cantarell,Ubuntu,DejaVu Sans,sans-serif"
#define SV_FONT_MONO "JetBrains Mono,JetBrainsMono Nerd Font Mono,Fira Code,FiraCode Nerd Font Mono," \
                     "Cascadia Mono,Source Code Pro,Hack,DejaVu Sans Mono,monospace"

#define FONT_CACHE_CAP 32

typedef struct {
    FontStyle style;
    int       size;
    XftFont*  font;
} FontEntry;

struct PlatformWindow {
    Display* display;       // connessione al server X (può essere remoto)
    Window   window;        // id finestra
    GC       gc;            // GC della finestra (per copiare il backbuffer)
    Pixmap   backbuf;       // backbuffer per double buffering, disegno nella Pixmap poi copio sulla finestra
    GC       gc_buf;        // GC del backbuffer dove disegnamo inizialmente
    int      screen;        // numero schermo (solitamente 0)
    int      w, h;          // dimensioni finestra
    Visual*  visual;
    Colormap colormap;
    int      depth;

    XftDraw* xft;           // contesto Xft legato al backbuffer
    FontEntry fonts[FONT_CACHE_CAP];
    int       num_fonts;

    Atom wm_delete;         // serve per non crashare o ignorare chiusura finestra

    // appunti
    Atom  a_clipboard, a_utf8, a_targets, a_text, a_prop;
    char* clip_text;        // testo che possediamo (NULL se non siamo owner)

    // cursori
    Cursor     cursors[CURSOR_COUNT];
    CursorKind cur_cursor;

    // clipping corrente
    bool has_clip;
    Rect clip;

    // icona nel system tray (XEmbed)
    Window tray;            // 0 = nessuna
    int    tray_w, tray_h;
    bool   tray_active;
    bool   visible;
    int    inst_fd;             // socket della finestra unica (B1), valido se inst_path[0]
    char   inst_path[108];

    // metodo di input (tasti morti, compose, IME): testo già composto in UTF-8
    XIM      xim;
    XIC      xic;
    uint32_t pending[64];   // codepoint ancora da consegnare come EVT_CHAR (testo composto lungo)
    int      npending, pending_pos;

    // scala dell'interfaccia: i widget lavorano in pixel "logici", qui si moltiplica per scale
    float    scale;         // 1.0 = 96 dpi
    float    scale_req;     // 0 = automatica (Xft.dpi / SV_UI_SCALE), altrimenti richiesta da Settings
    bool     resize_pending;// scala cambiata: al prossimo poll un EVT_RESIZE con la nuova dimensione logica
};

// conversioni logico <-> fisico
static inline int SC(const PlatformWindow* w, int v) { return (int)lroundf((float)v * w->scale); }
static inline int UNSC(const PlatformWindow* w, int v) { return (int)lroundf((float)v / w->scale); }
static inline Rect SCR(const PlatformWindow* w, Rect r) {
    // bordi arrotondati separatamente: rettangoli adiacenti restano adiacenti
    int x0 = SC(w, r.x), y0 = SC(w, r.y), x1 = SC(w, r.x + r.w), y1 = SC(w, r.y + r.h);
    return (Rect){x0, y0, x1 - x0, y1 - y0};
}

#include "a11y_atspi.c"   // lettori di schermo (U2)

// -- utilità --

static unsigned long to_pixel(Color c) {
    return ((unsigned long)c.r << 16) | ((unsigned long)c.g << 8) | c.b;
}

static XRenderColor to_render(Color c) {
    // XRender lavora con colori premoltiplicati a 16 bit
    XRenderColor rc;
    rc.red   = (unsigned short)((c.r * c.a / 255) * 257);
    rc.green = (unsigned short)((c.g * c.a / 255) * 257);
    rc.blue  = (unsigned short)((c.b * c.a / 255) * 257);
    rc.alpha = (unsigned short)(c.a * 257);
    return rc;
}

static XftFont* get_font(PlatformWindow* win, int size, FontStyle style) {
    if (size < 6) size = 6;
    for (int i = 0; i < win->num_fonts; i++)
        if (win->fonts[i].size == size && win->fonts[i].style == style)
            return win->fonts[i].font;

    char name[512];
    const char* family = (style == FONT_MONO || style == FONT_MONO_BOLD) ? SV_FONT_MONO : SV_FONT_UI;
    const char* weight = (style == FONT_UI_BOLD) ? ":weight=semibold"
                       : (style == FONT_MONO_BOLD) ? ":weight=bold" : "";
    snprintf(name, sizeof(name), "%s:pixelsize=%d%s:antialias=true", family, size, weight);

    XftFont* f = XftFontOpenName(win->display, win->screen, name);
    if (!f) f = XftFontOpenName(win->display, win->screen, "sans-serif");
    if (!f) return NULL;

    if (win->num_fonts < FONT_CACHE_CAP) {
        win->fonts[win->num_fonts++] = (FontEntry){style, size, f};
    } else {
        // cache piena: sostituisce l'ultima voce
        XftFontClose(win->display, win->fonts[FONT_CACHE_CAP - 1].font);
        win->fonts[FONT_CACHE_CAP - 1] = (FontEntry){style, size, f};
    }
    return f;
}

static void apply_clip(PlatformWindow* win) {
    if (win->has_clip) {
        Rect c = SCR(win, win->clip);
        XRectangle xr = {(short)c.x, (short)c.y,
                         (unsigned short)(c.w > 0 ? c.w : 0),
                         (unsigned short)(c.h > 0 ? c.h : 0)};
        XSetClipRectangles(win->display, win->gc_buf, 0, 0, &xr, 1, Unsorted);
        XftDrawSetClipRectangles(win->xft, 0, 0, &xr, 1);
    } else {
        XSetClipMask(win->display, win->gc_buf, None);
        XftDrawSetClip(win->xft, NULL);
    }
}

// -- init / finestra --

// rende disponibili a fontconfig i font inclusi nel progetto (assets/fonts accanto
// all'eseguibile o nella cartella corrente)
static bool is_dir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }

// i font inclusi nell'eseguibile, copiati una volta in ~/.cache/segvault/fonts (fontconfig vuole dei file)
static bool load_embedded_fonts(void) {
    const char* base = getenv("XDG_CACHE_HOME");
    const char* home = getenv("HOME");
    char dir[4200];
    if (base && base[0]) snprintf(dir, sizeof(dir), "%s/segvault", base);
    else if (home && home[0]) snprintf(dir, sizeof(dir), "%s/.cache/segvault", home);
    else return false;
    char parent[4200];
    snprintf(parent, sizeof(parent), "%s", dir);
    char* sl = strrchr(parent, '/');
    if (sl) { *sl = '\0'; mkdir(parent, 0755); }
    mkdir(dir, 0755);
    snprintf(dir + strlen(dir), sizeof(dir) - strlen(dir), "/fonts");
    mkdir(dir, 0755);
    for (int i = 0; i < sv_embedded_font_count(); i++) {
        EmbeddedFont f = sv_embedded_font(i);
        char path[4400];
        snprintf(path, sizeof(path), "%s/%s", dir, f.name);
        struct stat st;
        if (stat(path, &st) == 0 && (size_t)st.st_size == f.size) continue;   // già copiato
        char tmp[4500];
        snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
        FILE* o = fopen(tmp, "wb" SV_FE);
        if (!o) return false;
        bool ok = fwrite(f.data, 1, f.size, o) == f.size;
        if (fclose(o) != 0) ok = false;
        if (!ok || rename(tmp, path) != 0) { remove(tmp); return false; }
    }
    return FcConfigAppFontAddDir(NULL, (const FcChar8*)dir);
}

static void load_bundled_fonts(void) {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char* slash = strrchr(exe, '/');
        if (slash) *slash = '\0';
        char dir[4200];
        snprintf(dir, sizeof(dir), "%s/assets/fonts", exe);
        if (is_dir(dir) && FcConfigAppFontAddDir(NULL, (const FcChar8*)dir)) return;
        snprintf(dir, sizeof(dir), "%s/fonts", exe);
        if (is_dir(dir) && FcConfigAppFontAddDir(NULL, (const FcChar8*)dir)) return;
    }
    if (is_dir("assets/fonts") && FcConfigAppFontAddDir(NULL, (const FcChar8*)"assets/fonts")) return;
    load_embedded_fonts();                      // eseguibile scaricato da solo
}

bool platform_init(void) {
    // xlib richiede XInitThreads() perché le query girano in un thread separato
    if (!XInitThreads()) return false;
    load_bundled_fonts();
    return true;
}

// scala automatica: SV_UI_SCALE (es. 1.5), altrimenti Xft.dpi / 96 (GNOME, KDE, xrdb), altrimenti 1
static float auto_scale(Display* d) {
    const char* e = getenv("SV_UI_SCALE");
    float s = 0;
    if (e && *e) s = strtof(e, NULL);
    if (s <= 0) {
        const char* dpi = XGetDefault(d, "Xft", "dpi");
        if (dpi) s = strtof(dpi, NULL) / 96.0f;
    }
    if (!(s > 0)) s = 1.0f;
    if (s < 0.75f) s = 0.75f;
    if (s > 4.0f) s = 4.0f;
    s = roundf(s * 4.0f) / 4.0f;            // passi di 25 %: niente metà pixel ovunque
    return s;
}

// metodo di input X (XIM): lo apre nel locale dell'utente solo per il tipo dei caratteri (LC_CTYPE),
// poi rimette il locale com'era, così printf / strtod non cambiano. Senza IM resta XLookupString
static void open_input_method(PlatformWindow* win) {
    char* old = setlocale(LC_CTYPE, NULL);
    char saved[128] = "C";
    if (old) snprintf(saved, sizeof(saved), "%s", old);
    if (!setlocale(LC_CTYPE, "") || !XSupportsLocale()) setlocale(LC_CTYPE, "C.UTF-8");
    if (XSupportsLocale()) {
        XSetLocaleModifiers("");
        win->xim = XOpenIM(win->display, NULL, NULL, NULL);
        if (!win->xim) { XSetLocaleModifiers("@im=none"); win->xim = XOpenIM(win->display, NULL, NULL, NULL); }
        if (win->xim) {
            win->xic = XCreateIC(win->xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                 XNClientWindow, win->window, XNFocusWindow, win->window, NULL);
            if (!win->xic) { XCloseIM(win->xim); win->xim = NULL; }
        }
    }
    setlocale(LC_CTYPE, saved);
}

PlatformWindow* platform_window_create(const char* title, int w, int h) {
    PlatformWindow* win = calloc(1, sizeof(PlatformWindow));
    if (!win) return NULL;

    // apertura della connessione al server X
    win->display = XOpenDisplay(NULL); // NULL per usare $DISPLAY default dell'OS
    if (!win->display) { free(win); return NULL; }
    win->scale = auto_scale(win->display);
    w = SC(win, w);
    h = SC(win, h);

    win->screen   = DefaultScreen(win->display);
    win->visual   = DefaultVisual(win->display, win->screen);
    win->colormap = DefaultColormap(win->display, win->screen);
    win->depth    = DefaultDepth(win->display, win->screen);
    win->w = w;
    win->h = h;

    // creazione finestra (sfondo = colore dell'app, evita il flash nero all'avvio)
    win->window = XCreateSimpleWindow(
        win->display,
        RootWindow(win->display, win->screen),
        0, 0, w, h,
        0,
        to_pixel(COLOR_BG),
        to_pixel(COLOR_BG)
    );

    // registrazione eventi da ricevere nella finestra
    open_input_method(win);
    long im_mask = 0;
    if (win->xic) XGetICValues(win->xic, XNFilterEvents, &im_mask, NULL);
    XSelectInput(
        win->display,
        win->window,
        ExposureMask        | // finestra da disegnare
        KeyPressMask        | // EVT_KEY_DOWN / EVT_CHAR
        KeyReleaseMask      | // alcuni metodi di input compongono al rilascio
        ButtonPressMask     | // EVT_MOUSE_DOWN / EVT_MOUSE_WHEEL
        ButtonReleaseMask   | // EVT_MOUSE_UP
        PointerMotionMask   | // EVT_MOUSE_MOVE
        StructureNotifyMask | // EVT_RESIZE
        FocusChangeMask     |
        im_mask
    );

    // intercettazione click sulla X per generazione eventi chiusure
    win->wm_delete = XInternAtom(win->display, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(win->display, win->window, &win->wm_delete, 1);

    // titolo (anche in UTF-8 per i window manager moderni)
    XStoreName(win->display, win->window, title);
    Atom net_name = XInternAtom(win->display, "_NET_WM_NAME", False);
    Atom utf8     = XInternAtom(win->display, "UTF8_STRING", False);
    XChangeProperty(win->display, win->window, net_name, utf8, 8, PropModeReplace,
                    (const unsigned char*)title, (int)strlen(title));
    // EWMH: il processo della finestra, per i window manager e per tests/check_close.sh
    long pid = (long)getpid();
    XChangeProperty(win->display, win->window, XInternAtom(win->display, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, (const unsigned char*)&pid, 1);
    // icona della finestra (barra delle applicazioni, Alt+Tab): Xlib vuole i CARDINAL a 32 bit come long
    enum { ICON_N = sizeof(APP_ICON) / sizeof(APP_ICON[0]) };
    long* icon = malloc(ICON_N * sizeof(long));
    if (icon) {
        for (size_t i = 0; i < ICON_N; i++) icon[i] = (long)APP_ICON[i];
        XChangeProperty(win->display, win->window, XInternAtom(win->display, "_NET_WM_ICON", False), XA_CARDINAL, 32,
                        PropModeReplace, (const unsigned char*)icon, ICON_N);
        free(icon);
    }

    XClassHint* ch = XAllocClassHint();
    if (ch) {
        ch->res_name  = "segvault";
        ch->res_class = "SegVault";
        XSetClassHint(win->display, win->window, ch);
        XFree(ch);
    }

    // dimensione minima
    XSizeHints* sh = XAllocSizeHints();
    if (sh) {
        sh->flags = PMinSize;
        sh->min_width  = SC(win, 820);
        sh->min_height = SC(win, 520);
        XSetWMNormalHints(win->display, win->window, sh);
        XFree(sh);
    }

    // creazione backbuffer
    win->backbuf = XCreatePixmap(win->display, win->window, w, h, win->depth);

    // creazione dei graphic contexts
    win->gc     = XCreateGC(win->display, win->window, 0, NULL);
    win->gc_buf = XCreateGC(win->display, win->backbuf, 0, NULL);

    // contesto Xft per il testo antialiasing
    win->xft = XftDrawCreate(win->display, win->backbuf, win->visual, win->colormap);

    // appunti
    win->a_clipboard = XInternAtom(win->display, "CLIPBOARD", False);
    win->a_utf8      = utf8;
    win->a_targets   = XInternAtom(win->display, "TARGETS", False);
    win->a_text      = XInternAtom(win->display, "TEXT", False);
    win->a_prop      = XInternAtom(win->display, "SV_CLIPBOARD", False);

    // cursori
    win->cursors[CURSOR_ARROW]    = XCreateFontCursor(win->display, XC_left_ptr);
    win->cursors[CURSOR_IBEAM]    = XCreateFontCursor(win->display, XC_xterm);
    win->cursors[CURSOR_HAND]     = XCreateFontCursor(win->display, XC_hand2);
    win->cursors[CURSOR_RESIZE_V] = XCreateFontCursor(win->display, XC_sb_v_double_arrow);
    win->cursors[CURSOR_RESIZE_H] = XCreateFontCursor(win->display, XC_sb_h_double_arrow);
    win->cur_cursor = CURSOR_ARROW;
    XDefineCursor(win->display, win->window, win->cursors[CURSOR_ARROW]);

    // pre-carica i font principali
    get_font(win, 13, FONT_UI);
    get_font(win, 14, FONT_MONO);
    ax_start(win->display);

    return win;
}

// funzione per mostrare la finestra passata
void platform_window_show(PlatformWindow* win) {
    XMapWindow(win->display, win->window); // rende visibile la finestra
    XFlush(win->display); // invia i comandi al server X
    win->visible = true;
}

void platform_window_set_visible(PlatformWindow* win, bool visible) {
    if (visible) {
        XMapRaised(win->display, win->window);
        // XMapRaised non dà il fuoco: lo chiede al window manager (EWMH, sorgente 2 = richiesta dell'utente)
        XEvent ev = {0};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = win->window;
        ev.xclient.message_type = XInternAtom(win->display, "_NET_ACTIVE_WINDOW", False);
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 2;
        ev.xclient.data.l[1] = CurrentTime;
        XSendEvent(win->display, DefaultRootWindow(win->display), False,
                   SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    }
    else XUnmapWindow(win->display, win->window);
    XFlush(win->display);
    win->visible = visible;
}

bool platform_window_visible(PlatformWindow* win) { return win->visible; }

// ── una sola finestra per cartella dei dati (B1) ──

static bool inst_addr(const char* data_dir, struct sockaddr_un* a) {
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    // shortcut: una cartella con un percorso oltre ~100 byte non ha il socket (resta il messaggio d'errore)
    int n = snprintf(a->sun_path, sizeof(a->sun_path), "%s/gui.sock", data_dir);
    return n > 0 && (size_t)n < sizeof(a->sun_path);
}

void platform_instance_listen(PlatformWindow* win, const char* data_dir) {
    struct sockaddr_un a;
    if (!inst_addr(data_dir, &a)) return;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    unlink(a.sun_path);                     // chi chiama ha il lock della cartella: un socket rimasto è di un'istanza morta
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 4) != 0) { close(fd); return; }
    win->inst_fd = fd;
    snprintf(win->inst_path, sizeof(win->inst_path), "%s", a.sun_path);
}

bool platform_instance_activate(const char* data_dir) {
    struct sockaddr_un a;
    if (!inst_addr(data_dir, &a)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    bool ok = connect(fd, (struct sockaddr*)&a, sizeof(a)) == 0;
    close(fd);
    return ok;
}

static bool inst_poll(PlatformWindow* win) {
    if (!win->inst_path[0]) return false;
    bool any = false;
    for (int c; (c = accept4(win->inst_fd, NULL, NULL, SOCK_CLOEXEC)) >= 0; ) { close(c); any = true; }
    return any;
}

// ── system tray (protocollo XEmbed di freedesktop.org) ──

static void tray_draw(PlatformWindow* win) {
    if (!win->tray) return;
    Display* d = win->display;
    int w = win->tray_w > 0 ? win->tray_w : 22, h = win->tray_h > 0 ? win->tray_h : 22;
    int sz = (w < h ? w : h) - 4;
    if (sz < 8) sz = 8;
    int x = (w - sz) / 2, y = (h - sz) / 2;
    GC gc = XCreateGC(d, win->tray, 0, NULL);
    XClearWindow(d, win->tray);
    // pila di dischi (un database): verde se il server gira, grigia altrimenti
    unsigned long col = win->tray_active ? 0x22a35a : 0x8a919c;
    XSetForeground(d, gc, col);
    int dh = sz / 3;
    for (int i = 0; i < 3; i++) {
        XFillArc(d, win->tray, gc, x, y + i * (sz - dh) / 2, sz, dh, 0, 360 * 64);
    }
    XFillRectangle(d, win->tray, gc, x, y + dh / 2, sz, sz - dh);
    XSetForeground(d, gc, 0xffffff);
    for (int i = 1; i < 3; i++) XDrawArc(d, win->tray, gc, x, y + i * (sz - dh) / 2 - 1, sz - 1, dh, 180 * 64, 180 * 64);
    XFreeGC(d, gc);
    XFlush(d);
}

bool platform_tray_enable(PlatformWindow* win, const char* tooltip) {
    if (win->tray) return true;
    Display* d = win->display;
    char name[48];
    snprintf(name, sizeof(name), "_NET_SYSTEM_TRAY_S%d", win->screen);
    Window owner = XGetSelectionOwner(d, XInternAtom(d, name, False));
    if (owner == None) return false;                          // nessuna area di notifica (es. GNOME senza estensione)
    XSetWindowAttributes a;
    memset(&a, 0, sizeof(a));
    a.background_pixmap = ParentRelative;
    a.event_mask = ExposureMask | ButtonPressMask | StructureNotifyMask;
    win->tray = XCreateWindow(d, RootWindow(d, win->screen), 0, 0, 22, 22, 0, CopyFromParent, InputOutput, CopyFromParent,
                              CWBackPixmap | CWEventMask, &a);
    win->tray_w = win->tray_h = 22;
    XSizeHints* sh = XAllocSizeHints();
    if (sh) { sh->flags = PMinSize; sh->min_width = sh->min_height = 16; XSetWMNormalHints(d, win->tray, sh); XFree(sh); }
    XStoreName(d, win->tray, tooltip ? tooltip : "SegVault");
    Atom xi = XInternAtom(d, "_XEMBED_INFO", False);
    long info[2] = { 0, 1 };                                  // versione 0, XEMBED_MAPPED
    XChangeProperty(d, win->tray, xi, xi, 32, PropModeReplace, (unsigned char*)info, 2);
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = owner;
    ev.xclient.message_type = XInternAtom(d, "_NET_SYSTEM_TRAY_OPCODE", False);
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = CurrentTime;
    ev.xclient.data.l[1] = 0;                                 // SYSTEM_TRAY_REQUEST_DOCK
    ev.xclient.data.l[2] = (long)win->tray;
    XSendEvent(d, owner, False, NoEventMask, &ev);
    XFlush(d);
    return true;
}

void platform_tray_update(PlatformWindow* win, const char* tooltip, bool active) {
    if (!win->tray) return;
    if (tooltip) XStoreName(win->display, win->tray, tooltip);
    if (active != win->tray_active) { win->tray_active = active; tray_draw(win); }
}

void platform_tray_disable(PlatformWindow* win) {
    if (!win->tray) return;
    XDestroyWindow(win->display, win->tray);
    win->tray = 0;
    XFlush(win->display);
}

// ── avvio con il computer: ~/.config/autostart (specifica XDG) ──

static void autostart_path(char* out, size_t n) {
    const char* cfg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    if (cfg && cfg[0]) snprintf(out, n, "%s/autostart/segvault.desktop", cfg);
    else snprintf(out, n, "%s/.config/autostart/segvault.desktop", home ? home : ".");
}

bool platform_autostart_set(bool on, const char* command) {
    char p[1100];
    autostart_path(p, sizeof(p));
    if (!on) return remove(p) == 0 || access(p, F_OK) != 0;
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s", p);
    char* sl = strrchr(dir, '/');
    if (sl) { *sl = '\0'; char* sl2 = strrchr(dir, '/'); if (sl2) { *sl2 = '\0'; mkdir(dir, 0755); *sl2 = '/'; } mkdir(dir, 0755); }
    FILE* f = fopen(p, "w" SV_FE);
    if (!f) return false;
    fprintf(f, "[Desktop Entry]\nType=Application\nName=SegVault\nComment=Local development server and database\n"
               "Exec=%s\nTerminal=false\nX-GNOME-Autostart-enabled=true\n", command);
    return fclose(f) == 0;
}

bool platform_autostart_get(void) {
    char p[1100];
    autostart_path(p, sizeof(p));
    return access(p, F_OK) == 0;
}

// -- appunti: risposta alle richieste di altri programmi --

static void handle_selection_request(PlatformWindow* win, XSelectionRequestEvent* req) {
    XSelectionEvent ev = {0};
    ev.type      = SelectionNotify;
    ev.display   = req->display;
    ev.requestor = req->requestor;
    ev.selection = req->selection;
    ev.target    = req->target;
    ev.time      = req->time;
    ev.property  = None;

    Atom prop = req->property != None ? req->property : req->target;

    if (win->clip_text) {
        if (req->target == win->a_targets) {
            Atom targets[] = { win->a_targets, win->a_utf8, XA_STRING, win->a_text };
            XChangeProperty(win->display, req->requestor, prop, XA_ATOM, 32,
                            PropModeReplace, (unsigned char*)targets, 4);
            ev.property = prop;
        } else if (req->target == win->a_utf8 || req->target == XA_STRING || req->target == win->a_text) {
            XChangeProperty(win->display, req->requestor, prop, req->target, 8,
                            PropModeReplace, (unsigned char*)win->clip_text,
                            (int)strlen(win->clip_text));
            ev.property = prop;
        }
    }
    XSendEvent(win->display, req->requestor, False, 0, (XEvent*)&ev);
    XFlush(win->display);
}

// conversione keysym -> codepoint unicode (latin-1 e keysym unicode)
static uint32_t keysym_to_unicode(KeySym sym) {
    if (sym >= 0x20 && sym <= 0x7e) return (uint32_t)sym;
    if (sym >= 0xa0 && sym <= 0xff) return (uint32_t)sym;
    if ((sym & 0xff000000) == 0x01000000) return (uint32_t)(sym & 0x00ffffff);
    if (sym == XK_EuroSign) return 0x20ac;
    if (sym >= XK_KP_0 && sym <= XK_KP_9) return '0' + (uint32_t)(sym - XK_KP_0);
    switch (sym) {
        case XK_KP_Add:      return '+';
        case XK_KP_Subtract: return '-';
        case XK_KP_Multiply: return '*';
        case XK_KP_Divide:   return '/';
        case XK_KP_Decimal:  return '.';
        case XK_KP_Separator:return ',';
        default: return 0;
    }
}

static uint32_t x_modifiers(unsigned int state) {
    uint32_t m = 0;
    if (state & ControlMask) m |= SV_MOD_CTRL;
    if (state & ShiftMask)   m |= SV_MOD_SHIFT;
    if (state & Mod1Mask)    m |= SV_MOD_ALT;
    return m;
}

// decodifica UTF-8 (testo dal metodo di input) in codepoint; sequenze non valide saltate
static int utf8_to_cps(const char* s, int n, uint32_t* out, int max) {
    int k = 0;
    for (int i = 0; i < n && k < max; ) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp; int len;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xe0) == 0xc0) { cp = c & 0x1f; len = 2; }
        else if ((c & 0xf0) == 0xe0) { cp = c & 0x0f; len = 3; }
        else if ((c & 0xf8) == 0xf0) { cp = c & 0x07; len = 4; }
        else { i++; continue; }
        if (i + len > n) break;
        bool ok = true;
        for (int j = 1; j < len; j++) {
            unsigned char cc = (unsigned char)s[i + j];
            if ((cc & 0xc0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3f);
        }
        if (!ok) { i++; continue; }
        i += len;
        if (cp >= 0x20 && cp != 0x7f && cp <= 0x10ffff && !(cp >= 0xd800 && cp <= 0xdfff)) out[k++] = cp;
    }
    return k;
}

bool platform_poll_event(PlatformWindow *win, sEvent *evt) {
    ax_dispatch(win);
    if (ax_pop_event(evt)) return true;
    if (win->resize_pending) {
        win->resize_pending = false;
        memset(evt, 0, sizeof(*evt));
        evt->type       = EVT_RESIZE;
        evt->new_width  = UNSC(win, win->w);
        evt->new_height = UNSC(win, win->h);
        return true;
    }
    if (win->pending_pos < win->npending) {             // resto di un testo composto
        memset(evt, 0, sizeof(*evt));
        evt->type      = EVT_CHAR;
        evt->character = win->pending[win->pending_pos++];
        return true;
    }
    if (inst_poll(win)) {                              // un secondo avvio: mostra questa finestra
        memset(evt, 0, sizeof(*evt));
        evt->type = EVT_TRAY_OPEN;
        return true;
    }
    while (XPending(win->display)) {
        XEvent xe;
        XNextEvent(win->display, &xe);
        memset(evt, 0, sizeof(*evt));
        evt->type = EVT_NONE;
        if (win->xic && XFilterEvent(&xe, None)) continue;   // tasto morto / composizione in corso

        if (win->tray && xe.xany.window == win->tray) {          // eventi dell'icona nel tray
            if (xe.type == Expose && xe.xexpose.count == 0) tray_draw(win);
            else if (xe.type == ConfigureNotify) { win->tray_w = xe.xconfigure.width; win->tray_h = xe.xconfigure.height; tray_draw(win); }
            else if (xe.type == DestroyNotify) win->tray = 0;
            else if (xe.type == ButtonPress) { evt->type = EVT_TRAY_OPEN; return true; }
            continue;
        }
        switch (xe.type) {
            case ClientMessage:
                if ((Atom)xe.xclient.data.l[0] == win->wm_delete)
                    evt->type = EVT_QUIT;
                break;

            case Expose:
                if (xe.xexpose.count == 0) evt->type = EVT_PAINT;
                break;

            case FocusIn:
            case FocusOut:
                if (win->xic) {
                    if (xe.type == FocusIn) XSetICFocus(win->xic);
                    else XUnsetICFocus(win->xic);
                }
                evt->type = EVT_PAINT;
                break;

            case MotionNotify:
                evt->type      = EVT_MOUSE_MOVE;
                evt->mouse_x   = UNSC(win, xe.xmotion.x);
                evt->mouse_y   = UNSC(win, xe.xmotion.y);
                evt->modifiers = x_modifiers(xe.xmotion.state);
                break;

            case ButtonPress:
                evt->mouse_x   = UNSC(win, xe.xbutton.x);
                evt->mouse_y   = UNSC(win, xe.xbutton.y);
                evt->modifiers = x_modifiers(xe.xbutton.state);
                if (xe.xbutton.button == Button4 || xe.xbutton.button == Button5) {
                    evt->type        = EVT_MOUSE_WHEEL;
                    evt->wheel_delta = (xe.xbutton.button == Button4) ? 1 : -1;
                } else if (xe.xbutton.button == 6 || xe.xbutton.button == 7) {
                    // rotella orizzontale: trattata come Shift + rotella
                    evt->type        = EVT_MOUSE_WHEEL;
                    evt->wheel_delta = (xe.xbutton.button == 6) ? 1 : -1;
                    evt->modifiers  |= SV_MOD_SHIFT;
                } else {
                    evt->type         = EVT_MOUSE_DOWN;
                    evt->mouse_button = (int)xe.xbutton.button;
                }
                break;

            case ButtonRelease:
                if (xe.xbutton.button >= Button4 && xe.xbutton.button <= 7) break; // rilascio rotella: ignorato
                evt->type         = EVT_MOUSE_UP;
                evt->mouse_x      = UNSC(win, xe.xbutton.x);
                evt->mouse_y      = UNSC(win, xe.xbutton.y);
                evt->mouse_button = (int)xe.xbutton.button;
                evt->modifiers    = x_modifiers(xe.xbutton.state);
                break;

            case KeyPress: {
                char   buff[256] = {0};
                KeySym sym = 0;
                int    nbytes = 0;
                Status st = XLookupKeySym;
                if (win->xic) {
                    nbytes = Xutf8LookupString(win->xic, &xe.xkey, buff, (int)sizeof(buff) - 1, &sym, &st);
                    if (st == XBufferOverflow) { nbytes = 0; st = XLookupNone; }
                    if (st == XLookupChars) sym = NoSymbol;
                    else if (st != XLookupBoth) nbytes = 0;
                } else {
                    XLookupString(&xe.xkey, buff, sizeof(buff) - 1, &sym, NULL);
                }
                KeySym base = XLookupKeysym(&xe.xkey, 0);

                evt->type      = EVT_KEY_DOWN;
                evt->modifiers = x_modifiers(xe.xkey.state);

                switch (sym) {
                    case XK_Return:
                    case XK_KP_Enter:     evt->key = KEY_ENTER;     break;
                    case XK_Escape:       evt->key = KEY_ESCAPE;    break;
                    case XK_BackSpace:    evt->key = KEY_BACKSPACE; break;
                    case XK_Delete:
                    case XK_KP_Delete:    evt->key = KEY_DELETE;    break;
                    case XK_Left:
                    case XK_KP_Left:      evt->key = KEY_LEFT;      break;
                    case XK_Right:
                    case XK_KP_Right:     evt->key = KEY_RIGHT;     break;
                    case XK_Up:
                    case XK_KP_Up:        evt->key = KEY_UP;        break;
                    case XK_Down:
                    case XK_KP_Down:      evt->key = KEY_DOWN;      break;
                    case XK_Home:
                    case XK_KP_Home:      evt->key = KEY_HOME;      break;
                    case XK_End:
                    case XK_KP_End:       evt->key = KEY_END;       break;
                    case XK_Page_Up:
                    case XK_KP_Page_Up:   evt->key = KEY_PAGEUP;    break;
                    case XK_Page_Down:
                    case XK_KP_Page_Down: evt->key = KEY_PAGEDOWN;  break;
                    case XK_Tab:
                    case XK_ISO_Left_Tab: evt->key = KEY_TAB;       break;
                    case XK_F1:           evt->key = KEY_F1;        break;
                    case XK_F2:           evt->key = KEY_F2;        break;
                    case XK_F3:           evt->key = KEY_F3;        break;
                    case XK_F4:           evt->key = KEY_F4;        break;
                    case XK_F5:           evt->key = KEY_F5;        break;
                    default:              evt->key = KEY_NONE;      break;
                }

                if (evt->key == KEY_NONE) {
                    if (evt->modifiers & (SV_MOD_CTRL | SV_MOD_ALT)) {
                        // scorciatoia (Ctrl+C, Ctrl+Z, Ctrl+/ ...): lettera "base" del tasto
                        if (base >= 0x20 && base <= 0x7e) {
                            evt->key       = KEY_LETTER;
                            evt->character = (uint32_t)base;
                        } else {
                            evt->type = EVT_NONE;
                        }
                    } else if (nbytes > 0) {
                        // testo dal metodo di input (anche più caratteri: CJK, compose)
                        int k = utf8_to_cps(buff, nbytes, win->pending, (int)(sizeof(win->pending) / sizeof(win->pending[0])));
                        if (k > 0) {
                            evt->type      = EVT_CHAR;
                            evt->character = win->pending[0];
                            win->npending = k;
                            win->pending_pos = 1;
                        } else {
                            evt->type = EVT_NONE;
                        }
                    } else {
                        uint32_t cp = keysym_to_unicode(sym);
                        if (cp >= 0x20 && cp != 0x7f) {
                            evt->type      = EVT_CHAR;
                            evt->character = cp;
                        } else {
                            evt->type = EVT_NONE;
                        }
                    }
                }
                break;
            }

            case ConfigureNotify: {
                // finestra ridimensionata: ricrea il backbuffer
                if (xe.xconfigure.width != win->w || xe.xconfigure.height != win->h) {
                    win->w = xe.xconfigure.width;
                    win->h = xe.xconfigure.height;
                    XFreePixmap(win->display, win->backbuf);
                    win->backbuf = XCreatePixmap(win->display, win->window,
                                                 win->w, win->h, win->depth);
                    XFreeGC(win->display, win->gc_buf);
                    win->gc_buf = XCreateGC(win->display, win->backbuf, 0, NULL);
                    XftDrawChange(win->xft, win->backbuf);
                    win->has_clip = false;
                    apply_clip(win);
                    evt->type       = EVT_RESIZE;
                    evt->new_width  = UNSC(win, win->w);
                    evt->new_height = UNSC(win, win->h);
                }
                break;
            }

            case SelectionRequest:
                handle_selection_request(win, &xe.xselectionrequest);
                break;

            case SelectionClear:
                if (xe.xselectionclear.selection == win->a_clipboard) {
                    free(win->clip_text);
                    win->clip_text = NULL;
                }
                break;

            default:
                break;
        }

        if (evt->type != EVT_NONE) return true;
    }
    return false;
}

void platform_wait_event(PlatformWindow* win, int timeout_ms) {
    if (XPending(win->display) || ax_pending()) return;
    int fd = ConnectionNumber(win->display);
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    int maxfd = fd;
    if (win->inst_path[0]) { FD_SET(win->inst_fd, &fds); if (win->inst_fd > maxfd) maxfd = win->inst_fd; }
    int afd = ax_fd();
    if (afd >= 0) { FD_SET(afd, &fds); if (afd > maxfd) maxfd = afd; }
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    select(maxfd + 1, &fds, NULL, NULL, &tv);
}

uint64_t platform_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

// -- disegno --

void platform_clear(PlatformWindow* win, Color c) {
    XSetForeground(win->display, win->gc_buf, to_pixel(c));
    XFillRectangle(win->display, win->backbuf, win->gc_buf, 0, 0, win->w, win->h);
}

// in pixel fisici
static void phys_fill_rect(PlatformWindow* win, Rect r, Color c) {
    if (r.w <= 0 || r.h <= 0 || c.a == 0) return;
    if (c.a == 255) {
        XSetForeground(win->display, win->gc_buf, to_pixel(c));
        XFillRectangle(win->display, win->backbuf, win->gc_buf, r.x, r.y, r.w, r.h);
    } else {
        XRenderColor rc = to_render(c);
        XRenderFillRectangle(win->display, PictOpOver, XftDrawPicture(win->xft),
                             &rc, r.x, r.y, r.w, r.h);
    }
}

void platform_fill_rect(PlatformWindow* win, Rect r, Color c) {
    phys_fill_rect(win, SCR(win, r), c);
}

// un poligono è una sola richiesta XRender (rasterizzato dal server, con antialiasing),
// al posto di una striscia di rettangoli per ogni riga di pixel
bool platform_fill_polygon(PlatformWindow* win, const float* xy, int n, Color c) {
    enum { MAXN = 64 };
    if (n < 3 || n > MAXN) return true;
    if (c.a == 0) return true;
    XPointDouble pt[MAXN];
    for (int i = 0; i < n; i++) {
        pt[i].x = (double)xy[i * 2] * win->scale;
        pt[i].y = (double)xy[i * 2 + 1] * win->scale;
    }
    XRenderColor rc = to_render(c);
    Picture src = XRenderCreateSolidFill(win->display, &rc);
    if (!src) return false;
    XRenderCompositeDoublePoly(win->display, PictOpOver, src, XftDrawPicture(win->xft),
                               XRenderFindStandardFormat(win->display, PictStandardA8),
                               0, 0, 0, 0, pt, n, 0);
    XRenderFreePicture(win->display, src);
    return true;
}

void platform_draw_rect(PlatformWindow* win, Rect r, Color c, int thickness) {
    r = SCR(win, r);
    thickness = thickness <= 1 ? (win->scale >= 2.0f ? (int)win->scale : 1) : SC(win, thickness);
    if (thickness <= 1) {
        XSetForeground(win->display, win->gc_buf, to_pixel(c));
        XSetLineAttributes(win->display, win->gc_buf, 1, LineSolid, CapButt, JoinMiter);
        XDrawRectangle(win->display, win->backbuf, win->gc_buf, r.x, r.y,
                       r.w > 0 ? r.w - 1 : 0, r.h > 0 ? r.h - 1 : 0);
        return;
    }
    phys_fill_rect(win, (Rect){r.x, r.y, r.w, thickness}, c);
    phys_fill_rect(win, (Rect){r.x, r.y + r.h - thickness, r.w, thickness}, c);
    phys_fill_rect(win, (Rect){r.x, r.y, thickness, r.h}, c);
    phys_fill_rect(win, (Rect){r.x + r.w - thickness, r.y, thickness, r.h}, c);
}

void platform_draw_line(PlatformWindow* win, Point a, Point b, Color c, int thickness) {
    XSetForeground(win->display, win->gc_buf, to_pixel(c));
    int t = SC(win, thickness < 1 ? 1 : thickness);
    XSetLineAttributes(win->display, win->gc_buf,
                       t <= 1 ? 0 : t, LineSolid, CapButt, JoinMiter);
    XDrawLine(win->display, win->backbuf, win->gc_buf, SC(win, a.x), SC(win, a.y), SC(win, b.x), SC(win, b.y));
}

// rettangolo arrotondato con angoli antialiasing (copertura calcolata con 4x4 sotto-campioni)
void platform_fill_rect_rounded(PlatformWindow* win, Rect r, Color c, int radius) {
    if (r.w <= 0 || r.h <= 0) return;
    r = SCR(win, r);
    int rad = SC(win, radius);
    if (rad > r.w / 2) rad = r.w / 2;
    if (rad > r.h / 2) rad = r.h / 2;
    if (rad <= 0) { phys_fill_rect(win, r, c); return; }

    // corpo centrale
    phys_fill_rect(win, (Rect){r.x, r.y + rad, r.w, r.h - 2 * rad}, c);
    phys_fill_rect(win, (Rect){r.x + rad, r.y, r.w - 2 * rad, rad}, c);
    phys_fill_rect(win, (Rect){r.x + rad, r.y + r.h - rad, r.w - 2 * rad, rad}, c);

    // angoli: per ogni pixel del quadrato rad x rad calcola la copertura del cerchio
    float rr = (float)rad * (float)rad;
    for (int j = 0; j < rad; j++) {
        int full_from = rad; // prima colonna completamente coperta
        for (int i = 0; i < rad; i++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    float px = (float)i + (sx + 0.5f) / 4.0f - (float)rad;
                    float py = (float)j + (sy + 0.5f) / 4.0f - (float)rad;
                    if (px * px + py * py <= rr) inside++;
                }
            }
            if (inside == 16) { full_from = i; break; }
            if (inside > 0) {
                Color pc = c;
                pc.a = (uint8_t)(c.a * inside / 16);
                int lx = r.x + i,            rx = r.x + r.w - 1 - i;
                int ty = r.y + j,            by = r.y + r.h - 1 - j;
                phys_fill_rect(win, (Rect){lx, ty, 1, 1}, pc);
                phys_fill_rect(win, (Rect){rx, ty, 1, 1}, pc);
                phys_fill_rect(win, (Rect){lx, by, 1, 1}, pc);
                phys_fill_rect(win, (Rect){rx, by, 1, 1}, pc);
            }
        }
        int run = rad - full_from;
        if (run > 0) {
            phys_fill_rect(win, (Rect){r.x + full_from, r.y + j, run, 1}, c);
            phys_fill_rect(win, (Rect){r.x + r.w - rad, r.y + j, run, 1}, c);
            phys_fill_rect(win, (Rect){r.x + full_from, r.y + r.h - 1 - j, run, 1}, c);
            phys_fill_rect(win, (Rect){r.x + r.w - rad, r.y + r.h - 1 - j, run, 1}, c);
        }
    }
}

void platform_set_clip(PlatformWindow* win, Rect r) {
    win->has_clip = true;
    win->clip = r;
    apply_clip(win);
}

void platform_reset_clip(PlatformWindow* win) {
    win->has_clip = false;
    apply_clip(win);
}

// -- testo --

int platform_draw_text_ex(PlatformWindow* win, const char* text, int len, Point pos, Color c, int size, FontStyle style) {
    if (!text) return 0;
    if (len < 0) len = (int)strlen(text);
    if (len == 0) return 0;
    XftFont* f = get_font(win, SC(win, size), style);
    if (!f) return 0;

    XftColor xc;
    XRenderColor rc = { (unsigned short)(c.r * 257), (unsigned short)(c.g * 257),
                        (unsigned short)(c.b * 257), (unsigned short)(c.a * 257) };
    XftColorAllocValue(win->display, win->visual, win->colormap, &rc, &xc);
    XftDrawStringUtf8(win->xft, &xc, f, SC(win, pos.x), SC(win, pos.y) + f->ascent, (const FcChar8*)text, len);
    XftColorFree(win->display, win->visual, win->colormap, &xc);

    XGlyphInfo ext;
    XftTextExtentsUtf8(win->display, f, (const FcChar8*)text, len, &ext);
    ax_text(win, text, len, (Rect){ pos.x, pos.y, UNSC(win, ext.xOff), UNSC(win, f->ascent + f->descent) });
    return UNSC(win, ext.xOff);
}

int platform_measure_text_ex(PlatformWindow* win, const char* text, int len, int size, FontStyle style) {
    if (!text) return 0;
    if (len < 0) len = (int)strlen(text);
    if (len == 0) return 0;
    XftFont* f = get_font(win, SC(win, size), style);
    if (!f) return 0;
    XGlyphInfo ext;
    XftTextExtentsUtf8(win->display, f, (const FcChar8*)text, len, &ext);
    return UNSC(win, ext.xOff);
}

int platform_text_height(PlatformWindow* win, int size, FontStyle style) {
    XftFont* f = get_font(win, SC(win, size), style);
    return f ? UNSC(win, f->ascent + f->descent) : size;
}

int platform_draw_text(PlatformWindow *win, const char *text, Point pos, Color c, int size) {
    return platform_draw_text_ex(win, text, -1, pos, c, size, FONT_UI);
}

int platform_measure_text(PlatformWindow* win, const char* text, int size) {
    return platform_measure_text_ex(win, text, -1, size, FONT_UI);
}

// componente di un pixel secondo la maschera del visual (0..255)
static uint32_t mask_channel(unsigned long px, unsigned long mask) {
    if (!mask) return 0;
    int shift = 0;
    while (!((mask >> shift) & 1)) shift++;
    unsigned long v = (px & mask) >> shift, max = mask >> shift;
    return (uint32_t)(v * 255 / max);
}

bool platform_read_pixels(PlatformWindow* win, Rect lr, uint32_t* out) {
    if (!win || !out || lr.w <= 0 || lr.h <= 0 || lr.x < 0 || lr.y < 0) return false;
    Rect r = SCR(win, lr);
    if (r.w <= 0 || r.h <= 0 || r.x + r.w > win->w || r.y + r.h > win->h) return false;
    XImage* img = XGetImage(win->display, win->backbuf, r.x, r.y, (unsigned)r.w, (unsigned)r.h, AllPlanes, ZPixmap);
    if (!img) return false;
    unsigned long rm = img->red_mask, gm = img->green_mask, bm = img->blue_mask;
    if (!rm) { rm = win->visual->red_mask; gm = win->visual->green_mask; bm = win->visual->blue_mask; }
    for (int y = 0; y < lr.h; y++)
        for (int x = 0; x < lr.w; x++) {           // un pixel fisico per pixel logico (il più vicino)
            int sx = (int)((float)x * (float)r.w / (float)lr.w), sy = (int)((float)y * (float)r.h / (float)lr.h);
            if (sx >= r.w) sx = r.w - 1;
            if (sy >= r.h) sy = r.h - 1;
            unsigned long px = XGetPixel(img, sx, sy);
            out[y * lr.w + x] = mask_channel(px, rm) << 16 | mask_channel(px, gm) << 8 | mask_channel(px, bm);
        }
    XDestroyImage(img);
    return true;
}

void platform_present(PlatformWindow *win) {
    // copio il backbuffer sulla finestra principale (equivalente a BitBlt)
    XCopyArea(win->display, win->backbuf, win->window, win->gc,
              0, 0, win->w, win->h, 0, 0);
    // XSync (non solo XFlush): aspetta che il server abbia eseguito il disegno. Su un server
    // lento (desktop remoto, X senza accelerazione) altrimenti i fotogrammi si accumulano e
    // l'interfaccia resta indietro di secondi rispetto all'input
    XSync(win->display, False);
    ax_present();
}

// alfa premoltiplicato: lo vogliono sia XRender sia AlphaBlend
static uint32_t* premultiply(const uint32_t* px, int n) {
    uint32_t* o = malloc((size_t)n * sizeof *o);
    if (!o) return NULL;
    for (int i = 0; i < n; i++) {
        uint32_t a = px[i] >> 24, c = px[i];
        o[i] = (a << 24) | ((((c >> 16) & 255) * a / 255) << 16) | ((((c >> 8) & 255) * a / 255) << 8) | ((c & 255) * a / 255);
    }
    return o;
}

void platform_draw_bitmap(PlatformWindow* win, Rect dest, const uint32_t* pixels, int pw, int ph) {
    dest = SCR(win, dest);
    if (pw <= 0 || ph <= 0 || dest.w <= 0 || dest.h <= 0) return;
    uint32_t* pm = premultiply(pixels, pw * ph);
    if (!pm) return;
    Display* d = win->display;
    XRenderPictFormat* fmt = XRenderFindStandardFormat(d, PictStandardARGB32);
    Pixmap pix = XCreatePixmap(d, win->window, (unsigned)pw, (unsigned)ph, 32);
    GC gc = XCreateGC(d, pix, 0, NULL);
    XImage* img = XCreateImage(d, DefaultVisual(d, DefaultScreen(d)), 32, ZPixmap, 0, (char*)pm,
                               (unsigned)pw, (unsigned)ph, 32, 0);
    if (img) {
        XPutImage(d, pix, gc, img, 0, 0, 0, 0, (unsigned)pw, (unsigned)ph);
        img->data = NULL;   // pm è nostro
        XDestroyImage(img);
        Picture src = XRenderCreatePicture(d, pix, fmt, 0, NULL);
        XTransform t = {{{XDoubleToFixed((double)pw / dest.w), 0, 0},
                         {0, XDoubleToFixed((double)ph / dest.h), 0},
                         {0, 0, XDoubleToFixed(1)}}};
        XRenderSetPictureTransform(d, src, &t);
        XRenderSetPictureFilter(d, src, FilterBilinear, NULL, 0);
        XRenderComposite(d, PictOpOver, src, None, XftDrawPicture(win->xft),
                         0, 0, 0, 0, dest.x, dest.y, (unsigned)dest.w, (unsigned)dest.h);
        XRenderFreePicture(d, src);
    }
    XFreeGC(d, gc);
    XFreePixmap(d, pix);
    free(pm);
}

// -- scala --

float platform_ui_scale(PlatformWindow* win) { return win ? win->scale : 1.0f; }

void platform_set_ui_scale(PlatformWindow* win, float scale) {
    if (!win) return;
    win->scale_req = scale > 0 ? scale : 0;
    float s = scale > 0 ? scale : auto_scale(win->display);
    if (s < 0.75f) s = 0.75f;
    if (s > 4.0f) s = 4.0f;
    if (fabsf(s - win->scale) < 0.001f) return;
    // stessa finestra logica: la dimensione fisica segue la scala (il gestore delle finestre può rifiutare)
    int lw = UNSC(win, win->w), lh = UNSC(win, win->h);
    win->scale = s;
    XSizeHints* sh = XAllocSizeHints();
    if (sh) {
        sh->flags = PMinSize;
        sh->min_width  = SC(win, 820);
        sh->min_height = SC(win, 520);
        XSetWMNormalHints(win->display, win->window, sh);
        XFree(sh);
    }
    XResizeWindow(win->display, win->window, (unsigned)SC(win, lw), (unsigned)SC(win, lh));
    win->has_clip = false;
    apply_clip(win);
    win->resize_pending = true;
    XFlush(win->display);
}

// -- cursore --

void platform_set_cursor(PlatformWindow* win, CursorKind kind) {
    if (kind < 0 || kind >= CURSOR_COUNT || kind == win->cur_cursor) return;
    win->cur_cursor = kind;
    XDefineCursor(win->display, win->window, win->cursors[kind]);
    XFlush(win->display);
}

// -- appunti --

// figlio di fork prima di exec: niente descrittori ereditati oltre 0-2. Il browser aperto da "apri nel browser"
// teneva il lock del file dei dati e i socket in ascolto: dopo l'uscita il riavvio diceva "cartella in uso" /
// "porta occupata" finché il browser restava aperto
static void close_inherited_fds(void) {
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3u, ~0u, 0u) == 0) return;
#endif
    long mx = sysconf(_SC_OPEN_MAX);
    if (mx < 0 || mx > 65536) mx = 65536;
    for (int fd = 3; fd < mx; fd++) close(fd);
}

// indirizzo che l'app può aprire: pagine https, il server locale (127.0.0.1, localhost) e i suoi siti
// (http://NOME.localhost:PORTA/, pannello dei siti); mai comandi o file
static bool url_allowed(const char* url) {
    if (!url) return false;
    if (!strncmp(url, "https://", 8) || !strncmp(url, "http://127.0.0.1:", 17) || !strncmp(url, "http://localhost:", 17)) return true;
    if (strncmp(url, "http://", 7)) return false;
    const char* h = url + 7;
    size_t n = strcspn(h, ":/");
    return n > 10 && !strncmp(h + n - 10, ".localhost", 10) && h[n] == ':';
}

bool platform_open_url(const char* url) {
    if (!url_allowed(url)) return false;
    for (const char* c = url; *c; c++) if ((unsigned char)*c <= ' ' || *c == '"' || *c == '\'') return false;
    // doppio fork: il browser non resta figlio dell'app (niente processi zombie, nessuna attesa)
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            close_inherited_fds();
            execlp("xdg-open", "xdg-open", url, (char*)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    return true;
}

bool platform_open_folder(const char* path) {
    char full[PATH_MAX];
    struct stat st;
    if (!path || !realpath(path, full) || stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    for (const char* c = full; *c; c++) if ((unsigned char)*c < ' ') return false;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            close_inherited_fds();
            execlp("xdg-open", "xdg-open", full, (char*)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int st2;
    waitpid(pid, &st2, 0);
    return true;
}

bool platform_open_file(const char* path) {
    struct stat st;
    if (!path || path[0] != '/' || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    for (const char* c = path; *c; c++) if ((unsigned char)*c < ' ') return false;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        setsid();
        if (fork() == 0) {
            close_inherited_fds();
            execlp("xdg-open", "xdg-open", path, (char*)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int st2;
    waitpid(pid, &st2, 0);
    return true;
}

// ── finestra Apri / Salva: zenity (GNOME, XFCE, ...) o kdialog (KDE) ──

static bool in_path(const char* prog, char* full, size_t fn) {
    const char* path = getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";
    while (*path) {
        const char* e = strchr(path, ':');
        size_t n = e ? (size_t)(e - path) : strlen(path);
        if (n) {
            snprintf(full, fn, "%.*s/%s", (int)n, path, prog);
            if (access(full, X_OK) == 0) return true;
        }
        path += n + (e ? 1 : 0);
    }
    return false;
}

// esegue argv e legge stdout (prima riga): 1 = uscita 0 con un percorso, 0 = annullato, -1 = non parte
static int run_chooser(char* const* argv, char* out, size_t outsz) {
    int fd[2];
    if (pipe(fd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (pid == 0) {
        dup2(fd[1], 1);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) dup2(nul, 2);
        close(fd[0]); close(fd[1]);
        close_inherited_fds();
        execv(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);
    size_t got = 0;
    char buf[4096];
    for (;;) {
        ssize_t r = read(fd[0], buf + got, sizeof(buf) - 1 - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
        if (got >= sizeof(buf) - 1) break;
    }
    buf[got] = '\0';
    close(fd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) return -1;
    char* nl = strchr(buf, '\n');
    if (nl) *nl = '\0';
    if (WEXITSTATUS(st) != 0 || !buf[0]) return 0;
    snprintf(out, outsz, "%s", buf);
    return 1;
}

int platform_file_dialog(PlatformWindow* win, FileDialogKind kind, const char* title, const char* filter,
                         const char* initial, char* out, size_t outsz) {
    (void)win;
    if (!out || !outsz) return -1;
    out[0] = '\0';
    // "SQL files|*.sql;*.txt" -> nome e modelli separati da spazi
    char fname[128] = "", fpat[256] = "";
    if (filter && *filter && kind != FILE_DIALOG_FOLDER) {
        const char* bar = strchr(filter, '|');
        snprintf(fname, sizeof(fname), "%.*s", bar ? (int)(bar - filter) : (int)strlen(filter), filter);
        snprintf(fpat, sizeof(fpat), "%s", bar ? bar + 1 : "*");
        for (char* c = fpat; *c; c++) if (*c == ';') *c = ' ';
    }
    char start[1200];
    snprintf(start, sizeof(start), "%s", initial && *initial ? initial : (getenv("HOME") ? getenv("HOME") : "/"));
    struct stat st;
    size_t sl = strlen(start);
    if (stat(start, &st) == 0 && S_ISDIR(st.st_mode) && sl && start[sl - 1] != '/' && sl + 1 < sizeof(start)) {
        start[sl] = '/'; start[sl + 1] = '\0';                  // zenity: cartella di partenza solo con la '/'
    }
    const char* t = title && *title ? title : (kind == FILE_DIALOG_SAVE ? "Save as" : kind == FILE_DIALOG_FOLDER ? "Choose folder" : "Open");
    char prog[1100];
    const char* desk = getenv("XDG_CURRENT_DESKTOP");
    bool kde = desk && strstr(desk, "KDE");
    for (int pass = 0; pass < 2; pass++) {
        bool use_kdialog = (pass == 0) == kde;
        char* argv[16];
        int a = 0;
        char a_title[300], a_file[1300], a_f1[400], a_f2[64];
        if (!use_kdialog) {
            if (!in_path("zenity", prog, sizeof(prog)) && !in_path("qarma", prog, sizeof(prog))) continue;
            argv[a++] = prog;
            argv[a++] = "--file-selection";
            snprintf(a_title, sizeof(a_title), "--title=%s", t);
            argv[a++] = a_title;
            if (kind == FILE_DIALOG_SAVE) argv[a++] = "--save";
            if (kind == FILE_DIALOG_FOLDER) argv[a++] = "--directory";
            snprintf(a_file, sizeof(a_file), "--filename=%s", start);
            argv[a++] = a_file;
            if (fpat[0]) {
                snprintf(a_f1, sizeof(a_f1), "--file-filter=%s | %s", fname[0] ? fname : "Files", fpat);
                argv[a++] = a_f1;
                snprintf(a_f2, sizeof(a_f2), "--file-filter=All files | *");
                argv[a++] = a_f2;
            }
        } else {
            if (!in_path("kdialog", prog, sizeof(prog))) continue;
            argv[a++] = prog;
            argv[a++] = "--title";
            snprintf(a_title, sizeof(a_title), "%s", t);
            argv[a++] = a_title;
            argv[a++] = kind == FILE_DIALOG_SAVE ? "--getsavefilename"
                      : kind == FILE_DIALOG_FOLDER ? "--getexistingdirectory" : "--getopenfilename";
            snprintf(a_file, sizeof(a_file), "%s", start);
            argv[a++] = a_file;
            if (fpat[0]) {
                snprintf(a_f1, sizeof(a_f1), "%s|%s\n*|All files", fpat, fname[0] ? fname : "Files");
                argv[a++] = a_f1;
            }
        }
        argv[a] = NULL;
        int r = run_chooser(argv, out, outsz);
        if (r >= 0) return r;
    }
    return -1;
}

void platform_set_clipboard(PlatformWindow* win, const char* text) {
    if (!text) return;
    free(win->clip_text);
    win->clip_text = strdup(text);
    XSetSelectionOwner(win->display, win->a_clipboard, win->window, CurrentTime);
    XFlush(win->display);
}

char* platform_get_clipboard(PlatformWindow* win) {
    Window owner = XGetSelectionOwner(win->display, win->a_clipboard);
    if (owner == win->window && win->clip_text) return strdup(win->clip_text);
    if (owner == None) return NULL;

    XConvertSelection(win->display, win->a_clipboard, win->a_utf8, win->a_prop,
                      win->window, CurrentTime);
    XFlush(win->display);

    // attende la risposta (max ~1 s) senza bloccare per sempre
    uint64_t start = platform_time_ms();
    XEvent ev;
    bool got = false;
    while (platform_time_ms() - start < 1000) {
        if (XCheckTypedWindowEvent(win->display, win->window, SelectionNotify, &ev)) {
            got = true;
            break;
        }
        if (XCheckTypedEvent(win->display, SelectionRequest, &ev))
            handle_selection_request(win, &ev.xselectionrequest);
        platform_wait_event(win, 10);
    }
    if (!got || ev.xselection.property == None) return NULL;

    Atom type; int format; unsigned long nitems, after;
    unsigned char* data = NULL;
    char* out = NULL;
    if (XGetWindowProperty(win->display, win->window, win->a_prop, 0, 1 << 24, True,
                           AnyPropertyType, &type, &format, &nitems, &after, &data) == Success) {
        if (data && format == 8) {
            out = malloc(nitems + 1);
            if (out) {
                memcpy(out, data, nitems);
                out[nitems] = '\0';
            }
        }
        if (data) XFree(data);
    }
    return out;
}

// -- cleanup --

void platform_window_destroy(PlatformWindow* win) {
    if (!win) return;
    platform_tray_disable(win);
    if (win->inst_path[0]) { close(win->inst_fd); unlink(win->inst_path); }
    for (int i = 0; i < win->num_fonts; i++)
        XftFontClose(win->display, win->fonts[i].font);
    for (int i = 0; i < CURSOR_COUNT; i++)
        if (win->cursors[i]) XFreeCursor(win->display, win->cursors[i]);
    if (win->xft) XftDrawDestroy(win->xft);
    if (win->xic) XDestroyIC(win->xic);
    if (win->xim) XCloseIM(win->xim);
    XFreePixmap(win->display, win->backbuf);
    XFreeGC(win->display, win->gc);
    XFreeGC(win->display, win->gc_buf);
    XDestroyWindow(win->display, win->window);
    XCloseDisplay(win->display);
    free(win->clip_text);
    free(win);
}

void platform_shutdown(void) {
    // Niente da fare a livello globale su Xlib
}

// -- thread --

struct PlatformThread {
    pthread_t id;
    void (*fn)(void*);
    void* arg;
};

static void* thread_entry(void* p) {
    PlatformThread* t = (PlatformThread*)p;
    t->fn(t->arg);
    return NULL;
}

PlatformThread* platform_thread_start(void (*fn)(void* arg), void* arg) {
    PlatformThread* t = calloc(1, sizeof(PlatformThread));
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    pthread_attr_t attr;                                   // stack 16 MB per il motore (query molto annidate)
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)16 << 20);
    int rc = pthread_create(&t->id, &attr, thread_entry, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) { free(t); return NULL; }
    return t;
}

void platform_thread_join(PlatformThread* t) {
    if (!t) return;
    pthread_join(t->id, NULL);
    free(t);
}

// prossimo a capo di una riga larga al massimo max px: all'ultimo spazio che ci sta, altrimenti (un percorso
// senza spazi) all'ultimo carattere UTF-8 intero che ci sta
static int wrap_len(PlatformWindow* w, const char* s, int max) {
    int n = (int)strlen(s), sp = 0, i = 0;
    while (i < n && s[i] != '\n') {
        int j = i + 1;
        while (j < n && ((unsigned char)s[j] & 0xC0) == 0x80) j++;
        if (platform_measure_text_ex(w, s, j, 14, FONT_UI) > max) return sp ? sp : (i ? i : j);
        if (s[i] == ' ') sp = i;
        i = j;
    }
    return i;
}

// finestrella con il messaggio nel font dell'interfaccia: si chiude con un click, un tasto o la X della finestra
void platform_error_box(const char* title, const char* message) {
    fprintf(stderr, "[%s] %s\n", title, message);
    if (!platform_init()) return;                   // si può chiamare prima di platform_init (avvio fallito)
    PlatformWindow* w = platform_window_create(title, 560, 210);
    if (!w) return;
    platform_window_show(w);
    for (bool open = true; open;) {
        sEvent e;
        while (platform_poll_event(w, &e))
            if (e.type == EVT_QUIT || e.type == EVT_KEY_DOWN || e.type == EVT_MOUSE_DOWN) open = false;
        platform_clear(w, COLOR_BG);
        platform_draw_text_ex(w, title, -1, (Point){24, 20}, COLOR_TEXT, 16, FONT_UI_BOLD);
        int lh = platform_text_height(w, 14, FONT_UI) + 4, y = 56;
        for (const char* m = message; *m && y < 160; y += lh) {
            int len = wrap_len(w, m, 512);
            platform_draw_text_ex(w, m, len, (Point){24, y}, COLOR_TEXT, 14, FONT_UI);
            m += len;
            while (*m == ' ' || *m == '\n') m++;
        }
        platform_draw_text_ex(w, "Click or press a key to close.", -1, (Point){24, 178}, COLOR_TEXT_DIM, 13, FONT_UI);
        platform_present(w);
        if (open) platform_wait_event(w, 500);
    }
    platform_window_destroy(w);
}
