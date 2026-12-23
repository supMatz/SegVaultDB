// Indici in memoria (valore -> righe), indici pigri sugli alberi su disco, diario degli indici per ROLLBACK, alberi scritti ai checkpoint
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"
#include <stdatomic.h>

// ═════════════════════════════════════════════════════════════════
//  Indici in memoria
//  Chiave primaria, AUTO_INCREMENT e colonne con CREATE INDEX hanno un indice
//  valore -> righe, costruito dalle righe della tabella al primo uso e mantenuto da
//  INSERT/UPDATE/DELETE. Non vive su disco: non può mai essere disallineato dai dati
//  (dopo un arresto anomalo o un ROLLBACK viene semplicemente ricostruito).
// ═════════════════════════════════════════════════════════════════

// ── chiavi di testo ─────────────────────────────────────────────
// Un testo corto (fino a KEY_INLINE_MAX byte, senza i separatori \x1e e \x1f) è la chiave di
// se stesso. Uno più lungo diventa "prefisso\x1e<hash a 128 bit>:<lunghezza>": la chiave resta
// corta (gli indici e i controlli di unicità non troncano più), le due forme non coincidono mai
// (solo la seconda contiene \x1e) e testi diversi non collidono. Il seme è casuale a ogni avvio:
// le chiavi vivono solo in memoria, e nessuno può costruire apposta due testi con la stessa chiave.

static uint64_t g_key_seed[2];

static uint64_t kmix64(uint64_t x) {
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

// al primo uso, anche da più letture in parallelo: il seme si pubblica una volta sola, completo
static atomic_int g_key_seed_ready;
static SvRwLock g_key_seed_lock = SV_RWLOCK_INIT;

static void key_seed_init(void) {
    if (atomic_load_explicit(&g_key_seed_ready, memory_order_acquire)) return;
    sv_rw_wr(&g_key_seed_lock);
    if (!atomic_load_explicit(&g_key_seed_ready, memory_order_relaxed)) {
        uint64_t seed[2] = { 0, 0 };
        uint64_t s = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)&g_key_seed << 13) ^ ((uint64_t)clock() << 32);
        FILE* f = fopen("/dev/urandom", "rb" SV_FE);
        if (f) { if (fread(seed, 1, sizeof(seed), f) != sizeof(seed)) seed[0] = seed[1] = 0; fclose(f); }
        g_key_seed[0] = kmix64(seed[0] ^ s) | 1;
        g_key_seed[1] = kmix64(seed[1] ^ s ^ 0x9E3779B97F4A7C15ULL) | 1;
        atomic_store_explicit(&g_key_seed_ready, 1, memory_order_release);
    }
    sv_rw_wrunlock(&g_key_seed_lock);
}

static uint64_t key_hash(const char* s, size_t n, uint64_t seed) {
    uint64_t h = seed ^ kmix64(n);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t w; memcpy(&w, s + i, 8); h = kmix64(h ^ w) + 0x9E3779B97F4A7C15ULL; }
    uint64_t t = 0;
    memcpy(&t, s + i, n - i);
    return kmix64(h ^ t ^ ((uint64_t)(n - i) << 56));
}

bool key_is_long(const char* s, size_t n) {
    return n > KEY_INLINE_MAX || memchr(s, '\x1e', n) || memchr(s, '\x1f', n);
}

// scrive la chiave del testo s in buf (cap >= KEY_INLINE_MAX + 1); true se in forma lunga
bool key_text(char* buf, size_t cap, const char* s) {
    size_t n = strlen(s);
    if (!key_is_long(s, n) && n < cap) { memcpy(buf, s, n + 1); return false; }
    key_seed_init();
    size_t pre = n < 64 ? n : 64;
    if (pre + 60 > cap) pre = cap > 60 ? cap - 60 : 0;
    for (size_t k = 0; k < pre; k++) buf[k] = (s[k] == '\x1e' || s[k] == '\x1f') ? '?' : s[k];
    snprintf(buf + pre, cap - pre, "\x1e%016llx%016llx:%llu", (unsigned long long)key_hash(s, n, g_key_seed[0]),
             (unsigned long long)key_hash(s, n, g_key_seed[1]), (unsigned long long)n);
    return true;
}


// Protezione: la lista si legge / allunga con g_mi_lock; gli indici cambiano (insert / delete / free)
// solo con il motore in esclusiva (db_lock), quando nessuna lettura parallela è in corso.
// P1.23: con le corsie di scrittura (più UPDATE su tabelle diverse insieme, g_lane) gli indici di una tabella cambiano
// solo nella corsia che ha la tabella; la lista si scorre col lock in lettura e si accorcia con quello in scrittura.
MemIndex* g_mem_indexes;
static MemIndex* g_mi_zombies;          // tolti dalla lista con letture in parallelo possibili: liberati in esclusiva
static SvRwLock g_mi_lock;

static void ij_forget_index(const MemIndex* ix);
static uint64_t (*g_ij_seq)(void);       // (diario degli indici, più sotto)

static void mi_free(MemIndex* ix) {
    ij_forget_index(ix);
    sm_free(&ix->map);
    for (int i = 0; i < ix->nlists; i++) if (!ix->lists[i].inl) free(ix->lists[i].r);
    karena_free(&ix->arena);
    free(ix->lists);
    free(ix->lkeys);
    free(ix->ord);
    free(ix->okey);
    free(ix);
}

static void mi_free_zombies(void) {
    while (g_mi_zombies) { MemIndex* nx = g_mi_zombies->next; mi_free(g_mi_zombies); g_mi_zombies = nx; }
}

void executor_invalidate_indexes(void) {
    heap_cache_clear();
    mi_free_zombies();
    sp_invalidate_all();
    fti_invalidate_all();
    while (g_mem_indexes) {
        MemIndex* nx = g_mem_indexes->next;
        mi_free(g_mem_indexes);
        g_mem_indexes = nx;
    }
}

void executor_invalidate_table(BufferPool* bp, const char* db, const char* table, uint32_t root_page_id) {
    mi_invalidate_table(db, table);
    heap_cache_forget(bp, root_page_id);
}

// P8: CREATE / DROP / ALTER INDEX cambiano solo le dichiarazioni, non le righe: gli indici in memoria già costruiti
// restano giusti (prima buttati: la prima lettura dopo rileggeva la tabella, 56 ms su 500 000 righe col lock);
// spaziali e full-text sì, il planner li rilegge dalle dichiarazioni
void mi_index_changed(const char* db, const char* table) {
    sp_invalidate_table(db, table);
    fti_invalidate_table(db, table);
}

void mi_invalidate_table(const char* db, const char* table) {
    if (g_lane) {                                      // altre corsie scorrono la lista: fuori ora, liberati in esclusiva
        sp_invalidate_table(db, table);
        fti_invalidate_table(db, table);
        sv_rw_wr(&g_mi_lock);
        MemIndex** pp = &g_mem_indexes;
        while (*pp) {
            MemIndex* ix = *pp;
            if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table)) { *pp = ix->next; ix->next = g_mi_zombies; g_mi_zombies = ix; }
            else pp = &ix->next;
        }
        sv_rw_wrunlock(&g_mi_lock);
        return;
    }
    mi_free_zombies();                                 // (motore in esclusiva: nessuna lettura in corso)
    sp_invalidate_table(db, table);
    fti_invalidate_table(db, table);
    MemIndex** pp = &g_mem_indexes;
    while (*pp) {
        MemIndex* ix = *pp;
        if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table)) { *pp = ix->next; mi_free(ix); }
        else pp = &ix->next;
    }
}

// chiave canonica di un valore (NULL non viene indicizzato)
void mi_key(const Value* v, DataType t, char* buf, size_t n, bool ci) {
    if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_FLOAT && t != SV_TYPE_BOOL) {   // testo
        const char* s = v->str_val ? v->str_val : "";
        char* f = ci ? ci_fold(s) : NULL;
        key_text(buf, n, f ? f : s);
        free(f);
    } else value_to_string((Value*)v, t, buf, n);
}

// chiave della tupla sulle colonne indicate; false se una colonna è NULL (non indicizzata:
// in SQL una chiave con NULL non è mai uguale a un'altra)
// chiave della colonna col di una riga serializzata, come la scrivono gli indici (false: NULL o riga illeggibile)
bool executor_row_key(const TableSchema* ts, const uint8_t* data, size_t len, int col, char* buf, size_t n) {
    Tuple* t = tuple_deserialize(data, len, (TableSchema*)ts);
    if (!t) return false;
    bool ok = tuple_key(ts, t, &col, 1, buf, n);
    tuple_free(t);
    return ok;
}

bool tuple_key(const TableSchema* ts, const Tuple* t, const int* cols, int ncols, char* buf, size_t n) {
    size_t len = 0;
    buf[0] = '\0';
    for (int k = 0; k < ncols; k++) {
        int ci = cols[k];
        if (ci < 0 || ci >= t->num_values || t->values[ci].is_null) return false;
        if (k) { if (len + KEY_INLINE_MAX + 2 >= n) return false; buf[len++] = '\x1f'; buf[len] = '\0'; }
        mi_key(&t->values[ci], ts->columns[ci].type, buf + len, n - len, col_is_ci(ts, ci));
        len += strlen(buf + len);
    }
    return true;
}


KeyChecks* keychecks_new(const TableSchema* ns, int conv) {
    KeyChecks* kc = sv_try_calloc(1, sizeof(KeyChecks) + sizeof(kc->k[0]) * ((size_t)ns->num_constraints + 1));
    if (!kc) return NULL;
    bool pk_cons = false;
    for (int i = 0; i < ns->num_constraints; i++) {
        const Constraint* c = &ns->constraints[i];
        if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE) continue;
        if (c->kind == CONS_PRIMARY) pk_cons = true;
        bool has = false;
        for (int q = 0; q < c->ncols; q++) if (c->cols[q] == conv) has = true;
        if (!has || c->ncols > SV_MAX_KEY_COLS) continue;
        for (int q = 0; q < c->ncols; q++) kc->k[kc->n].cols[q] = c->cols[q];
        kc->k[kc->n].ncols = c->ncols;
        kc->k[kc->n].pk = c->kind == CONS_PRIMARY;
        kc->k[kc->n].name = c->name;
        kc->n++;
    }
    if (!pk_cons && ns->columns[conv].primary_key) {           // chiave primaria solo come attributo della colonna
        kc->k[kc->n].cols[0] = conv; kc->k[kc->n].ncols = 1; kc->k[kc->n].pk = true; kc->k[kc->n].name = "PRIMARY";
        kc->n++;
    }
    return kc;
}

const char* keychecks_add(KeyChecks* kc, const TableSchema* ns, const Tuple* nt, int conv, char* msg, size_t mn) {
    for (int u = 0; u < kc->n; u++) {
        char key[KEY_BUF];
        if (!tuple_key(ns, nt, kc->k[u].cols, kc->k[u].ncols, key, sizeof(key))) continue;   // con un NULL: non conta
        SMSlot* sl = sm_slot(&kc->k[u].seen, key, true);
        if (!sl) return "Out of memory";
        if (sl->val >= 0) {
            for (char* q = key; *q; q++) if (*q == '\x1f') *q = '-';
            snprintf(msg, mn, "Cannot change the type of '%.64s': Duplicate entry '%.80s' for %s '%.64s'",
                     ns->columns[conv].name, key, kc->k[u].pk ? "primary key" : "unique key", kc->k[u].name);
            return msg;
        }
        sl->val = 1;
    }
    return NULL;
}

void keychecks_free(KeyChecks* kc) {
    if (!kc) return;
    for (int u = 0; u < kc->n; u++) sm_free(&kc->k[u].seen);
    free(kc);
}

static bool mi_add_key_pk(MemIndex* ix, const char* key, RID rid, bool has_pk, int64_t pk);
static bool mi_add_key(MemIndex* ix, const char* key, RID rid) { return mi_add_key_pk(ix, key, rid, false, 0); }
static bool mi_add_key_pk(MemIndex* ix, const char* key, RID rid, bool has_pk, int64_t pk) {
    if (strchr(key, '\x1e')) ix->has_long = true;
    SMSlot* s = sm_slot(&ix->map, key, true);
    if (!s) return false;
    if (s->val < 0) {
        size_t kl = strlen(key) + 1;
        char* kc = karena_alloc(&ix->arena, kl, 1);           // la chiave una volta sola: mappa e lkeys
        if (!kc) { s->key = NULL; ix->map.n--; return false; }
        memcpy(kc, key, kl);
        s->key = kc;
        if (ix->nlists >= ix->caplists) {
            int nc = ix->caplists ? ix->caplists * 2 : 64;
            RidList* nl = sv_realloc(ix->lists, sizeof(RidList) * (size_t)nc);
            if (!nl) return false;
            ix->lists = nl;
            char** nk = sv_realloc(ix->lkeys, sizeof(char*) * (size_t)nc);
            if (!nk) return false;
            ix->lkeys = nk;
            ix->caplists = nc;
        }
        ix->lists[ix->nlists] = (RidList){ NULL, 0, 0, false, false, 0 };
        ix->lkeys[ix->nlists] = kc;
        s->val = ix->nlists++;
        ix->ord_ok = false;
    }
    RidList* l = &ix->lists[s->val];
    if (l->n >= l->cap) {
        if (!l->cap) {                                         // il primo RID nell'arena (le chiavi uniche: tutte)
            RID* one = karena_alloc(&ix->arena, sizeof(RID), _Alignof(RID));
            if (!one) return false;
            l->r = one;
            l->cap = 1;
            l->inl = true;
        } else {
            int nc = l->cap * 2;
            RID* nr = l->inl ? sv_try_malloc(sizeof(RID) * (size_t)nc) : sv_try_realloc(l->r, sizeof(RID) * (size_t)nc);
            if (!nr) return false;
            if (l->inl) memcpy(nr, l->r, sizeof(RID) * (size_t)l->n);
            l->r = nr;
            l->cap = nc;
            l->inl = false;
        }
    }
    ix->nrids++;
    l->pk_sorted = l->n == 0 ? has_pk : l->pk_sorted && has_pk && pk > l->last_pk;
    l->last_pk = pk;
    l->r[l->n++] = rid;
    return true;
}

static bool row_pk(const MemIndex* ix, const TableSchema* ts, const Tuple* t, int64_t* pk) {
    int c = ix->pkcol;
    if (c < 0 || c >= t->num_values || t->values[c].is_null) return false;
    *pk = ts->columns[c].type == SV_TYPE_BIGINT ? t->values[c].bigint_val : t->values[c].int_val;
    return true;
}

// via un RID dalla lista: in ordine se la lista è ordinata per chiave primaria, altrimenti scambio con l'ultimo
static void rl_remove_at(RidList* l, int i) {   // (chi chiama scala MemIndex.nrids)
    if (l->pk_sorted) memmove(l->r + i, l->r + i + 1, sizeof(RID) * (size_t)(l->n - i - 1)), l->n--;
    else l->r[i] = l->r[--l->n];
}

static bool mi_fault_in(MemIndex* ix, const char* key);

// key: tuple_key della riga, già calcolata (B3: INSERT e UPDATE la riusano per il giornale)
static bool mi_add_keyed(MemIndex* ix, const TableSchema* ts, const Tuple* t, const char* key, RID rid) {
    if (ix->base_root && !mi_fault_in(ix, key)) return false;
    int64_t pk = 0;
    bool has_pk = row_pk(ix, ts, t, &pk);
    if (!mi_add_key_pk(ix, key, rid, has_pk, pk)) return false;
    if (ix->ncols == 1) {
        int ci = ix->cols[0];
        DataType ty = ts->columns[ci].type;
        if (ty == SV_TYPE_INT || ty == SV_TYPE_BIGINT) {
            int64_t x = ty == SV_TYPE_INT ? t->values[ci].int_val : t->values[ci].bigint_val;
            if (!ix->has_max || x > ix->max_int) ix->max_int = x;
            ix->has_max = true;
        }
    }
    return true;
}

static bool mi_add_tuple(MemIndex* ix, const TableSchema* ts, const Tuple* t, RID rid) {
    char key[KEY_BUF];
    return !tuple_key(ts, t, ix->cols, ix->ncols, key, sizeof(key)) || mi_add_keyed(ix, ts, t, key, rid);
}

static void mi_remove_tuple(MemIndex* ix, const TableSchema* ts, const Tuple* t, RID rid) {
    char key[KEY_BUF];
    if (!tuple_key(ts, t, ix->cols, ix->ncols, key, sizeof(key))) return;
    if (ix->base_root && !mi_fault_in(ix, key)) return;
    SMSlot* s = sm_slot(&ix->map, key, false);
    if (!s || s->val < 0) return;
    RidList* l = &ix->lists[s->val];
    for (int i = 0; i < l->n; i++)
        if (l->r[i].page_id == rid.page_id && l->r[i].slot_id == rid.slot_id) { rl_remove_at(l, i); ix->nrids--; return; }
}

// alberi su disco trovati illeggibili (pagina danneggiata): non si usano più fino al riavvio (P1.15)
#define BAD_ROOTS 64
static atomic_uint g_bad_roots[BAD_ROOTS];
static atomic_int g_nbad_roots;
void tree_mark_bad(uint32_t root) {
    int k = atomic_fetch_add(&g_nbad_roots, 1);
    if (k < BAD_ROOTS) atomic_store(&g_bad_roots[k], root);
}
static bool tree_is_bad(uint32_t root) {
    int n = atomic_load(&g_nbad_roots);
    for (int i = 0; i < n && i < BAD_ROOTS; i++) if (atomic_load(&g_bad_roots[i]) == root) return true;
    return false;
}

// risultati delle ricerche nella base di un indice pigro: non si scrivono nell'indice (le letture in parallelo lo
// condividono), restano validi per le MI_SCRATCH ricerche successive dello stesso thread
#define MI_SCRATCH 8
static _Thread_local RidList g_mi_scratch[MI_SCRATCH];
static _Thread_local int g_mi_scratch_next;

// ── chiavi intere degli alberi in ordine numerico (P1.15) ──
// Negli indici in memoria una chiave intera è il suo decimale ("-5", "123"): in ordine di testo "10" < "9", e l'albero
// su disco (confronto byte per byte) non poteva servire intervalli né ORDER BY. Gli alberi nuovi delle colonne intere
// hanno la chiave in 16 cifre esadecimali di x con il bit del segno invertito: l'ordine del testo è quello dei numeri.
// Il descrittore lo dice (TREE_ORD in tree_ci): un binario precedente non lo riconosce e ignora l'albero
static const char* tkey_enc(const char* dec, char* out) {           // NULL: non è un intero (nessuna riga può averlo)
    char* end;
    errno = 0;
    long long x = strtoll(dec, &end, 10);
    if (end == dec || *end || errno) return NULL;
    unsigned long long u = (unsigned long long)x ^ 0x8000000000000000ULL;  // "%016llx" senza snprintf (a ogni ricerca)
    for (int i = 15; i >= 0; i--, u >>= 4) out[i] = "0123456789abcdef"[u & 15];
    out[16] = 0;
    return out;
}
static void tkey_dec(const char* tk, char* out, size_t n) {
    unsigned long long u = strtoull(tk, NULL, 16) ^ 0x8000000000000000ULL;
    snprintf(out, n, "%lld", (long long)u);
}
// P1.15: albero con una voce per riga ("chiave\x01" + 8 cifre della pagina + 4 dello slot) per le colonne con più di
// BPT_MAX_RIDS righe per chiave (stato, città, categoria): prima nessun albero, e dopo un riavvio la prima ricerca
// ricostruiva l'indice leggendo tutta la tabella. La ricerca di una chiave è l'intervallo del suo prefisso
static int tree_get(BufferPool* bp, uint32_t root, uint8_t fl, const char* key, RID** r, int* n) {
    *r = NULL;
    *n = 0;
    char tb[24];
    const char* tk = (fl & TREE_ORD) ? tkey_enc(key, tb) : key;
    if (!tk) return 0;                                           // non intero in una colonna intera: nessuna riga
    if (!(fl & TREE_DUPS)) return bpt_lookup(bp, root, tk, r, n, NULL);
    size_t kl = strlen(tk);
    if (kl + 16 > BPT_MAX_KEY) return 0;
    char lo[BPT_MAX_KEY + 1], hi[BPT_MAX_KEY + 1];
    snprintf(lo, sizeof(lo), "%s\x01", tk);
    snprintf(hi, sizeof(hi), "%s" TREE_DUPS_HI, tk);
    RidAcc acc = { NULL, 0, 0, false };
    if (!bpt_range(bp, root, lo, hi, false, rid_acc_cb, &acc) || acc.oom) { free(acc.r); return -1; }
    if (!acc.n) { free(acc.r); return 0; }
    *r = acc.r;
    *n = acc.n;
    return 1;
}

const RidList* mi_lookup(MemIndex* ix, const char* key) {
    SMSlot* s = sm_slot(&ix->map, key, false);
    if (s && s->val >= 0) return &ix->lists[s->val];
    if (!ix->base_root) return NULL;
    RID* r = NULL;
    int n = 0;
    int f = tree_get(ix->bp, ix->base_root, ix->base_fl, key, &r, &n);
    if (f < 0) {                                   // lo statement fallisce; il prossimo ricostruisce l'indice dalla tabella
        tree_mark_bad(ix->base_root);
        heap_damage_note(ix->base_root, "an unreadable on-disk index (rebuilt from the table by the next statement)");
        return NULL;
    }
    if (f == 0) return NULL;
    RidList* out = &g_mi_scratch[g_mi_scratch_next];
    g_mi_scratch_next = (g_mi_scratch_next + 1) % MI_SCRATCH;
    free(out->r);
    *out = (RidList){ r, n, n, false, false, 0 };
    return out;
}

// prima di cambiare la chiave key di un indice pigro: la sua lista dalla base in map (motore in esclusiva)
static bool mi_fault_in(MemIndex* ix, const char* key) {
    if (!ix->base_root) return true;
    SMSlot* s = sm_slot(&ix->map, key, false);
    if (s && s->val >= 0) return true;
    RID* r = NULL;
    int n = 0;
    int f = tree_get(ix->bp, ix->base_root, ix->base_fl, key, &r, &n);
    if (f < 0) {
        tree_mark_bad(ix->base_root);
        heap_damage_note(ix->base_root, "an unreadable on-disk index (rebuilt from the table by the next statement)");
        return false;
    }
    bool ok = mi_add_key(ix, key, (RID){0, 0}) ;                   // crea la voce (con un RID provvisorio)
    if (ok) {
        RidList* l = &ix->lists[sm_slot(&ix->map, key, false)->val];
        l->n = 0;                                                  // via il provvisorio
        ix->nrids--;
        for (int i = 0; i < n && ok; i++) ok = mi_add_key(ix, key, r[i]);
    }
    free(r);
    return ok;
}

// ── vista ordinata dell'indice: scansione per intervallo ──
//  Un indice hash trova solo chiavi uguali. Per "colonna < costante" o BETWEEN serve
//  l'ordine delle chiavi, come in un B+-albero: qui le chiavi distinte vengono ordinate
//  una volta (e di nuovo solo se ne arrivano di nuove) e l'intervallo si trova con una
//  ricerca binaria. I RID trovati vengono poi ordinati per pagina, così ogni pagina
//  della tabella viene letta una volta sola e nell'ordine del file.

static _Thread_local const MemIndex* g_ord_ix;

static int ord_cmp(const void* a, const void* b) {
    int x = *(const int*)a, y = *(const int*)b;
    if (g_ord_ix->okey) { int64_t p = g_ord_ix->okey[x], q = g_ord_ix->okey[y]; return p < q ? -1 : p > q; }
    return strcmp(g_ord_ix->lkeys[x], g_ord_ix->lkeys[y]);
}

// (chiamata con g_mi_lock in scrittura: più letture parallele possono arrivare qui insieme)
static bool mi_ordered(MemIndex* ix, bool numeric) {
    if (ix->ord_ok) return true;
    free(ix->ord);
    free(ix->okey);
    ix->okey = NULL;
    ix->ord = sv_malloc(sizeof(int) * (size_t)(ix->nlists ? ix->nlists : 1));
    if (!ix->ord) return false;
    if (numeric) {
        ix->okey = sv_malloc(sizeof(int64_t) * (size_t)(ix->nlists ? ix->nlists : 1));
        if (!ix->okey) { free(ix->ord); ix->ord = NULL; return false; }
        for (int i = 0; i < ix->nlists; i++) ix->okey[i] = strtoll(ix->lkeys[i], NULL, 10);
    }
    for (int i = 0; i < ix->nlists; i++) ix->ord[i] = i;
    g_ord_ix = ix;
    qsort(ix->ord, (size_t)ix->nlists, sizeof(int), ord_cmp);
    ix->nord = ix->nlists;
    ix->ord_ok = true;
    return true;
}

// confronto fra la chiave della lista li e un estremo dell'intervallo
static int ord_key_cmp(const MemIndex* ix, int li, const EvalVal* b) {
    if (ix->okey) {
        int64_t k = ix->okey[li];
        if (b->is_int) return k < b->inum ? -1 : k > b->inum;
        double d = (double)k;
        return d < b->num ? -1 : d > b->num;
    }
    int c = strcmp(ix->lkeys[li], ev_s(b));
    return c < 0 ? -1 : c > 0;
}

static int rid_cmp(const void* a, const void* b) {
    const RID* x = a; const RID* y = b;
    if (x->page_id != y->page_id) return x->page_id < y->page_id ? -1 : 1;
    return x->slot_id < y->slot_id ? -1 : x->slot_id > y->slot_id;
}

// RID delle righe con chiave in [lo, hi] (estremo NULL = illimitato), in ordine fisico.
// Gli estremi sono sempre inclusi: chi chiama riapplica le condizioni esatte.
static SvRwLock g_mi_lock;
static bool mi_range_locked(MemIndex* ix, bool numeric, const EvalVal* lo, const EvalVal* hi, RID** out, int* nout);

bool mi_range(MemIndex* ix, bool numeric, const EvalVal* lo, const EvalVal* hi, RID** out, int* nout) {
    *out = NULL;
    *nout = 0;
    if (ix->base_root) return false;                            // indice pigro: l'intervallo legge la tabella
    if (!numeric && ix->has_long) return false;                 // testi lunghi: l'ordine delle chiavi non vale
    // la vista ordinata si costruisce al primo uso: con più letture in parallelo, una alla volta
    sv_rw_wr(&g_mi_lock);
    bool ok = mi_range_locked(ix, numeric, lo, hi, out, nout);
    sv_rw_wrunlock(&g_mi_lock);
    return ok;
}

static bool mi_range_locked(MemIndex* ix, bool numeric, const EvalVal* lo, const EvalVal* hi, RID** out, int* nout) {
    if (!mi_ordered(ix, numeric)) return false;
    int a = 0, b = ix->nord;
    if (lo) {                                   // prima chiave >= lo
        while (a < b) { int m = a + (b - a) / 2; if (ord_key_cmp(ix, ix->ord[m], lo) < 0) a = m + 1; else b = m; }
    }
    int end = ix->nord;
    if (hi) {                                   // prima chiave > hi
        int l = a, r = ix->nord;
        while (l < r) { int m = l + (r - l) / 2; if (ord_key_cmp(ix, ix->ord[m], hi) <= 0) l = m + 1; else r = m; }
        end = l;
    }
    size_t n = 0;
    for (int i = a; i < end; i++) n += (size_t)ix->lists[ix->ord[i]].n;
    RID* r = sv_malloc(sizeof(RID) * (n ? n : 1));
    if (!r) return false;
    n = 0;
    for (int i = a; i < end; i++) {
        const RidList* l = &ix->lists[ix->ord[i]];
        memcpy(r + n, l->r, sizeof(RID) * (size_t)l->n);
        n += (size_t)l->n;
    }
    bool sorted = true;                         // chiavi in ordine di inserimento (AUTO_INCREMENT): già in ordine di pagina
    for (size_t i = 1; i < n && sorted; i++) sorted = rid_cmp(&r[i - 1], &r[i]) <= 0;
    if (!sorted) qsort(r, n, sizeof(RID), rid_cmp);
    *out = r;
    *nout = (int)n;
    return true;
}

// la colonna ha un indice (chiave primaria, AUTO_INCREMENT, UNIQUE o CREATE INDEX)?
bool col_is_indexed(const TableSchema* ts, int ci) {
    if (ts->columns[ci].primary_key || ts->columns[ci].auto_increment || ts->columns[ci].unique) return true;
    for (int i = 0; i < ts->num_indexes; i++)          // (SPATIAL: R-tree a parte, spatial_index.c)
        if (ts->indexes[i].fulltext != 2 && !ts->indexes[i].invisible && !strcasecmp(ts->indexes[i].col_name, ts->columns[ci].name)) return true;
    for (int i = 0; i < ts->num_constraints; i++) {
        const Constraint* c = &ts->constraints[i];
        // (le chiavi esterne hanno un indice solo per i controlli di integrità, come in PostgreSQL:
        // per cercare le righe di una colonna di chiave esterna serve CREATE INDEX)
        if (c->kind == CONS_UNIQUE && c->ncols == 1 && c->cols[0] == ci) return true;
    }
    return false;
}

// indice sulle colonne indicate (costruito leggendo la tabella se manca). NULL se manca
// memoria o la lettura è stata annullata.
static MemIndex* mi_get_cols_locked(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int ncols);

// letture in parallelo: la ricerca e la costruzione dell'elenco degli indici sono serializzate;
// un indice costruito è poi solo letto (le scritture hanno il motore in esclusiva)
static SvRwLock g_mi_lock = SV_RWLOCK_INIT;

MemIndex* mi_get_cols(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int ncols) {
    // versione confermata (MVCC): gli indici descrivono le righe attuali, si legge la tabella
    if (heap_snapshot_active(ts->root_page_id)) return NULL;
    // già costruito (il caso di ogni ricerca dopo la prima): col lock in lettura, così le letture in parallelo non
    // si mettono in fila qui a ogni query (prima il lock in scrittura sempre: 16 lettori andavano come uno solo)
    if (ncols == 1 && cols[0] >= 0 && cols[0] < ts->num_columns) {
        sv_rw_rd(&g_mi_lock);
        MemIndex* f = NULL;
        for (MemIndex* ix = g_mem_indexes; ix && !f; ix = ix->next)
            if (!strcasecmp(ix->col, ts->columns[cols[0]].name) && !strcasecmp(ix->table, ts->name) && !strcasecmp(ix->db, db))
                f = ix;
        if (f && f->base_root && tree_is_bad(f->base_root)) f = NULL;   // da rifare: col lock in scrittura
        sv_rw_rdunlock(&g_mi_lock);
        if (f) return f;
    }
    sv_rw_wr(&g_mi_lock);
    MemIndex* ix = mi_get_cols_locked(ctx, db, ts, cols, ncols);
    sv_rw_wrunlock(&g_mi_lock);
    return ix;
}

// nome dell'indice: la colonna, o "a,b" per una chiave composta
static bool mi_name(const TableSchema* ts, const int* cols, int ncols, char* name, size_t cap) {
    if (ncols < 1 || ncols > SV_MAX_KEY_COLS) return false;
    size_t len = 0;
    name[0] = '\0';
    for (int k = 0; k < ncols; k++) {
        if (cols[k] < 0 || cols[k] >= ts->num_columns) return false;
        int w = snprintf(name + len, cap - len, "%s%s", k ? "," : "", ts->columns[cols[k]].name);
        if (w < 0 || (size_t)w >= cap - len) return false;
        len += (size_t)w;
    }
    return true;
}

// indice vuoto, non ancora nella lista
static MemIndex* mi_alloc(ExecCtx* ctx, const char* db, const TableSchema* ts, const int* cols, int ncols, const char* name) {
    MemIndex* ix = sv_calloc(1, sizeof(MemIndex));
    if (!ix) return NULL;
    ix->map.borrowed = true;                       // testi delle chiavi nell'arena dell'indice
    sv_strlcpy(ix->db, sizeof(ix->db), db);
    sv_strlcpy(ix->table, sizeof(ix->table), ts->name);
    sv_strlcpy(ix->col, sizeof(ix->col), name);
    memcpy(ix->cols, cols, sizeof(int) * (size_t)ncols);
    ix->ncols = ncols;
    ix->bp = ctx->bp;
    ix->built_seq = g_ij_seq ? g_ij_seq() : 0;
    ix->pkcol = -1;
    int pk = -1, npk = 0;
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) { npk = ts->constraints[k].ncols; pk = npk == 1 ? ts->constraints[k].cols[0] : -1; }
    if (npk == 1 && pk >= 0 && (ts->columns[pk].type == SV_TYPE_INT || ts->columns[pk].type == SV_TYPE_BIGINT)) ix->pkcol = pk;
    return ix;
}

static MemIndex* mi_get_cols_locked(ExecCtx* ctx, const char* db, TableSchema* ts, const int* cols, int ncols) {
    char name[SV_MAX_NAME_LEN * SV_MAX_KEY_COLS];
    if (!mi_name(ts, cols, ncols, name, sizeof(name))) return NULL;
    for (MemIndex** pp = &g_mem_indexes; *pp; pp = &(*pp)->next) {
        MemIndex* ix = *pp;
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name) || strcasecmp(ix->col, name)) continue;
        if (ix->base_root && tree_is_bad(ix->base_root)) {          // ricostruito qui sotto; liberato più tardi (una
            *pp = ix->next;                                        // lettura in parallelo può ancora usarlo)
            ix->next = g_mi_zombies;
            g_mi_zombies = ix;
            break;
        }
        return ix;
    }
    MemIndex* ix = mi_alloc(ctx, db, ts, cols, ncols, name);
    if (!ix) return NULL;
    int ti = ncols == 1 ? tree_for(ts, cols[0]) : -1;
    if (ti >= 0) {                                              // P1.15: l'albero su disco fa da base, niente lettura
        ix->base_root = ts->tree_root[ti];
        ix->base_fl = ts->tree_ci[ti];                      // (con il segno della piegatura, come mi_to_lazy)
        ix->has_max = ts->tree_hasmax[ti] != 0;
        ix->max_int = ts->tree_max[ti];
        ix->next = g_mem_indexes;
        g_mem_indexes = ix;
        return ix;
    }
    HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
    HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
    bool ok = scan != NULL;
    Tuple* t;
    RID rid;
    while (ok && (t = heap_scan_next(scan, &rid)) != NULL) {
        ok = mi_add_tuple(ix, ts, t, rid);
        tuple_free(t);
    }
    if (scan) heap_scan_close(scan);
    free(hf);
    if (!ok || sv_scan_cancelled() || heap_damage(NULL, 0)) { mi_free(ix); return NULL; }   // incompleto: scartato
    ix->next = g_mem_indexes;
    g_mem_indexes = ix;
    return ix;
}

// P7: gli indici in memoria che la tabella ha già, rifatti durante la sua riscrittura (ALTER) con le colonne del
// nuovo schema e i RID nuovi, e pubblicati dopo lo scambio. Prima la prima lettura dopo un ALTER rileggeva tutta la
// tabella per ricostruire l'indice della chiave primaria (56 ms su 500 000 righe, col motore fermo)
#define MI_REBUILD_MAX 16
struct MiRebuild { int n; MemIndex* ix[MI_REBUILD_MAX]; };

void mi_rebuild_free(MiRebuild* mr) {
    if (!mr) return;
    for (int i = 0; i < mr->n; i++) mi_free(mr->ix[i]);
    free(mr);
}

MiRebuild* mi_rebuild_begin(ExecCtx* ctx, const char* db, const TableSchema* ts, const TableSchema* ns, const int* map) {
    MiRebuild* mr = sv_calloc(1, sizeof(MiRebuild));
    if (!mr) return NULL;
    sv_rw_rd(&g_mi_lock);
    for (MemIndex* ix = g_mem_indexes; ix && mr->n < MI_REBUILD_MAX; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        int nc[SV_MAX_KEY_COLS] = {0};
        bool ok = ix->ncols >= 1 && ix->ncols <= SV_MAX_KEY_COLS;
        for (int k = 0; ok && k < ix->ncols; k++) {            // la colonna vecchia nel nuovo schema (tolta: niente)
            nc[k] = -1;
            for (int j = 0; j < ns->num_columns; j++) if (map[j] == ix->cols[k]) nc[k] = j;
            ok = nc[k] >= 0;
        }
        char name[SV_MAX_NAME_LEN * SV_MAX_KEY_COLS];
        if (!ok || !mi_name(ns, nc, ix->ncols, name, sizeof(name))) continue;
        MemIndex* n = mi_alloc(ctx, db, ns, nc, ix->ncols, name);
        if (n) mr->ix[mr->n++] = n;
    }
    sv_rw_rdunlock(&g_mi_lock);
    if (!mr->n) { free(mr); return NULL; }
    return mr;
}

// una riga nuova: se manca la memoria si rinuncia (il primo uso dopo li ricostruisce come prima)
void mi_rebuild_add(MiRebuild** mr, const TableSchema* ns, const Tuple* nt, RID rid) {
    for (int i = 0; *mr && i < (*mr)->n; i++)
        if (!mi_add_tuple((*mr)->ix[i], ns, nt, rid)) { mi_rebuild_free(*mr); *mr = NULL; }
}

// dopo lo scambio (e mi_invalidate_table): gli indici nella lista; uno già costruito nel frattempo resta quello
void mi_rebuild_publish(MiRebuild* mr) {
    if (!mr) return;
    sv_rw_wr(&g_mi_lock);
    for (int i = 0; i < mr->n; i++) {
        MemIndex* n = mr->ix[i];
        bool dup = false;
        for (MemIndex* ix = g_mem_indexes; ix && !dup; ix = ix->next)
            dup = !strcasecmp(ix->db, n->db) && !strcasecmp(ix->table, n->table) && !strcasecmp(ix->col, n->col);
        if (dup) { mi_free(n); continue; }
        n->built_seq = g_ij_seq ? g_ij_seq() : 0;
        n->next = g_mem_indexes;
        g_mem_indexes = n;
    }
    sv_rw_wrunlock(&g_mi_lock);
    free(mr);
}

// indice di una colonna (solo se la colonna è indicizzata)
MemIndex* mi_get(ExecCtx* ctx, const char* db, TableSchema* ts, int ci) {
    if (ci < 0 || ci >= ts->num_columns || !col_is_indexed(ts, ci)) return NULL;
    return mi_get_cols(ctx, db, ts, &ci, 1);
}

// aggiornamento degli indici già costruiti della tabella
// ── diario degli indici in memoria (ROLLBACK senza ricostruirli) ─────────────────────────────────
// Prima un ROLLBACK (anche di un solo statement fallito) buttava gli indici in memoria delle tabelle toccate e il
// primo statement dopo li ricostruiva leggendo tutta la tabella: BEGIN; INSERT 10 righe; ROLLBACK su una tabella di
// 100 000 righe = 100 000 righe rilette (1 300 rollback/s contro 89 000 di SQLite). Ora ogni chiave aggiunta / tolta
// dentro una transazione va nel diario con la sequenza della modifica di db_api; l'annullamento fa il contrario
// delle voci più recenti del punto a cui si torna. Un indice costruito dopo quel punto (contiene righe annullate
// senza diario) viene scartato come prima; senza memoria per il diario la transazione torna al vecchio modo.
// Una chiave corta (quasi tutte) sta nella voce, senza una malloc per riga; big solo per quelle più lunghe
typedef struct { uint64_t tx, seq; MemIndex* ix; char* big; RID rid; bool add; char small[23]; } IjEnt;
static IjEnt*   g_ij;
static int      g_nij, g_capij;
static uint64_t (*g_ij_tx)(void);        // transazione corrente (0 = nessuna)
#define IJ_MAX_LOST 16
static uint64_t g_ij_lost[IJ_MAX_LOST];  // transazioni con il diario incompleto
static int      g_nij_lost;
static bool     g_ij_lost_all;           // troppe: tutte

void executor_set_tx_source(uint64_t (*seq)(void), uint64_t (*tx)(void)) { g_ij_seq = seq; g_ij_tx = tx; }

static bool ij_lost(uint64_t tx) {
    if (g_ij_lost_all) return true;
    for (int i = 0; i < g_nij_lost; i++) if (g_ij_lost[i] == tx) return true;
    return false;
}

static void ij_mark_lost(uint64_t tx) {
    if (ij_lost(tx)) return;
    if (g_nij_lost < IJ_MAX_LOST) g_ij_lost[g_nij_lost++] = tx;
    else g_ij_lost_all = true;
}

static void ij_note_key(MemIndex* ix, const char* key, RID rid, bool add) {
    uint64_t tx = g_ij_tx ? g_ij_tx() : 0;
    if (!tx || ij_lost(tx)) return;
    if (g_nij == g_capij) {
        int nc = g_capij ? g_capij * 2 : 256;
        IjEnt* g = nc <= (1 << 22) ? sv_try_realloc(g_ij, sizeof(IjEnt) * (size_t)nc) : NULL;
        if (!g) { ij_mark_lost(tx); return; }
        g_ij = g;
        g_capij = nc;
    }
    IjEnt* e = &g_ij[g_nij];
    size_t kl = strlen(key) + 1;
    e->big = NULL;
    if (kl > sizeof(e->small) && !(e->big = sv_try_malloc(kl))) { ij_mark_lost(tx); return; }
    memcpy(e->big ? e->big : e->small, key, kl);
    e->tx = tx;
    e->seq = g_ij_seq ? g_ij_seq() : 0;
    e->ix = ix;
    e->rid = rid;
    e->add = add;
    g_nij++;
}

static void ij_note(MemIndex* ix, const TableSchema* ts, const Tuple* t, RID rid, bool add) {
    if (!g_ij_tx || !g_ij_tx()) return;
    char key[KEY_BUF];
    if (tuple_key(ts, t, ix->cols, ix->ncols, key, sizeof(key))) ij_note_key(ix, key, rid, add);   // NULL: nella chiave non c'è
}

static void ij_forget_index(const MemIndex* ix) {
    for (int i = 0; i < g_nij; i++) if (g_ij[i].ix == ix) g_ij[i].ix = NULL;
}

// voci della transazione tx dopo la sequenza after: via (COMMIT: after = 0; ROLLBACK [TO]: dopo l'annullamento)
void executor_index_journal_drop(uint64_t tx, uint64_t after) {
    int k = 0;
    for (int i = 0; i < g_nij; i++) {
        if (g_ij[i].tx == tx && g_ij[i].seq > after) { free(g_ij[i].big); continue; }
        if (k != i) g_ij[k] = g_ij[i];
        k++;
    }
    g_nij = k;
    if (after == 0) {
        for (int i = 0; i < g_nij_lost; i++) if (g_ij_lost[i] == tx) { g_ij_lost[i] = g_ij_lost[--g_nij_lost]; break; }
        if (g_nij == 0) { g_ij_lost_all = false; g_nij_lost = 0; }
    }
    if (g_nij == 0 && g_capij > 4096) { free(g_ij); g_ij = NULL; g_capij = 0; }
}

// dopo l'annullamento delle modifiche di tx più recenti di after sulla tabella: indici riportati indietro con il
// diario (o scartati se non si può), mappa dello spazio libero da rifare
void executor_index_undo(BufferPool* bp, const char* db, const char* table, uint32_t root_page_id, uint64_t tx, uint64_t after) {
    sp_invalidate_table(db, table);                    // R-tree: rifatto alla prossima ricerca
    fti_invalidate_table(db, table);
    if (ij_lost(tx)) { executor_invalidate_table(bp, db, table, root_page_id); return; }
    mi_free_zombies();
    MemIndex** pp = &g_mem_indexes;
    while (*pp) {                                      // costruiti dopo il punto di ritorno: scartati
        MemIndex* ix = *pp;
        if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table) && ix->built_seq > after) { *pp = ix->next; mi_free(ix); }
        else pp = &ix->next;
    }
    for (int i = g_nij - 1; i >= 0; i--) {
        IjEnt* e = &g_ij[i];
        if (e->tx != tx || e->seq <= after || !e->ix) continue;
        MemIndex* ix = e->ix;
        const char* key = e->big ? e->big : e->small;
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, table)) continue;
        if (e->add) {                                  // chiave aggiunta: via il suo RID
            SMSlot* s = sm_slot(&ix->map, key, false);
            if (!s || s->val < 0) continue;
            RidList* l = &ix->lists[s->val];
            for (int k = 0; k < l->n; k++)
                if (l->r[k].page_id == e->rid.page_id && l->r[k].slot_id == e->rid.slot_id) { rl_remove_at(l, k); ix->nrids--; break; }
        } else if ((ix->base_root && !mi_fault_in(ix, key)) || !mi_add_key(ix, key, e->rid)) {
            executor_invalidate_table(bp, db, table, root_page_id);    // (memoria / albero illeggibile)
            return;
        }
    }
    (void)root_page_id;                                // la mappa dello spazio libero la aggiorna db_api (heap_meta_refresh)
}

void mi_on_insert(const char* db, TableSchema* ts, const Tuple* t, RID rid) {
    sp_on_write(db, ts, NULL, rid, t, rid);
    fti_on_write(db, ts, NULL, rid, t, rid);
    bool lost = false;
    sv_rw_rd(&g_mi_lock);
    for (MemIndex* ix = g_mem_indexes; ix && !lost; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        char key[KEY_BUF];
        if (!tuple_key(ts, t, ix->cols, ix->ncols, key, sizeof(key))) continue;    // NULL: nella chiave non c'è
        if (!mi_add_keyed(ix, ts, t, key, rid)) lost = true;   // memoria esaurita: meglio ricostruire che usarlo incompleto
        else ij_note_key(ix, key, rid, true);
    }
    sv_rw_rdunlock(&g_mi_lock);
    if (lost) mi_invalidate_table(db, ts->name);
}

// UPDATE: negli indici la cui chiave non cambia, con la riga allo stesso posto, niente (prima via e di nuovo dentro,
// in fondo alla lista, per ogni indice a ogni UPDATE). Se cambia la chiave primaria la lista perde l'ordine
void mi_on_update(const char* db, TableSchema* ts, const Tuple* old, const Tuple* nt, RID rid, RID nrid) {
    sp_on_write(db, ts, old, rid, nt, nrid);
    fti_on_write(db, ts, old, rid, nt, nrid);
    bool same_rid = rid.page_id == nrid.page_id && rid.slot_id == nrid.slot_id;
    bool lost = false;
    sv_rw_rd(&g_mi_lock);
    for (MemIndex* ix = g_mem_indexes; ix && !lost; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        if (same_rid) {
            char ko[KEY_BUF], kn[KEY_BUF];
            bool ho = tuple_key(ts, old, ix->cols, ix->ncols, ko, sizeof(ko));
            bool hn = tuple_key(ts, nt, ix->cols, ix->ncols, kn, sizeof(kn));
            if (ho == hn && (!ho || !strcmp(ko, kn))) {
                int64_t po = 0, pn = 0;
                bool hpo = row_pk(ix, ts, old, &po), hpn = row_pk(ix, ts, nt, &pn);
                if (ho && (hpo != hpn || po != pn)) {          // chiave primaria cambiata: l'ordine non vale più
                    if (ix->base_root && !mi_fault_in(ix, kn)) { lost = true; continue; }
                    SMSlot* sl = sm_slot(&ix->map, kn, false);
                    if (sl && sl->val >= 0) ix->lists[sl->val].pk_sorted = false;
                }
                continue;
            }
        }
        mi_remove_tuple(ix, ts, old, rid);
        ij_note(ix, ts, old, rid, false);
        char key[KEY_BUF];
        if (!tuple_key(ts, nt, ix->cols, ix->ncols, key, sizeof(key))) continue;
        if (!mi_add_keyed(ix, ts, nt, key, nrid)) { lost = true; continue; }
        ij_note_key(ix, key, nrid, true);
    }
    sv_rw_rdunlock(&g_mi_lock);
    if (lost) mi_invalidate_table(db, ts->name);
}

void mi_on_delete(const char* db, TableSchema* ts, const Tuple* t, RID rid) {
    sp_on_write(db, ts, t, rid, NULL, rid);
    fti_on_write(db, ts, t, rid, NULL, rid);
    sv_rw_rd(&g_mi_lock);
    for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next) {
        if (strcasecmp(ix->db, db) || strcasecmp(ix->table, ts->name)) continue;
        mi_remove_tuple(ix, ts, t, rid);
        ij_note(ix, ts, t, rid, false);
    }
    sv_rw_rdunlock(&g_mi_lock);
}

// ── alberi su disco (P1.6, passo 1) ─────────────────────────────
// Al checkpoint finale (chiusura) e con CHECKPOINT, ogni indice in memoria di una colonna di una tabella con almeno
// TREE_MIN_ROWS righe viene scritto come B+tree di sola lettura (src/index/bptree.c) e la sua radice va nel catalogo
// (TableSchema.tree_*). Dopo un riavvio una ricerca per chiave legge radice e foglia (2-3 pagine) invece di
// costruire l'indice leggendo tutta la tabella. La prima scrittura sulla tabella azzera i suoi alberi e il motore
// lo registra nel log prima della riga (g_tree_hook); un albero vale solo se la tabella ha ancora la radice, e la
// colonna il tipo e la collation, di quando è stato scritto (ALTER / TRUNCATE riscrivono la tabella). Le pagine
// degli alberi abbandonati si liberano al checkpoint successivo (executor_trees_garbage), o con VACUUM.
#define TREE_MIN_ROWS 64

static void (*g_tree_hook)(void);
void executor_set_tree_hook(void (*hook)(void)) { g_tree_hook = hook; }

static uint32_t* g_tree_garbage;
static int g_ntree_garbage, g_captree_garbage;
static int g_trees_live;                    // tabelle del catalogo con alberi (0: nessun controllo in più)
_Thread_local unsigned g_stmt_gen;   // statement corrente (controllo del catalogo una volta per statement)
static _Thread_local const TableSchema* g_tw_ts;
static _Thread_local unsigned g_tw_gen;

static void tree_garbage_add(uint32_t root) {
    if (!root) return;
    if (g_ntree_garbage == g_captree_garbage) {
        int nc = g_captree_garbage ? g_captree_garbage * 2 : 16;
        uint32_t* nv = sv_try_realloc(g_tree_garbage, sizeof(uint32_t) * (size_t)nc);
        if (!nv) return;                                    // pagine perse fino a un VACUUM
        g_tree_garbage = nv;
        g_captree_garbage = nc;
    }
    g_tree_garbage[g_ntree_garbage++] = root;
}

// P1.15: pagine sciolte del vecchio albero dopo un aggiornamento copy-on-write (tree_apply_lazy): le altre passano
// all'albero nuovo, queste nessuno le usa più. Si liberano come le radici qui sopra, dopo il salvataggio del catalogo
static uint32_t* g_page_garbage;
static int g_npage_garbage, g_cappage_garbage;

static void page_garbage_add(const uint32_t* pages, int n) {
    if (n <= 0) return;
    if (g_npage_garbage > INT_MAX - n) return;
    if (g_npage_garbage + n > g_cappage_garbage) {
        int nc = g_cappage_garbage ? g_cappage_garbage : 64;
        while (nc < g_npage_garbage + n) nc = nc > INT_MAX / 2 ? g_npage_garbage + n : nc * 2;
        uint32_t* nv = sv_try_realloc(g_page_garbage, sizeof(uint32_t) * (size_t)nc);
        if (!nv) return;                                    // pagine perse fino a un VACUUM
        g_page_garbage = nv;
        g_cappage_garbage = nc;
    }
    memcpy(g_page_garbage + g_npage_garbage, pages, sizeof(uint32_t) * (size_t)n);
    g_npage_garbage += n;
}

// la lista passa a chi chiama (malloc'd, può essere NULL con 0): da liberare dopo un salvataggio del catalogo
int executor_trees_garbage_pages(uint32_t** pages) {
    int n = g_npage_garbage;
    *pages = g_page_garbage;
    g_page_garbage = NULL;
    g_npage_garbage = g_cappage_garbage = 0;
    return n;
}

// la radice è un albero abbandonato che solo l'indice ix usa come base: le sue pagine si possono dividere fra
// l'albero nuovo e la lista qui sopra (tree_garbage_remove: le radici abbandonate lo libererebbero tutto)
static bool tree_garbage_holds(uint32_t root, const MemIndex* ix) {
    bool found = false;
    for (int i = 0; i < g_ntree_garbage && !found; i++) found = g_tree_garbage[i] == root;
    for (MemIndex* o = g_mem_indexes; o && found; o = o->next) if (o != ix && o->base_root == root) found = false;
    return found;
}
static void tree_garbage_remove(uint32_t root) {
    int k = 0;
    for (int i = 0; i < g_ntree_garbage; i++) if (g_tree_garbage[i] != root) g_tree_garbage[k++] = g_tree_garbage[i];
    g_ntree_garbage = k;
}

static void trees_drop(TableSchema* ts) {
    if (!ts || !ts->ntrees) return;
    for (int i = 0; i < ts->ntrees; i++) tree_garbage_add(ts->tree_root[i]);
    ts->ntrees = 0;
    if (g_trees_live > 0) g_trees_live--;
}

// radici degli alberi abbandonati (la lista passa a chi chiama, da liberare dopo un salvataggio del catalogo).
// Quelle ancora base di un indice pigro in memoria (P1.15) restano in lista: le sue pagine servono ancora
int executor_trees_garbage(uint32_t** roots) {
    uint32_t* out = sv_try_malloc(sizeof(uint32_t) * (size_t)(g_ntree_garbage ? g_ntree_garbage : 1));
    if (!out) { *roots = NULL; return 0; }
    int n = 0, k = 0;
    for (int i = 0; i < g_ntree_garbage; i++) {
        bool used = false;
        for (MemIndex* ix = g_mem_indexes; ix && !used; ix = ix->next) used = ix->base_root == g_tree_garbage[i];
        if (used) g_tree_garbage[k++] = g_tree_garbage[i];
        else out[n++] = g_tree_garbage[i];
    }
    g_ntree_garbage = k;
    *roots = out;
    return n;
}

// basi degli indici pigri in memoria (VACUUM non deve liberarne le pagine): n radici in *roots (malloc'd)
int executor_lazy_roots(uint32_t** roots) {
    int n = 0;
    for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next) if (ix->base_root) n++;
    *roots = sv_try_malloc(sizeof(uint32_t) * (size_t)(n ? n : 1));
    if (!*roots) return 0;
    n = 0;
    for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next) if (ix->base_root) (*roots)[n++] = ix->base_root;
    return n;
}

// indice pigro -> completo: le chiavi della base che non sono in map (P1.15). false = albero illeggibile o memoria
static bool lazy_fill_cb(void* ctx, const char* key, const RID* rids, int n) {
    MemIndex* ix = ctx;
    char kb[BPT_MAX_KEY + 1], db[32];
    if (ix->base_fl & TREE_DUPS) {                           // via il suffisso della riga
        const char* cut = strchr(key, '\x01');
        size_t l = cut ? (size_t)(cut - key) : strlen(key);
        memcpy(kb, key, l);
        kb[l] = '\0';
        key = kb;
    }
    if (ix->base_fl & TREE_ORD) { tkey_dec(key, db, sizeof(db)); key = db; }
    SMSlot* s = sm_slot(&ix->map, key, false);
    if (s && s->val >= 0) return true;                       // cambiata da allora: vale quella in memoria
    for (int i = 0; i < n; i++) if (!mi_add_key(ix, key, rids[i])) return false;
    return true;
}
static bool mi_materialize(MemIndex* ix) {
    if (!ix->base_root) return true;
    if (!bpt_iterate(ix->bp, ix->base_root, lazy_fill_cb, ix)) return false;
    ix->base_root = 0;
    return true;
}

void executor_trees_drop_all(Catalog* c) {
    for (int d = 0; c && d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++) trees_drop(c->databases[d].tables[t]);
    g_trees_live = 0;
}

void executor_trees_count(Catalog* c) {
    g_trees_live = 0;
    for (int d = 0; c && d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++) if (c->databases[d].tables[t]->ntrees) g_trees_live++;
}

// prima di registrare una modifica della tabella: i suoi alberi non valgono più
static bool mi_exists(const char* db, const char* table, const char* col);

// prima di abbandonare gli alberi di una tabella: un indice in memoria "pigro" per ognuno che ancora non ce l'ha
// (base = l'albero, in memoria solo le chiavi cambiate). Senza, la prima scrittura dopo un riavvio faceva costruire
// ogni altro indice della tabella leggendola tutta (P1.15: 1 678 pagine per 3 scritture e 5 ricerche su 20 000
// righe). Le pagine dell'albero restano finché un indice le usa (executor_trees_garbage)
static void trees_adopt_in(ExecCtx* ctx, const char* db, TableSchema* ts) {
    for (int i = 0; i < ts->ntrees; i++) {
        int col = ts->tree_col[i];
        if (col < 0 || col >= ts->num_columns || tree_for(ts, col) < 0) continue;
        if (mi_exists(db, ts->name, ts->columns[col].name)) continue;
        (void)mi_get_cols(ctx, db, ts, &col, 1);                // pigro: nessuna lettura della tabella
    }
}
static void trees_adopt(ExecCtx* ctx, TableSchema* ts) {
    Database* db = catalog_current_db(ctx->catalog);
    if (db) trees_adopt_in(ctx, db->name, ts);
}

// (P1.24) dopo il recupero: gli alberi di base (quelli del checkpoint) tornano indici pigri della tabella ts, poi
// le righe toccate da allora: via la versione del checkpoint (old), dentro quella di adesso. Le radici vanno tra
// quelle abbandonate, che restano finché un indice le usa (come alla prima scrittura dopo un riavvio)
void executor_trees_readopt(ExecCtx* ctx, const char* db, TableSchema* ts, const TableSchema* base,
                            const WalTouched* t, int n) {
    ts->ntrees = base->ntrees;
    memcpy(ts->tree_col, base->tree_col, sizeof(ts->tree_col));
    memcpy(ts->tree_type, base->tree_type, sizeof(ts->tree_type));
    memcpy(ts->tree_ci, base->tree_ci, sizeof(ts->tree_ci));
    memcpy(ts->tree_root, base->tree_root, sizeof(ts->tree_root));
    memcpy(ts->tree_tabroot, base->tree_tabroot, sizeof(ts->tree_tabroot));
    memcpy(ts->tree_max, base->tree_max, sizeof(ts->tree_max));
    memcpy(ts->tree_hasmax, base->tree_hasmax, sizeof(ts->tree_hasmax));
    g_trees_live++;
    trees_adopt_in(ctx, db, ts);
    trees_drop(ts);
    HeapFile* hf = heap_open_read(ctx->bp, ts->root_page_id, ts->num_pages);
    if (!hf) { mi_invalidate_table(db, ts->name); return; }
    for (int i = 0; i < n; i++) {
        RID rid = { t[i].page, t[i].slot };
        if (t[i].old) {
            Tuple* o = tuple_deserialize(t[i].old, t[i].olen, ts);
            if (!o) { mi_invalidate_table(db, ts->name); break; }
            mi_on_delete(db, ts, o, rid);
            tuple_free(o);
        }
        Tuple* now = heap_get(hf, rid, ts);
        if (now) { mi_on_insert(db, ts, now, rid); tuple_free(now); }
    }
    free(hf);
}

// P1.24: dopo un arresto anomalo il recupero rimette gli alberi di una tabella invece di perderli. Il primo cambiamento
// di una tabella con alberi scrive un segno (LOG_OWNER, pagina 0, dati = radice della tabella); prima di ogni riga su
// una pagina di una tabella segnata, se la pagina non ha ancora un LSN dopo il segno, un annuncio (LOG_OWNER, pagina,
// radice): così il recupero sa quali righe sono cambiate da quando gli alberi sono stati scritti (wal_recovery_trees)
#define OWN_MAX 256
static struct { uint32_t root; int64_t lsn; } g_own[OWN_MAX];
static atomic_int g_nown;       // cresce solo col motore in esclusiva; le corsie leggono (acquire)

// dati del segno: [radice][radici degli alberi lasciati]: il recupero li confronta col catalogo su disco, che può
// essere più nuovo del segno (corrente saltata tra il salvataggio del catalogo e l'accorciamento del log)
static void owner_mark(ExecCtx* ctx, uint32_t root, const uint32_t* tr, int nt) {
    int n = atomic_load_explicit(&g_nown, memory_order_relaxed);
    if (!ctx->wal || !root || n >= OWN_MAX) return;        // pieno: la tabella riparte senza alberi, come prima
    for (int i = 0; i < n; i++) if (g_own[i].root == root) return;
    uint32_t d[1 + SV_MAX_TREES] = { root };
    memcpy(d + 1, tr, sizeof(uint32_t) * (size_t)nt);
    int64_t lsn;
    if (wal_write_at(ctx->wal, LOG_OWNER, 0, 0, (SVRID){ 0, 0 }, (const uint8_t*)d, (uint32_t)(4 * (1 + nt)), NULL, 0, &lsn) != SV_OK) return;
    g_own[n].root = root;
    g_own[n].lsn = lsn;
    atomic_store_explicit(&g_nown, n + 1, memory_order_release);
}

void owner_announce(ExecCtx* ctx, uint32_t root, uint32_t page) {
    int n = atomic_load_explicit(&g_nown, memory_order_acquire);
    for (int i = 0; i < n; i++) {
        if (g_own[i].root != root) continue;
        if (bp_page_lsn(ctx->bp, page) < g_own[i].lsn)
            (void)wal_write(ctx->wal, LOG_OWNER, 0, page, (SVRID){ page, 0 }, (const uint8_t*)&root, 4, NULL, 0);
        return;
    }
}

// checkpoint: gli alberi appena scritti valgono da qui, i segni di prima no
void executor_owner_reset(void) { atomic_store_explicit(&g_nown, 0, memory_order_release); }

void trees_on_write(ExecCtx* ctx, TableSchema* ts) {
    bool any = false;
    uint32_t tr[SV_MAX_TREES];
    int nt = 0;
    if (ts->ntrees) { nt = ts->ntrees; memcpy(tr, ts->tree_root, sizeof(uint32_t) * (size_t)nt); trees_adopt(ctx, ts); trees_drop(ts); any = true; }
    // (corsia: la tabella del catalogo non ha alberi, verificato sotto il lock; nessuno li crea mentre scorre)
    if (!g_lane && g_trees_live > 0 && (g_tw_ts != ts || g_tw_gen != g_stmt_gen)) {      // ts copia di lavoro: quella del catalogo
        g_tw_ts = ts;
        g_tw_gen = g_stmt_gen;
        Database* db = catalog_current_db(ctx->catalog);
        TableSchema* c = db ? catalog_get_table(ctx->catalog, db->name, ts->name) : NULL;
        if (c && c != ts && c->ntrees) {
            if (!nt) { nt = c->ntrees; memcpy(tr, c->tree_root, sizeof(uint32_t) * (size_t)nt); }
            trees_adopt(ctx, c); trees_drop(c); any = true;
        }
    }
    if (any) owner_mark(ctx, ts->root_page_id, tr, nt);
    if (any && g_tree_hook) g_tree_hook();
}

// segno della piegatura delle chiavi in un albero su disco: 0 = testo così com'è, 2 = minuscolo UTF-8 (u8case.h).
// Gli alberi delle versioni precedenti hanno 1 (minuscolo solo ASCII): non coincide più e si ricostruiscono
static uint8_t tree_ci_mark(const TableSchema* ts, int col) { return col_is_ci(ts, col) ? 2 : 0; }

// albero valido della colonna (-1 = nessuno)
int tree_for(const TableSchema* ts, int col) {
    for (int i = 0; i < ts->ntrees; i++)
        if (ts->tree_col[i] == col && ts->tree_root[i] && ts->tree_tabroot[i] == ts->root_page_id && !tree_is_bad(ts->tree_root[i]) &&
            ts->tree_type[i] == (uint8_t)ts->columns[col].type && (ts->tree_ci[i] & ~(TREE_ORD | TREE_DUPS | TREE_TXT)) == tree_ci_mark(ts, col)) return i;
    return -1;
}

// P1.18: un indice di una colonna già costruito, senza costruirlo (lettura della versione confermata: un indice
// costruito da lì descriverebbe righe che non ci sono e resterebbe in memoria)
MemIndex* mi_peek(const char* db, const char* table, const char* col) {
    sv_rw_rd(&g_mi_lock);
    MemIndex* f = NULL;
    for (MemIndex* ix = g_mem_indexes; ix && !f; ix = ix->next)
        if (!strcasecmp(ix->db, db) && !strcasecmp(ix->table, table) && !strcasecmp(ix->col, col)) f = ix;
    sv_rw_rdunlock(&g_mi_lock);
    return f;
}

static bool mi_exists(const char* db, const char* table, const char* col) {
    sv_rw_rd(&g_mi_lock);
    bool f = false;
    for (MemIndex* ix = g_mem_indexes; ix && !f; ix = ix->next)
        f = !strcasecmp(ix->db, db) && !strcasecmp(ix->table, table) && !strcasecmp(ix->col, col);
    sv_rw_rdunlock(&g_mi_lock);
    return f;
}

// ricerca nell'albero su disco della colonna, se c'è e l'indice in memoria non è già costruito: 1 trovata / 0 assente
// (*r malloc'd), -1 = nessun albero utilizzabile (si usa l'indice in memoria)
int tree_probe(ExecCtx* x, const char* db, TableSchema* ts, int col, const char* key, RID** r, int* n) {
    *r = NULL;
    *n = 0;
    int ti = tree_for(ts, col);
    if (ti < 0 || mi_exists(db, ts->name, ts->columns[col].name)) return -1;
    if (heap_snapshot_active(ts->root_page_id)) return -1;
    int f = tree_get(x->bp, ts->tree_root[ti], ts->tree_ci[ti], key, r, n);
    if (f < 0) tree_mark_bad(ts->tree_root[ti]);               // illeggibile: da qui l'indice si costruisce dalla tabella
    return f < 0 ? -1 : f;
}

typedef struct { const char* key; int list; } TreeKey;
static int rid_order(const void* a, const void* b) {
    const RID* x = a; const RID* y = b;
    if (x->page_id != y->page_id) return x->page_id < y->page_id ? -1 : 1;
    return x->slot_id < y->slot_id ? -1 : x->slot_id > y->slot_id;
}
// P1.15: albero con una voce per riga (TREE_DUPS) dalle chiavi già ordinate tk: "chiave\x01pppppppps ssss" in ordine
static int tree_build_dups(BufferPool* bp, const TreeKey* tk, int n, MemIndex* ix, uint64_t lsn, uint32_t* root, bool* dups) {
    size_t total = 0, bytes = 0;
    for (int i = 0; i < n; i++) {
        size_t kl = strlen(tk[i].key);
        if (kl + 13 > BPT_MAX_KEY) return SV_FULL;                // chiave lunga: niente albero
        for (size_t j = 0; j < kl; j++) if ((unsigned char)tk[i].key[j] < 0x02) return SV_FULL;   // il separatore non sarebbe univoco
        total += (size_t)ix->lists[tk[i].list].n;
        bytes += (size_t)ix->lists[tk[i].list].n * (kl + 14);
    }
    if (!total || total > (size_t)INT_MAX) return SV_FULL;
    char* kbuf = sv_try_malloc(bytes);
    BptEntry* e = sv_try_malloc(sizeof(BptEntry) * total);
    RID* rbuf = sv_try_malloc(sizeof(RID) * total);
    if (!kbuf || !e || !rbuf) { free(kbuf); free(e); free(rbuf); return SV_FULL; }
    size_t m = 0, o = 0;
    for (int i = 0; i < n; i++) {
        const RidList* l = &ix->lists[tk[i].list];
        RID* rs = rbuf + m;
        memcpy(rs, l->r, sizeof(RID) * (size_t)l->n);
        qsort(rs, (size_t)l->n, sizeof(RID), rid_order);
        for (int k = 0; k < l->n; k++) {
            int w = snprintf(kbuf + o, bytes - o, "%s\x01%08x%04x", tk[i].key, rs[k].page_id, (unsigned)rs[k].slot_id);
            e[m] = (BptEntry){ kbuf + o, &rs[k], 1 };
            o += (size_t)w + 1;
            m++;
        }
    }
    int rc = bpt_build(bp, e, (int)m, lsn, root, NULL);
    free(kbuf);
    free(e);
    free(rbuf);
    if (rc == SV_OK) *dups = true;
    return rc;
}
static int treekey_cmp(const void* a, const void* b) { return strcmp(((const TreeKey*)a)->key, ((const TreeKey*)b)->key); }

// stima veloce (O(indici)): tabella hash, liste, arena delle chiavi, RID
size_t executor_index_bytes(void) {
    size_t b = 0;
    for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next)
        b += sizeof(MemIndex) + ix->map.cap * sizeof(SMSlot) + (size_t)ix->caplists * (sizeof(RidList) + sizeof(char*)) + ix->arena.bytes +
             (size_t)(ix->nrids > 0 ? ix->nrids : 0) * sizeof(RID) + (size_t)ix->nord * 12;
    return b;
}

// P1.15: dopo aver scritto l'albero di un indice completo, l'indice torna pigro con l'albero come base: in memoria
// restano solo le chiavi cambiate da qui (prima un indice costruito o caricato col server acceso restava tutto in
// memoria fino alla chiusura: 5 milioni di righe, 1,6 GB). Col motore in esclusiva, senza transazioni aperte
static void mi_to_lazy(MemIndex* ix, uint32_t root, uint8_t fl) {
    sm_free(&ix->map);
    ix->map.borrowed = true;
    for (int i = 0; i < ix->nlists; i++) if (!ix->lists[i].inl) free(ix->lists[i].r);
    karena_free(&ix->arena);
    free(ix->lists);
    free(ix->lkeys);
    free(ix->ord);
    free(ix->okey);
    ix->lists = NULL;
    ix->lkeys = NULL;
    ix->ord = NULL;
    ix->okey = NULL;
    ix->nlists = ix->caplists = ix->nord = 0;
    ix->nrids = 0;
    ix->ord_ok = false;
    ix->has_long = false;
    ix->base_root = root;
    ix->base_fl = fl;
}

// scrive gli alberi degli indici in memoria che non ne hanno uno valido (nessuna transazione aperta: gli indici
// descrivono le righe confermate). Ritorna gli alberi scritti. shrink_over > 0: solo se gli indici in memoria
// superano tanti byte, e gli indici scritti tornano pigri (la memoria scende alle sole modifiche)
// ── albero di una colonna dalla tabella, con memoria limitata (P1.21) ──
// Prima la chiusura costruiva l'indice in memoria leggendo tutta la tabella e poi ne scriveva l'albero: dopo l'import
// di 5 milioni di righe +1,1 GB alla chiusura. Qui: coppie (chiave dell'albero, RID) in blocchi da 32 MB ordinati,
// scritti in file temporanei quando non basta un blocco, poi fusi in ordine e passati al costruttore in streaming.
// Una chiave con più di BPT_MAX_RIDS righe: si rifà la fusione con una voce per riga (TREE_DUPS)
#define TS_BLOCK_BYTES (32u << 20)
static size_t g_ts_block = TS_BLOCK_BYTES;
void executor_set_tree_sort_block(size_t bytes) { g_ts_block = bytes ? bytes : TS_BLOCK_BYTES; }   // (test: tanti run)
typedef struct { uint8_t* b; size_t n, cap; uint32_t* off; size_t noff, capoff; } TsBlock;
typedef struct { FILE* f; long long left, count; uint16_t kl; char key[BPT_MAX_KEY + 1]; RID rid; bool have; } TsRun;
static const uint8_t* g_ts_base;            // (qsort senza contesto: un blocco alla volta, motore in esclusiva)
static int ts_cmp(const void* a, const void* b) {
    const uint8_t* x = g_ts_base + *(const uint32_t*)a;
    const uint8_t* y = g_ts_base + *(const uint32_t*)b;
    uint16_t xl, yl;
    memcpy(&xl, x, 2); memcpy(&yl, y, 2);
    int c = memcmp(x + 2, y + 2, xl < yl ? xl : yl);
    if (c) return c;
    if (xl != yl) return xl < yl ? -1 : 1;
    uint32_t xp, yp; uint16_t xs, ys;
    memcpy(&xp, x + 2 + xl, 4); memcpy(&yp, y + 2 + yl, 4);
    if (xp != yp) return xp < yp ? -1 : 1;
    memcpy(&xs, x + 6 + xl, 2); memcpy(&ys, y + 6 + yl, 2);
    return xs < ys ? -1 : xs > ys;
}
static bool ts_add(TsBlock* k, const char* key, size_t kl, RID r) {
    size_t need = 2 + kl + 6;
    if (k->n + need > k->cap) {
        size_t nc = k->cap ? k->cap * 2 : (1u << 20);
        while (nc < k->n + need) nc *= 2;
        uint8_t* nb = sv_try_realloc(k->b, nc);
        if (!nb) return false;
        k->b = nb; k->cap = nc;
    }
    if (k->noff == k->capoff) {
        size_t nc = k->capoff ? k->capoff * 2 : 4096;
        uint32_t* no = sv_try_realloc(k->off, sizeof(uint32_t) * nc);
        if (!no) return false;
        k->off = no; k->capoff = nc;
    }
    k->off[k->noff++] = (uint32_t)k->n;
    uint16_t l16 = (uint16_t)kl;
    memcpy(k->b + k->n, &l16, 2);
    memcpy(k->b + k->n + 2, key, kl);
    memcpy(k->b + k->n + 2 + kl, &r.page_id, 4);
    memcpy(k->b + k->n + 6 + kl, &r.slot_id, 2);
    k->n += need;
    return true;
}
static void ts_sort(TsBlock* k) { g_ts_base = k->b; qsort(k->off, k->noff, sizeof(uint32_t), ts_cmp); }
static bool ts_spill(TsBlock* k, TsRun** runs, int* nruns) {
    ts_sort(k);
    FILE* f = tmpfile();
    if (!f) return false;
    for (size_t i = 0; i < k->noff; i++) {
        const uint8_t* x = k->b + k->off[i];
        uint16_t kl;
        memcpy(&kl, x, 2);
        if (fwrite(x, 1, (size_t)kl + 8, f) != (size_t)kl + 8) { fclose(f); return false; }
    }
    if (fflush(f) != 0) { fclose(f); return false; }
    TsRun* nr = sv_try_realloc(*runs, sizeof(TsRun) * (size_t)(*nruns + 1));
    if (!nr) { fclose(f); return false; }
    *runs = nr;
    memset(&nr[*nruns], 0, sizeof(TsRun));
    nr[*nruns].f = f;
    nr[*nruns].count = (long long)k->noff;
    (*nruns)++;
    k->n = k->noff = 0;
    return true;
}
static bool run_next(TsRun* r) {
    r->have = false;
    if (r->left <= 0) return true;
    uint8_t rb[6];
    if (fread(&r->kl, 1, 2, r->f) != 2 || r->kl > BPT_MAX_KEY || fread(r->key, 1, r->kl, r->f) != r->kl || fread(rb, 1, 6, r->f) != 6) return false;
    r->key[r->kl] = '\0';
    memcpy(&r->rid.page_id, rb, 4);
    memcpy(&r->rid.slot_id, rb + 4, 2);
    r->left--;
    r->have = true;
    return true;
}
// una passata della fusione verso il costruttore: dups = una voce per riga
static int ts_merge(BufferPool* bp, uint64_t lsn, TsBlock* mem, TsRun* runs, int nruns, bool dups, uint32_t* root) {
    for (int i = 0; i < nruns; i++) if (fseek(runs[i].f, 0, SEEK_SET) != 0) return SV_ERR;   // (seconda passata: da capo)
    BptBuilder* bb = bpt_builder_new(bp, lsn);
    if (!bb) return SV_ERR;
    RID* list = NULL;
    int nl = 0, capl = 0, rc = SV_OK;
    char cur[BPT_MAX_KEY + 1] = "", dk[BPT_MAX_KEY + 16];
    bool have_cur = false;
    size_t mi = 0;
    for (int i = 0; i < nruns; i++) {                     // primo record di ogni run
        runs[i].left = runs[i].count;
        if (!run_next(&runs[i])) { bpt_builder_abort(bb); return SV_ERR; }
    }
    for (;;) {
        // il più piccolo fra il blocco in memoria e i run
        const char* bk = NULL; size_t bkl = 0; RID br = {0, 0}; int from = -2;
        if (mem && mi < mem->noff) {
            const uint8_t* x = mem->b + mem->off[mi];
            uint16_t kl; memcpy(&kl, x, 2);
            bk = (const char*)x + 2; bkl = kl;
            memcpy(&br.page_id, x + 2 + kl, 4); memcpy(&br.slot_id, x + 6 + kl, 2);
            from = -1;
        }
        for (int i = 0; i < nruns; i++) {
            if (!runs[i].have) continue;
            int c = 1;
            if (bk) {
                c = memcmp(runs[i].key, bk, runs[i].kl < bkl ? runs[i].kl : bkl);
                if (!c) c = runs[i].kl < bkl ? -1 : runs[i].kl > bkl;
                if (!c) c = runs[i].rid.page_id != br.page_id ? (runs[i].rid.page_id < br.page_id ? -1 : 1)
                                                               : (runs[i].rid.slot_id < br.slot_id ? -1 : runs[i].rid.slot_id > br.slot_id);
            }
            if (!bk || c < 0) { bk = runs[i].key; bkl = runs[i].kl; br = runs[i].rid; from = i; }
        }
        bool end = from == -2;
        // chiave nuova (o fine): la lista della chiave corrente va all'albero
        if (!dups && have_cur && (end || bkl != strlen(cur) || memcmp(bk, cur, bkl))) {
            rc = bpt_builder_add(bb, cur, list, nl);
            nl = 0;
            if (rc != SV_OK) break;
        }
        if (end) break;
        if (dups) {
            int w = snprintf(dk, sizeof(dk), "%.*s\x01%08x%04x", (int)bkl, bk, br.page_id, (unsigned)br.slot_id);
            if (w < 0 || (size_t)w >= sizeof(dk) || (rc = bpt_builder_add(bb, dk, &br, 1)) != SV_OK) { if (rc == SV_OK) rc = SV_FULL; break; }
        } else {
            if (!have_cur || bkl != strlen(cur) || memcmp(bk, cur, bkl)) { memcpy(cur, bk, bkl); cur[bkl] = '\0'; have_cur = true; }
            if (nl == capl) {
                int nc = capl ? capl * 2 : 64;
                RID* nv = sv_try_realloc(list, sizeof(RID) * (size_t)nc);
                if (!nv) { rc = SV_ERR; break; }
                list = nv; capl = nc;
            }
            list[nl++] = br;
            if (nl > BPT_MAX_RIDS) { rc = SV_FULL; break; }      // troppe righe per una chiave: una voce per riga
        }
        if (from == -1) mi++;
        else if (!run_next(&runs[from])) { rc = SV_ERR; break; }
    }
    free(list);
    if (rc != SV_OK) { bpt_builder_abort(bb); return rc; }
    return bpt_builder_finish(bb, root, NULL);
}

// P1.15: una chiave di testo nell'ordine dei byte è nell'ordine di ORDER BY? Senza piegatura sempre (strcmp, come key_cmp);
// piegata (_ci) solo se è UTF-8 ben formato: allora strcmp sulle chiavi piegate = u8_ci_cmp sui valori (u8case.h:
// un byte fuori posto conta come "grezzo", dopo ogni carattere, mentre nei byte può venire prima)
bool tkey_txt_ok(const char* k, bool ci) {
    if (!ci) return true;
    const unsigned char* p = (const unsigned char*)k;
    while (*p) {
        int n = *p < 0x80 ? 0 : *p >= 0xC2 && *p <= 0xDF ? 1 : *p >= 0xE0 && *p <= 0xEF ? 2 : *p >= 0xF0 && *p <= 0xF4 ? 3 : -1;
        if (n < 0) return false;
        p++;
        for (int j = 0; j < n; j++, p++) if ((*p & 0xC0) != 0x80) return false;
    }
    return true;
}
// colonne con chiavi di testo nell'ordine dei byte (DATE e DATETIME compresi: testo anche per key_cmp)
static bool tkey_txt_col(const TableSchema* ts, int col) { return is_text_type(ts->columns[col].type); }

// albero della colonna col di ts letto dalla tabella. SV_OK: *root, *fl (TREE_ORD / TREE_DUPS), massimo intero;
// SV_FULL: niente albero (chiave lunga, NULL soltanto...); SV_ERR: lettura o memoria
static int tree_from_table(ExecCtx* ctx, TableSchema* ts, int col, uint64_t lsn, uint32_t* root, uint8_t* fl, bool* hasmax, int64_t* maxv) {
    *root = 0; *fl = 0; *hasmax = false; *maxv = 0;
    DataType ty = ts->columns[col].type;
    bool ordk = (ty == SV_TYPE_INT || ty == SV_TYPE_BIGINT) && !col_is_ci(ts, col);
    bool txtk = tkey_txt_col(ts, col), ci = col_is_ci(ts, col);
    HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
    HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
    if (!scan) { free(hf); return SV_ERR; }
    TsBlock k = {0};
    TsRun* runs = NULL;
    int nruns = 0, rc = SV_OK;
    bool nodups = false;                                   // una chiave con un byte < 2: niente forma con una voce per riga
    Tuple* t;
    RID rid;
    char key[KEY_BUF], enc[17];
    while (rc == SV_OK && (t = heap_scan_next(scan, &rid)) != NULL) {
        bool kk = tuple_key(ts, t, &col, 1, key, sizeof(key));
        if (kk && (ty == SV_TYPE_INT || ty == SV_TYPE_BIGINT) && !t->values[col].is_null) {
            int64_t x = ty == SV_TYPE_INT ? t->values[col].int_val : t->values[col].bigint_val;
            if (!*hasmax || x > *maxv) *maxv = x;
            *hasmax = true;
        }
        tuple_free(t);
        if (!kk) continue;                                 // NULL: non nell'indice
        if (strchr(key, '\x1e')) { rc = SV_FULL; break; }  // chiave in forma lunga: l'ordine non vale (come prima)
        const char* kt = key;
        if (ordk && !(kt = tkey_enc(key, enc))) continue;
        size_t kl = strlen(kt);
        if (kl > BPT_MAX_KEY) { rc = SV_FULL; break; }
        for (size_t j = 0; j < kl && !nodups; j++) if ((unsigned char)kt[j] < 0x02) nodups = true;
        if (txtk && !tkey_txt_ok(kt, ci)) txtk = false;
        if (k.n + kl + 8 > g_ts_block && k.noff && !ts_spill(&k, &runs, &nruns)) rc = SV_ERR;
        if (rc == SV_OK && !ts_add(&k, kt, kl, rid)) rc = SV_ERR;
    }
    heap_scan_close(scan);
    free(hf);
    if (rc == SV_OK && sv_scan_cancelled()) rc = SV_ERR;
    if (rc == SV_OK) {
        ts_sort(&k);
        rc = ts_merge(ctx->bp, lsn, &k, runs, nruns, false, root);
        if (rc == SV_FULL && !nodups) {                    // una chiave con troppe righe: una voce per riga
            rc = ts_merge(ctx->bp, lsn, &k, runs, nruns, true, root);
            if (rc == SV_OK) *fl |= TREE_DUPS;
        }
    }
    if (rc == SV_OK && ordk) *fl |= TREE_ORD;
    if (rc == SV_OK && txtk) *fl |= TREE_TXT;
    for (int i = 0; i < nruns; i++) fclose(runs[i].f);
    free(runs);
    free(k.b);
    free(k.off);
    return rc;
}

// ── albero nuovo di un indice pigro: albero base + modifiche in memoria, fusi in streaming (P1.21) ──
// Prima l'indice si materializzava per intero (mi_materialize: dopo un import di 1,8 M righe +224 MB alla chiusura)
typedef struct { const char* tk; int list; } OvKey;
typedef struct {
    BptBuilder* bb;
    MemIndex*   ix;
    OvKey*      ov;
    int         nov, oi, rc;
    bool        dups;
    char        skip[BPT_MAX_KEY + 1];      // chiave della base sostituita dalle modifiche (dups: le sue voci si saltano)
    RID*        tmp;
    int         captmp;
} LazyMerge;
static int ovkey_cmp(const void* a, const void* b) { return strcmp(((const OvKey*)a)->tk, ((const OvKey*)b)->tk); }
static void lm_list(LazyMerge* m, const char* tk, const RidList* l) {
    if (m->rc != SV_OK || l->n <= 0) return;
    if (!m->dups) { m->rc = bpt_builder_add(m->bb, tk, l->r, l->n); return; }
    if (l->n > m->captmp) {
        RID* nv = sv_try_realloc(m->tmp, sizeof(RID) * (size_t)l->n);
        if (!nv) { m->rc = SV_ERR; return; }
        m->tmp = nv;
        m->captmp = l->n;
    }
    memcpy(m->tmp, l->r, sizeof(RID) * (size_t)l->n);
    qsort(m->tmp, (size_t)l->n, sizeof(RID), rid_order);
    char dk[BPT_MAX_KEY + 16];
    for (int k = 0; k < l->n && m->rc == SV_OK; k++) {
        int w = snprintf(dk, sizeof(dk), "%s\x01%08x%04x", tk, m->tmp[k].page_id, (unsigned)m->tmp[k].slot_id);
        m->rc = w < 0 || (size_t)w >= sizeof(dk) ? SV_FULL : bpt_builder_add(m->bb, dk, &m->tmp[k], 1);
    }
}
static bool lm_cb(void* ctx, const char* key, const RID* rids, int n) {
    LazyMerge* m = ctx;
    char lk[BPT_MAX_KEY + 1];
    size_t l = strlen(key);
    if (m->dups) { const char* cut = strchr(key, '\x01'); if (cut) l = (size_t)(cut - key); }
    if (l > BPT_MAX_KEY) { m->rc = SV_FULL; return false; }
    memcpy(lk, key, l);
    lk[l] = '\0';
    while (m->rc == SV_OK && m->oi < m->nov && strcmp(m->ov[m->oi].tk, lk) < 0) {   // modifiche prima di questa chiave
        lm_list(m, m->ov[m->oi].tk, &m->ix->lists[m->ov[m->oi].list]);
        m->oi++;
    }
    if (m->rc == SV_OK && m->oi < m->nov && !strcmp(m->ov[m->oi].tk, lk)) {         // chiave cambiata: vale la memoria
        lm_list(m, m->ov[m->oi].tk, &m->ix->lists[m->ov[m->oi].list]);
        m->oi++;
        memcpy(m->skip, lk, l + 1);
        return m->rc == SV_OK;
    }
    if (m->skip[0] && !strcmp(m->skip, lk)) return true;                            // (altre voci della stessa chiave)
    if (m->rc == SV_OK) m->rc = bpt_builder_add(m->bb, key, rids, n);
    return m->rc == SV_OK;
}
// SV_OK: *root (stessa forma della base: base_fl); SV_FULL / SV_ERR: chi chiama ripiega su mi_materialize
static int tree_from_lazy(BufferPool* bp, MemIndex* ix, bool ordk, uint64_t lsn, uint32_t* root) {
    *root = 0;
    if (!ix->base_root || ordk != ((ix->base_fl & TREE_ORD) != 0)) return SV_FULL;
    LazyMerge m;
    memset(&m, 0, sizeof(m));
    m.ix = ix;
    m.dups = (ix->base_fl & TREE_DUPS) != 0;
    m.rc = SV_OK;
    m.ov = sv_try_malloc(sizeof(OvKey) * (size_t)(ix->nlists ? ix->nlists : 1));
    char (*enc)[17] = ordk ? sv_try_malloc(sizeof(*enc) * (size_t)(ix->nlists ? ix->nlists : 1)) : NULL;
    if (!m.ov || (ordk && !enc)) { free(m.ov); free(enc); return SV_ERR; }
    for (int i = 0; i < ix->nlists; i++) {                   // anche le liste vuote: nascondono la chiave della base
        const char* k = ix->lkeys[i];
        if (ordk && !(k = tkey_enc(k, enc[m.nov]))) continue;
        m.ov[m.nov++] = (OvKey){ k, i };
    }
    qsort(m.ov, (size_t)m.nov, sizeof(OvKey), ovkey_cmp);
    m.bb = bpt_builder_new(bp, lsn);
    if (!m.bb) { free(m.ov); free(enc); return SV_ERR; }
    if (!bpt_iterate(bp, ix->base_root, lm_cb, &m) && m.rc == SV_OK) m.rc = SV_ERR;   // albero base illeggibile
    while (m.rc == SV_OK && m.oi < m.nov) { lm_list(&m, m.ov[m.oi].tk, &ix->lists[m.ov[m.oi].list]); m.oi++; }
    int rc = m.rc;
    if (rc == SV_OK) rc = bpt_builder_finish(m.bb, root, NULL);
    else bpt_builder_abort(m.bb);
    free(m.ov);
    free(enc);
    free(m.tmp);
    return rc;
}

// ── aggiornamento copy-on-write dell'albero di un indice pigro (P1.15) ──
// Con poche modifiche rispetto alla tabella, invece di riscrivere tutto l'albero (tree_from_lazy: O(righe) pagine a
// ogni checkpoint) si riscrivono solo i cammini delle chiavi cambiate (bpt_apply). Albero DUPS: per ogni chiave
// cambiata le voci "chiave\x01pppppppps ssss" della base si confrontano con le righe in memoria, e si mettono o
// tolgono solo le differenze. SV_OK: *root, *freed / *nfreed (pagine della base non più usate); altrimenti nulla
// allocato e chi chiama ripiega su tree_from_lazy
typedef struct { size_t koff; RID r; int n; } DupOp;
typedef struct {
    DupOp*  op;
    int     nop, capop;
    char*   kb;
    size_t  nkb, capkb;
    char    (*sfx)[13];             // suffissi della base per la chiave corrente, in ordine
    int     nsfx, capsfx;
    size_t  kl;
    bool    bad;
} DupDiff;
static bool dd_put(DupDiff* d, const char* tk, size_t kl, const char* sfx, const RID* r) {
    if (d->nop == d->capop) {
        int nc = d->capop ? (d->capop > INT_MAX / 2 ? -1 : d->capop * 2) : 64;
        DupOp* nv = nc > 0 ? sv_try_realloc(d->op, sizeof(DupOp) * (size_t)nc) : NULL;
        if (!nv) return false;
        d->op = nv;
        d->capop = nc;
    }
    size_t need = kl + 14;
    if (d->nkb + need > d->capkb) {
        size_t nc = d->capkb ? d->capkb : 4096;
        while (nc < d->nkb + need) nc *= 2;
        char* nv = sv_try_realloc(d->kb, nc);
        if (!nv) return false;
        d->kb = nv;
        d->capkb = nc;
    }
    memcpy(d->kb + d->nkb, tk, kl);
    d->kb[d->nkb + kl] = '\x01';
    memcpy(d->kb + d->nkb + kl + 1, sfx, 12);
    d->kb[d->nkb + kl + 13] = '\0';
    d->op[d->nop++] = (DupOp){ d->nkb, r ? *r : (RID){ 0 }, r ? 1 : 0 };
    d->nkb += need;
    return true;
}
static bool dd_cb(void* ctx, const char* key, const RID* rids, int n) {
    DupDiff* d = ctx;
    (void)rids; (void)n;
    if (strlen(key) != d->kl + 13) { d->bad = true; return false; }   // non nella forma di tree_build_dups
    if (d->nsfx == d->capsfx) {
        int nc = d->capsfx ? (d->capsfx > INT_MAX / 2 ? -1 : d->capsfx * 2) : 64;
        char (*nv)[13] = nc > 0 ? sv_try_realloc(d->sfx, sizeof(*nv) * (size_t)nc) : NULL;
        if (!nv) { d->bad = true; return false; }
        d->sfx = nv;
        d->capsfx = nc;
    }
    memcpy(d->sfx[d->nsfx], key + d->kl + 1, 13);
    d->nsfx++;
    return true;
}
// voci da mettere / togliere per la chiave tk (righe in memoria l) rispetto alla base. false: tk o base non adatte
static bool dd_key(DupDiff* d, BufferPool* bp, uint32_t base, const char* tk, const RidList* l, RID** tmp, int* captmp) {
    size_t kl = strlen(tk);
    if (kl + 13 > BPT_MAX_KEY) return false;
    for (size_t j = 0; j < kl; j++) if ((unsigned char)tk[j] < 0x02) return false;
    char lo[BPT_MAX_KEY + 1], hi[BPT_MAX_KEY + 1];
    memcpy(lo, tk, kl); memcpy(lo + kl, "\x01", 2);
    memcpy(hi, tk, kl); memcpy(hi + kl, "\x01g", 3);
    d->kl = kl;
    d->nsfx = 0;
    if (!bpt_range(bp, base, lo, hi, false, dd_cb, d) || d->bad) return false;
    int n = l->n > 0 ? l->n : 0;
    if (n > *captmp) {
        RID* nv = sv_try_realloc(*tmp, sizeof(RID) * (size_t)n);
        if (!nv) return false;
        *tmp = nv;
        *captmp = n;
    }
    if (n) memcpy(*tmp, l->r, sizeof(RID) * (size_t)n);
    qsort(*tmp, (size_t)n, sizeof(RID), rid_order);
    int i = 0, j = 0;
    while (i < d->nsfx || j < n) {
        char ns[13];
        if (j < n) snprintf(ns, sizeof(ns), "%08x%04x", (*tmp)[j].page_id, (unsigned)(*tmp)[j].slot_id);
        int c = i >= d->nsfx ? 1 : j >= n ? -1 : memcmp(d->sfx[i], ns, 12);
        if (c < 0) { if (!dd_put(d, tk, kl, d->sfx[i], NULL)) return false; i++; }          // riga tolta
        else if (c > 0) { if (!dd_put(d, tk, kl, ns, &(*tmp)[j])) return false; j++; }    // riga nuova
        else {
            i++;
            j++;
            while (j < n && !rid_order(&(*tmp)[j], &(*tmp)[j - 1])) j++;                // (RID doppi in memoria)
        }
    }
    return true;
}
static int tree_apply_lazy(BufferPool* bp, MemIndex* ix, bool ordk, uint64_t lsn, uint32_t* root, uint32_t** freed, int* nfreed) {
    *root = 0;
    *freed = NULL;
    *nfreed = 0;
    if (!ix->base_root || !ix->nlists || ordk != ((ix->base_fl & TREE_ORD) != 0) || tree_is_bad(ix->base_root)) return SV_FULL;
    bool dups = (ix->base_fl & TREE_DUPS) != 0;
    OvKey* ov = sv_try_malloc(sizeof(OvKey) * (size_t)ix->nlists);
    char (*enc)[17] = ordk ? sv_try_malloc(sizeof(*enc) * (size_t)ix->nlists) : NULL;
    if (!ov || (ordk && !enc)) { free(ov); free(enc); return SV_ERR; }
    int nov = 0;
    for (int i = 0; i < ix->nlists; i++) {                   // anche le liste vuote: tolgono la chiave dalla base
        const char* k = ix->lkeys[i];
        if (ordk && !(k = tkey_enc(k, enc[nov]))) continue;
        ov[nov++] = (OvKey){ k, i };
    }
    qsort(ov, (size_t)nov, sizeof(OvKey), ovkey_cmp);
    int rc = SV_OK, ne = 0;
    BptEntry* e = NULL;
    DupDiff d;
    memset(&d, 0, sizeof(d));
    if (!dups) {
        e = sv_try_malloc(sizeof(BptEntry) * (size_t)(nov ? nov : 1));
        if (!e) rc = SV_ERR;
        for (int i = 0; rc == SV_OK && i < nov; i++) {
            const RidList* l = &ix->lists[ov[i].list];
            if (i && !strcmp(ov[i].tk, ov[i - 1].tk)) { rc = SV_FULL; break; }   // (due liste per una chiave)
            e[ne++] = (BptEntry){ ov[i].tk, l->r, l->n > 0 ? l->n : 0 };
        }
    } else {
        RID* tmp = NULL;
        int captmp = 0;
        for (int i = 0; rc == SV_OK && i < nov; i++) {
            if (i && !strcmp(ov[i].tk, ov[i - 1].tk)) rc = SV_FULL;
            else if (!dd_key(&d, bp, ix->base_root, ov[i].tk, &ix->lists[ov[i].list], &tmp, &captmp)) rc = SV_FULL;
        }
        free(tmp);
        if (rc == SV_OK) {
            e = sv_try_malloc(sizeof(BptEntry) * (size_t)(d.nop ? d.nop : 1));
            if (!e) rc = SV_ERR;
            for (int i = 0; rc == SV_OK && i < d.nop; i++) e[ne++] = (BptEntry){ d.kb + d.op[i].koff, &d.op[i].r, d.op[i].n };
        }
    }
    if (rc == SV_OK) rc = bpt_apply(bp, ix->base_root, e, ne, lsn, root, freed, nfreed, NULL);
    free(e);
    free(d.op);
    free(d.kb);
    free(d.sfx);
    free(ov);
    free(enc);
    if (rc != SV_OK) { *root = 0; *freed = NULL; *nfreed = 0; }
    return rc;
}

// ── visita in ordine di chiave di un indice pigro: albero base + modifiche in memoria (P1.15) ──
// Dopo la prima scrittura gli alberi della tabella diventano indici pigri e intervalli, ORDER BY ... LIMIT e MIN/MAX
// leggevano tutta la tabella (300 000 righe: 14 ms invece di 0,1). Qui le chiavi della base fra lo e hi, saltando
// quelle cambiate in memoria, fuse con le liste in memoria nello stesso intervallo. Chiavi nella forma dell'albero
typedef struct {
    MemIndex*   ix;
    OvKey*      ov;
    int         nov, oi;
    bool        dups, desc, stop;
    char        skip[BPT_MAX_KEY + 1];
    bool        (*fn)(void* ctx, const char* key, const RID* rids, int n);
    void*       ctx;
} LazyWalk;
static int ov_before(const LazyWalk* w, const char* a, const char* b) {     // a viene prima di b nella visita?
    int c = strcmp(a, b);
    return w->desc ? -c : c;
}
static bool lw_emit(LazyWalk* w, int i) {
    const RidList* l = &w->ix->lists[w->ov[i].list];
    if (l->n > 0 && !w->fn(w->ctx, w->ov[i].tk, l->r, l->n)) w->stop = true;
    return !w->stop;
}
static bool lw_cb(void* ctx, const char* key, const RID* rids, int n) {
    LazyWalk* w = ctx;
    char lk[BPT_MAX_KEY + 1];
    size_t l = strlen(key);
    if (w->dups) { const char* cut = strchr(key, '\x01'); if (cut) l = (size_t)(cut - key); }
    if (l > BPT_MAX_KEY) l = BPT_MAX_KEY;
    memcpy(lk, key, l);
    lk[l] = '\0';
    while (w->oi < w->nov && ov_before(w, w->ov[w->oi].tk, lk) < 0) if (!lw_emit(w, w->oi++)) return false;
    if (w->oi < w->nov && !strcmp(w->ov[w->oi].tk, lk)) {           // chiave cambiata: vale la memoria
        memcpy(w->skip, lk, l + 1);
        return lw_emit(w, w->oi++);
    }
    if (w->skip[0] && !strcmp(w->skip, lk)) return true;              // (altre voci della stessa chiave)
    if (!w->fn(w->ctx, key, rids, n)) { w->stop = true; return false; }
    return true;
}
static int ovkey_cmp_desc(const void* a, const void* b) { return -ovkey_cmp(a, b); }
// false: memoria esaurita o albero illeggibile (segnato: il prossimo statement ricostruisce l'indice)
bool mi_tree_walk(MemIndex* ix, const char* lo, const char* hi, bool desc,
                  bool (*fn)(void* ctx, const char* key, const RID* rids, int n), void* ctx) {
    bool txt = (ix->base_fl & TREE_TXT) != 0;
    if (!ix->base_root || !(ix->base_fl & (TREE_ORD | TREE_TXT)) || tree_is_bad(ix->base_root) || ix->has_long) return false;
    bool ci = txt && (ix->base_fl & ~(TREE_ORD | TREE_DUPS | TREE_TXT));   // (segno della piegatura, tree_ci_mark)
    for (int i = 0; ci && i < ix->nlists; i++) if (ix->lists[i].n > 0 && !tkey_txt_ok(ix->lkeys[i], true)) return false;
    LazyWalk w;
    memset(&w, 0, sizeof(w));
    w.ix = ix;
    w.dups = (ix->base_fl & TREE_DUPS) != 0;
    w.desc = desc;
    w.fn = fn;
    w.ctx = ctx;
    char (*enc)[17] = NULL;
    if (ix->nlists) {
        w.ov = sv_try_malloc(sizeof(OvKey) * (size_t)ix->nlists);
        enc = txt ? NULL : sv_try_malloc(sizeof(*enc) * (size_t)ix->nlists);
        if (!w.ov || (!txt && !enc)) { free(w.ov); free(enc); return false; }
    }
    for (int i = 0; i < ix->nlists; i++) {                   // anche le liste vuote: nascondono la chiave della base
        const char* k = txt ? ix->lkeys[i] : tkey_enc(ix->lkeys[i], enc[w.nov]);
        if (!k || (lo && strcmp(k, lo) < 0) || (hi && strcmp(k, hi) > 0)) continue;
        w.ov[w.nov++] = (OvKey){ k, i };
    }
    if (w.nov > 1) qsort(w.ov, (size_t)w.nov, sizeof(OvKey), desc ? ovkey_cmp_desc : ovkey_cmp);
    bool ok = bpt_range(ix->bp, ix->base_root, lo, hi, desc, lw_cb, &w);
    if (!ok && !w.stop) {
        tree_mark_bad(ix->base_root);
        heap_damage_note(ix->base_root, "an unreadable on-disk index (rebuilt from the table by the next statement)");
    }
    while (ok && !w.stop && w.oi < w.nov) lw_emit(&w, w.oi++);
    free(w.ov);
    free(enc);
    return ok;
}

static int trees_write_impl(ExecCtx* ctx, uint64_t lsn, bool build_missing, size_t shrink_over);
int executor_trees_shrink(ExecCtx* ctx, uint64_t lsn, size_t over) {
    if (!over || executor_index_bytes() <= over) return 0;
    return trees_write_impl(ctx, lsn, false, over);
}
int executor_trees_write(ExecCtx* ctx, uint64_t lsn, bool build_missing) { return trees_write_impl(ctx, lsn, build_missing, 0); }
static int trees_write_impl(ExecCtx* ctx, uint64_t lsn, bool build_missing, size_t shrink_over) {
    int written = 0;
    // colonne indicizzate senza albero né indice in memoria (un DDL li butta tutti: CREATE INDEX dopo un import
    // grande lasciava ogni indice da ricostruire con una scansione completa e GB di memoria dopo ogni riavvio,
    // 1,6 s e +900 MB per la prima ricerca su 5 milioni di righe): l'albero si costruisce qui dalla tabella, con
    // memoria limitata (ordinamento esterno, tree_from_table; prima l'indice intero in memoria: +1,1 GB alla chiusura)
    for (int d = 0; build_missing && d < ctx->catalog->num_databases; d++) {
        Database* db = &ctx->catalog->databases[d];
        int prev = ctx->catalog->current_db;
        for (int t = 0; t < db->num_tables; t++) {
            TableSchema* ts = db->tables[t];
            if (!ts || ts->num_rows < TREE_MIN_ROWS) continue;
            for (int c = 0; c < ts->num_columns; c++) {
                if (!col_is_indexed(ts, c) || tree_for(ts, c) >= 0 || mi_exists(db->name, ts->name, ts->columns[c].name)) continue;
                uint32_t root = 0;
                uint8_t fl = 0;
                bool hasmax = false;
                int64_t maxv = 0;
                ctx->catalog->current_db = d;
                int rc = tree_from_table(ctx, ts, c, lsn, &root, &fl, &hasmax, &maxv);
                ctx->catalog->current_db = prev;
                if (rc != SV_OK) continue;                  // niente albero: l'indice si costruirà quando serve
                int slot = -1;
                for (int i = 0; i < ts->ntrees; i++) if (ts->tree_col[i] == c) slot = i;
                if (slot >= 0) tree_garbage_add(ts->tree_root[slot]);
                else if (ts->ntrees < SV_MAX_TREES) { slot = ts->ntrees++; if (slot == 0) g_trees_live++; }
                else { tree_garbage_add(root); continue; }
                ts->tree_col[slot] = (uint16_t)c;
                ts->tree_type[slot] = (uint8_t)ts->columns[c].type;
                ts->tree_ci[slot] = (uint8_t)(tree_ci_mark(ts, c) | fl);
                ts->tree_root[slot] = root;
                ts->tree_tabroot[slot] = ts->root_page_id;
                ts->tree_hasmax[slot] = hasmax;
                ts->tree_max[slot] = maxv;
                written++;
            }
        }
    }
    for (MemIndex* ix = g_mem_indexes; ix; ix = ix->next) {
        if (ix->ncols != 1 || ix->has_long) continue;
        TableSchema* ts = catalog_get_table(ctx->catalog, ix->db, ix->table);
        if (!ts || ts->num_rows < TREE_MIN_ROWS) continue;
        int col = ix->cols[0];
        if (col < 0 || col >= ts->num_columns) continue;
        int have = tree_for(ts, col);
        if (have >= 0) {
            // albero valido (nessuna scrittura da quando è stato scritto: le scritture lo scartano), indice completo:
            // per ridurre la memoria basta prendere l'albero come base
            if (shrink_over && !ix->base_root && ts->tree_root[have]) {
                sv_rw_wr(&g_mi_lock);
                mi_to_lazy(ix, ts->tree_root[have], ts->tree_ci[have]);
                sv_rw_wrunlock(&g_mi_lock);
                written++;
            }
            continue;
        }
        if (shrink_over && ix->base_root && ix->nlists < 4096) continue;   // già pigro con poche modifiche: resta così
        // colonne intere: chiavi ordinate come numeri (TREE_ORD)
        bool ordk = (ts->columns[col].type == SV_TYPE_INT || ts->columns[col].type == SV_TYPE_BIGINT) && !col_is_ci(ts, col);
        bool was_lazy = ix->base_root != 0;
        uint32_t root = 0;
        bool dups = false, txt = tkey_txt_col(ts, col), ci = col_is_ci(ts, col);   // (txt: anche le chiavi in memoria)
        for (int i = 0; txt && i < ix->nlists; i++) if (ix->lists[i].n > 0 && !tkey_txt_ok(ix->lkeys[i], ci)) txt = false;
        int rc = SV_FULL;
        uint32_t shared = 0;                                 // base le cui pagine il nuovo albero condivide
        if (was_lazy) {                                      // pigro con modifiche: albero base + modifiche in streaming
            uint8_t bfl = ix->base_fl;
            uint32_t old = ix->base_root;
            // poche chiavi cambiate rispetto alle righe: si riscrivono solo i loro cammini (le pagine lasciate dalla
            // base si liberano dopo il salvataggio del catalogo, come gli alberi abbandonati)
            if ((size_t)ix->nlists * 16 <= (size_t)ts->num_rows && tree_garbage_holds(old, ix)) {
                uint32_t* fr = NULL;
                int nfr = 0;
                rc = tree_apply_lazy(ctx->bp, ix, ordk, lsn, &root, &fr, &nfr);
                if (rc == SV_OK) {
                    tree_garbage_remove(old);
                    page_garbage_add(fr, nfr);
                    shared = old;
                }
                free(fr);
            }
            if (rc != SV_OK) rc = tree_from_lazy(ctx->bp, ix, ordk, lsn, &root);
            if (rc == SV_OK) { dups = (bfl & TREE_DUPS) != 0; txt = txt && (bfl & TREE_TXT); }
            else if (!mi_materialize(ix)) continue;         // (non riuscito: come prima, base + modifiche in memoria)
            else txt = tkey_txt_col(ts, col);               // materializzato: si controllano tutte le chiavi qui sotto
        }
        if (rc == SV_OK) goto install;
        TreeKey* tk = sv_try_malloc(sizeof(TreeKey) * (size_t)(ix->nlists ? ix->nlists : 1));
        BptEntry* e = sv_try_malloc(sizeof(BptEntry) * (size_t)(ix->nlists ? ix->nlists : 1));
        if (!tk || !e) { free(tk); free(e); continue; }
        int n = 0;
        char (*enc)[17] = ordk ? sv_try_malloc(sizeof(*enc) * (size_t)(ix->nlists ? ix->nlists : 1)) : NULL;
        if (ordk && !enc) { free(tk); free(e); continue; }
        bool bad = false;
        for (int i = 0; i < ix->nlists && !bad; i++) {
            if (ix->lists[i].n <= 0) continue;
            const char* k = ix->lkeys[i];
            if (ordk && !(k = tkey_enc(k, enc[n]))) bad = true;
            if (txt && !tkey_txt_ok(k, ci)) txt = false;
            tk[n++] = (TreeKey){ k, i };
        }
        if (bad) { free(enc); free(tk); free(e); continue; }
        qsort(tk, (size_t)n, sizeof(TreeKey), treekey_cmp);
        for (int i = 0; i < n; i++) e[i] = (BptEntry){ tk[i].key, ix->lists[tk[i].list].r, ix->lists[tk[i].list].n };
        rc = bpt_build(ctx->bp, e, n, lsn, &root, NULL);
        if (rc == SV_FULL) rc = tree_build_dups(ctx->bp, tk, n, ix, lsn, &root, &dups);   // troppi doppioni: una voce per riga
        free(tk);
        free(e);
        free(enc);
        if (rc != SV_OK) continue;                          // chiave lunga: niente albero
        install:;
        int slot = -1;
        for (int i = 0; i < ts->ntrees; i++) if (ts->tree_col[i] == col) slot = i;
        if (slot >= 0) { if (ts->tree_root[slot] != shared) tree_garbage_add(ts->tree_root[slot]); }   // albero vecchio
        else if (ts->ntrees < SV_MAX_TREES) { slot = ts->ntrees++; if (slot == 0) g_trees_live++; }
        else { tree_garbage_add(root); continue; }
        ts->tree_col[slot] = (uint16_t)col;
        ts->tree_type[slot] = (uint8_t)ts->columns[col].type;
        ts->tree_ci[slot] = (uint8_t)(tree_ci_mark(ts, col) | (ordk ? TREE_ORD : 0) | (dups ? TREE_DUPS : 0) | (txt ? TREE_TXT : 0));
        ts->tree_root[slot] = root;
        ts->tree_tabroot[slot] = ts->root_page_id;
        ts->tree_hasmax[slot] = ix->has_max;
        ts->tree_max[slot] = ix->max_int;
        written++;
        if (shrink_over || was_lazy) {                       // (un pigro resta pigro: ora sull'albero nuovo)
            sv_rw_wr(&g_mi_lock);
            mi_to_lazy(ix, root, ts->tree_ci[slot]);
            sv_rw_wrunlock(&g_mi_lock);
        }
    }
    return written;
}

