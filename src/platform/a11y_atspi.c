// Accessibilità su Linux (U2): ponte AT-SPI2 verso i lettori di schermo (Orca, Accerciser).
// Incluso da xlib.c (stessa unità di compilazione). libdbus si apre con dlopen: nessuna dipendenza
// di compilazione, e senza bus di accessibilità tutto resta spento e non costa nulla.
// Durante il disegno i widget dichiarano i nodi (platform_a11y_node; ogni testo disegnato fuori da un
// nodo è un'etichetta); a platform_present l'elenco del fotogramma diventa quello servito sul bus.
// shortcut: albero piatto (applicazione > finestra > nodi) e percorsi = posizione nel fotogramma, che
// cambiano se l'interfaccia cambia; un albero con identità stabili se servirà la navigazione per gruppi.
#include <dlfcn.h>

typedef struct DBusConnection DBusConnection;
typedef struct DBusMessage DBusMessage;
typedef struct { const char *name, *message; unsigned int dummy; void* pad; } DBusError;
typedef struct { void* pad[20]; } DBusMessageIter;          // più grande del vero: solo allocato qui
typedef uint32_t dbus_bool_t;

#define DBUS_FNS(X) \
    X(DBusConnection*, dbus_bus_get_private, (int, DBusError*)) \
    X(DBusConnection*, dbus_connection_open_private, (const char*, DBusError*)) \
    X(dbus_bool_t, dbus_bus_register, (DBusConnection*, DBusError*)) \
    X(const char*, dbus_bus_get_unique_name, (DBusConnection*)) \
    X(void, dbus_connection_set_exit_on_disconnect, (DBusConnection*, dbus_bool_t)) \
    X(dbus_bool_t, dbus_connection_get_unix_fd, (DBusConnection*, int*)) \
    X(dbus_bool_t, dbus_connection_read_write, (DBusConnection*, int)) \
    X(DBusMessage*, dbus_connection_pop_message, (DBusConnection*)) \
    X(dbus_bool_t, dbus_connection_send, (DBusConnection*, DBusMessage*, uint32_t*)) \
    X(void, dbus_connection_flush, (DBusConnection*)) \
    X(DBusMessage*, dbus_connection_send_with_reply_and_block, (DBusConnection*, DBusMessage*, int, DBusError*)) \
    X(void, dbus_connection_close, (DBusConnection*)) \
    X(void, dbus_connection_unref, (DBusConnection*)) \
    X(DBusMessage*, dbus_message_new_method_call, (const char*, const char*, const char*, const char*)) \
    X(DBusMessage*, dbus_message_new_method_return, (DBusMessage*)) \
    X(DBusMessage*, dbus_message_new_error, (DBusMessage*, const char*, const char*)) \
    X(DBusMessage*, dbus_message_new_signal, (const char*, const char*, const char*)) \
    X(void, dbus_message_unref, (DBusMessage*)) \
    X(int, dbus_message_get_type, (DBusMessage*)) \
    X(const char*, dbus_message_get_path, (DBusMessage*)) \
    X(const char*, dbus_message_get_interface, (DBusMessage*)) \
    X(const char*, dbus_message_get_member, (DBusMessage*)) \
    X(dbus_bool_t, dbus_message_iter_init, (DBusMessage*, DBusMessageIter*)) \
    X(void, dbus_message_iter_init_append, (DBusMessage*, DBusMessageIter*)) \
    X(int, dbus_message_iter_get_arg_type, (DBusMessageIter*)) \
    X(void, dbus_message_iter_get_basic, (DBusMessageIter*, void*)) \
    X(dbus_bool_t, dbus_message_iter_next, (DBusMessageIter*)) \
    X(void, dbus_message_iter_recurse, (DBusMessageIter*, DBusMessageIter*)) \
    X(dbus_bool_t, dbus_message_iter_append_basic, (DBusMessageIter*, int, const void*)) \
    X(dbus_bool_t, dbus_message_iter_open_container, (DBusMessageIter*, int, const char*, DBusMessageIter*)) \
    X(dbus_bool_t, dbus_message_iter_close_container, (DBusMessageIter*, DBusMessageIter*)) \
    X(void, dbus_error_init, (DBusError*)) \
    X(void, dbus_error_free, (DBusError*))

#define X(ret, name, args) static ret (*p_##name) args;
DBUS_FNS(X)
#undef X

// AT-SPI: ruoli e stati (valori di Atspi.Role / Atspi.StateType)
enum { R_APPLICATION = 75, R_FRAME = 23 };
enum { S_ACTIVE = 1, S_EDITABLE = 7, S_ENABLED = 8, S_FOCUSABLE = 11, S_FOCUSED = 12, S_MULTI_LINE = 17,
       S_SELECTABLE = 22, S_SELECTED = 23, S_SENSITIVE = 24, S_SHOWING = 25, S_VISIBLE = 30 };

#define ATSPI_ROOT "/org/a11y/atspi/accessible/root"
#define ATSPI_PFX  "/org/a11y/atspi/accessible/"

typedef struct { A11yRole role; int flags; Rect r; uint32_t name, text; } A11yNode;   // name/text: offset in chars
typedef struct { A11yNode* n; int count, cap; char* chars; uint32_t used, chars_cap; } A11yFrame;

static struct {
    DBusConnection* conn;
    char   bus[64];                 // nostro nome unico sul bus di accessibilità
    char   reg_bus[64], reg_path[128]; // genitore dell'applicazione (il desktop del registro)
    int    app_id;
    A11yFrame build, pub;           // fotogramma in costruzione / servito
    bool   open;                    // un nodo è già arrivato dopo l'ultimo present
    int    focus;                   // nodo con il fuoco servito (-1)
    sEvent queue[8];                // clic chiesti da DoAction
    int    qhead, qtail;
} g_ax = { .focus = -1 };

static uint32_t ax_chars(A11yFrame* f, const char* s, int len) {
    if (!s) return UINT32_MAX;
    if (len < 0) len = (int)strlen(s);
    if (f->used + (uint32_t)len + 1 > f->chars_cap) {
        uint32_t cap = f->chars_cap ? f->chars_cap : 4096;
        while (f->used + (uint32_t)len + 1 > cap) cap *= 2;
        char* p = realloc(f->chars, cap);
        if (!p) return UINT32_MAX;
        f->chars = p; f->chars_cap = cap;
    }
    uint32_t off = f->used;
    memcpy(f->chars + off, s, (size_t)len);
    f->chars[off + (uint32_t)len] = 0;
    f->used += (uint32_t)len + 1;
    return off;
}

static const char* ax_str(const A11yFrame* f, uint32_t off) { return off == UINT32_MAX ? "" : f->chars + off; }

// un nodo il cui testo lo rappresenta già: le etichette disegnate dentro non si ripetono
static bool ax_owns_text(A11yRole r) { return r == A11Y_BUTTON || r == A11Y_TAB || r == A11Y_MENU_ITEM || r == A11Y_TEXT; }
static bool ax_clickable(A11yRole r) { return r == A11Y_BUTTON || r == A11Y_TAB || r == A11Y_MENU_ITEM; }

static void ax_add(A11yRole role, const char* name, int name_len, const char* text, Rect r, int flags) {
    A11yFrame* f = &g_ax.build;
    if (!g_ax.open) { f->count = 0; f->used = 0; g_ax.open = true; }
    if (f->count == f->cap) {
        int cap = f->cap ? f->cap * 2 : 256;
        A11yNode* p = realloc(f->n, (size_t)cap * sizeof(*p));
        if (!p) return;
        f->n = p; f->cap = cap;
    }
    // shortcut: testo di un editor limitato a 64 KB per fotogramma, copiato a ogni disegno
    int tl = text ? (int)strnlen(text, 65536) : 0;
    f->n[f->count++] = (A11yNode){ role, flags, r, ax_chars(f, name, name_len), text ? ax_chars(f, text, tl) : UINT32_MAX };
}

void platform_a11y_node(PlatformWindow* win, A11yRole role, const char* name, const char* text, Rect r, int flags) {
    (void)win;
    if (!g_ax.conn) return;
    ax_add(role, name, -1, text, r, flags);
}

// ogni testo disegnato: un'etichetta, se è visibile e non appartiene a un nodo che lo dice già
static void ax_text(PlatformWindow* win, const char* s, int len, Rect r) {
    if (!g_ax.conn) return;
    int i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i == len) return;
    if (r.x + r.w <= 0 || r.y + r.h <= 0 || SC(win, r.x) >= win->w || SC(win, r.y) >= win->h) return;
    if (win->has_clip) {
        Rect c = win->clip;
        if (r.x >= c.x + c.w || r.x + r.w <= c.x || r.y >= c.y + c.h || r.y + r.h <= c.y) return;
    }
    A11yFrame* f = &g_ax.build;
    if (g_ax.open)
        for (int k = f->count - 1; k >= 0; k--) {
            const A11yNode* n = &f->n[k];
            if (ax_owns_text(n->role) && r.x >= n->r.x && r.x < n->r.x + n->r.w && r.y + r.h / 2 >= n->r.y
                && r.y + r.h / 2 < n->r.y + n->r.h) return;
        }
    ax_add(A11Y_LABEL, s, len, NULL, r, 0);
}

// -- D-Bus: scrittura delle risposte --

static void ax_put(DBusMessageIter* it, int type, const void* v) { p_dbus_message_iter_append_basic(it, type, v); }
static void ax_puts(DBusMessageIter* it, const char* s) { ax_put(it, 's', &s); }

static void ax_ref(DBusMessageIter* it, const char* bus, const char* path) {
    DBusMessageIter st;
    p_dbus_message_iter_open_container(it, 'r', NULL, &st);
    ax_puts(&st, bus);
    ax_put(&st, 'o', &path);
    p_dbus_message_iter_close_container(it, &st);
}

// oggetti: -1 applicazione, 0 finestra, k >= 1 nodo k - 1 del fotogramma servito
static void ax_path(int obj, char* out, size_t cap) {
    if (obj < 0) snprintf(out, cap, "%s", ATSPI_ROOT);
    else snprintf(out, cap, ATSPI_PFX "%d", obj + 1);
}

static void ax_ref_obj(DBusMessageIter* it, int obj) {
    char p[96];
    ax_path(obj, p, sizeof p);
    ax_ref(it, g_ax.bus, p);
}

static int ax_obj_of(const char* path) {                 // -2 = sconosciuto
    if (!path) return -2;
    if (!strcmp(path, ATSPI_ROOT)) return -1;
    size_t pl = strlen(ATSPI_PFX);
    if (strncmp(path, ATSPI_PFX, pl)) return -2;
    char* end;
    long v = strtol(path + pl, &end, 10);
    if (*end || v < 1 || v > g_ax.pub.count + 1) return -2;
    return (int)v - 1;
}

static const A11yNode* ax_node(int obj) { return obj >= 1 ? &g_ax.pub.n[obj - 1] : NULL; }

static uint32_t ax_role(int obj) {
    static const uint32_t map[] = { [A11Y_LABEL] = 29, [A11Y_BUTTON] = 43, [A11Y_TEXT] = 61, [A11Y_TAB] = 37,
                                    [A11Y_TABLE] = 55, [A11Y_TREE] = 65, [A11Y_MENU_ITEM] = 35 };
    if (obj < 0) return R_APPLICATION;
    if (obj == 0) return R_FRAME;
    return map[ax_node(obj)->role];
}

static const char* ax_role_name(uint32_t r) {
    switch (r) {
    case R_APPLICATION: return "application";
    case R_FRAME: return "frame";
    case 29: return "label";
    case 43: return "push button";
    case 61: return "text";
    case 37: return "page tab";
    case 55: return "table";
    case 65: return "tree";
    case 35: return "menu item";
    }
    return "unknown";
}

static const char* ax_name(int obj) {
    if (obj < 0) return "SegVault";
    if (obj == 0) return "SegVault";
    return ax_str(&g_ax.pub, ax_node(obj)->name);
}

static const char* ax_content(int obj) {
    const A11yNode* n = ax_node(obj);
    if (!n) return "";
    return n->text != UINT32_MAX ? ax_str(&g_ax.pub, n->text) : ax_str(&g_ax.pub, n->name);
}

static int ax_utf8_len(const char* s) { int n = 0; for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++; return n; }

static const char* ax_utf8_at(const char* s, int cp) {
    for (; *s && cp > 0; cp--) { s++; while (((unsigned char)*s & 0xC0) == 0x80) s++; }
    return s;
}

static void ax_state(DBusMessageIter* it, int obj) {
    uint32_t w = (1u << S_ENABLED) | (1u << S_SENSITIVE) | (1u << S_SHOWING) | (1u << S_VISIBLE);
    if (obj == 0) w |= 1u << S_ACTIVE;
    const A11yNode* n = ax_node(obj);
    if (n) {
        if (n->flags & A11Y_DISABLED) w &= ~((1u << S_ENABLED) | (1u << S_SENSITIVE));
        if (n->flags & A11Y_FOCUSED) w |= (1u << S_FOCUSED) | (1u << S_FOCUSABLE);
        if (n->flags & A11Y_SELECTED) w |= (1u << S_SELECTED);
        if (n->role == A11Y_TAB) w |= 1u << S_SELECTABLE;
        if (n->role == A11Y_TEXT) w |= (1u << S_FOCUSABLE) | (1u << S_EDITABLE) | (1u << S_MULTI_LINE);
        if (n->role == A11Y_BUTTON) w |= 1u << S_FOCUSABLE;
    }
    DBusMessageIter a;
    uint32_t hi = 0;
    p_dbus_message_iter_open_container(it, 'a', "u", &a);
    ax_put(&a, 'u', &w);
    ax_put(&a, 'u', &hi);
    p_dbus_message_iter_close_container(it, &a);
}

static Rect ax_extents(PlatformWindow* win, int obj, uint32_t coord) {
    Rect r = obj == 0 || obj < 0 ? (Rect){0, 0, UNSC(win, win->w), UNSC(win, win->h)} : ax_node(obj)->r;
    r = SCR(win, r);
    if (coord == 0) {                                     // coordinate dello schermo
        int x = 0, y = 0;
        Window child;
        XTranslateCoordinates(win->display, win->window, DefaultRootWindow(win->display), 0, 0, &x, &y, &child);
        r.x += x; r.y += y;
    }
    return r;
}

// valore di una proprietà dentro una variante; false se la proprietà non esiste
static bool ax_prop(DBusMessageIter* it, int obj, const char* iface, const char* prop) {
    DBusMessageIter v;
    int32_t i;
    #define VAR(sig) p_dbus_message_iter_open_container(it, 'v', sig, &v)
    #define END() p_dbus_message_iter_close_container(it, &v)
    if (!strcmp(iface, "org.a11y.atspi.Accessible")) {
        if (!strcmp(prop, "Name")) { VAR("s"); ax_puts(&v, ax_name(obj)); END(); return true; }
        if (!strcmp(prop, "Description") || !strcmp(prop, "Locale") || !strcmp(prop, "AccessibleId")
            || !strcmp(prop, "HelpText")) { VAR("s"); ax_puts(&v, !strcmp(prop, "Locale") ? "it_IT.UTF-8" : ""); END(); return true; }
        if (!strcmp(prop, "ChildCount")) { i = obj < 0 ? 1 : obj == 0 ? g_ax.pub.count : 0; VAR("i"); ax_put(&v, 'i', &i); END(); return true; }
        if (!strcmp(prop, "Parent")) {
            VAR("(so)");
            if (obj < 0) ax_ref(&v, g_ax.reg_bus, g_ax.reg_path);
            else ax_ref_obj(&v, obj == 0 ? -1 : 0);
            END(); return true;
        }
    } else if (!strcmp(iface, "org.a11y.atspi.Application") && obj < 0) {
        if (!strcmp(prop, "ToolkitName")) { VAR("s"); ax_puts(&v, "SegVault"); END(); return true; }
        if (!strcmp(prop, "Version")) { VAR("s"); ax_puts(&v, SV_VERSION_STR); END(); return true; }
        if (!strcmp(prop, "AtspiVersion")) { VAR("s"); ax_puts(&v, "2.1"); END(); return true; }
        if (!strcmp(prop, "Id")) { VAR("i"); ax_put(&v, 'i', &g_ax.app_id); END(); return true; }
    } else if (!strcmp(iface, "org.a11y.atspi.Text") && obj >= 1) {
        if (!strcmp(prop, "CharacterCount")) { i = ax_utf8_len(ax_content(obj)); VAR("i"); ax_put(&v, 'i', &i); END(); return true; }
        if (!strcmp(prop, "CaretOffset")) { i = 0; VAR("i"); ax_put(&v, 'i', &i); END(); return true; }
    } else if (!strcmp(iface, "org.a11y.atspi.Action") && obj >= 1) {
        if (!strcmp(prop, "NActions")) { i = ax_clickable(ax_node(obj)->role); VAR("i"); ax_put(&v, 'i', &i); END(); return true; }
    }
    #undef VAR
    #undef END
    return false;
}

// -- D-Bus: richieste dei lettori di schermo --

static bool ax_arg_i(DBusMessage* m, int idx, int32_t* out) {
    DBusMessageIter it;
    if (!p_dbus_message_iter_init(m, &it)) return false;
    for (int k = 0; k < idx; k++) if (!p_dbus_message_iter_next(&it)) return false;
    int t = p_dbus_message_iter_get_arg_type(&it);
    if (t != 'i' && t != 'u') return false;
    p_dbus_message_iter_get_basic(&it, out);
    return true;
}

static bool ax_arg_s(DBusMessage* m, int idx, const char** out) {
    DBusMessageIter it;
    if (!p_dbus_message_iter_init(m, &it)) return false;
    for (int k = 0; k < idx; k++) if (!p_dbus_message_iter_next(&it)) return false;
    if (p_dbus_message_iter_get_arg_type(&it) != 's') return false;
    p_dbus_message_iter_get_basic(&it, out);
    return true;
}

static void ax_click(int obj) {
    Rect r = ax_node(obj)->r;
    int x = r.x + r.w / 2, y = r.y + r.h / 2;
    static const sEventType seq[3] = { EVT_MOUSE_MOVE, EVT_MOUSE_DOWN, EVT_MOUSE_UP };
    for (int k = 0; k < 3; k++) {
        int next = (g_ax.qtail + 1) % 8;
        if (next == g_ax.qhead) return;
        sEvent* e = &g_ax.queue[g_ax.qtail];
        memset(e, 0, sizeof(*e));
        e->type = seq[k]; e->mouse_x = x; e->mouse_y = y; e->mouse_button = k ? SV_MOUSE_LEFT : 0;
        g_ax.qtail = next;
    }
}

// risposta per un metodo; NULL = sconosciuto
static DBusMessage* ax_call(PlatformWindow* win, DBusMessage* m, int obj, const char* iface, const char* mem) {
    DBusMessage* r = p_dbus_message_new_method_return(m);
    DBusMessageIter it, a, st;
    p_dbus_message_iter_init_append(r, &it);
    int32_t i0 = 0, i1 = 0;
    const A11yNode* n = ax_node(obj);

    if (!strcmp(iface, "org.freedesktop.DBus.Properties")) {
        const char *pi = NULL, *pn = NULL;
        if (!strcmp(mem, "Get") && ax_arg_s(m, 0, &pi) && ax_arg_s(m, 1, &pn) && ax_prop(&it, obj, pi, pn)) return r;
        if (!strcmp(mem, "Set")) {                        // il registro assegna l'Id all'applicazione
            if (obj < 0 && ax_arg_s(m, 1, &pn) && !strcmp(pn, "Id")) {
                DBusMessageIter in, v;
                p_dbus_message_iter_init(m, &in);
                p_dbus_message_iter_next(&in); p_dbus_message_iter_next(&in);
                p_dbus_message_iter_recurse(&in, &v);
                if (p_dbus_message_iter_get_arg_type(&v) == 'i') p_dbus_message_iter_get_basic(&v, &g_ax.app_id);
            }
            return r;
        }
        if (!strcmp(mem, "GetAll") && ax_arg_s(m, 0, &pi)) {
            static const char* props[] = { "Name", "Description", "Parent", "ChildCount", "Locale", "AccessibleId",
                                           "ToolkitName", "Version", "AtspiVersion", "Id", "CharacterCount",
                                           "CaretOffset", "NActions" };
            p_dbus_message_iter_open_container(&it, 'a', "{sv}", &a);
            for (size_t k = 0; k < sizeof props / sizeof *props; k++) {
                DBusMessage* probe = p_dbus_message_new_method_return(m);   // la proprietà esiste per questa interfaccia?
                DBusMessageIter pit;
                p_dbus_message_iter_init_append(probe, &pit);
                bool has = ax_prop(&pit, obj, pi, props[k]);
                p_dbus_message_unref(probe);
                if (!has) continue;
                p_dbus_message_iter_open_container(&a, 'e', NULL, &st);
                ax_puts(&st, props[k]);
                ax_prop(&st, obj, pi, props[k]);
                p_dbus_message_iter_close_container(&a, &st);
            }
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
    } else if (!strcmp(iface, "org.a11y.atspi.Accessible")) {
        int nchild = obj < 0 ? 1 : obj == 0 ? g_ax.pub.count : 0;
        if (!strcmp(mem, "GetChildAtIndex") && ax_arg_i(m, 0, &i0)) {
            if (i0 >= 0 && i0 < nchild) ax_ref_obj(&it, obj < 0 ? 0 : i0 + 1);
            else ax_ref(&it, g_ax.bus, "/org/a11y/atspi/null");
            return r;
        }
        if (!strcmp(mem, "GetChildren")) {
            p_dbus_message_iter_open_container(&it, 'a', "(so)", &a);
            for (int k = 0; k < nchild; k++) ax_ref_obj(&a, obj < 0 ? 0 : k + 1);
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
        if (!strcmp(mem, "GetIndexInParent")) { i0 = obj <= 0 ? 0 : obj - 1; ax_put(&it, 'i', &i0); return r; }
        if (!strcmp(mem, "GetRole")) { uint32_t u = ax_role(obj); ax_put(&it, 'u', &u); return r; }
        if (!strcmp(mem, "GetRoleName") || !strcmp(mem, "GetLocalizedRoleName")) { ax_puts(&it, ax_role_name(ax_role(obj))); return r; }
        if (!strcmp(mem, "GetState")) { ax_state(&it, obj); return r; }
        if (!strcmp(mem, "GetAttributes")) {
            p_dbus_message_iter_open_container(&it, 'a', "{ss}", &a);
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
        if (!strcmp(mem, "GetRelationSet")) {
            p_dbus_message_iter_open_container(&it, 'a', "(ua(so))", &a);
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
        if (!strcmp(mem, "GetApplication")) { ax_ref_obj(&it, -1); return r; }
        if (!strcmp(mem, "GetInterfaces")) {
            p_dbus_message_iter_open_container(&it, 'a', "s", &a);
            ax_puts(&a, "org.a11y.atspi.Accessible");
            if (obj < 0) ax_puts(&a, "org.a11y.atspi.Application");
            else ax_puts(&a, "org.a11y.atspi.Component");
            if (n && (n->role == A11Y_TEXT || n->role == A11Y_LABEL)) ax_puts(&a, "org.a11y.atspi.Text");
            if (n && ax_clickable(n->role)) ax_puts(&a, "org.a11y.atspi.Action");
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
    } else if (!strcmp(iface, "org.a11y.atspi.Component") && obj >= 0) {
        int32_t c = 0;
        ax_arg_i(m, !strcmp(mem, "Contains") || !strcmp(mem, "GetAccessibleAtPoint") ? 2 : 0, &c);
        Rect e = ax_extents(win, obj, (uint32_t)c);
        if (!strcmp(mem, "GetExtents")) {
            p_dbus_message_iter_open_container(&it, 'r', NULL, &st);
            ax_put(&st, 'i', &e.x); ax_put(&st, 'i', &e.y); ax_put(&st, 'i', &e.w); ax_put(&st, 'i', &e.h);
            p_dbus_message_iter_close_container(&it, &st);
            return r;
        }
        if (!strcmp(mem, "GetPosition")) { ax_put(&it, 'i', &e.x); ax_put(&it, 'i', &e.y); return r; }
        if (!strcmp(mem, "GetSize")) { ax_put(&it, 'i', &e.w); ax_put(&it, 'i', &e.h); return r; }
        if ((!strcmp(mem, "Contains") || !strcmp(mem, "GetAccessibleAtPoint")) && ax_arg_i(m, 0, &i0) && ax_arg_i(m, 1, &i1)) {
            bool in = i0 >= e.x && i0 < e.x + e.w && i1 >= e.y && i1 < e.y + e.h;
            if (mem[0] == 'C') { dbus_bool_t b = in; ax_put(&it, 'b', &b); return r; }
            int hit = -1;                                  // l'ultimo disegnato è quello in primo piano
            for (int k = g_ax.pub.count; in && obj == 0 && k >= 1 && hit < 0; k--) {
                Rect q = ax_extents(win, k, (uint32_t)c);
                if (i0 >= q.x && i0 < q.x + q.w && i1 >= q.y && i1 < q.y + q.h) hit = k;
            }
            if (hit >= 0) ax_ref_obj(&it, hit); else ax_ref(&it, g_ax.bus, "/org/a11y/atspi/null");
            return r;
        }
        if (!strcmp(mem, "GetLayer")) { uint32_t u = obj == 0 ? 7 : 3; ax_put(&it, 'u', &u); return r; }
        if (!strcmp(mem, "GetMDIZOrder")) { int16_t z = 0; ax_put(&it, 'n', &z); return r; }
        if (!strcmp(mem, "GetAlpha")) { double d = 1.0; ax_put(&it, 'd', &d); return r; }
    } else if (!strcmp(iface, "org.a11y.atspi.Text") && n) {
        if (!strcmp(mem, "GetText") && ax_arg_i(m, 0, &i0) && ax_arg_i(m, 1, &i1)) {
            const char* s = ax_content(obj);
            const char* b = ax_utf8_at(s, (i0 > 0 ? i0 : 0));
            const char* e = i1 < 0 ? b + strlen(b) : ax_utf8_at(s, (i1 > i0 ? i1 : i0));
            char* out = strndup(b, (size_t)(e - b));
            ax_puts(&it, out ? out : "");
            free(out);
            return r;
        }
    } else if (!strcmp(iface, "org.a11y.atspi.Action") && n && ax_clickable(n->role)) {
        dbus_bool_t ok = true;
        if (!strcmp(mem, "DoAction")) { ax_click(obj); ax_put(&it, 'b', &ok); return r; }
        if (!strcmp(mem, "GetName") || !strcmp(mem, "GetLocalizedName")) { ax_puts(&it, "click"); return r; }
        if (!strcmp(mem, "GetDescription") || !strcmp(mem, "GetKeyBinding")) { ax_puts(&it, ""); return r; }
        if (!strcmp(mem, "GetActions")) {
            p_dbus_message_iter_open_container(&it, 'a', "(sss)", &a);
            p_dbus_message_iter_open_container(&a, 'r', NULL, &st);
            ax_puts(&st, "click"); ax_puts(&st, ""); ax_puts(&st, "");
            p_dbus_message_iter_close_container(&a, &st);
            p_dbus_message_iter_close_container(&it, &a);
            return r;
        }
    }
    p_dbus_message_unref(r);
    return NULL;
}

static void ax_handle(PlatformWindow* win, DBusMessage* m) {
    if (p_dbus_message_get_type(m) != 1) return;           // solo chiamate di metodo
    const char *iface = p_dbus_message_get_interface(m), *mem = p_dbus_message_get_member(m);
    int obj = ax_obj_of(p_dbus_message_get_path(m));
    DBusMessage* r = obj >= -1 && iface && mem ? ax_call(win, m, obj, iface, mem) : NULL;
    if (!r) r = p_dbus_message_new_error(m, "org.freedesktop.DBus.Error.UnknownMethod", "sconosciuto");
    if (r) { p_dbus_connection_send(g_ax.conn, r, NULL); p_dbus_message_unref(r); }
}

static DBusMessage* ax_block(DBusConnection* c, DBusMessage* m, int ms) {
    DBusError e;
    p_dbus_error_init(&e);
    DBusMessage* r = m ? p_dbus_connection_send_with_reply_and_block(c, m, ms, &e) : NULL;
    if (m) p_dbus_message_unref(m);
    p_dbus_error_free(&e);
    return r;
}

// si collega al bus di accessibilità e si annuncia al registro; senza bus resta spento
// stesso ordine di libatspi (Orca e le app GTK): AT_SPI_BUS_ADDRESS, poi la proprietà AT_SPI_BUS sulla root X,
// poi org.a11y.Bus sul bus di sessione; un altro ordine finirebbe su un bus che il lettore non guarda
static void ax_start(Display* dpy) {
    const char* env = getenv("SEGVAULT_A11Y");
    if (env && !strcmp(env, "0")) return;
    void* lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
#define X(ret, name, args) if (!(p_##name = (ret (*) args)dlsym(lib, #name))) return;
    DBUS_FNS(X)
#undef X
    DBusError e;
    DBusMessage* r;
    DBusMessageIter it;
    char addr[512] = "";
    const char* ea = getenv("AT_SPI_BUS_ADDRESS");
    if (ea) snprintf(addr, sizeof addr, "%s", ea);
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char* xp = NULL;
    if (!addr[0] && XGetWindowProperty(dpy, DefaultRootWindow(dpy), XInternAtom(dpy, "AT_SPI_BUS", False), 0, 128, False,
                                       XA_STRING, &type, &fmt, &n, &after, &xp) == Success && xp) {
        if (type == XA_STRING && fmt == 8) snprintf(addr, sizeof addr, "%.*s", (int)n, (char*)xp);
        XFree(xp);
    }
    if (!addr[0]) {
        p_dbus_error_init(&e);
        DBusConnection* sess = p_dbus_bus_get_private(0, &e);   // DBUS_BUS_SESSION
        p_dbus_error_free(&e);
        if (!sess) return;
        p_dbus_connection_set_exit_on_disconnect(sess, false);
        r = ax_block(sess, p_dbus_message_new_method_call("org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress"), 1000);
        if (r && p_dbus_message_iter_init(r, &it) && p_dbus_message_iter_get_arg_type(&it) == 's') {
            const char* a;
            p_dbus_message_iter_get_basic(&it, &a);
            snprintf(addr, sizeof addr, "%s", a);
        }
        if (r) p_dbus_message_unref(r);
        p_dbus_connection_close(sess);
        p_dbus_connection_unref(sess);
    }
    if (!addr[0]) return;

    p_dbus_error_init(&e);
    DBusConnection* c = p_dbus_connection_open_private(addr, &e);
    p_dbus_error_free(&e);
    if (!c) return;
    p_dbus_error_init(&e);
    bool ok = p_dbus_bus_register(c, &e);
    p_dbus_error_free(&e);
    if (!ok) { p_dbus_connection_close(c); p_dbus_connection_unref(c); return; }
    p_dbus_connection_set_exit_on_disconnect(c, false);
    snprintf(g_ax.bus, sizeof g_ax.bus, "%s", p_dbus_bus_get_unique_name(c));

    DBusMessage* em = p_dbus_message_new_method_call("org.a11y.atspi.Registry", ATSPI_ROOT, "org.a11y.atspi.Socket", "Embed");
    if (em) {
        DBusMessageIter ai;
        p_dbus_message_iter_init_append(em, &ai);
        ax_ref(&ai, g_ax.bus, ATSPI_ROOT);
    }
    r = ax_block(c, em, 1500);
    DBusMessageIter st;
    if (r && p_dbus_message_iter_init(r, &it) && p_dbus_message_iter_get_arg_type(&it) == 'r') {
        const char *b, *p;
        p_dbus_message_iter_recurse(&it, &st);
        p_dbus_message_iter_get_basic(&st, &b);
        p_dbus_message_iter_next(&st);
        p_dbus_message_iter_get_basic(&st, &p);
        snprintf(g_ax.reg_bus, sizeof g_ax.reg_bus, "%s", b);
        snprintf(g_ax.reg_path, sizeof g_ax.reg_path, "%s", p);
    }
    if (r) p_dbus_message_unref(r);
    if (!g_ax.reg_bus[0]) { p_dbus_connection_close(c); p_dbus_connection_unref(c); return; }
    g_ax.conn = c;
}

static int ax_fd(void) {
    int fd = -1;
    if (g_ax.conn && !p_dbus_connection_get_unix_fd(g_ax.conn, &fd)) fd = -1;
    return fd;
}

static void ax_dispatch(PlatformWindow* win) {
    if (!g_ax.conn) return;
    p_dbus_connection_read_write(g_ax.conn, 0);
    for (DBusMessage* m; (m = p_dbus_connection_pop_message(g_ax.conn)); p_dbus_message_unref(m)) ax_handle(win, m);
    p_dbus_connection_flush(g_ax.conn);
}

static bool ax_pop_event(sEvent* out) {
    if (g_ax.qhead == g_ax.qtail) return false;
    *out = g_ax.queue[g_ax.qhead];
    g_ax.qhead = (g_ax.qhead + 1) % 8;
    return true;
}

// fine fotogramma: quello costruito diventa quello servito; un cambio di fuoco si annuncia
static void ax_present(void) {
    if (!g_ax.conn) return;
    if (!g_ax.open) { g_ax.build.count = 0; g_ax.build.used = 0; }
    A11yFrame t = g_ax.pub; g_ax.pub = g_ax.build; g_ax.build = t;
    g_ax.open = false;
    int focus = -1;
    for (int k = 0; k < g_ax.pub.count; k++) if (g_ax.pub.n[k].flags & A11Y_FOCUSED) focus = k + 1;
    if (focus == g_ax.focus) return;
    g_ax.focus = focus;
    if (focus < 0) return;
    char path[96];
    ax_path(focus, path, sizeof path);
    DBusMessage* s = p_dbus_message_new_signal(path, "org.a11y.atspi.Event.Object", "StateChanged");
    if (!s) return;
    DBusMessageIter it, v, d;
    p_dbus_message_iter_init_append(s, &it);
    int32_t one = 1, zero = 0;
    ax_puts(&it, "focused");
    ax_put(&it, 'i', &one);
    ax_put(&it, 'i', &zero);
    p_dbus_message_iter_open_container(&it, 'v', "i", &v);
    ax_put(&v, 'i', &zero);
    p_dbus_message_iter_close_container(&it, &v);
    p_dbus_message_iter_open_container(&it, 'a', "{sv}", &d);
    p_dbus_message_iter_close_container(&it, &d);
    p_dbus_connection_send(g_ax.conn, s, NULL);
    p_dbus_message_unref(s);
    p_dbus_connection_flush(g_ax.conn);
}
