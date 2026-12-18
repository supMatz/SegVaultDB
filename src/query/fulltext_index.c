// Indice FULLTEXT (P4.3): indice invertito in memoria, parola -> righe che la contengono
// Come gli altri indici in memoria: costruito leggendo la tabella al primo uso, mantenuto da INSERT/UPDATE/DELETE,
// scartato (e ricostruito alla prossima ricerca) dopo ROLLBACK, ALTER, TRUNCATE. Non vive su disco.
// Le parole sono quelle della ricerca senza indice (eval.c: lettere, cifre, '_', byte UTF-8 non ASCII, minuscole
// byte per byte), tutte, anche corte e vuote, così i prefissi restano esatti. Dà le statistiche della rilevanza
// (righe per parola, righe della tabella) e i candidati: la condizione si ricontrolla su ogni riga.
#include "exec_int.h"

#define FTI_WMAX 256                 // parole più lunghe: tenute troncate a 256 byte, mai uguali a una parola cercata

typedef struct { char* w; int wl; RID* p; int n, cap; } FtiWord;

typedef struct FtiIndex {
    char db[SV_MAX_NAME_LEN + 1], table[SV_MAX_NAME_LEN + 1], name[SV_MAX_NAME_LEN + 1];
    char cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];
    int ci[SV_MAX_KEY_COLS], nc;
    FtiWord* w; int nw, cw;
    int32_t* h; int hcap;                          // parola -> posizione in w (-1 = vuoto)
    long long ndocs;
    struct FtiIndex* next;
} FtiIndex;

static FtiIndex* g_fti;
static SvRwLock g_fti_lock = SV_RWLOCK_INIT;

static bool fti_wordch(unsigned char ch) { return isalnum(ch) || ch == '_' || ch >= 0x80; }

static uint32_t fti_hash(const char* w, int wl) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < wl; i++) { h ^= (unsigned char)w[i]; h *= 16777619u; }
    return h;
}

static void fti_free(FtiIndex* ix) {
    if (!ix) return;
    for (int i = 0; i < ix->nw; i++) { free(ix->w[i].w); free(ix->w[i].p); }
    free(ix->w); free(ix->h); free(ix);
}

static int fti_find(const FtiIndex* ix, const char* w, int wl) {
    if (!ix->hcap) return -1;
    int m = ix->hcap - 1;
    for (int i = (int)(fti_hash(w, wl) & (uint32_t)m); ix->h[i] >= 0; i = (i + 1) & m) {
        const FtiWord* e = &ix->w[ix->h[i]];
        if (e->wl == wl && !memcmp(e->w, w, (size_t)wl)) return ix->h[i];
    }
    return -1;
}

static bool fti_rehash(FtiIndex* ix) {
    int nc = ix->hcap ? ix->hcap * 2 : 1024;
    int32_t* nh = sv_try_malloc(sizeof(int32_t) * (size_t)nc);
    if (!nh) return false;
    memset(nh, 0xFF, sizeof(int32_t) * (size_t)nc);
    for (int k = 0; k < ix->nw; k++) {
        int i = (int)(fti_hash(ix->w[k].w, ix->w[k].wl) & (uint32_t)(nc - 1));
        while (nh[i] >= 0) i = (i + 1) & (nc - 1);
        nh[i] = k;
    }
    free(ix->h);
    ix->h = nh; ix->hcap = nc;
    return true;
}

// la riga rid contiene la parola w: aggiunta una sola volta (le parole di una riga si aggiungono insieme)
static bool fti_post(FtiIndex* ix, const char* w, int wl, RID rid) {
    int k = fti_find(ix, w, wl);
    if (k < 0) {
        if ((ix->nw + 1) * 2 > ix->hcap && !fti_rehash(ix)) return false;
        if (ix->nw == ix->cw) {
            int nc = ix->cw ? ix->cw * 2 : 1024;
            FtiWord* nw = sv_try_realloc(ix->w, sizeof(FtiWord) * (size_t)nc);
            if (!nw) return false;
            ix->w = nw; ix->cw = nc;
        }
        char* c = sv_try_malloc((size_t)wl + 1);
        if (!c) return false;
        memcpy(c, w, (size_t)wl); c[wl] = '\0';
        k = ix->nw++;
        ix->w[k] = (FtiWord){ c, wl, NULL, 0, 0 };
        int i = (int)(fti_hash(w, wl) & (uint32_t)(ix->hcap - 1));
        while (ix->h[i] >= 0) i = (i + 1) & (ix->hcap - 1);
        ix->h[i] = k;
    }
    FtiWord* e = &ix->w[k];
    if (e->n && e->p[e->n - 1].page_id == rid.page_id && e->p[e->n - 1].slot_id == rid.slot_id) return true;
    if (e->n == e->cap) {
        int nc = e->cap ? e->cap * 2 : 4;
        RID* np = sv_try_realloc(e->p, sizeof(RID) * (size_t)nc);
        if (!np) return false;
        e->p = np; e->cap = nc;
    }
    e->p[e->n++] = rid;
    return true;
}

// shortcut: O(righe con la parola) per parola a ogni cancellazione; posizioni per riga se DELETE di massa pesano
static void fti_unpost(FtiIndex* ix, const char* w, int wl, RID rid) {
    int k = fti_find(ix, w, wl);
    if (k < 0) return;
    FtiWord* e = &ix->w[k];
    for (int i = 0; i < e->n; i++)
        if (e->p[i].page_id == rid.page_id && e->p[i].slot_id == rid.slot_id) { e->p[i] = e->p[--e->n]; return; }
}

// le parole della riga t nelle colonne dell'indice (del: toglie la riga invece di aggiungerla)
static bool fti_row(FtiIndex* ix, const TableSchema* ts, const Tuple* t, RID rid, bool del) {
    char buf[FTI_WMAX];
    for (int c = 0; c < ix->nc; c++) {
        int ci = ix->ci[c];
        if (ci >= t->num_values || ci >= ts->num_columns) continue;
        EvalVal v;
        ev_from_col(&v, &t->values[ci], &ts->columns[ci]);
        if (v.null) continue;
        const unsigned char* p = (const unsigned char*)ev_s(&v);
        while (*p) {
            while (*p && !fti_wordch(*p)) p++;
            int l = 0;
            while (*p && fti_wordch(*p)) { if (l < FTI_WMAX) buf[l++] = (char)tolower(*p); p++; }
            if (!l) continue;
            if (del) fti_unpost(ix, buf, l, rid);
            else if (!fti_post(ix, buf, l, rid)) return false;
        }
    }
    if (del) ix->ndocs--; else ix->ndocs++;
    return true;
}

// ── indice FULLTEXT della tabella con proprio quelle colonne (in qualsiasi ordine) ──
static const Index* fti_key(TableSchema* ts, const int* cols, int nc) {
    if (nc < 1 || nc > SV_MAX_KEY_COLS) return NULL;
    for (int i = 0; i < ts->num_indexes; i++) {
        const Index* ix = &ts->indexes[i];
        int kn = ix->ncols > 0 ? ix->ncols : 1;
        if (ix->fulltext != 1 || ix->invisible || kn != nc) continue;
        bool all = true;
        for (int j = 0; j < kn && all; j++) {
            int ci = catalog_get_col_index(ts, ix->ncols > 0 ? ix->cols[j] : ix->col_name);
            bool in = false;
            for (int k = 0; k < nc && !in; k++) in = cols[k] == ci;
            all = in && ci >= 0;
        }
        if (all) return ix;
    }
    return NULL;
}

bool fti_covers(TableSchema* ts, const int* cols, int nc) { return fti_key(ts, cols, nc) != NULL; }

static FtiIndex* fti_find_ix(const char* db, const char* table, const char* name) {
    for (FtiIndex* ix = g_fti; ix; ix = ix->next)
        if (!strcasecmp(ix->name, name) && !strcasecmp(ix->table, table) && !strcasecmp(ix->db, db)) return ix;
    return NULL;
}

static const Index* fti_get(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int nc) {
    const Index* key = fti_key(ts, cols, nc);
    if (!key || heap_snapshot_active(ts->root_page_id)) return NULL;
    sv_rw_rd(&g_fti_lock);
    FtiIndex* f = fti_find_ix(db, ts->name, key->name);
    sv_rw_rdunlock(&g_fti_lock);
    if (f) return key;
    sv_rw_wr(&g_fti_lock);
    FtiIndex* ix = fti_find_ix(db, ts->name, key->name);
    if (!ix && (ix = sv_try_malloc(sizeof(FtiIndex))) != NULL) {
        memset(ix, 0, sizeof(*ix));
        snprintf(ix->db, sizeof(ix->db), "%s", db);
        snprintf(ix->table, sizeof(ix->table), "%s", ts->name);
        snprintf(ix->name, sizeof(ix->name), "%s", key->name);
        ix->nc = key->ncols > 0 ? key->ncols : 1;
        for (int j = 0; j < ix->nc; j++) {
            ix->ci[j] = catalog_get_col_index(ts, key->ncols > 0 ? key->cols[j] : key->col_name);
            snprintf(ix->cols[j], sizeof(ix->cols[j]), "%s", ts->columns[ix->ci[j]].name);
        }
        HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
        HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
        bool ok = scan != NULL && fti_rehash(ix);
        Tuple* t;
        RID rid;
        while (ok && (t = heap_scan_next(scan, &rid)) != NULL) { ok = fti_row(ix, ts, t, rid, false); tuple_free(t); }
        if (scan) heap_scan_close(scan);
        free(hf);
        if (ok && !sv_scan_cancelled() && !heap_damage(NULL, 0)) { ix->next = g_fti; g_fti = ix; }
        else { fti_free(ix); ix = NULL; }
    }
    sv_rw_wrunlock(&g_fti_lock);
    return ix ? key : NULL;
}

int fti_ridcmp(const void* a, const void* b) {
    const RID* x = a, * y = b;
    if (x->page_id != y->page_id) return x->page_id < y->page_id ? -1 : 1;
    return (x->slot_id > y->slot_id) - (x->slot_id < y->slot_id);
}

// righe (in ordine di pagina, senza doppioni) con la parola w (minuscola), o con una parola che inizia con w;
// ndocs: righe della tabella. false = indice non utilizzabile (manca, memoria, transazione con istantanea)
bool fti_lookup(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int nc, const char* w, size_t wl, bool prefix,
                RID** out, int* nout, long long* ndocs) {
    const Index* key = fti_get(ctx, db, ts, cols, nc);
    if (!key) return false;
    sv_rw_rd(&g_fti_lock);                                    // (un'invalidazione concorrente non lo libera durante la visita)
    FtiIndex* ix = fti_find_ix(db, ts->name, key->name);
    if (!ix) { sv_rw_rdunlock(&g_fti_lock); return false; }
    RidAcc acc = { NULL, 0, 0, false };
    if (!prefix) {
        int k = wl < FTI_WMAX ? fti_find(ix, w, (int)wl) : -1;
        if (k >= 0 && ix->w[k].n) rid_acc_cb(&acc, NULL, ix->w[k].p, ix->w[k].n);
    } else {
        // shortcut: il prefisso scorre tutto il vocabolario; un vocabolario ordinato se le parole diventano milioni
        for (int k = 0; k < ix->nw && !acc.oom; k++)
            if ((size_t)ix->w[k].wl >= wl && ix->w[k].n && !memcmp(ix->w[k].w, w, wl)) rid_acc_cb(&acc, NULL, ix->w[k].p, ix->w[k].n);
    }
    long long nd = ix->ndocs;
    sv_rw_rdunlock(&g_fti_lock);
    if (acc.oom) { free(acc.r); return false; }
    if (acc.n > 1) {
        qsort(acc.r, (size_t)acc.n, sizeof(RID), fti_ridcmp);
        int m = 1;
        for (int i = 1; i < acc.n; i++) if (fti_ridcmp(&acc.r[i], &acc.r[m - 1])) acc.r[m++] = acc.r[i];
        acc.n = m;
    }
    *out = acc.r;
    *nout = acc.n;
    *ndocs = nd;
    return true;
}

// ── manutenzione (le scritture hanno il motore in esclusiva) ──
static void fti_drop_table(const char* db, const char* table) {
    FtiIndex** pp = &g_fti;
    while (*pp) {
        FtiIndex* ix = *pp;
        if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table)) { *pp = ix->next; fti_free(ix); }
        else pp = &ix->next;
    }
}

void fti_invalidate_table(const char* db, const char* table) {
    if (!g_fti) return;
    sv_rw_wr(&g_fti_lock);
    fti_drop_table(db, table);
    sv_rw_wrunlock(&g_fti_lock);
}

void fti_invalidate_all(void) {
    sv_rw_wr(&g_fti_lock);
    while (g_fti) { FtiIndex* nx = g_fti->next; fti_free(g_fti); g_fti = nx; }
    sv_rw_wrunlock(&g_fti_lock);
}

void fti_on_write(const char* db, TableSchema* ts, const Tuple* old, RID orid, const Tuple* nt, RID nrid) {
    if (!g_fti) return;
    sv_rw_wr(&g_fti_lock);
    for (FtiIndex* ix = g_fti; ix; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        bool same = true;                                     // colonna rinominata o spostata: si rifà alla prossima ricerca
        for (int j = 0; j < ix->nc && same; j++) same = ix->ci[j] < ts->num_columns && !strcasecmp(ts->columns[ix->ci[j]].name, ix->cols[j]);
        if (!same) { fti_drop_table(db, ts->name); break; }
        if (old) fti_row(ix, ts, old, orid, true);
        if (nt && !fti_row(ix, ts, nt, nrid, false)) { fti_drop_table(db, ts->name); break; }
    }
    sv_rw_wrunlock(&g_fti_lock);
}
