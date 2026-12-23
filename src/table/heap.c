#include "heap.h"
#include "platform_compat.h"
#include "overflow.h"
#include "sv_alloc.h"
#include "../platform_lock.h"

// limite di sicurezza contro catene corrotte (cicli)
#define HEAP_MAX_CHAIN SV_MAX_PAGE_ID

// ═════════════════════════════════════════════════════════════════
//  Free-space map (FSM)
//  Per ogni tabella si tiene in memoria l'elenco delle sue pagine con lo spazio libero
//  stimato: l'INSERT sceglie subito una pagina adatta invece di leggere tutta la catena
//  (che rendeva quadratico il caricamento di una tabella). I valori sono solo indicazioni:
//  la pagina viene sempre controllata, e se la stima era sbagliata viene corretta.
//  La mappa si costruisce alla prima apertura della tabella e si scarta con
//  heap_cache_clear() quando le pagine cambiano fuori da questo modulo (ROLLBACK).
// ═════════════════════════════════════════════════════════════════

#define FSM_MIN_USEFUL 48   // pagine con meno spazio non vengono più considerate per i buchi

struct HeapMeta {
    BufferPool* bp;
    uint32_t    root;
    uint32_t    last;
    uint32_t    npages;
    uint32_t*   pages;      // pagine in ordine di catena
    uint16_t*   freeb;      // spazio libero stimato di ogni pagina
    uint32_t    cap;
    uint32_t    hint;       // nessuna pagina prima di hint ha spazio utile
    uint32_t*   hkeys;      // tabella hash page_id -> indice (0 = vuoto: la pagina 0 non è mai di dati)
    uint32_t*   hvals;
    uint32_t    hcap;
    // mappa parziale (P1.15): costruita dall'ultima pagina nota (heap_tail_hint) invece di leggere tutta la catena;
    // walk = prossima pagina da visitare dall'inizio della catena, qualche pagina a ogni INSERT finché la mappa
    // non è completa (poi i buchi lasciati dai DELETE tornano utilizzabili)
    bool        partial;
    uint32_t    walk;
    struct HeapMeta* next;
};

static HeapMeta* g_heaps;
// Le letture parallele (db_execute_readonly, lock del motore in lettura) aprono le tabelle insieme: la ricerca e
// l'aggiunta di una mappa a g_heaps passano da questo lock (CR-A1). Le modifiche delle mappe esistenti e la loro
// rimozione avvengono solo con il motore in esclusiva, quando nessun lettore è dentro.
static SvRwLock g_heaps_lock = SV_RWLOCK_INIT;

// ultima pagina nota della catena di ogni tabella (dal catalogo all'avvio, o dalla mappa scartata): una catena si
// libera solo intera e con lei la sua radice (heap_tail_forget), una pagina non esce mai da metà catena; quindi
// una coda registrata con la sua radice è sempre una pagina della catena (al più non l'ultima: si segue next)
typedef struct { BufferPool* bp; uint32_t root, tail; } TailHint;
static TailHint* g_tails;
static int       g_ntails, g_captails;

static int tail_find(BufferPool* bp, uint32_t root) {
    for (int i = 0; i < g_ntails; i++) if (g_tails[i].bp == bp && g_tails[i].root == root) return i;
    return -1;
}

void heap_tail_hint(BufferPool* bp, uint32_t root, uint32_t tail) {
    if (!root || !tail) return;
    int i = tail_find(bp, root);
    if (i < 0) {
        if (g_ntails == g_captails) {
            int nc = g_captails ? g_captails * 2 : 64;
            TailHint* g = sv_try_realloc(g_tails, sizeof(TailHint) * (size_t)nc);
            if (!g) return;                       // (solo un suggerimento)
            g_tails = g;
            g_captails = nc;
        }
        i = g_ntails++;
    }
    g_tails[i] = (TailHint){ bp, root, tail };
}

void heap_tail_forget(BufferPool* bp, uint32_t root) {
    int i = tail_find(bp, root);
    if (i >= 0) g_tails[i] = g_tails[--g_ntails];
}

void heap_tail_reset(void) { free(g_tails); g_tails = NULL; g_ntails = g_captails = 0; }

static void meta_free(HeapMeta* m) {
    free(m->pages); free(m->freeb); free(m->hkeys); free(m->hvals); free(m);
}

void heap_cache_clear(void) {
    while (g_heaps) {
        HeapMeta* n = g_heaps->next;
        heap_tail_hint(g_heaps->bp, g_heaps->root, g_heaps->last);   // la coda resta nota (la catena non cambia)
        meta_free(g_heaps);
        g_heaps = n;
    }
}

void heap_cache_forget(BufferPool* bp, uint32_t root_page_id) {
    for (HeapMeta** pp = &g_heaps; *pp; pp = &(*pp)->next)
        if ((*pp)->bp == bp && (*pp)->root == root_page_id) {
            HeapMeta* m = *pp;
            *pp = m->next;
            heap_tail_hint(bp, m->root, m->last);
            meta_free(m);
            return;
        }
}

// dopo un ROLLBACK sulle pagine della cache: lo spazio libero delle pagine toccate si rilegge, la mappa resta (prima
// si buttava e ogni INSERT seguente la ricostruiva un po' alla volta leggendo 16 pagine: con BEGIN / INSERT /
// ROLLBACK ripetuti era metà del tempo). La catena non cambia: l'annullamento non scollega pagine
static int64_t meta_index(const HeapMeta* m, uint32_t pid);
void heap_meta_refresh(BufferPool* bp, const uint32_t* pids, int n) {
    for (HeapMeta* m = g_heaps; m; m = m->next) {
        if (m->bp != bp) continue;
        for (int i = 0; i < n; i++) {
            int64_t idx = meta_index(m, pids[i]);
            if (idx < 0) continue;
            Page* p = bp_fetch(bp, pids[i]);
            if (!p) continue;
            uint32_t u = page_usable_space(p);
            m->freeb[idx] = (uint16_t)(u > 0xFFFF ? 0xFFFF : u);
            if ((uint32_t)idx < m->hint) m->hint = (uint32_t)idx;
            bp_unpin(bp, pids[i], false);
        }
    }
}

uint32_t heap_tail_of(BufferPool* bp, uint32_t root_page_id) {
    for (HeapMeta* m = g_heaps; m; m = m->next) if (m->bp == bp && m->root == root_page_id) return m->last;
    int i = tail_find(bp, root_page_id);
    return i >= 0 ? g_tails[i].tail : 0;
}

static bool meta_hash_put(HeapMeta* m, uint32_t pid, uint32_t idx) {
    if ((m->npages + 1) * 2 > m->hcap) {
        uint32_t nc = m->hcap ? m->hcap * 2 : 64;
        uint32_t* nk = sv_calloc(nc, sizeof(uint32_t));
        uint32_t* nv = sv_malloc(sizeof(uint32_t) * nc);
        if (!nk || !nv) { free(nk); free(nv); return false; }
        for (uint32_t i = 0; i < m->hcap; i++) {
            if (!m->hkeys[i]) continue;
            uint32_t j = (m->hkeys[i] * 2654435761u) & (nc - 1);
            while (nk[j]) j = (j + 1) & (nc - 1);
            nk[j] = m->hkeys[i]; nv[j] = m->hvals[i];
        }
        free(m->hkeys); free(m->hvals);
        m->hkeys = nk; m->hvals = nv; m->hcap = nc;
    }
    uint32_t j = (pid * 2654435761u) & (m->hcap - 1);
    while (m->hkeys[j] && m->hkeys[j] != pid) j = (j + 1) & (m->hcap - 1);
    m->hkeys[j] = pid; m->hvals[j] = idx;
    return true;
}

static int64_t meta_index(const HeapMeta* m, uint32_t pid) {
    if (!m->hcap || !pid) return -1;
    uint32_t j = (pid * 2654435761u) & (m->hcap - 1);
    while (m->hkeys[j]) {
        if (m->hkeys[j] == pid) return m->hvals[j];
        j = (j + 1) & (m->hcap - 1);
    }
    return -1;
}

// set_last = false: pagina trovata dalla visita della catena (prima della coda), non la nuova ultima
static bool meta_add(HeapMeta* m, uint32_t pid, uint16_t freeb, bool set_last) {
    if (m->npages >= m->cap) {
        uint32_t nc = m->cap ? m->cap * 2 : 16;
        uint32_t* np = sv_realloc(m->pages, sizeof(uint32_t) * nc);
        if (!np) return false;
        m->pages = np;
        uint16_t* nf = sv_realloc(m->freeb, sizeof(uint16_t) * nc);
        if (!nf) return false;
        m->freeb = nf;
        m->cap = nc;
    }
    if (!meta_hash_put(m, pid, m->npages)) return false;
    m->pages[m->npages] = pid;
    m->freeb[m->npages] = freeb;
    m->npages++;
    if (set_last) m->last = pid;
    return true;
}

static bool meta_append(HeapMeta* m, uint32_t pid, uint16_t freeb) { return meta_add(m, pid, freeb, true); }

// mappa parziale: visita fino a budget pagine della catena dall'inizio; completa quando arriva a una pagina già
// nella mappa (la coda) o alla fine
static void meta_walk(HeapMeta* m, int budget) {
    uint32_t pid = m->walk;
    for (int k = 0; k < budget && m->partial; k++) {
        if (!pid || meta_index(m, pid) >= 0) { m->partial = false; break; }
        Page* p = bp_fetch(m->bp, pid);
        if (!p) { m->partial = false; break; }               // (pagina illeggibile: la mappa resta com'è)
        uint32_t next = page_next(p);
        uint16_t fb = page_usable_space(p);
        bp_unpin(m->bp, pid, false);
        if (!meta_add(m, pid, fb, false)) { m->partial = false; break; }
        pid = next;
    }
    m->walk = pid;
}

// mappa parziale dalla coda nota: la coda (controllata: pagina dati della catena) e le pagine dopo di lei
static HeapMeta* meta_from_tail(BufferPool* bp, uint32_t root_page_id, uint32_t tail) {
    Page* p = bp_fetch(bp, tail);
    if (!p) return NULL;
    bool ok = (p->flags & PAGE_FLAG_CHAINED) && !(p->flags & (PAGE_FLAG_FREE | PAGE_FLAG_OVERFLOW));
    bp_unpin(bp, tail, false);
    if (!ok) return NULL;
    HeapMeta* m = sv_try_calloc(1, sizeof(HeapMeta));
    if (!m) return NULL;
    m->bp = bp;
    m->root = root_page_id;
    m->partial = true;
    m->walk = root_page_id;
    for (uint32_t pid = tail, guard = 0; pid && guard < HEAP_MAX_CHAIN; guard++) {
        if (meta_index(m, pid) >= 0) break;
        Page* q = bp_fetch(bp, pid);
        if (!q) break;
        uint32_t next = page_next(q);
        uint16_t fb = page_usable_space(q);
        bp_unpin(bp, pid, false);
        if (!meta_append(m, pid, fb)) { meta_free(m); return NULL; }
        pid = next;
    }
    if (!m->npages) { meta_free(m); return NULL; }
    m->next = g_heaps;
    g_heaps = m;
    return m;
}

// apre la catena (convertendo il formato contiguo precedente) e costruisce la mappa
static HeapMeta* meta_build(BufferPool* bp, uint32_t root_page_id, uint32_t num_pages) {
    Page* root = bp_fetch(bp, root_page_id);
    if (!root) return NULL;
    if (!(root->flags & PAGE_FLAG_CHAINED)) {
        // formato precedente: pagine contigue root..root+num_pages-1 -> convertite in catena
        bp_unpin(bp, root_page_id, false);
        uint32_t n = num_pages ? num_pages : 1;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t pid = root_page_id + k;
            Page* p = bp_fetch(bp, pid);
            if (!p) break;
            page_set_next(p, k + 1 < n ? pid + 1 : 0);
            p->flags |= PAGE_FLAG_CHAINED;
            bp_unpin(bp, pid, true);
        }
    } else {
        bp_unpin(bp, root_page_id, false);
    }

    HeapMeta* m = sv_calloc(1, sizeof(HeapMeta));
    if (!m) return NULL;
    m->bp = bp;
    m->root = root_page_id;
    m->last = root_page_id;
    uint32_t pid = root_page_id, count = 0;
    while (pid && count < HEAP_MAX_CHAIN) {
        if (meta_index(m, pid) >= 0) break;          // ciclo nella catena: si ferma
        Page* p = bp_fetch(bp, pid);
        if (!p) break;
        uint32_t next = page_next(p);
        uint16_t fb = page_usable_space(p);
        bp_unpin(bp, pid, false);
        if (!meta_append(m, pid, fb)) { meta_free(m); return NULL; }
        count++;
        pid = next;
    }
    m->next = g_heaps;
    g_heaps = m;
    return m;
}

HeapFile* heap_open_read(BufferPool* bp, uint32_t root_page_id, uint32_t num_pages) {
    HeapFile* hf = SV_ALLOC(HeapFile);
    if (!hf) return NULL;
    hf->bp           = bp;
    hf->root_page_id = root_page_id;
    hf->num_pages    = num_pages;
    hf->last_page_id = root_page_id;
    return hf;
}

HeapFile* heap_open(BufferPool* bp, uint32_t root_page_id, uint32_t num_pages) {
    HeapFile* hf = SV_ALLOC(HeapFile);
    if (!hf) return NULL;
    hf->bp           = bp;
    hf->root_page_id = root_page_id;
    hf->num_pages    = num_pages;
    hf->last_page_id = root_page_id;
    if (root_page_id == 0) return hf;

    HeapMeta* m = NULL;
    sv_rw_rd(&g_heaps_lock);
    for (HeapMeta* x = g_heaps; x; x = x->next)
        if (x->bp == bp && x->root == root_page_id) { m = x; break; }
    sv_rw_rdunlock(&g_heaps_lock);
    if (!m) {
        // costruzione con il lock esclusivo, ripetendo la ricerca: un altro lettore può averla appena aggiunta
        sv_rw_wr(&g_heaps_lock);
        for (HeapMeta* x = g_heaps; x; x = x->next)
            if (x->bp == bp && x->root == root_page_id) { m = x; break; }
        if (!m) {                                      // dalla coda nota se c'è: niente lettura di tutta la catena
            int ti = tail_find(bp, root_page_id);
            if (ti >= 0 && g_tails[ti].tail != root_page_id) m = meta_from_tail(bp, root_page_id, g_tails[ti].tail);
        }
        if (!m) m = meta_build(bp, root_page_id, num_pages);
        sv_rw_wrunlock(&g_heaps_lock);
    }
    if (m) {
        hf->meta = m;
        hf->num_pages = m->partial && num_pages > m->npages ? num_pages : m->npages;
        hf->last_page_id = m->last;
        return hf;
    }

    // senza memoria per la mappa: percorre la catena
    uint32_t pid = root_page_id, count = 0;
    while (pid && count < HEAP_MAX_CHAIN) {
        Page* p = bp_fetch(bp, pid);
        if (!p) break;
        uint32_t next = page_next(p);
        bp_unpin(bp, pid, false);
        hf->last_page_id = pid;
        count++;
        pid = next;
    }
    hf->num_pages = count;
    return hf;
}

// prova a inserire nella pagina pid; aggiorna la stima dello spazio (idx >= 0)
// P1.18: pagina con modifiche non confermate di un'altra transazione (righe diverse della stessa tabella): niente
// spazio nuovo occupato lì, così il suo ROLLBACK trova sempre il posto per rimettere le sue righe
static bool (*g_page_guard)(uint32_t pid);
void heap_set_page_guard(bool (*guard)(uint32_t pid)) { g_page_guard = guard; }

static int try_page(HeapFile* hf, uint32_t pid, int64_t idx, const uint8_t* data, uint16_t len, uint32_t* next_out) {
    Page* p = bp_fetch(hf->bp, pid);
    if (!p) return -2;
    if (next_out) *next_out = page_next(p);
    if (g_page_guard && g_page_guard(pid)) { bp_unpin(hf->bp, pid, false); return -1; }
    int slot = page_insert(p, data, len);
    if (hf->meta && idx >= 0)
        hf->meta->freeb[idx] = slot >= 0 ? p->free_space : page_usable_space(p);
    bp_unpin(hf->bp, pid, slot >= 0);
    return slot;
}

int heap_insert(HeapFile* hf, Tuple* t, TableSchema* schema, RID* out_rid) { return heap_insert_keep(hf, t, schema, out_rid, NULL, NULL); }

#define HEAP_DONE_OK() do { if (keep && inline_row) { *keep = data; *keeplen = tuple_len; } else free(data); return SV_OK; } while (0)
// keep != NULL: la riga serializzata passa a chi chiama (*keep, *keeplen; da liberare) quando è proprio quella scritta
// nella pagina (non una riga grande, che nella pagina ha lo stub): il record del log la riusa invece di rifarla
int heap_insert_keep(HeapFile* hf, Tuple* t, TableSchema* schema, RID* out_rid, uint8_t** keep, size_t* keeplen) {
    if (keep) { *keep = NULL; *keeplen = 0; }
    if (!hf || !t || !schema) return SV_ERR;

    size_t tuple_len;
    uint8_t* data = tuple_serialize(t, schema, &tuple_len);
    if (!data) return SV_ERR;
    bool inline_row = true;
    // riga grande: in pagine di overflow, nello slot lo stub. Anche una riga che per caso (o ad arte) ha la
    // forma di uno stub va in overflow: così uno slot con la forma di uno stub è sempre uno stub vero, e
    // una riga costruita non può puntare alla catena di un'altra tabella (P1.12)
    if (tuple_len > OV_INLINE_MAX || ov_is_stub(data, tuple_len, NULL, NULL)) {
        uint8_t* stub = sv_malloc(OV_STUB_LEN);
        int rc = stub ? ov_store_bp(hf->bp, data, tuple_len, stub) : SV_ERR;
        free(data);
        inline_row = false;
        if (rc != SV_OK) { free(stub); return rc; }
        data = stub;
        tuple_len = OV_STUB_LEN;
    }
    uint16_t data_len = (uint16_t)tuple_len;
    uint32_t need = (uint32_t)data_len + SV_SLOT_ENTRY_SIZE;

    HeapMeta* m = hf->meta;
    if (m) {
        // 1. l'ultima pagina (caso tipico: tabella che cresce)
        // 2. una pagina con un buco abbastanza grande (dopo DELETE)
        if (m->partial) meta_walk(m, 16);              // mappa parziale: si completa un po' alla volta
        int64_t li = meta_index(m, m->last);           // (non sempre in fondo all'elenco: vedi meta_walk)
        if (li >= 0 && m->freeb[li] >= need) {
            int slot = try_page(hf, m->pages[li], li, data, data_len, NULL);
            if (slot >= 0) { if (out_rid) *out_rid = (RID){m->pages[li], (uint16_t)slot}; HEAP_DONE_OK(); }
        }
        while (m->hint < m->npages && ((int64_t)m->hint == li || m->freeb[m->hint] < FSM_MIN_USEFUL)) m->hint++;
        for (uint32_t i = m->hint; i < m->npages; i++) {
            if ((int64_t)i == li || m->freeb[i] < need) continue;
            int slot = try_page(hf, m->pages[i], i, data, data_len, NULL);
            if (slot >= 0) { if (out_rid) *out_rid = (RID){m->pages[i], (uint16_t)slot}; HEAP_DONE_OK(); }
        }
        hf->last_page_id = m->last;
    } else {
        // prima pagina della catena con spazio sufficiente (first-fit)
        uint32_t pid = hf->root_page_id, count = 0;
        while (pid && count++ < HEAP_MAX_CHAIN) {
            uint32_t next = 0;
            int slot = try_page(hf, pid, -1, data, data_len, &next);
            if (slot == -2) break;
            if (slot >= 0) { if (out_rid) *out_rid = (RID){pid, (uint16_t)slot}; HEAP_DONE_OK(); }
            if (!next) hf->last_page_id = pid;
            pid = next;
        }
    }

    // nuova pagina in fondo al file, collegata all'ultima della catena
    if (hf->root_page_id) {
        // l'ultima pagina nota deve chiudere la catena (altrimenti la si segue fino alla fine)
        uint32_t guard = 0;
        for (;;) {
            Page* last = bp_fetch(hf->bp, hf->last_page_id);
            if (!last) break;
            uint32_t nx = page_next(last);
            bp_unpin(hf->bp, hf->last_page_id, false);
            if (!nx || ++guard > HEAP_MAX_CHAIN) break;
            hf->last_page_id = nx;
            if (m && meta_index(m, nx) < 0) meta_append(m, nx, 0);
        }
    }
    uint32_t new_pid;
    if (bp_new_page(hf->bp, &new_pid) != SV_OK) {
        free(data);
        return SV_FULL;
    }
    Page* p = bp_fetch(hf->bp, new_pid);
    if (!p) { bp_unpin(hf->bp, new_pid, false); free(data); return SV_ERR; }
    p->flags |= PAGE_FLAG_CHAINED;
    page_set_next(p, 0);
    // nel log prima dei collegamenti: se la pagina o il puntatore non arrivano su disco (caduta di
    // corrente prima di un checkpoint), il recupero li ricrea (LOG_LINK)
    if (hf->bp->on_link) hf->bp->on_link(hf->bp->on_link_ctx, hf->root_page_id ? hf->last_page_id : 0, new_pid,
                                         hf->root_page_id ? hf->root_page_id : new_pid);

    // la pagina nuova e il collegamento restano nella cache come le altre: il record LOG_LINK (scritto sopra)
    // li fa ricreare dal recupero se non arrivano su disco (prima: due scritture di pagina in più ogni volta)
    bp_unpin(hf->bp, new_pid, true);
    p = bp_fetch(hf->bp, new_pid);
    if (!p) { bp_unpin(hf->bp, new_pid, false); free(data); return SV_ERR; }
    if (hf->root_page_id == 0) {
        hf->root_page_id = new_pid;
    } else {
        Page* last = bp_fetch(hf->bp, hf->last_page_id);
        if (last) {
            page_set_next(last, new_pid);
            last->flags |= PAGE_FLAG_CHAINED;
            bp_unpin(hf->bp, hf->last_page_id, true);
        }
    }
    hf->last_page_id = new_pid;
    hf->num_pages++;

    int slot = page_insert(p, data, data_len);
    if (m && !meta_append(m, new_pid, p->free_space)) {   // mappa incompleta: scartata
        heap_cache_forget(hf->bp, m->root);
        hf->meta = m = NULL;
    }
    bp_unpin(hf->bp, new_pid, true);
    bp_unpin(hf->bp, new_pid, false);   // pin di bp_new_page
    if (slot < 0) { free(data); return SV_FULL; }
    if (out_rid) *out_rid = (RID){new_pid, (uint16_t)slot};
    HEAP_DONE_OK();
}
#undef HEAP_DONE_OK

// ── versione confermata (MVCC) ──

static _Thread_local const HeapSnapshot* t_snaps;
static _Thread_local int t_nsnaps;

void heap_snapshot_set(const HeapSnapshot* snaps, int n) { t_snaps = snaps; t_nsnaps = snaps ? n : 0; }

static _Thread_local const HeapSnapshot* (*t_resolver)(uint32_t root);
void heap_set_snapshot_resolver(const HeapSnapshot* (*fn)(uint32_t root)) { t_resolver = fn; }

static const HeapSnapshot* snap_of(uint32_t root) {
    for (int i = 0; i < t_nsnaps; i++) if (t_snaps[i].root == root && root) return &t_snaps[i];
    return t_resolver && root ? t_resolver(root) : NULL;
}

bool heap_snapshot_active(uint32_t root) { return snap_of(root) != NULL; }
const HeapSnapshot* heap_snapshot_of(uint32_t root) { return snap_of(root); }

static int rid_cmp(RID a, RID b) {
    if (a.page_id != b.page_id) return a.page_id < b.page_id ? -1 : 1;
    return a.slot_id < b.slot_id ? -1 : a.slot_id > b.slot_id;
}

static int rid_find(const RID* v, int n, RID r) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2, c = rid_cmp(v[m], r);
        if (!c) return m;
        if (c < 0) lo = m + 1; else hi = m - 1;
    }
    return -1;
}

int heap_snapshot_lookup(const HeapSnapshot* sn, RID r, const uint8_t** data, size_t* len) {
    if (sn->inc) return sn->find(sn->inc, r, data, len);
    if (rid_find(sn->hide, sn->nhide, r) >= 0) return -1;
    int k = rid_find(sn->repl_rid, sn->nrepl, r);
    if (k < 0) return 0;
    *data = sn->repl[k];
    *len = sn->repl_len[k];
    return 1;
}
static const uint8_t* snap_extra(const HeapSnapshot* sn, int k, size_t* len) {
    if (sn->inc) return sn->extra_at(sn->inc, k, len);
    *len = sn->extra_len[k];
    return sn->extra[k];
}

Tuple* heap_get(HeapFile* hf, RID rid, TableSchema* schema) {
    if (!hf || !schema) return NULL;
    const HeapSnapshot* sn = snap_of(hf->root_page_id);
    if (sn) {
        const uint8_t* rd = NULL;
        size_t rl = 0;
        int st = heap_snapshot_lookup(sn, rid, &rd, &rl);
        if (st < 0) return NULL;
        if (st > 0) {
            Tuple* t = tuple_deserialize(rd, rl, schema);
            if (t) t->rid = rid;
            return t;
        }
    }

    Page* p = bp_fetch(hf->bp, rid.page_id);
    if (!p) return NULL;

    uint16_t len;
    const void* data = page_get_slot(p, rid.slot_id, &len);
    if (!data) { bp_unpin(hf->bp, rid.page_id, false); return NULL; }

    Tuple* t;
    if (ov_is_stub(data, len, NULL, NULL)) {    // riga grande: ricomposta dalle pagine di overflow
        uint8_t stub[OV_STUB_LEN];
        memcpy(stub, data, OV_STUB_LEN);
        bp_unpin(hf->bp, rid.page_id, false);
        size_t n = 0;
        uint8_t* full = ov_load_bp(hf->bp, stub, OV_STUB_LEN, &n);
        t = full ? tuple_deserialize(full, n, schema) : NULL;
        free(full);
        if (t) t->rid = rid;
        return t;
    }
    t = tuple_deserialize((const uint8_t*)data, len, schema);
    if (t) t->rid = rid;

    bp_unpin(hf->bp, rid.page_id, false);
    return t;
}

Tuple* heap_get_kept(HeapFile* hf, RID rid, TableSchema* schema, HeapKeep* k) {
    if (!hf || !schema) return NULL;
    if (snap_of(hf->root_page_id)) return heap_get(hf, rid, schema);   // versione confermata: la via completa
    if (!k->p || k->pid != rid.page_id) {
        heap_keep_release(hf, k);
        k->p = bp_fetch(hf->bp, rid.page_id);
        if (!k->p) return NULL;
        k->pid = rid.page_id;
    }
    uint16_t len;
    const void* data = page_get_slot(k->p, rid.slot_id, &len);
    if (!data) return NULL;
    if (ov_is_stub(data, len, NULL, NULL)) return heap_get(hf, rid, schema);   // riga grande: la via completa
    Tuple* t = tuple_deserialize((const uint8_t*)data, len, schema);
    if (t) t->rid = rid;
    return t;
}

const uint8_t* heap_row_kept(HeapFile* hf, RID rid, HeapKeep* k, size_t* len, uint8_t** own) {
    *own = NULL;
    if (!hf) return NULL;
    const HeapSnapshot* sn = snap_of(hf->root_page_id);
    if (sn) {
        const uint8_t* rd = NULL;
        int st = heap_snapshot_lookup(sn, rid, &rd, len);
        if (st < 0) return NULL;
        if (st > 0) return rd;
    }
    if (!k->p || k->pid != rid.page_id) {
        heap_keep_release(hf, k);
        k->p = bp_fetch(hf->bp, rid.page_id);
        if (!k->p) return NULL;
        k->pid = rid.page_id;
    }
    uint16_t l16;
    const void* data = page_get_slot(k->p, rid.slot_id, &l16);
    if (!data) return NULL;
    if (ov_is_stub(data, l16, NULL, NULL)) {           // riga grande: ricomposta dalle pagine di overflow
        uint8_t stub[OV_STUB_LEN];
        memcpy(stub, data, OV_STUB_LEN);
        size_t n = 0;
        uint8_t* full = ov_load_bp(hf->bp, stub, OV_STUB_LEN, &n);
        if (!full) return NULL;
        *own = full;
        *len = n;
        return full;
    }
    *len = l16;
    return (const uint8_t*)data;
}

void heap_keep_release(HeapFile* hf, HeapKeep* k) {
    if (k->p) bp_unpin(hf->bp, k->pid, false);
    k->p = NULL;
    k->pid = 0;
}

// catena di overflow non più riferita (riga grande eliminata o sostituita): la callback del motore (db_api.c) la
// libera quando la modifica è confermata (P1.5); senza callback conta per il VACUUM automatico come prima
static void (*g_abandon_hook)(uint32_t first, uint32_t total);
void heap_set_abandon_hook(void (*hook)(uint32_t first, uint32_t total)) { g_abandon_hook = hook; }
void heap_chain_abandoned(uint32_t first, uint32_t total) {
    if (g_abandon_hook) g_abandon_hook(first, total);
    else atomic_fetch_add(&g_sv_abandoned_pages, (int)(total / (SV_PAGE_SIZE - 16) + 1));
}

int heap_delete(HeapFile* hf, RID rid) {
    if (!hf) return SV_ERR;
    Page* p = bp_fetch(hf->bp, rid.page_id);
    if (!p) return SV_NOT_FOUND;
    uint16_t len = 0;
    const void* old = page_get_slot(p, rid.slot_id, &len);
    uint32_t ovtotal = 0, ovfirst = 0;
    bool stub = old && ov_is_stub(old, len, &ovtotal, &ovfirst);
    int rc = page_delete_slot(p, rid.slot_id);
    // una riga grande eliminata (o sostituita da un UPDATE): la sua catena di overflow non serve più
    if (rc == SV_OK && stub) heap_chain_abandoned(ovfirst, ovtotal);
    if (rc == SV_OK && hf->meta) {
        // lo spazio della riga torna utilizzabile (con la compattazione della pagina)
        int64_t idx = meta_index(hf->meta, rid.page_id);
        if (idx >= 0) {
            uint32_t f = (uint32_t)hf->meta->freeb[idx] + len;
            hf->meta->freeb[idx] = (uint16_t)(f > 0xFFFF ? 0xFFFF : f);
            if ((uint32_t)idx < hf->meta->hint) hf->meta->hint = (uint32_t)idx;
        }
    }
    bp_unpin(hf->bp, rid.page_id, (rc == SV_OK));
    return rc;
}

// UPDATE sul posto (P1.5): la riga nuova prende lo stesso slot se ci sta nella pagina (anche compattandola), così
// un UPDATE non consuma più uno slot e 4 byte di directory ogni volta; altrimenti delete + insert (la riga cambia
// posizione e il WAL registra il RID nuovo). Una riga grande ha una catena nuova, lo stub resta nello stesso slot
int heap_update(HeapFile* hf, RID rid, Tuple* t, TableSchema* schema, RID* out_new_rid) {
    if (!hf || !t || !schema) return SV_ERR;
    size_t nl = 0;
    uint8_t* nd = tuple_serialize(t, schema, &nl);
    if (nd) {
        Page* p = bp_fetch(hf->bp, rid.page_id);
        if (!p) { free(nd); return SV_NOT_FOUND; }
        uint16_t olen = 0;
        const void* old = page_get_slot(p, rid.slot_id, &olen);
        if (!old) { bp_unpin(hf->bp, rid.page_id, false); free(nd); return SV_NOT_FOUND; }
        bool big = nl > OV_INLINE_MAX || ov_is_stub(nd, nl, NULL, NULL);
        uint32_t need = big ? OV_STUB_LEN : (uint32_t)nl;
        // spazio: quello della riga vecchia più quello recuperabile della pagina (P1.18: in una pagina con modifiche
        // aperte di un'altra transazione solo quello della riga vecchia; altrimenti la riga si sposta)
        bool guarded = g_page_guard && g_page_guard(rid.page_id);
        bool fits = need <= (uint32_t)olen + (guarded ? 0u : (uint32_t)page_usable_space(p));
        if (g_lane && (big || guarded || !fits || ov_is_stub(old, olen, NULL, NULL))) {   // corsia: prima di toccare
            bp_unpin(hf->bp, rid.page_id, false);
            free(nd);
            g_lane_bail = true;
            return SV_ERR;
        }
        if (fits) {
            uint32_t ovtotal = 0, ovfirst = 0;
            bool was_stub = ov_is_stub(old, olen, &ovtotal, &ovfirst);
            uint8_t stubb[OV_STUB_LEN];
            const uint8_t* put = nd;
            int rc = SV_OK;
            if (big) {                                  // catena nuova prima di toccare lo slot
                bp_unpin(hf->bp, rid.page_id, false);
                rc = ov_store_bp(hf->bp, nd, nl, stubb);
                p = rc == SV_OK ? bp_fetch(hf->bp, rid.page_id) : NULL;
                if (!p) { free(nd); return rc != SV_OK ? rc : SV_ERR; }
                if (!page_get_slot(p, rid.slot_id, &olen)) { bp_unpin(hf->bp, rid.page_id, false); free(nd); return SV_NOT_FOUND; }
                put = stubb;
            }
            // non più lunga: agli stessi byte; altrimenti lo slot rinasce nello spazio libero (compattando se serve)
            if (need <= olen) rc = page_overwrite_slot(p, rid.slot_id, put, (uint16_t)need);
            else {
                page_delete_slot(p, rid.slot_id);
                rc = page_revive_slot(p, rid.slot_id, put, (uint16_t)need);
            }
            if (rc == SV_OK) {
                if (was_stub) heap_chain_abandoned(ovfirst, ovtotal);
                if (hf->meta) {
                    int64_t idx = meta_index(hf->meta, rid.page_id);
                    if (idx >= 0) hf->meta->freeb[idx] = page_usable_space(p);
                }
                bp_unpin(hf->bp, rid.page_id, true);
                free(nd);
                if (out_new_rid) *out_new_rid = rid;
                return SV_OK;
            }
            // (non dovrebbe succedere: lo spazio c'era) la riga torna com'era e si sposta
            bp_unpin(hf->bp, rid.page_id, true);
            free(nd);
            return SV_ERR;
        }
        bp_unpin(hf->bp, rid.page_id, false);
        free(nd);
    }
    if (g_lane) { g_lane_bail = true; return SV_ERR; }
    // delete + insert: la riga può cambiare posizione (il WAL registra il nuovo RID)
    int rc = heap_delete(hf, rid);
    if (rc != SV_OK) return rc;
    return heap_insert(hf, t, schema, out_new_rid);
}

static _Thread_local int t_scans;                   // scansioni aperte da questo thread
HeapScan* heap_scan_open(HeapFile* hf, TableSchema* schema) {
    if (!hf || !schema) return NULL;
    HeapScan* scan = SV_ALLOC(HeapScan);
    if (!scan) return NULL;
    scan->hf           = hf;
    scan->schema       = schema;
    scan->current_page = hf->root_page_id;
    scan->current_slot = 0;
    scan->done         = false;
    scan->snap         = snap_of(hf->root_page_id);
    t_scans++;
    return scan;
}

static void damage(uint32_t page, const char* what);
static _Thread_local void (*t_page_hook)(HeapScan*);
static _Thread_local int t_yscans;                  // scansioni aperte che possono cedere il motore
void heap_set_page_hook(void (*fn)(HeapScan* scan)) { t_page_hook = fn; }
void heap_scan_allow_yield(HeapScan* scan) {
    if (!scan || scan->yieldable) return;
    scan->yieldable = true;
    t_yscans++;
}
// fra due pagine: la lettura può cedere il motore (una sola scansione così aperta: nessun'altra ha una pagina a metà)
#define PAGE_HOOK_OK(scan) (t_page_hook && (scan)->yieldable && t_yscans == 1 && (scan)->pages_seen)

static int org_cmp(const void* a, const void* b) {
    const HeapOrg* x = a;
    const HeapOrg* y = b;
    return (int)x->slot - (int)y->slot;
}
// righe confermate cambiate con origine nella pagina pid (versione confermata per posizione), ordinate per slot
static void scan_load_orgs(HeapScan* scan, uint32_t pid) {
    scan->norgs = scan->org_i = 0;
    const HeapSnapshot* sn = scan->snap;
    if (!sn || !sn->page_orgs) return;
    int n = sn->page_orgs(sn->inc, pid, scan->orgs, scan->caporgs);
    if (n > scan->caporgs) {
        int nc = scan->caporgs ? scan->caporgs : 16;
        while (nc < n) nc *= 2;
        HeapOrg* no = sv_try_realloc(scan->orgs, sizeof(HeapOrg) * (size_t)nc);
        if (!no) { damage(pid, "unreadable (out of memory for the committed version)"); return; }
        scan->orgs = no;
        scan->caporgs = nc;
        n = sn->page_orgs(sn->inc, pid, scan->orgs, scan->caporgs);
    }
    if (n > 1) qsort(scan->orgs, (size_t)n, sizeof(HeapOrg), org_cmp);
    scan->norgs = n;
}

atomic_int g_sv_scan_cancel = 0;
atomic_int g_sv_abandoned_pages = 0;
_Thread_local bool g_lane;
_Thread_local bool g_lane_bail;
static _Thread_local double g_scan_deadline;
static _Thread_local unsigned g_scan_ticks;

void sv_scan_set_deadline(double deadline_ms) { g_scan_deadline = deadline_ms; g_scan_ticks = 0; }

static _Thread_local atomic_int* t_cancel;          // annullamento di questa connessione (KILL QUERY)
void sv_scan_set_cancel(atomic_int* flag) { t_cancel = flag; }
bool sv_thread_cancelled(void) { return t_cancel && atomic_load(t_cancel); }

// lo statement di questo thread ha già un errore che lo farà fallire (per ora: una regex oltre il limite di passi):
// le scansioni si fermano invece di rifare il lavoro su ogni riga rimasta. Azzerato a ogni nuovo statement
static _Thread_local bool t_abort;
static _Thread_local char t_abort_why[200];
void sv_scan_abort(const char* why) {
    t_abort = why != NULL;
    sv_strlcpy(t_abort_why, sizeof(t_abort_why), why ? why : "");
}
const char* sv_scan_abort_why(void) { return t_abort ? t_abort_why : NULL; }

// lo stesso controllo, con la scadenza guardata a ogni chiamata (attese lunghe: SLEEP)
bool sv_cancel_now(void) {
    if (t_abort || atomic_load(&g_sv_scan_cancel)) return true;
    if (t_cancel && atomic_load(t_cancel)) return true;
    return g_scan_deadline > 0 && sv_get_time_ms() > g_scan_deadline;
}

bool sv_yield_cancelled(bool may_yield) {
    if (may_yield && t_page_hook && t_scans == 0) t_page_hook(NULL);
    return sv_scan_cancelled();
}

bool sv_scan_cancelled(void) {
    if (t_abort || atomic_load(&g_sv_scan_cancel)) return true;
    if (t_cancel && atomic_load(t_cancel)) return true;
    if (g_scan_deadline > 0 && (++g_scan_ticks & 255) == 0 && sv_get_time_ms() > g_scan_deadline) {
        g_scan_ticks = 255;                  // da qui in poi si controlla ogni volta
        return true;
    }
    return false;
}

static _Thread_local struct { bool set; uint32_t page; const char* what; } t_damage;

static void damage(uint32_t page, const char* what) {
    if (t_damage.set) return;                    // il primo danno trovato
    t_damage.set = true;
    t_damage.page = page;
    t_damage.what = what;
}

void heap_damage_clear(void) { t_damage.set = false; }
void heap_damage_note(uint32_t page, const char* what) { damage(page, what); }

bool heap_damage(char* msg, size_t n) {
    if (!t_damage.set) return false;
    if (msg && n) snprintf(msg, n, "Page %u of the data file is %s: the statement was stopped (run CHECK TABLE)",
                           t_damage.page, t_damage.what);
    return true;
}

static void scan_release(HeapScan* scan) {
    if (scan->page) { bp_unpin(scan->hf->bp, scan->page->page_id, false); scan->page = NULL; }
}

const uint8_t* heap_scan_next_raw(HeapScan* scan, RID* out_rid, size_t* out_len) {
    if (!scan || scan->done) return NULL;
    if (sv_scan_cancelled()) { scan_release(scan); scan->done = true; return NULL; }
    while (scan->current_page != 0) {
        // la pagina resta pinnata finché la scansione non passa alla successiva
        if (!scan->page || scan->page->page_id != scan->current_page) {
            scan_release(scan);
            if (PAGE_HOOK_OK(scan)) {                       // fra due pagine: la lettura può cedere il motore
                t_page_hook(scan);
                if (sv_scan_cancelled()) { scan->done = true; return NULL; }
            }
            // a freddo: le pagine seguenti del file con una sola lettura (le catene dei caricamenti sono contigue)
            if (scan->current_page >= scan->ra_end || scan->current_page + 64 < scan->ra_end) {
                bp_prefetch(scan->hf->bp, scan->current_page, 32);
                scan->ra_end = scan->current_page + 32;
            }
            scan->page = bp_fetch(scan->hf->bp, scan->current_page);
            if (!scan->page) { damage(scan->current_page, "damaged or unreadable"); break; }
            if (scan->current_slot == 0) scan_load_orgs(scan, scan->current_page);
        }
        Page* p = scan->page;
        while (scan->current_slot < p->num_slots || scan->org_i < scan->norgs) {
            if (scan->org_i < scan->norgs && scan->orgs[scan->org_i].slot <= scan->current_slot) {
                // riga confermata cambiata, al suo posto: quello che c'è ora in questo slot è nuovo o cambiato
                const HeapOrg* o = &scan->orgs[scan->org_i++];
                if (o->slot == scan->current_slot && !o->keep_cur) scan->current_slot++;
                if (out_rid) *out_rid = (RID){ scan->current_page, o->slot };
                if (out_len) *out_len = o->len;
                return o->data;
            }
            if (scan->current_slot >= p->num_slots) { scan->current_slot = scan->orgs[scan->org_i].slot; continue; }
            uint16_t len;
            const void* data = page_get_slot(p, scan->current_slot, &len);
            uint16_t slot = scan->current_slot++;
            if (data && scan->snap) {                       // versione confermata
                RID r = { scan->current_page, slot };
                const uint8_t* rd = NULL;
                size_t rl = 0;
                int st = heap_snapshot_lookup(scan->snap, r, &rd, &rl);
                if (st < 0 || (st > 0 && scan->snap->page_orgs)) continue;   // (per posizione: l'origine ha il suo posto)
                if (st > 0) {
                    if (out_rid) *out_rid = r;
                    if (out_len) *out_len = rl;
                    return rd;
                }
            }
            if (data) {
                if (out_rid) *out_rid = (RID){scan->current_page, slot};
                if (ov_is_stub(data, len, NULL, NULL)) {        // riga grande: ricomposta
                    free(scan->ovbuf);
                    size_t n = 0;
                    scan->ovbuf = ov_load_bp(scan->hf->bp, data, len, &n);
                    if (!scan->ovbuf) { damage(scan->current_page, "pointing to a damaged overflow chain"); continue; }
                    if (out_len) *out_len = n;
                    return scan->ovbuf;
                }
                if (out_len) *out_len = len;
                return (const uint8_t*)data;
            }
        }
        uint32_t next = page_next(p);   // pagina successiva della tabella (0 = fine)
        if (++scan->pages_seen >= HEAP_MAX_CHAIN) break;
        scan->current_page = next;
        scan->current_slot = 0;
    }
    scan_release(scan);
    // in fondo, le righe confermate che la transazione ha cancellato
    if (scan->snap && !scan->snap->page_orgs && scan->extra_i < scan->snap->nextra) {
        int k = scan->extra_i++;
        size_t el = 0;
        const uint8_t* ed = snap_extra(scan->snap, k, &el);
        if (out_rid) *out_rid = (RID){ 0xFFFFFFFFu, (uint16_t)k };
        if (out_len) *out_len = el;
        return ed;
    }
    scan->done = true;
    return NULL;
}

// righe della tabella contate pagina per pagina (COUNT(*) senza filtri né versione confermata): gli slot vivi di ogni
// pagina senza passare riga per riga; le righe grandi si ricompongono comunque (una catena di overflow danneggiata si
// vede come con la scansione normale). -1 = annullata o scansione con versione confermata (la via normale)
long long heap_scan_count(HeapScan* scan) {
    if (!scan || scan->snap) return -1;
    long long n = 0;
    while (scan->current_page != 0) {
        if (sv_scan_cancelled()) { scan_release(scan); scan->done = true; return -1; }
        scan_release(scan);
        if (PAGE_HOOK_OK(scan)) {
            t_page_hook(scan);                               // la lettura ha ceduto il motore: da qui riga per riga
            if (sv_scan_cancelled()) { scan->done = true; return -1; }
            if (scan->snap) {                                // (le pagine già contate restano contate)
                scan->current_slot = 0;
                while (heap_scan_next_raw(scan, NULL, NULL)) n++;
                return sv_scan_cancelled() ? -1 : n;
            }
        }
        if (scan->current_page >= scan->ra_end || scan->current_page + 64 < scan->ra_end) {
            bp_prefetch(scan->hf->bp, scan->current_page, 32);
            scan->ra_end = scan->current_page + 32;
        }
        Page* p = bp_fetch(scan->hf->bp, scan->current_page);
        if (!p) { damage(scan->current_page, "damaged or unreadable"); break; }
        scan->page = p;
        uint16_t ns = p->num_slots < SV_MAX_SLOTS ? p->num_slots : (uint16_t)SV_MAX_SLOTS;
        for (uint16_t sl = 0; sl < ns; sl++) {
            uint16_t off, len;                                 // directory degli slot letta direttamente
            memcpy(&off, p->data + (size_t)sl * SV_SLOT_ENTRY_SIZE, 2);
            memcpy(&len, p->data + (size_t)sl * SV_SLOT_ENTRY_SIZE + 2, 2);
            if (!len || (uint32_t)off + len > sizeof(p->data)) continue;   // cancellato / danneggiato (come page_get_slot)
            const uint8_t* data = p->data + off;
            if (len == OV_STUB_LEN && ov_is_stub(data, len, NULL, NULL)) {   // riga grande: la catena deve leggersi
                size_t m = 0;
                uint8_t* full = ov_load_bp(scan->hf->bp, data, len, &m);
                if (!full) { damage(scan->current_page, "pointing to a damaged overflow chain"); continue; }
                free(full);
            }
            n++;
        }
        uint32_t next = page_next(p);
        if (++scan->pages_seen >= HEAP_MAX_CHAIN) break;
        scan->current_page = next;
    }
    scan_release(scan);
    scan->done = true;
    return n;
}

Tuple* heap_scan_next(HeapScan* scan, RID* out_rid) {
    RID rid;
    size_t len;
    const uint8_t* data;
    while ((data = heap_scan_next_raw(scan, &rid, &len)) != NULL) {
        Tuple* t = tuple_deserialize(data, len, scan->schema);
        if (!t) { damage(rid.page_id, "holding a row that cannot be decoded"); continue; }
        t->rid = rid;
        if (out_rid) *out_rid = rid;
        return t;
    }
    return NULL;
}

void heap_scan_close(HeapScan* scan) {
    if (!scan) return;
    t_scans--;
    if (scan->yieldable) t_yscans--;
    scan_release(scan);
    free(scan->ovbuf);
    free(scan->orgs);
    free(scan);
}

uint8_t* heap_pages_bitmap;

void heap_mark_overflow(HeapFile* hf, uint8_t* bitmap, uint32_t nbits) {
    uint32_t pid = hf ? hf->root_page_id : 0, count = 0;
    while (pid && count++ < HEAP_MAX_CHAIN) {
        Page* p = bp_fetch(hf->bp, pid);
        if (!p) { damage(pid, "damaged or unreadable"); break; }   // catena interrotta: VACUUM non libera niente
        if (heap_pages_bitmap && pid < nbits) heap_pages_bitmap[pid / 8] |= (uint8_t)(1u << (pid % 8));   // pagina della tabella
        for (uint16_t s = 0; s < p->num_slots; s++) {
            uint16_t len;
            const void* d = page_get_slot(p, s, &len);
            if (d && ov_is_stub(d, len, NULL, NULL)) {
                uint8_t stub[OV_STUB_LEN];
                memcpy(stub, d, OV_STUB_LEN);
                ov_mark_bp(hf->bp, stub, OV_STUB_LEN, bitmap, nbits);
            }
        }
        uint32_t next = page_next(p);
        bp_unpin(hf->bp, pid, false);
        pid = next;
    }
}
