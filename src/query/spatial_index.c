// Indice SPATIAL (P4.2 b): R-tree in memoria sui rettangoli (MBR) delle geometrie di una colonna
// Come gli altri indici in memoria: costruito leggendo la tabella al primo uso, mantenuto da INSERT/UPDATE/DELETE,
// scartato (e ricostruito alla prossima ricerca) dopo ROLLBACK, ALTER, TRUNCATE. Non vive su disco.
// L'albero è impacchettato con STR (Sort-Tile-Recursive); le righe aggiunte dopo stanno in coda e si scorrono
// una a una finché non sono troppe, poi l'albero si rifà. L'indice dà solo i candidati: la condizione si
// ricontrolla su ogni riga, quindi risultati ed errori restano quelli della lettura completa.
#include "exec_int.h"

#define SP_B 16                      // figli per nodo

typedef struct { double b[4]; RID rid; bool dead; } SpEnt;

typedef struct SpIndex {
    char db[SV_MAX_NAME_LEN + 1], table[SV_MAX_NAME_LEN + 1], col[SV_MAX_NAME_LEN + 1];
    int ci;
    SpEnt* e; int n, cap, nbuilt, ndead;          // [0,nbuilt) nell'albero, [nbuilt,n) in coda
    double* lv[24]; int lvn[24]; int nlv;         // riquadri dei nodi per livello (0 = foglie)
    RID* alw; int nalw, calw;                     // righe sempre candidate (geometria non valida, vuota, non finita)
    uint64_t* hk; int32_t* hv; int hcap, hn;      // RID -> posizione (>= 0 in e, < 0 in alw: -(k+1))
    uint32_t srid; bool has_srid, mixed;
    struct SpIndex* next;
} SpIndex;

static SpIndex* g_sp;
static SvRwLock g_sp_lock = SV_RWLOCK_INIT;

static uint64_t sp_rk(RID r) { return (((uint64_t)r.page_id << 16) | r.slot_id) + 1; }
static uint64_t sp_mix(uint64_t x) { x ^= x >> 33; x *= 0xFF51AFD7ED558CCDULL; x ^= x >> 33; return x; }

static void sp_free(SpIndex* ix) {
    if (!ix) return;
    free(ix->e); free(ix->alw); free(ix->hk); free(ix->hv);
    for (int i = 0; i < ix->nlv; i++) free(ix->lv[i]);
    free(ix);
}

// ── tabella RID -> posizione (indirizzamento aperto, cancellazione con spostamento all'indietro) ──
static int sp_hfind(const SpIndex* ix, uint64_t k) {
    if (!ix->hcap) return -1;
    int m = ix->hcap - 1, i = (int)(sp_mix(k) & (uint64_t)m);
    while (ix->hk[i]) { if (ix->hk[i] == k) return i; i = (i + 1) & m; }
    return -1;
}

static bool sp_hput(SpIndex* ix, uint64_t k, int32_t v);

static bool sp_hgrow(SpIndex* ix) {
    int nc = ix->hcap ? ix->hcap * 2 : 1024;
    uint64_t* ok = ix->hk; int32_t* ov = ix->hv; int oc = ix->hcap;
    uint64_t* nk = sv_try_malloc(sizeof(uint64_t) * (size_t)nc);
    int32_t* nv = sv_try_malloc(sizeof(int32_t) * (size_t)nc);
    if (!nk || !nv) { free(nk); free(nv); return false; }
    memset(nk, 0, sizeof(uint64_t) * (size_t)nc);
    ix->hk = nk; ix->hv = nv; ix->hcap = nc; ix->hn = 0;
    for (int i = 0; i < oc; i++) if (ok[i]) sp_hput(ix, ok[i], ov[i]);
    free(ok); free(ov);
    return true;
}

static bool sp_hput(SpIndex* ix, uint64_t k, int32_t v) {
    if ((ix->hn + 1) * 2 > ix->hcap && !sp_hgrow(ix)) return false;
    int m = ix->hcap - 1, i = (int)(sp_mix(k) & (uint64_t)m);
    while (ix->hk[i] && ix->hk[i] != k) i = (i + 1) & m;
    if (!ix->hk[i]) ix->hn++;
    ix->hk[i] = k; ix->hv[i] = v;
    return true;
}

static void sp_hdel(SpIndex* ix, int i) {
    int m = ix->hcap - 1;
    ix->hk[i] = 0; ix->hn--;
    for (int j = (i + 1) & m; ix->hk[j]; j = (j + 1) & m) {
        int h = (int)(sp_mix(ix->hk[j]) & (uint64_t)m);
        // l'elemento in j può tornare in i se la sua posizione naturale non sta in (i, j]
        if ((j > i && (h <= i || h > j)) || (j < i && h <= i && h > j)) {
            ix->hk[i] = ix->hk[j]; ix->hv[i] = ix->hv[j]; ix->hk[j] = 0; i = j;
        }
    }
}

// ── albero impacchettato (STR) ──
static int sp_cmpx(const void* a, const void* b) {
    const SpEnt* x = a, * y = b;
    double cx = x->b[0] + x->b[2], cy = y->b[0] + y->b[2];
    return cx < cy ? -1 : cx > cy;
}

static int sp_cmpy(const void* a, const void* b) {
    const SpEnt* x = a, * y = b;
    double cx = x->b[1] + x->b[3], cy = y->b[1] + y->b[3];
    return cx < cy ? -1 : cx > cy;
}

static void sp_union(double* d, const double* s) {
    if (s[0] < d[0]) d[0] = s[0];
    if (s[1] < d[1]) d[1] = s[1];
    if (s[2] > d[2]) d[2] = s[2];
    if (s[3] > d[3]) d[3] = s[3];
}

// via le righe cancellate, tutte nell'albero; false se manca memoria (l'indice va scartato)
static bool sp_pack(SpIndex* ix) {
    int w = 0;
    for (int i = 0; i < ix->n; i++) if (!ix->e[i].dead) ix->e[w++] = ix->e[i];
    ix->n = w; ix->ndead = 0;
    for (int i = 0; i < ix->nlv; i++) { free(ix->lv[i]); ix->lv[i] = NULL; ix->lvn[i] = 0; }
    ix->nlv = 0; ix->nbuilt = 0;
    int N = ix->n;
    if (N) {
        qsort(ix->e, (size_t)N, sizeof(SpEnt), sp_cmpx);
        int leaves = (N + SP_B - 1) / SP_B;
        int sl = (int)ceil(sqrt((double)leaves));
        long per = (long)sl * SP_B;
        for (long a = 0; a < N; a += per) {
            long m = N - a < per ? N - a : per;
            qsort(ix->e + a, (size_t)m, sizeof(SpEnt), sp_cmpy);
        }
        int cnt = N;
        for (int L = 0; L < 24; L++) {
            int nn = (cnt + SP_B - 1) / SP_B;
            double* bx = sv_try_malloc(sizeof(double) * 4 * (size_t)nn);
            if (!bx) return false;
            for (int j = 0; j < nn; j++) {
                double* d = bx + 4 * j;
                d[0] = d[1] = INFINITY; d[2] = d[3] = -INFINITY;
                for (int k = j * SP_B; k < cnt && k < (j + 1) * SP_B; k++)
                    sp_union(d, L ? ix->lv[L - 1] + 4 * k : ix->e[k].b);
            }
            ix->lv[L] = bx; ix->lvn[L] = nn; ix->nlv = L + 1;
            if (nn == 1) break;
            cnt = nn;
        }
        ix->nbuilt = N;
    }
    // posizioni cambiate: tabella dei RID rifatta
    if (ix->hk) memset(ix->hk, 0, sizeof(uint64_t) * (size_t)ix->hcap);
    ix->hn = 0;
    for (int i = 0; i < ix->n; i++) if (!sp_hput(ix, sp_rk(ix->e[i].rid), i)) return false;
    for (int k = 0; k < ix->nalw; k++) if (!sp_hput(ix, sp_rk(ix->alw[k]), -(k + 1))) return false;
    return true;
}

static bool sp_add(SpIndex* ix, const Tuple* t, RID rid) {
    const Value* v = &t->values[ix->ci];
    if (v->is_null) return true;                       // NULL: nessuna relazione è vera
    const char* s = v->str_val ? v->str_val : "";
    double m[4];
    uint32_t srid = 0;
    if (geo_blob_mbr(s, strlen(s), m, &srid)) {
        if (!ix->has_srid) { ix->srid = srid; ix->has_srid = true; }
        else if (srid != ix->srid) ix->mixed = true;
        if (ix->n == ix->cap) {
            int nc = ix->cap ? ix->cap * 2 : 256;
            SpEnt* ne = sv_try_realloc(ix->e, sizeof(SpEnt) * (size_t)nc);
            if (!ne) return false;
            ix->e = ne; ix->cap = nc;
        }
        SpEnt* E = &ix->e[ix->n];
        memcpy(E->b, m, sizeof(m)); E->rid = rid; E->dead = false;
        if (!sp_hput(ix, sp_rk(rid), ix->n)) return false;
        ix->n++;
        return true;
    }
    if (ix->nalw == ix->calw) {
        int nc = ix->calw ? ix->calw * 2 : 16;
        RID* na = sv_try_realloc(ix->alw, sizeof(RID) * (size_t)nc);
        if (!na) return false;
        ix->alw = na; ix->calw = nc;
    }
    ix->alw[ix->nalw] = rid;
    if (!sp_hput(ix, sp_rk(rid), -(ix->nalw + 1))) return false;
    ix->nalw++;
    return true;
}

static void sp_remove(SpIndex* ix, RID rid) {
    int h = sp_hfind(ix, sp_rk(rid));
    if (h < 0) return;
    int32_t v = ix->hv[h];
    sp_hdel(ix, h);
    if (v >= 0) { ix->e[v].dead = true; ix->ndead++; return; }
    int k = -v - 1;
    if (k != ix->nalw - 1) {
        ix->alw[k] = ix->alw[ix->nalw - 1];
        int hm = sp_hfind(ix, sp_rk(ix->alw[k]));
        if (hm >= 0) ix->hv[hm] = -(k + 1);
    }
    ix->nalw--;
}

static bool sp_maybe_pack(SpIndex* ix) {
    int lim = ix->nbuilt / 4 > 1024 ? ix->nbuilt / 4 : 1024;
    return (ix->n - ix->nbuilt) + ix->ndead <= lim || sp_pack(ix);
}

// ── costruzione e ricerca ──
static int sp_col(const TableSchema* ts, int ci) {
    for (int i = 0; i < ts->num_indexes; i++)
        if (ts->indexes[i].fulltext == 2 && !ts->indexes[i].invisible && !strcasecmp(ts->indexes[i].col_name, ts->columns[ci].name)) return 1;
    return 0;
}

bool col_is_spatial(const TableSchema* ts, int ci) {
    return ci >= 0 && ci < ts->num_columns && sp_col(ts, ci);
}

static SpIndex* sp_find(const char* db, const char* table, const char* col) {
    for (SpIndex* ix = g_sp; ix; ix = ix->next)
        if (!strcasecmp(ix->col, col) && !strcasecmp(ix->table, table) && !strcasecmp(ix->db, db)) return ix;
    return NULL;
}

static SpIndex* sp_get(ExecCtx* ctx, const char* db, TableSchema* ts, int ci) {
    if (!col_is_spatial(ts, ci) || heap_snapshot_active(ts->root_page_id)) return NULL;
    sv_rw_rd(&g_sp_lock);
    SpIndex* f = sp_find(db, ts->name, ts->columns[ci].name);
    sv_rw_rdunlock(&g_sp_lock);
    if (f) return f;
    sv_rw_wr(&g_sp_lock);
    SpIndex* ix = sp_find(db, ts->name, ts->columns[ci].name);
    if (!ix && (ix = sv_try_malloc(sizeof(SpIndex))) != NULL) {
        memset(ix, 0, sizeof(*ix));
        snprintf(ix->db, sizeof(ix->db), "%s", db);
        snprintf(ix->table, sizeof(ix->table), "%s", ts->name);
        snprintf(ix->col, sizeof(ix->col), "%s", ts->columns[ci].name);
        ix->ci = ci;
        HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
        HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
        bool ok = scan != NULL;
        Tuple* t;
        RID rid;
        while (ok && (t = heap_scan_next(scan, &rid)) != NULL) { ok = sp_add(ix, t, rid); tuple_free(t); }
        if (scan) heap_scan_close(scan);
        free(hf);
        if (ok && !sv_scan_cancelled() && !heap_damage(NULL, 0) && sp_pack(ix)) { ix->next = g_sp; g_sp = ix; }
        else { sp_free(ix); ix = NULL; }
    }
    sv_rw_wrunlock(&g_sp_lock);
    return ix;
}

static int sp_cmprid(const void* a, const void* b) {
    const RID* x = a, * y = b;
    if (x->page_id != y->page_id) return x->page_id < y->page_id ? -1 : 1;
    return (x->slot_id > y->slot_id) - (x->slot_id < y->slot_id);
}

static bool sp_hit(const double* a, const double* q) {
    return a[0] <= q[2] && q[0] <= a[2] && a[1] <= q[3] && q[1] <= a[3];
}

static bool sp_push(RidAcc* acc, RID r) { return rid_acc_cb(acc, NULL, &r, 1); }

// righe candidate per un riquadro q con SRID srid (in ordine di pagina): tutte quelle il cui MBR tocca q
// e quelle sempre candidate. false = indice non utilizzabile (manca, memoria, SRID diversi tra le righe)
bool sp_query(ExecCtx* ctx, const char* db, TableSchema* ts, int ci, const double q[4], uint32_t srid, RID** out, int* nout) {
    if (!sp_get(ctx, db, ts, ci)) return false;
    sv_rw_rd(&g_sp_lock);                                    // (un'invalidazione concorrente non lo libera durante la visita)
    SpIndex* ix = sp_find(db, ts->name, ts->columns[ci].name);
    if (!ix || ix->mixed || (ix->has_srid && ix->srid != srid)) { sv_rw_rdunlock(&g_sp_lock); return false; }   // (l'errore di SRID lo dà la lettura)
    RidAcc acc = { NULL, 0, 0, false };
    if (ix->nlv) {
        int stk[24 * SP_B + 8][2], sp = 0;
        int top = ix->nlv - 1;
        for (int j = 0; j < ix->lvn[top]; j++) { stk[sp][0] = top; stk[sp][1] = j; sp++; }
        while (sp > 0 && !acc.oom) {
            sp--;
            int L = stk[sp][0], j = stk[sp][1];
            if (!sp_hit(ix->lv[L] + 4 * j, q)) continue;
            int lim = L ? ix->lvn[L - 1] : ix->nbuilt;
            for (int k = j * SP_B; k < lim && k < (j + 1) * SP_B; k++) {
                if (L) { stk[sp][0] = L - 1; stk[sp][1] = k; sp++; }
                else if (!ix->e[k].dead && sp_hit(ix->e[k].b, q) && !sp_push(&acc, ix->e[k].rid)) break;
            }
        }
    }
    for (int i = ix->nbuilt; i < ix->n && !acc.oom; i++)
        if (!ix->e[i].dead && sp_hit(ix->e[i].b, q)) sp_push(&acc, ix->e[i].rid);
    for (int k = 0; k < ix->nalw && !acc.oom; k++) sp_push(&acc, ix->alw[k]);
    sv_rw_rdunlock(&g_sp_lock);
    if (acc.oom) { free(acc.r); return false; }
    if (acc.n > 1) qsort(acc.r, (size_t)acc.n, sizeof(RID), sp_cmprid);
    *out = acc.r;
    *nout = acc.n;
    return true;
}

// ── manutenzione (le scritture hanno il motore in esclusiva) ──
static void sp_drop_table(const char* db, const char* table) {
    SpIndex** pp = &g_sp;
    while (*pp) {
        SpIndex* ix = *pp;
        if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table)) { *pp = ix->next; sp_free(ix); }
        else pp = &ix->next;
    }
}

void sp_invalidate_table(const char* db, const char* table) {
    if (!g_sp) return;
    sv_rw_wr(&g_sp_lock);
    sp_drop_table(db, table);
    sv_rw_wrunlock(&g_sp_lock);
}

void sp_invalidate_all(void) {
    sv_rw_wr(&g_sp_lock);
    while (g_sp) { SpIndex* nx = g_sp->next; sp_free(g_sp); g_sp = nx; }
    sv_rw_wrunlock(&g_sp_lock);
}

void sp_on_write(const char* db, TableSchema* ts, const Tuple* old, RID orid, const Tuple* nt, RID nrid) {
    if (!g_sp) return;
    sv_rw_wr(&g_sp_lock);
    for (SpIndex* ix = g_sp; ix; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        if (ix->ci >= ts->num_columns || strcasecmp(ts->columns[ix->ci].name, ix->col)) { sp_drop_table(db, ts->name); break; }
        if (old) sp_remove(ix, orid);
        if ((nt && !sp_add(ix, nt, nrid)) || !sp_maybe_pack(ix)) { sp_drop_table(db, ts->name); break; }
    }
    sv_rw_wrunlock(&g_sp_lock);
}
