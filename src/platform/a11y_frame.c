// Accessibilità (U2, U7): l'elenco dei nodi di un fotogramma, comune ad AT-SPI (Linux) e UI Automation (Windows).
// Incluso dal ponte della piattaforma (stessa unità di compilazione di xlib.c / win32.c).
// Durante il disegno i widget dichiarano i nodi (platform_a11y_node; ogni testo disegnato fuori da un
// nodo è un'etichetta); a platform_present l'elenco costruito diventa quello servito (ax_swap).
// Ogni nodo ha un id (l'oggetto per il lettore; 0 è la finestra) che resta lo stesso da un fotogramma all'altro
// finché il nodo c'è ancora (stesso ruolo e nome, nello stesso ordine): un riferimento tenuto dal lettore non
// passa a un altro nodo quando ne compare uno prima.

#include <limits.h>

// name/text: offset in chars; parent: posizione del contenitore (albero o tabella) che lo contiene, -1 la finestra;
// end: per un contenitore, la posizione del primo nodo dopo la sua chiusura (A11Y_END)
typedef struct { A11yRole role; int flags; Rect r; uint32_t name, text; int id, parent, end; } A11yNode;
typedef struct { A11yNode* n; int count, cap; char* chars; uint32_t used, chars_cap; } A11yFrame;

static struct {
    bool      on;                   // un lettore di schermo può chiedere: altrimenti non si raccoglie nulla
    A11yFrame build, pub;           // fotogramma in costruzione / servito
    bool      open;                 // un nodo è già arrivato dopo l'ultimo present
    int       focus;                // id del nodo con il fuoco servito (-1)
    int       next_id;              // ultimo id dato
    sEvent    queue[8];             // clic chiesti dal lettore
    int       qhead, qtail;
    char*     given;                // testo dell'ultimo evento servito, liberato al prossimo
} g_axf = { .focus = -1 };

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
    A11yFrame* f = &g_axf.build;
    if (!g_axf.open) { f->count = 0; f->used = 0; g_axf.open = true; }
    if (f->count == f->cap) {
        int cap = f->cap ? f->cap * 2 : 256;
        A11yNode* p = realloc(f->n, (size_t)cap * sizeof(*p));
        if (!p) return;
        f->n = p; f->cap = cap;
    }
    // shortcut: testo di un editor limitato a 64 KB per fotogramma, copiato a ogni disegno
    int tl = text ? (int)strnlen(text, 65536) : 0;
    f->n[f->count++] = (A11yNode){ role, flags, r, ax_chars(f, name, name_len), text ? ax_chars(f, text, tl) : UINT32_MAX, 0, -1, INT_MAX };
}

void platform_a11y_node(PlatformWindow* win, A11yRole role, const char* name, const char* text, Rect r, int flags) {
    (void)win;
    if (!g_axf.on) return;
    if (flags & A11Y_END) {                                  // chiude l'ultimo contenitore di quel ruolo ancora aperto
        A11yFrame* f = &g_axf.build;
        for (int k = g_axf.open ? f->count - 1 : -1; k >= 0; k--)
            if (f->n[k].role == role && f->n[k].end == INT_MAX) { f->n[k].end = f->count; break; }
        return;
    }
    ax_add(role, name, -1, text, r, flags);
}

// testo disegnato in r (pixel logici): un'etichetta, se cade in view e non appartiene a un nodo che lo dice già
static void ax_label(const char* s, int len, Rect r, Rect view) {
    int i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i == len) return;
    if (r.x >= view.x + view.w || r.x + r.w <= view.x || r.y >= view.y + view.h || r.y + r.h <= view.y) return;
    A11yFrame* f = &g_axf.build;
    if (g_axf.open)
        for (int k = f->count - 1; k >= 0; k--) {
            const A11yNode* n = &f->n[k];
            if (ax_owns_text(n->role) && r.x >= n->r.x && r.x < n->r.x + n->r.w && r.y + r.h / 2 >= n->r.y
                && r.y + r.h / 2 < n->r.y + n->r.h) return;
        }
    ax_add(A11Y_LABEL, s, len, NULL, r, 0);
}

// posizione nel fotogramma servito del nodo con id obj (-1 se non c'è più)
static int ax_index(int obj) {
    if (obj < 1) return -1;
    for (int k = 0; k < g_axf.pub.count; k++) if (g_axf.pub.n[k].id == obj) return k;
    return -1;
}

static const A11yNode* ax_node(int obj) { int k = ax_index(obj); return k < 0 ? NULL : &g_axf.pub.n[k]; }

// id del nodo k del fotogramma servito
static int ax_obj(int k) { return g_axf.pub.n[k].id; }

// dà gli id al fotogramma nuovo: un nodo con lo stesso ruolo e nome di uno del fotogramma vecchio, più avanti
// dell'ultimo ritrovato, ne tiene l'id; gli altri ne prendono uno nuovo
static void ax_ids(A11yFrame* nf, const A11yFrame* of) {
    int j = 0;
    for (int k = 0; k < nf->count; k++) {
        A11yNode* n = &nf->n[k];
        n->id = 0;
        for (int i = j; i < of->count && i < j + 64; i++)   // shortcut: cerca solo 64 nodi avanti, basta per i fotogrammi veri
            if (of->n[i].role == n->role && !strcmp(ax_str(of, of->n[i].name), ax_str(nf, n->name))) {
                n->id = of->n[i].id; j = i + 1; break;
            }
        if (!n->id) { if (++g_axf.next_id <= 0) g_axf.next_id = 1; n->id = g_axf.next_id; }
    }
}

// gerarchia (Q3): un nodo disegnato dopo un albero o una tabella, prima della sua chiusura e col centro nel suo
// riquadro ne è figlio (un menu o un dialogo disegnato sopra dopo la chiusura no)
static bool ax_container(A11yRole r) { return r == A11Y_TREE || r == A11Y_TABLE; }

static void ax_parents(A11yFrame* f) {
    int cur = -1;
    for (int k = 0; k < f->count; k++) {
        A11yNode* n = &f->n[k];
        int cx = n->r.x + n->r.w / 2, cy = n->r.y + n->r.h / 2;
        while (cur >= 0) {
            Rect o = f->n[cur].r;
            if (k < f->n[cur].end && cx >= o.x && cx < o.x + o.w && cy >= o.y && cy < o.y + o.h) break;
            cur = f->n[cur].parent;
        }
        n->parent = cur;
        if (ax_container(n->role)) cur = k;
    }
}

// posizione nel fotogramma servito dei figli di obj (0 la finestra): -1 per la finestra, -2 se obj non ha figli
static int ax_pkey(int obj) {
    if (obj == 0) return -1;
    int k = ax_index(obj);
    return k >= 0 && ax_container(g_axf.pub.n[k].role) ? k : -2;
}

static int ax_nchild(int obj) {
    int p = ax_pkey(obj), c = 0;
    if (p == -2) return 0;
    for (int k = 0; k < g_axf.pub.count; k++) c += g_axf.pub.n[k].parent == p;
    return c;
}

// id del figlio i di obj (-1 se non c'è)
static int ax_child(int obj, int i) {
    int p = ax_pkey(obj);
    if (p == -2 || i < 0) return -1;
    for (int k = 0; k < g_axf.pub.count; k++) if (g_axf.pub.n[k].parent == p && i-- == 0) return ax_obj(k);
    return -1;
}

// id del genitore di obj (0 la finestra)
static int ax_parent(int obj) {
    int k = ax_index(obj);
    return k < 0 || g_axf.pub.n[k].parent < 0 ? 0 : ax_obj(g_axf.pub.n[k].parent);
}

// posizione di obj fra i figli del suo genitore (-1 se non c'è più)
static int ax_index_in_parent(int obj) {
    int k = ax_index(obj), c = 0;
    if (k < 0) return -1;
    for (int j = 0; j < k; j++) c += g_axf.pub.n[j].parent == g_axf.pub.n[k].parent;
    return c;
}

// il lettore preme un nodo: un clic sintetico al suo centro, servito da platform_poll_event
static void ax_click(int obj) {
    const A11yNode* n = ax_node(obj);
    if (!n) return;
    int x = n->r.x + n->r.w / 2, y = n->r.y + n->r.h / 2;
    static const sEventType seq[3] = { EVT_MOUSE_MOVE, EVT_MOUSE_DOWN, EVT_MOUSE_UP };
    for (int k = 0; k < 3; k++) {
        int next = (g_axf.qtail + 1) % 8;
        if (next == g_axf.qhead) return;
        sEvent* e = &g_axf.queue[g_axf.qtail];
        memset(e, 0, sizeof(*e));
        e->type = seq[k]; e->mouse_x = x; e->mouse_y = y; e->mouse_button = k ? SV_MOUSE_LEFT : 0;
        g_axf.qtail = next;
    }
}

// clic del lettore in coda: l'attesa non deve dormire (la sveglia può essere già stata consumata)
static bool ax_pending(void) { return g_axf.qhead != g_axf.qtail; }

// il lettore scrive in un campo: clic per dargli il fuoco, poi tutto il testo in un EVT_CHAR
static bool ax_set_text(int obj, const char* s) {
    const A11yNode* n = ax_node(obj);
    if (!n || n->role != A11Y_TEXT || !s) return false;
    if ((g_axf.qtail - g_axf.qhead + 8) % 8 > 8 - 1 - 4) return false;   // servono 3 posti per il clic e 1 per il testo
    char* t = strdup(s);
    if (!t) return false;
    ax_click(obj);
    sEvent* e = &g_axf.queue[g_axf.qtail];
    memset(e, 0, sizeof(*e));
    e->type = EVT_CHAR; e->text = t;
    g_axf.qtail = (g_axf.qtail + 1) % 8;
    return true;
}

static bool ax_pop_event(sEvent* out) {
    free(g_axf.given); g_axf.given = NULL;
    if (g_axf.qhead == g_axf.qtail) return false;
    *out = g_axf.queue[g_axf.qhead];
    g_axf.given = (char*)out->text;
    g_axf.qhead = (g_axf.qhead + 1) % 8;
    return true;
}

// fine fotogramma: quello costruito diventa quello servito; true se il fuoco è passato a un altro nodo
static bool ax_swap(void) {
    if (!g_axf.on) return false;
    if (!g_axf.open) { g_axf.build.count = 0; g_axf.build.used = 0; }
    A11yFrame t = g_axf.pub; g_axf.pub = g_axf.build; g_axf.build = t;
    g_axf.open = false;
    ax_ids(&g_axf.pub, &g_axf.build);
    ax_parents(&g_axf.pub);
    int focus = -1;
    for (int k = 0; k < g_axf.pub.count; k++) if (g_axf.pub.n[k].flags & A11Y_FOCUSED) focus = g_axf.pub.n[k].id;
    if (focus == g_axf.focus) return false;
    g_axf.focus = focus;
    return focus > 0;
}
