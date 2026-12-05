// SELECT: piano (sorgenti, binding, filtri, indici, riordino dei join), esecuzione (JOIN, GROUP BY, finestre, DISTINCT, ORDER BY, LIMIT, UNION), EXPLAIN, risultati in streaming
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"

// ═════════════════════════════════════════════════════════════════
//  SELECT: sorgenti -> JOIN -> WHERE -> GROUP BY / HAVING -> proiezione
//          -> DISTINCT -> ORDER BY -> OFFSET / LIMIT
// ═════════════════════════════════════════════════════════════════

#define MAX_VIEW_DEPTH   16
#define MAX_JOIN_ROWS    10000000

static bool is_text_type(DataType t) {
    return t == SV_TYPE_VARCHAR || t == SV_TYPE_CHAR || t == SV_TYPE_TEXT || t == SV_TYPE_DATE || t == SV_TYPE_DATETIME;
}
// tipi conservati come numeri nella tupla (gli altri sono testo)
static bool is_num_storage(DataType t) { return t == SV_TYPE_INT || t == SV_TYPE_BIGINT || t == SV_TYPE_FLOAT || t == SV_TYPE_BOOL; }


// chiave per l'hash join: interi -> numero, testo -> testo; false per NULL
static bool join_key(const Tuple* t, int col, DataType type, char* buf, size_t n, bool ci) {
    if (!t || col >= t->num_values || t->values[col].is_null) return false;
    const Value* v = &t->values[col];
    if (type == SV_TYPE_INT)         snprintf(buf, n, "%d", v->int_val);
    else if (type == SV_TYPE_BIGINT) snprintf(buf, n, "%lld", (long long)v->bigint_val);
    else {
        char* f = ci ? ci_fold(v->str_val ? v->str_val : "") : NULL;
        key_text(buf, n, f ? f : (v->str_val ? v->str_val : ""));
        free(f);
    }
    return true;
}

// in una congiunzione di AND cerca "colonna indicizzata della sorgente 0 = costante"
static bool find_index_eq(ASTExpr* w, TableSchema* ts, int* out_ci, char* key, size_t keyn) {
    if (!w || w->type != EXPR_BINARY) return false;
    if (w->op == OP_AND) return find_index_eq(w->left, ts, out_ci, key, keyn) || find_index_eq(w->right, ts, out_ci, key, keyn);
    if (w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        ASTExpr* col = side ? w->right : w->left;
        ASTExpr* val = side ? w->left : w->right;
        if (col->type != EXPR_COLUMN || col->bound <= 0 || BOUND_SRC(col->bound) != 0) continue;
        int ci = BOUND_COL(col->bound);
        if (!col_is_indexed(ts, ci)) continue;
        DataType t = ts->columns[ci].type;
        double d;
        if (is_int_type(t) && val->type == EXPR_INT) {
            if (t == SV_TYPE_INT && (val->int_val < INT32_MIN || val->int_val > INT32_MAX)) continue;
            snprintf(key, keyn, "%lld", (long long)val->int_val);
        } else if (is_int_type(t) && val->type == EXPR_STRING && val->str_val && text_is_number(val->str_val, &d) &&
                   d == floor(d) && fabs(d) <= 2147483647.0) {                // WHERE id = '5'
            snprintf(key, keyn, "%lld", (long long)d);
        } else if (is_text_type(t) && val->type == EXPR_STRING) {
            char* f = col_is_ci(ts, ci) ? ci_fold(val->str_val ? val->str_val : "") : NULL;
            key_text(key, keyn, f ? f : (val->str_val ? val->str_val : ""));
            free(f);
        } else {
            continue;
        }
        *out_ci = ci;
        return true;
    }
    return false;
}

// carica le righe di una tabella (tutte, o solo quelle trovate con l'indice)
bool source_load(ExecCtx* ctx, const char* db, Source* s, ASTExpr* where_for_index, char* plan, size_t plann) {
    if (s->loaded) return true;
    s->loaded = true;
    if (g_describe) return true;                               // descrizione: tabella vuota, niente letto
    HeapFile* hf = heap_open(ctx->bp, s->ts->root_page_id, s->ts->num_pages);
    if (!hf) return false;
    int cap = 0, ci = -1;
    char key[KEY_BUF];
    if (where_for_index && find_index_eq(where_for_index, s->ts, &ci, key, sizeof(key))) {
        MemIndex* ix = mi_get(ctx, db, s->ts, ci);
        if (ix) {
            if (plan) snprintf(plan, plann, "%s = %s", s->ts->columns[ci].name, key);
            const RidList* l = mi_lookup(ix, key);
            for (int i = 0; l && i < l->n; i++) {
                Tuple* t = heap_get(hf, l->r[i], s->ts);
                if (t && !source_push(s, t, l->r[i], &cap)) { tuple_free(t); free(hf); return false; }
            }
            free(hf);
            return true;
        }
    }
    HeapScan* scan = heap_scan_open(hf, s->ts);
    if (!scan) { free(hf); return false; }
    Tuple* t;
    RID rid;
    bool ok = true;
    unsigned ny = 0;
    while (ok && (t = heap_scan_next(scan, &rid)) != NULL) {
        if (!source_push(s, t, rid, &cap)) { tuple_free(t); ok = false; }
        if (!(++ny & 255) && g_yield_hook && !ctx->trig_depth) g_yield_hook();   // (UPDATE / DELETE: righe da cambiare)
    }
    heap_scan_close(scan);
    free(hf);
    // annullata a metà (KILL QUERY, limite di tempo): mai righe in meno, la lettura fallisce
    // (un UPDATE / DELETE si ferma così prima di scrivere)
    if (ok && sv_scan_cancelled()) ok = false;
    return ok;
}


// ── valori del risultato (tipizzati: i numeri restano numeri) ──



// copia di un valore calcolato (il testo viene duplicato; i numeri senza testo restano binari)
static void key_set(SortKey* k, const EvalVal* v) {
    k->null = v->null; k->is_num = v->is_num; k->is_int = v->is_int; k->inum = v->inum; k->num = v->num; k->ci = v->ci && !v->is_num;
    k->is_dec = !v->null && v->is_dec;
    k->str = (v->null || (v->is_num && !v->str)) ? NULL : sv_strdup(ev_s(v));
}

void ev_from_oval(EvalVal* v, const OVal* o) {
    if (o->null) { ev_null(v); return; }
    v->null = false; v->is_num = o->is_num; v->is_int = o->is_int; v->inum = o->inum; v->num = o->num;
    v->str = o->str ? o->str : (o->is_num ? NULL : "");
    v->ci = o->ci;
    v->is_dec = o->is_dec && v->str;
}

static int key_cmp(const SortKey* a, const SortKey* b) {
    if (a->null || b->null) return a->null == b->null ? 0 : a->null ? -1 : 1;   // NULL per primi
    if (a->is_int && b->is_int) return a->inum < b->inum ? -1 : a->inum > b->inum;
    if (a->is_num && b->is_num && !a->is_dec && !b->is_dec) return a->num < b->num ? -1 : a->num > b->num;
    if (!a->is_num && !b->is_num) {
        int c = (a->ci || b->ci) ? ci_cmp(a->str ? a->str : "", b->str ? b->str : "") : strcmp(a->str ? a->str : "", b->str ? b->str : "");
        return c < 0 ? -1 : c > 0;
    }
    EvalVal x, y;
    ev_from_oval(&x, a);
    ev_from_oval(&y, b);
    return ev_cmp(&x, &y);
}

// ── hash tipizzati (GROUP BY, hash join) ──

static uint64_t mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL; x ^= x >> 33;
    return x;
}

// valori uguali per il raggruppamento hanno lo stesso hash (5 e 5.0 compresi)
static uint64_t ev_hash(const EvalVal* v) {
    if (v->null) return 0x9e3779b97f4a7c15ULL;
    if (v->is_num) {
        if (v->is_int) return mix64((uint64_t)v->inum);
        Dec dd;
        int64_t iv;
        if (v->is_dec && ev_get_dec(v, &dd) && dec_to_i64(&dd, &iv)) {   // 5.00 come 5; altrimenti per il double
            Dec r;
            if (dec_round(&dd, 0, &r) && dec_cmp(&r, &dd) == 0) return mix64((uint64_t)iv);
        }
        double d = v->num;
        if (d == floor(d) && fabs(d) < 9e18) return mix64((uint64_t)(int64_t)d);
        uint64_t b;
        memcpy(&b, &d, 8);
        return mix64(b ^ 0x5bd1e995ULL);
    }
    // sempre senza maiuscole: 'Anna' e 'anna' finiscono nello stesso secchio, poi decide l'uguaglianza
    // (con o senza collation _ci): così i due lati di un confronto hanno sempre lo stesso hash
    return u8_ci_hash(ev_s(v)) ^ 0x27d4eb2f165667c5ULL;
}

// stessa chiave di raggruppamento? (NULL con NULL sì, numeri per valore, testi per contenuto)
static bool ev_eq_key(const EvalVal* a, const SortKey* b) {
    if (a->null || b->null) return a->null && b->null;
    if (a->is_num != b->is_num) return false;
    if (a->is_num && (a->is_dec || b->is_dec)) { EvalVal y; ev_from_oval(&y, b); Dec p, q; if (ev_dec_pair(a, &y, &p, &q)) return dec_cmp(&p, &q) == 0; }
    if (a->is_num) return (a->is_int && b->is_int) ? a->inum == b->inum : a->num == b->num;
    if (a->ci || b->ci) return ci_cmp(ev_s(a), b->str ? b->str : "") == 0;
    return strcmp(ev_s(a), b->str ? b->str : "") == 0;
}

typedef struct { uint64_t* h; int* v; size_t cap, n; } HMap;

static void hmap_free(HMap* m) { free(m->h); free(m->v); memset(m, 0, sizeof(*m)); }

// inserisce un elemento (anche con hash già presente: le collisioni si risolvono confrontando)
static bool hmap_put(HMap* m, uint64_t h, int val) {
    if ((m->n + 1) * 2 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 64;
        uint64_t* nh = sv_malloc(sizeof(uint64_t) * nc);
        int* nv = sv_malloc(sizeof(int) * nc);
        if (!nh || !nv) { free(nh); free(nv); return false; }
        for (size_t i = 0; i < nc; i++) nv[i] = -1;
        for (size_t i = 0; i < m->cap; i++) {
            if (m->v[i] < 0) continue;
            size_t j = m->h[i] & (nc - 1);
            while (nv[j] >= 0) j = (j + 1) & (nc - 1);
            nh[j] = m->h[i]; nv[j] = m->v[i];
        }
        free(m->h); free(m->v);
        m->h = nh; m->v = nv; m->cap = nc;
    }
    size_t j = h & (m->cap - 1);
    while (m->v[j] >= 0) j = (j + 1) & (m->cap - 1);
    m->h[j] = h; m->v[j] = val;
    m->n++;
    return true;
}

// hash del valore di una colonna (interi come numero, testi come testo); false per NULL
static bool col_hash(const Tuple* t, int col, DataType type, uint64_t* h, bool ci) {
    if (!t || col >= t->num_values || t->values[col].is_null) return false;
    const Value* v = &t->values[col];
    if (type == SV_TYPE_INT) *h = mix64((uint64_t)(int64_t)v->int_val);
    else if (type == SV_TYPE_BIGINT) *h = mix64((uint64_t)v->bigint_val);
    else {                                                     // senza maiuscole: vedi ev_hash
        (void)ci;
        *h = u8_ci_hash(v->str_val ? v->str_val : "");
    }
    return true;
}

// chiave canonica (DISTINCT, UNION, INTERSECT, EXCEPT): numeri uguali hanno la stessa chiave
static size_t oval_key(const OVal* o, char* buf, size_t cap) {
    int n;
    if (o->null)        n = snprintf(buf, cap, "\x01\x1f");
    else if (o->is_int) n = snprintf(buf, cap, "n%lld\x1f", (long long)o->inum);
    else if (o->is_dec && o->str) {                     // decimale: forma canonica (1.50 = 1.5, 5.0 = 5)
        Dec dd;
        char kt[DEC_LIMBS * 9 + 80];
        if (dec_parse(o->str, &dd)) { dec_key(&dd, kt, sizeof(kt)); n = snprintf(buf, cap, "n%s\x1f", kt); }
        else n = snprintf(buf, cap, "n%.17g\x1f", o->num);
    }
    else if (o->is_num && o->num == floor(o->num) && fabs(o->num) < 9e18) n = snprintf(buf, cap, "n%lld\x1f", (long long)o->num);
    else if (o->is_num) n = snprintf(buf, cap, "n%.17g\x1f", o->num);
    else {
        if (cap < KEY_INLINE_MAX + 3) { buf[0] = '\0'; return 0; }
        buf[0] = 's';
        char* f = o->ci ? ci_fold(o->str ? o->str : "") : NULL;
        key_text(buf + 1, cap - 2, f ? f : (o->str ? o->str : ""));
        free(f);
        n = (int)strlen(buf);
        buf[n++] = '\x1f';
        buf[n] = '\0';
    }
    return n < 0 ? 0 : (size_t)n >= cap ? cap - 1 : (size_t)n;
}



void orows_free(ORows* r) {
    for (long i = 0; !r->sarena && i < (long)r->nrows * r->ncols; i++) free(r->v[i].str);
    arena_free(&r->sa);
    free(r->v);
    int nc = r->ncols;
    memset(r, 0, sizeof(*r));
    r->ncols = nc;
}

static OVal* orows_add(ORows* r) {
    int w = r->ncols > 0 ? r->ncols : 1;
    if (r->nrows >= r->cap) {
        int nc = r->cap ? r->cap * 2 : 64;
        OVal* nv = sv_realloc(r->v, sizeof(OVal) * (size_t)nc * (size_t)w);
        if (!nv) return NULL;
        r->v = nv;
        r->cap = nc;
    }
    OVal* row = r->v + (size_t)r->nrows * (size_t)w;
    memset(row, 0, sizeof(OVal) * (size_t)w);
    r->nrows++;
    return row;
}


// key_set per una riga di r: il testo nell'arena di r se r usa l'arena (una malloc e una free in meno per valore:
// un intervallo di 1 000 righe passava un terzo del tempo in malloc / free)
static void orows_set(ORows* r, SortKey* k, const EvalVal* v) {
    if (!r->sarena) { key_set(k, v); return; }
    k->null = v->null; k->is_num = v->is_num; k->is_int = v->is_int; k->inum = v->inum; k->num = v->num; k->ci = v->ci && !v->is_num;
    k->is_dec = !v->null && v->is_dec;
    k->str = NULL;
    if (v->null || (v->is_num && !v->str)) return;
    const char* t = ev_s(v);
    size_t n = strlen(t) + 1;
    char* d = arena_alloc(&r->sa, n);
    if (!d) { k->null = true; return; }               // (memoria esaurita: come sv_strdup fallita)
    memcpy(d, t, n);
    k->str = d;
}

static size_t row_sig(const OVal* row, int ncols, char* buf, size_t cap) {
    size_t len = 0;
    buf[0] = '\0';
    for (int j = 0; j < ncols && len + 1 < cap; j++) len += oval_key(&row[j], buf + len, cap - len);
    return len;
}

// stessa espressione (dopo il binding): stesse colonne, operatori, funzioni e costanti
static bool expr_same(const ASTExpr* a, const ASTExpr* b) {
    if (!a || !b) return a == b;
    if (a->type == EXPR_COLUMN && b->type == EXPR_COLUMN)
        return a->bound != 0 && a->bound == b->bound && a->outer == b->outer;
    if (a->type != b->type || a->op != b->op || a->nargs != b->nargs || a->agg_distinct != b->agg_distinct ||
        strcasecmp(a->func, b->func)) return false;
    switch (a->type) {
        case EXPR_INT:    if (a->int_val != b->int_val) return false; break;
        case EXPR_FLOAT:  if (a->float_val != b->float_val) return false; break;
        case EXPR_STRING: if (strcmp(a->str_val ? a->str_val : "", b->str_val ? b->str_val : "")) return false; break;
        case EXPR_SUBQUERY: case EXPR_WINDOW: {          // stesso testo
            char x[512], y[512];
            ast_expr_format(a, x, sizeof(x));
            ast_expr_format(b, y, sizeof(y));
            return !strcasecmp(x, y);
        }
        default: break;
    }
    if (!expr_same(a->left, b->left) || !expr_same(a->right, b->right)) return false;
    for (int i = 0; i < a->nargs; i++) if (!expr_same(a->args[i], b->args[i])) return false;
    return true;
}

// ── colonne di output ──



// ── vettori di espressioni ──



static bool xv_push(ExprVec* xv, ASTExpr* e) {
    if (xv->n >= xv->cap) {
        int nc = xv->cap ? xv->cap * 2 : 4;
        ASTExpr** nv = sv_realloc(xv->v, sizeof(ASTExpr*) * (size_t)nc);
        if (!nv) return false;
        xv->v = nv;
        xv->cap = nc;
    }
    xv->v[xv->n++] = e;
    return true;
}

static bool xv_all_true(const ExprVec* xv, EvalCtx* c) {
    for (int i = 0; i < xv->n; i++) if (!eval_cond(xv->v[i], c)) return false;
    return true;
}

// ═════════════════════════════════════════════════════════════════
//  Piano di una SELECT
//  plan_prepare apre le sorgenti, risolve i nomi e decide dove applicare ogni condizione;
//  query_exec lo esegue (una volta, o una volta per riga esterna se è una subquery correlata).
//
//  Ottimizzazioni (le stesse dei DBMS reali, visibili con EXPLAIN):
//  - selection pushdown: le condizioni della WHERE su una sola tabella vengono applicate
//    durante la lettura della tabella, prima dei join
//  - le condizioni fra due tabelle (anche di FROM a, b WHERE a.x = b.y) diventano condizioni
//    di join: con un'uguaglianza il join è un hash join invece di un prodotto cartesiano
//  - accesso con indice per "colonna indicizzata = costante"
//  - subquery non correlate eseguite una sola volta (IN con una tabella hash);
//    subquery correlate con le righe lette una volta sola e una ricerca per chiave
//  - ORDER BY + LIMIT: si ordina e si taglia prima di calcolare le colonne di output
// ═════════════════════════════════════════════════════════════════


int plan_width(const SelectPlan* p) { return p->nout; }
int plan_using_left(const SelectPlan* p, int s, int c) {
    return (s >= 0 && s < p->cap_src && c >= 0 && c < p->using_n[s] && p->using_left[s]) ? p->using_left[s][c] : 0;
}

static bool plan_using_set(SelectPlan* p, int s, int c, int v) {
    if (s < 0 || s >= p->cap_src || c < 0 || c >= SV_MAX_COLUMNS) return false;
    if (c >= p->using_n[s]) {
        int nn = c + 1 > 16 ? c + 1 : 16;
        int* nv = sv_try_realloc(p->using_left[s], sizeof(int) * (size_t)nn);
        if (!nv) return false;
        memset(nv + p->using_n[s], 0, sizeof(int) * (size_t)(nn - p->using_n[s]));
        p->using_left[s] = nv;
        p->using_n[s] = nn;
    }
    p->using_left[s][c] = v;
    return true;
}

// una colonna di output in più (azzerata); NULL oltre SV_MAX_COLUMNS o senza memoria
static OutCol* plan_out_new(SelectPlan* p) {
    if (p->nout >= SV_MAX_COLUMNS) return NULL;
    if (p->nout >= p->cap_out) {
        int nc = p->cap_out ? p->cap_out * 2 : 16;
        OutCol* no = sv_try_realloc(p->out, sizeof(OutCol) * (size_t)nc);
        if (!no) return NULL;
        p->out = no;
        ASTExpr** ns = sv_try_realloc(p->sel, sizeof(ASTExpr*) * (size_t)nc);
        if (!ns) return NULL;
        p->sel = ns;
        p->cap_out = nc;
    }
    OutCol* oc = &p->out[p->nout++];
    memset(oc, 0, sizeof(*oc));
    return oc;
}
// la colonna (s, c) è unita (NATURAL / USING) a una colonna di una tabella successiva?
// restituisce il tipo di quel join (-1 = no)
int plan_joined_copy(const SelectPlan* p, int s, int c, int* rk, int* rc) {
    for (int q = s + 1; q < p->nsrc; q++)
        for (int cc = 0; cc < p->src[q].ts->num_columns && cc < SV_MAX_COLUMNS; cc++)
            if (plan_using_left(p, q, cc) == BOUND_MAKE(s, c)) { if (rk) *rk = q; if (rc) *rc = cc; return (int)p->n->select_stmt.joins[q - 1].type; }
    return -1;
}

int plan_join_type(const SelectPlan* p, int s) {
    return (s >= 1 && s < p->nsrc) ? (int)p->n->select_stmt.joins[s - 1].type : JOIN_INNER;
}
void plan_mark_correlated(SelectPlan* p) { for (; p; p = p->next_arm) p->correlated = true; }
bool plan_add_window(SelectPlan* p, ASTExpr* w) {
    for (int i = 0; i < p->nwins; i++) if (p->wins[i] == w) return true;
    if (p->nwins >= 64) return false;
    w->win->slot = p->nwins;
    p->wins[p->nwins++] = w;
    return true;
}


#define PLAN_SRC_FIELDS(X) X(Source, src) X(ExprVec, pre_static) X(ExprVec, pre_dyn) X(ExprVec, jcond) X(int, probe_col) X(ASTExpr*, probe_key) X(bool, probe_dyn) X(bool, used_index) X(bool, used_tree) X(int, range_col) X(ASTExpr*, range_lo) X(ASTExpr*, range_hi) X(long, range_rows) X(long, probe_rows) X(StrMap, pmap) X(int*, pnext) X(int*, using_left) X(int, using_n) X(long, st_scanned) X(long, st_loaded) X(long, st_dyn) X(long, st_join)

// gli array per sorgente del piano, per ns sorgenti, in un solo blocco azzerato
static bool plan_alloc_src(SelectPlan* p, int ns) {
    if (ns < 1) ns = 1;
    size_t off = 0;
#define X(T, f) size_t o_##f = off = (off + 15) & ~(size_t)15; off += sizeof(T) * (size_t)ns;
    PLAN_SRC_FIELDS(X)
#undef X
    char* b = sv_calloc(1, off);
    if (!b) return false;
#define X(T, f) p->f = (T*)(void*)(b + o_##f);
    PLAN_SRC_FIELDS(X)
#undef X
    p->srcblk = b;
    p->cap_src = ns;
    for (int s = 0; s < ns; s++) { p->probe_col[s] = -1; p->range_col[s] = -1; p->range_rows[s] = -1; p->probe_rows[s] = -1; }
    return true;
}

static void gaggs_free(struct GroupAggs* g) {
    if (!g) return;
    for (int b = 0; b < g->nblocks; b++) free(g->blocks[b]);
    free(g->blocks);
    free(g);
}

void plan_free(SelectPlan* p) {
    while (p) {
        SelectPlan* nx = p->next_arm;
        gaggs_free(p->gaggs);
        p->gaggs = NULL;
        for (int s = 0; s < p->cap_src; s++) free(p->using_left[s]);
        for (int s = 0; s < p->cap_src; s++) {
            free(p->pre_static[s].v); free(p->pre_dyn[s].v); free(p->jcond[s].v);
            sm_free(&p->pmap[s]); free(p->pnext[s]);
        }
        free(p->resid.v);
        for (int i = 0; i < p->nout; i++) if (p->out[i].owned) ast_expr_free(p->out[i].e);
        free(p->out);
        free(p->sel);
        for (int s = 0; s < p->nsrc; s++) source_free(&p->src[s]);
        orows_free(&p->cache);
        sm_free(&p->inset);
        free(p->srcblk);
        free(p->corder);
        free(p);
        p = nx;
    }
}

void plan_free_void(void* p) { plan_free((SelectPlan*)p); }

static bool arm_exec(SelectPlan* p, EvalCtx* outer, int stop_after, bool apply_order, ORows* res);
static bool rows_append(ORows* dst, ORows* src, int i);
static SelectPlan* plan_prepare_ex(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                   char* err, size_t errn, bool arm);

// tipo (nome) della colonna j del risultato: dallo schema, dalla funzione o dai valori
static const char* out_type_name(const SelectPlan* p, int j, const ORows* rows, bool for_schema) {
    const OutCol* oc = &p->out[j];
    const ASTExpr* e = oc->e;
    if (oc->src_type >= 0) return datatype_name((DataType)oc->src_type);
    if (e->type == EXPR_AGG && !strcmp(e->func, "COUNT")) return "INT";
    if (e->type == EXPR_AGG && (!strncmp(e->func, "STD", 3) || !strncmp(e->func, "VAR", 3))) return "FLOAT";
    if (e->type == EXPR_AGG && (!strncmp(e->func, "BIT_", 4) || !strncmp(e->func, "BOOL_", 5) || !strcmp(e->func, "EVERY"))) return "BIGINT";
    if (e->type == EXPR_AGG && !strncmp(e->func, "JSON_", 5)) return "JSON";
    if (e->type == EXPR_AGG && (!strcmp(e->func, "MIN") || !strcmp(e->func, "MAX")) && e->nargs == 1 && e->args[0]->type == EXPR_COLUMN &&
        e->args[0]->bound > 0 && e->args[0]->outer == 0)        // MIN/MAX di una colonna
        return datatype_name(p->src[BOUND_SRC(e->args[0]->bound)].ts->columns[BOUND_COL(e->args[0]->bound)].type);
    bool any = false, all_int = true, all_num = true, small = true, any_dec = false, any_dbl = false;
    for (int i = 0; rows && i < rows->nrows; i++) {
        const OVal* o = &orow(rows, i)[j];
        if (o->null) continue;
        any = true;
        if (!o->is_int) all_int = false;
        else if (o->inum < INT32_MIN || o->inum > INT32_MAX) small = false;
        if (!o->is_num) all_num = false;
        else if (o->is_dec) any_dec = true;
        else if (!o->is_int) any_dbl = true;
    }
    if (!any) return for_schema ? "VARCHAR" : (e->type == EXPR_AGG && !strcmp(e->func, "AVG") ? "FLOAT" : "");
    if (all_int) return (for_schema && !small) ? "BIGINT" : "INT";
    // decimali esatti (SUM / AVG di DECIMAL, 0.10 + 0.20, ...): DECIMAL, così il protocollo MySQL li manda come
    // NEWDECIMAL (testo esatto) e non come double
    if (all_num && any_dec && !any_dbl) return "DECIMAL";
    return all_num ? "FLOAT" : "VARCHAR";
}

// righe calcolate (vista, WITH, tabella derivata) -> tuple della sorgente con lo schema ts (che diventa suo)
static bool source_fill(Source* s, TableSchema* ts, const ORows* src_rows) {
    const ORows rows = *src_rows;
    bool ok = true;
    s->is_view = true;
    s->own_ts = s->ts = ts;
    int cap = 0;
    for (int i = 0; ok && i < rows.nrows; i++) {
        Tuple* t = tuple_create(ts->num_columns);
        if (!t) { ok = false; break; }
        for (int c = 0; c < ts->num_columns; c++) {
            const OVal* o = &orow(&rows, i)[c];
            Value* v = &t->values[c];
            if (o->null) { v->is_null = true; continue; }
            switch (ts->columns[c].type) {
                case SV_TYPE_INT:    v->int_val = (int32_t)(o->is_int ? o->inum : (int64_t)o->num); break;
                case SV_TYPE_BIGINT: v->bigint_val = o->is_int ? o->inum : (int64_t)o->num; break;
                case SV_TYPE_FLOAT:  v->float_val = o->num; break;
                case SV_TYPE_BOOL:   v->bool_val = (o->is_num ? o->num : 0) != 0; break;
                default: {
                    EvalVal ev;
                    ev_from_oval(&ev, o);
                    v->str_val = sv_strdup(ev_s(&ev));
                    v->owns_str = v->str_val != NULL;
                    if (!v->str_val) ok = false;
                    break;
                }
            }
        }
        if (!source_push(s, t, (RID){0, 0}, &cap)) { tuple_free(t); ok = false; }
    }
    return ok;
}

// (P1.17, vedi plan_prepare_ex)
static _Thread_local bool t_mat_yield;          // il prossimo piano è una sorgente materializzata di un piano che cede
static _Thread_local bool t_prep_yield;         // il piano che si sta preparando può cedere
// sorgente calcolata (vista, WITH, tabella derivata): esegue la query e ne copia le righe
static bool source_materialize(ExecCtx* x, Source* s, ASTNode* q, int depth, const CteScope* scope,
                               const char* what, char* err, size_t errn) {
    char perr[300] = "";
    t_mat_yield = t_prep_yield;                         // (si materializza mentre si prepara il piano che la usa)
    SelectPlan* sp = plan_prepare(x, q, depth + 1, NULL, scope, perr, sizeof(perr));
    t_mat_yield = false;
    ORows rows = {0};
    if (!sp || !query_exec(sp, NULL, 0, &rows)) {
        snprintf(err, errn, "%s '%.64s': %.200s", what, s->table, sp ? sp->err : perr);
        orows_free(&rows);
        plan_free(sp);
        return false;
    }
    TableSchema* ts = schema_new(sp->nout);
    bool ok = ts != NULL;
    if (ok) {
        sv_strlcpy(ts->name, sizeof(ts->name), s->table);
        ts->num_columns = sp->nout;
        for (int i = 0; i < sp->nout; i++) {
            const char* cn = sp->out[i].name;
            const char* dot = strrchr(cn, '.');
            snprintf(ts->columns[i].name, sizeof(ts->columns[i].name), "%.63s", dot ? dot + 1 : cn);
            ts->columns[i].type = parse_type(out_type_name(sp, i, &rows, true));
            ts->columns[i].nullable = true;
        }
        ts->num_rows = (uint64_t)rows.nrows;
    }
    if (ok) ok = source_fill(s, ts, &rows); else free(ts);
    orows_free(&rows);
    plan_free(sp);
    if (!ok) { snprintf(err, errn, "Out of memory while computing '%.64s'", s->table); return false; }
    s->loaded = true;
    return true;
}

// ── WITH RECURSIVE ──

#define MAX_RECURSION_STEPS 1000
#define MAX_RECURSION_ROWS  1000000

typedef struct { ORows* rows; TableSchema* ts; } WorkTable;

static bool expr_refs_table(const ASTExpr* e, const char* name);

// la query nomina la tabella (anche in un join, una tabella derivata o una subquery)?
static bool ast_refs_table(const ASTNode* n, const char* name) {
    if (!n || n->type != NODE_SELECT) return false;
    #define q (&n->select_stmt)
    if (q->from_sub ? ast_refs_table(q->from_sub, name) : !strcasecmp(q->table_name, name)) return true;
    for (int j = 0; j < q->num_joins; j++) {
        if (q->joins[j].sub ? ast_refs_table(q->joins[j].sub, name) : !strcasecmp(q->joins[j].table_name, name)) return true;
        if (expr_refs_table(q->joins[j].condition, name)) return true;
    }
    for (int i = 0; i < q->num_cols; i++) if (expr_refs_table(q->columns[i], name)) return true;
    if (expr_refs_table(q->where, name) || expr_refs_table(q->having, name)) return true;
    bool r = ast_refs_table(q->set_next, name);
    #undef q
    return r;
}

// solo questo ramo di una UNION (non i successivi)
static bool arm_refs_table(ASTNode* n, const char* name) {
    ASTNode* next = n->select_stmt.set_next;
    n->select_stmt.set_next = NULL;
    bool r = ast_refs_table(n, name);
    n->select_stmt.set_next = next;
    return r;
}

static bool expr_refs_table(const ASTExpr* e, const char* name) {
    if (!e) return false;
    if (e->type == EXPR_SUBQUERY && e->subq && ast_refs_table(e->subq->node, name)) return true;
    if (expr_refs_table(e->left, name) || expr_refs_table(e->right, name)) return true;
    for (int i = 0; i < e->nargs; i++) if (expr_refs_table(e->args[i], name)) return true;
    return false;
}

static bool orows_append_copy(ORows* dst, const OVal* row) {
    OVal* r = orows_add(dst);
    if (!r) return false;
    for (int j = 0; j < dst->ncols; j++) {
        r[j] = row[j];
        if (row[j].str && !(r[j].str = sv_strdup(row[j].str))) return false;
    }
    return true;
}

// esegue i rami [from, to) come SELECT indipendenti e ne accoda le righe
static bool run_arms(ExecCtx* x, ASTNode** arms, int from, int to, int depth, const CteScope* scope, ORows* out,
                     SelectPlan** first_plan, char* err, size_t errn) {
    for (int k = from; k < to; k++) {
        char perr[300] = "";
        SelectPlan* p = plan_prepare_ex(x, arms[k], depth + 1, NULL, scope, perr, sizeof(perr), true);
        if (!p) { snprintf(err, errn, "%.250s", perr); return false; }
        if (out->ncols && p->nout != out->ncols) {
            snprintf(err, errn, "Each SELECT of the recursive WITH must have %d column(s)", out->ncols);
            plan_free(p);
            return false;
        }
        ORows r = {0};
        r.ncols = p->nout;
        if (!arm_exec(p, NULL, 0, false, &r)) { snprintf(err, errn, "%.250s", p->err); orows_free(&r); plan_free(p); return false; }
        if (!out->ncols) out->ncols = r.ncols;
        bool ok = true;
        for (int i = 0; ok && i < r.nrows; i++) ok = rows_append(out, &r, i);
        orows_free(&r);
        if (first_plan && !*first_plan) *first_plan = p; else plan_free(p);
        if (!ok) { snprintf(err, errn, "Out of memory"); return false; }
    }
    return true;
}

// ancora UNION [ALL] passo ricorsivo: il passo viene ripetuto sulle righe dell'iterazione
// precedente finché non ne produce di nuove (con UNION le righe già viste non contano)
static int cte_recursive(ExecCtx* x, Source* s, ASTCte* c, const CteScope* sc, int i, int depth, char* err, size_t errn) {
    CteScope self = { sc->ctes, i + 1, sc->parent };
    // tutti i SELECT dell'unione (P3.11: con arms[64] quelli dopo il 64° venivano ignorati senza errore)
    int na = 0;
    for (ASTNode* a = c->node; a; a = a->select_stmt.set_next) na++;
    ASTNode** arms = sv_malloc(sizeof(ASTNode*) * (size_t)(na ? na : 1));
    if (!arms) { snprintf(err, errn, "Out of memory"); return 0; }
    na = 0;
    for (ASTNode* a = c->node; a; a = a->select_stmt.set_next) arms[na++] = a;
    int nanchor = 0;
    while (nanchor < na && !arm_refs_table(arms[nanchor], c->name)) nanchor++;
    if (nanchor == na) { free(arms); return -1; }                  // non ricorsiva: calcolo normale
    if (nanchor == 0) { snprintf(err, errn, "WITH RECURSIVE '%.64s': the first SELECT (the anchor) must not use '%.64s'", c->name, c->name); free(arms); return 0; }
    bool distinct = false;
    for (int k = 0; k + 1 < na; k++) {
        if (arms[k]->select_stmt.set_op != SETOP_UNION) { snprintf(err, errn, "WITH RECURSIVE '%.64s' must combine its SELECTs with UNION or UNION ALL", c->name); free(arms); return 0; }
        if (!arms[k]->select_stmt.set_all) distinct = true;
    }
    ORows all = {0}, work = {0}, step = {0};
    SelectPlan* anchor_plan = NULL;
    StrMap seen = {0};
    TableSchema* ts = NULL;
    char* sig = NULL;
    bool ok = run_arms(x, arms, 0, nanchor, depth, &self, &step, &anchor_plan, err, errn);
    size_t sigcap = 0;
    if (ok) {
        ts = schema_new(step.ncols);
        sigcap = (size_t)(step.ncols ? step.ncols : 1) * (EV_STR_MAX + 24) + 1;
        sig = sv_malloc(sigcap);
        if (!ts || !sig) { ok = false; snprintf(err, errn, "Out of memory"); }
    }
    if (ok && c->ncols && c->ncols != step.ncols) {
        snprintf(err, errn, "WITH '%.64s' names %d column(s) but its query returns %d", c->name, c->ncols, step.ncols);
        ok = false;
    }
    if (ok) {
        sv_strlcpy(ts->name, sizeof(ts->name), c->name);
        ts->num_columns = step.ncols;
        for (int j = 0; j < step.ncols; j++) {
            const char* cn = c->ncols ? c->cols[j] : anchor_plan->out[j].name;
            const char* dot = strrchr(cn, '.');
            snprintf(ts->columns[j].name, sizeof(ts->columns[j].name), "%.63s", dot ? dot + 1 : cn);
            DataType t = parse_type(out_type_name(anchor_plan, j, &step, true));
            if (t == SV_TYPE_INT && anchor_plan->out[j].src_type < 0) t = SV_TYPE_BIGINT;   // i calcoli possono crescere
            ts->columns[j].type = t;
            ts->columns[j].nullable = true;
        }
        all.ncols = work.ncols = step.ncols;
    }
    plan_free(anchor_plan);
    int iter = 0;
    while (ok) {
        // le righe del passo che non c'erano già diventano la nuova tabella di lavoro
        orows_free(&work);
        for (int r = 0; ok && r < step.nrows; r++) {
            if (distinct) {
                row_sig(orow(&step, r), step.ncols, sig, sigcap);
                SMSlot* sl = sm_slot(&seen, sig, true);
                if (!sl) { ok = false; snprintf(err, errn, "Out of memory"); break; }
                if (sl->val >= 0) continue;
                sl->val = 1;
            }
            ok = orows_append_copy(&all, orow(&step, r)) && orows_append_copy(&work, orow(&step, r));
            if (!ok) snprintf(err, errn, "Out of memory");
        }
        orows_free(&step);
        step.ncols = all.ncols;
        if (!ok || work.nrows == 0) break;
        if (++iter > MAX_RECURSION_STEPS || all.nrows > MAX_RECURSION_ROWS) {
            snprintf(err, errn, "WITH RECURSIVE '%.64s' does not stop (over %d steps or %d rows): check the condition that ends it",
                     c->name, MAX_RECURSION_STEPS, MAX_RECURSION_ROWS);
            ok = false;
            break;
        }
        if (sv_scan_cancelled()) { snprintf(err, errn, "Query cancelled"); ok = false; break; }
        WorkTable wt = { &work, ts };
        c->work = &wt;
        ok = run_arms(x, arms, nanchor, na, depth, &self, &step, NULL, err, errn);
        c->work = NULL;
    }
    orows_free(&work);
    orows_free(&step);
    sm_free(&seen);
    free(sig);
    if (ok) {
        ts->num_rows = (uint64_t)all.nrows;
        s->is_view = true;
        ok = source_fill(s, ts, &all);
        if (!ok) snprintf(err, errn, "Out of memory");
    } else {
        free(ts);
    }
    orows_free(&all);
    free(arms);
    return ok ? 1 : 0;
}


static bool source_open(ExecCtx* x, Database* db, Source* s, const char* table, const char* alias, ASTNode* derived,
                        int depth, const CteScope* scope, char* err, size_t errn, const char* tdb) {
    memset(s, 0, sizeof(*s));
    if (tdb && tdb[0] && !derived) {                       // db.tabella: quel database (anche diverso dal corrente)
        db = catalog_get_db(x->catalog, tdb);
        if (!db) { snprintf(err, errn, "Unknown database '%.63s'", tdb); return false; }
        sv_strlcpy(s->db, sizeof(s->db), db->name);
    }
    sv_strlcpy(s->table, sizeof(s->table), table);
    sv_strlcpy(s->name, sizeof(s->name), alias && alias[0] ? alias : table);
    if (depth >= MAX_VIEW_DEPTH) { snprintf(err, errn, "'%.64s' is nested too deeply (or refers to itself)", table); return false; }
    if (derived) return source_materialize(x, s, derived, depth, scope, "Subquery", err, errn);
    for (const CteScope* sc = scope; sc; sc = sc->parent)
        for (int i = sc->n - 1; i >= 0; i--)
            if (!strcasecmp(sc->ctes[i].name, table)) {
                ASTCte* c = &sc->ctes[i];
                if (c->work) {                                     // passo ricorsivo: righe dell'iterazione precedente
                    WorkTable* w = c->work;
                    TableSchema* ts = schema_dup(w->ts, 0);
                    if (!ts) { snprintf(err, errn, "Out of memory"); return false; }
                    s->is_view = true;
                    if (!source_fill(s, ts, w->rows)) { snprintf(err, errn, "Out of memory"); return false; }
                    s->loaded = true;
                    return true;
                }
                if (c->recursive) {
                    int r = cte_recursive(x, s, c, sc, i, depth, err, errn);
                    if (r >= 0) { if (r) s->loaded = true; return r == 1; }
                }
                CteScope before = { sc->ctes, i, sc->parent };   // un nome WITH vede solo quelli precedenti
                if (!source_materialize(x, s, c->node, depth, &before, "WITH query", err, errn)) return false;
                if (c->ncols) {                                    // WITH nome (colonne) AS ...
                    if (c->ncols != s->ts->num_columns) {
                        snprintf(err, errn, "WITH '%.64s' names %d column(s) but its query returns %d", c->name, c->ncols, s->ts->num_columns);
                        return false;
                    }
                    for (int k = 0; k < c->ncols; k++) sv_strlcpy(s->ts->columns[k].name, sizeof(s->ts->columns[k].name), c->cols[k]);
                }
                return true;
            }
    if (g_infoschema) return infoschema_open(x, s, table, err, errn);
    if (!db) { snprintf(err, errn, "No database selected"); return false; }
    s->ts = catalog_get_table(x->catalog, db->name, table);
    if (s->ts) {
        if (!executor_priv_ok(x, db->name, s->ts->name, AUTH_SELECT, err, errn)) { s->ts = NULL; return false; }
        return true;
    }

    ViewSchema* view = catalog_get_view(x->catalog, db->name, table);
    if (!view) { snprintf(err, errn, "Table or view '%.64s' not found", table); return false; }
    if (!executor_priv_ok(x, db->name, view->name, AUTH_SELECT, err, errn)) return false;
    TokenList* tk = lexer_tokenize(view->definition);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    if (!pr || !pr->success || pr->count != 1 || pr->statements[0]->type != NODE_SELECT) {
        snprintf(err, errn, "View '%.64s' has an invalid definition", table);
        parse_result_free(pr);
        lexer_free(tk);
        return false;
    }
    x->priv_off++;                                  // il corpo: con i permessi controllati a CREATE VIEW
    bool ok = source_materialize(x, s, pr->statements[0], depth, NULL, "View", err, errn);
    x->priv_off--;
    parse_result_free(pr);
    lexer_free(tk);
    return ok;
}

// ── analisi delle condizioni ──

void collect_conj(ASTExpr* e, ExprVec* out) {
    if (!e) return;
    if (e->type == EXPR_BINARY && e->op == OP_AND) { collect_conj(e->left, out); collect_conj(e->right, out); return; }
    xv_push(out, e);
}

// sorgenti della query usate dall'espressione; outer: usa colonne esterne; opaque: subquery,
// alias o aggregati (la condizione resta dov'è)
static bool expr_has_udf(const ASTExpr* e) {
    if (!e) return false;
    if (e->type == EXPR_FUNC && e->subkind == SUBK_UDF) return true;
    if (expr_has_udf(e->left) || expr_has_udf(e->right)) return true;
    for (int i = 0; i < e->nargs; i++) if (expr_has_udf(e->args[i])) return true;
    return false;
}

void expr_refs(const ASTExpr* e, uint64_t* mask, bool* outer, bool* opaque) {
    if (!e) return;
    switch (e->type) {
        case EXPR_COLUMN:
            if (e->bound < 0) *opaque = true;
            else if (e->rt_const) {}                          // variabile di routine: una costante
            else if (e->outer > 0) *outer = true;
            else if (e->bound > 0) *mask |= (uint64_t)1 << (BOUND_SRC(e->bound));   // fino a 64 sorgenti
            return;
        case EXPR_SUBQUERY: case EXPR_AGG: case EXPR_WINDOW:
            *opaque = true;
            return;
        default:
            break;
    }
    expr_refs(e->left, mask, outer, opaque);
    expr_refs(e->right, mask, outer, opaque);
    for (int i = 0; i < e->nargs; i++) expr_refs(e->args[i], mask, outer, opaque);
}

// la sorgente s può ricevere righe NULL da un outer join?
static bool src_nullable(const SelectPlan* p, int s) {
    const ASTNode* n = p->n;
    if (s >= 1 && (n->select_stmt.joins[s - 1].type == JOIN_LEFT || n->select_stmt.joins[s - 1].type == JOIN_FULL)) return true;
    for (int j = s + 1; j < p->nsrc; j++)
        if (n->select_stmt.joins[j - 1].type == JOIN_RIGHT || n->select_stmt.joins[j - 1].type == JOIN_FULL) return true;
    return false;
}

static int popcount_u(uint64_t m) { int c = 0; while (m) { c += (int)(m & 1u); m >>= 1; } return c; }
static int highest_bit(uint64_t m) { int h = -1; for (int i = 0; m; i++, m >>= 1) if (m & 1u) h = i; return h; }

// "colonna di s = espressione senza colonne di questa query" -> ricerca per chiave
static void find_probe(SelectPlan* p, int s, ExprVec* conds, bool dyn) {
    if (p->probe_col[s] >= 0) return;
    for (int i = 0; i < conds->n; i++) {
        ASTExpr* w = conds->v[i];
        if (w->type != EXPR_BINARY || w->op != OP_EQ) continue;
        for (int side = 0; side < 2; side++) {
            ASTExpr* col = side ? w->right : w->left;
            ASTExpr* key = side ? w->left : w->right;
            if (col->type != EXPR_COLUMN || col->bound <= 0 || col->outer || BOUND_SRC(col->bound) != s) continue;
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(key, &m, &o, &op);
            if (m || op || o != dyn) continue;
            int ci = BOUND_COL(col->bound);
            DataType t = p->src[s].ts->columns[ci].type;
            if (!is_int_type(t) && !is_text_type(t)) continue;
            // costante: solo una colonna indicizzata (senza indice la lettura è comunque completa, e una colonna
            // senza indice scelta per prima nascondeva l'indice di "a = 1 AND b = 2" e l'aggregazione durante la
            // scansione). Correlata (dyn): la tabella hash si costruisce per ogni colonna
            if (!dyn && !col_is_indexed(p->src[s].ts, ci)) continue;
            p->probe_col[s] = ci;
            p->probe_key[s] = key;
            p->probe_dyn[s] = dyn;
            return;
        }
    }
}

// "colonna indicizzata di s  <, <=, >, >=  espressione costante" (BETWEEN è già diventato
// due confronti): estremi per una scansione dell'indice ordinato
static void find_range(SelectPlan* p, int s, ExprVec* conds) {
    const TableSchema* ts = p->src[s].ts;
    for (int i = 0; i < conds->n; i++) {
        ASTExpr* w = conds->v[i];
        if (w->type != EXPR_BINARY || (w->op != OP_LT && w->op != OP_LE && w->op != OP_GT && w->op != OP_GE)) continue;
        for (int side = 0; side < 2; side++) {
            ASTExpr* col = side ? w->right : w->left;
            ASTExpr* key = side ? w->left : w->right;
            if (col->type != EXPR_COLUMN || col->bound <= 0 || col->outer || BOUND_SRC(col->bound) != s) continue;
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(key, &m, &o, &op);
            if (m || o || op) continue;
            int ci = BOUND_COL(col->bound);
            if (p->range_col[s] >= 0 && p->range_col[s] != ci) continue;
            DataType t = ts->columns[ci].type;
            if ((!is_int_type(t) && !is_text_type(t)) || !col_is_indexed(ts, ci)) continue;
            // colonna < chiave (o chiave > colonna): estremo superiore
            bool upper = (w->op == OP_LT || w->op == OP_LE) != (side == 1);
            ASTExpr** slot = upper ? &p->range_hi[s] : &p->range_lo[s];
            if (*slot) continue;
            *slot = key;
            p->range_col[s] = ci;
            p->src[s].rcond[upper ? 1 : 0] = (w->op == OP_LE || w->op == OP_GE) ? w : NULL;
        }
    }
}

// valuta gli estremi dell'intervallo e prende i RID dall'indice; false = indice non utilizzabile
// (tipo dell'estremo non confrontabile con quello della colonna, memoria, lettura annullata)
// RID raccolti da bpt_range (in ordine di chiave)
bool rid_acc_cb(void* ctx, const char* key, const RID* rids, int n) {
    (void)key;
    RidAcc* a = ctx;
    if (a->n + n > a->cap) {
        int nc = a->cap ? a->cap * 2 : 256;
        while (nc < a->n + n) nc *= 2;
        RID* nv = sv_try_realloc(a->r, sizeof(RID) * (size_t)nc);
        if (!nv) { a->oom = true; return false; }
        a->r = nv;
        a->cap = nc;
    }
    memcpy(a->r + a->n, rids, sizeof(RID) * (size_t)n);
    a->n += n;
    return true;
}

static bool range_rids(SelectPlan* p, int s, EvalCtx* ec, RID** rids, int* n) {
    Source* S = &p->src[s];
    Database* db = S->db[0] ? catalog_get_db(p->x->catalog, S->db) : catalog_current_db(p->x->catalog);
    int ci = p->range_col[s];
    if (!db || ci < 0) return false;
    bool numeric = is_int_type(S->ts->columns[ci].type);
    EvalVal lo, hi;
    ASTExpr* bx[2] = { p->range_lo[s], p->range_hi[s] };
    EvalVal* bv[2] = { &lo, &hi };
    char keep[2][EV_STR_MAX + 1];
    for (int k = 0; k < 2; k++) {
        if (!bx[k]) continue;
        eval_expr(bx[k], ec, bv[k]);
        if (bv[k]->null) { *rids = NULL; *n = 0; return true; }       // confronto con NULL: nessuna riga
        if (numeric ? !bv[k]->is_num : bv[k]->is_num) return false;
        if (!bv[k]->is_num) {                                          // il testo deve sopravvivere alla prossima eval
            const char* bt = ev_s(bv[k]);
            if (key_is_long(bt, strlen(bt))) return false;               // chiave in forma lunga: niente intervallo
            sv_strlcpy(keep[k], sizeof(keep[k]), bt);
            if (col_is_ci(S->ts, ci)) u8_ci_fold(keep[k], keep[k]);   // stessa piegatura delle chiavi dell'indice
            bv[k]->str = keep[k];
        }
    }
    // P1.15: albero su disco con chiavi intere ordinate e nessun indice completo in memoria (dopo un riavvio): l'intervallo
    // dall'albero, senza costruire l'indice leggendo tutta la tabella (5 milioni di righe: 340 ms per 1 000 righe)
    int ti = numeric ? tree_for(S->ts, ci) : -1;
    if (ti >= 0 && (S->ts->tree_ci[ti] & TREE_ORD) && !heap_snapshot_active(S->ts->root_page_id)) {
        MemIndex* have = mi_peek(S->db[0] ? S->db : db->name, S->ts->name, S->ts->columns[ci].name);
        if (!have || have->base_root) {
            char lb[24], hb[40];
            const char* lk = NULL, *hk = NULL;
            if (bx[0]) {
                double d = lo.is_int ? (double)lo.inum : ceil(lo.num);
                long long v = lo.is_int ? lo.inum : d <= -9.2e18 ? LLONG_MIN : d >= 9.2e18 ? LLONG_MAX : (long long)d;
                snprintf(lb, sizeof(lb), "%016llx", (unsigned long long)v ^ 0x8000000000000000ULL);
                lk = lb;
            }
            if (bx[1]) {
                double d = hi.is_int ? (double)hi.inum : floor(hi.num);
                long long v = hi.is_int ? hi.inum : d <= -9.2e18 ? LLONG_MIN : d >= 9.2e18 ? LLONG_MAX : (long long)d;
                snprintf(hb, sizeof(hb), "%016llx%s", (unsigned long long)v ^ 0x8000000000000000ULL,
                         (S->ts->tree_ci[ti] & TREE_DUPS) ? TREE_DUPS_HI : "");
                hk = hb;
            }
            RidAcc acc = { NULL, 0, 0, false };
            if (bpt_range(p->x->bp, S->ts->tree_root[ti], lk, hk, false, rid_acc_cb, &acc) && !acc.oom) {
                *rids = acc.r;
                *n = acc.n;
                return true;
            }
            free(acc.r);
            tree_mark_bad(S->ts->tree_root[ti]);
            return false;
        }
    }
    MemIndex* ix = mi_get(p->x, db->name, S->ts, ci);
    return ix && mi_range(ix, numeric, bx[0] ? &lo : NULL, bx[1] ? &hi : NULL, rids, n);
}

// conviene leggere le righe con l'indice? Ogni riga trovata costa un accesso alla sua
// pagina; la scansione legge tutte le pagine in sequenza. Sopra 1/4 della tabella vince la scansione.
static bool range_worth(const Source* S, int n) {
    return (uint64_t)n * 4 <= S->ts->num_rows + 4;
}

// chiave di ricerca dal valore calcolato; false se il tipo non è confrontabile esattamente
bool probe_text_ci(const EvalVal* v, DataType col, char* buf, size_t n, bool ci) {
    if (v->null) return false;
    if (is_int_type(col)) {
        // colonna intera: anche 1.0 e '1' (MySQL: WHERE ID = '1') trovano la chiave 1
        long long x;
        double d;
        if (v->is_int) x = v->inum;
        else if (v->is_num) { if (v->num != floor(v->num) || fabs(v->num) > 9e18) return false; x = (long long)v->num; }
        else if (text_is_number(ev_s(v), &d) && d == floor(d) && fabs(d) <= 9e18) x = (long long)d;
        else return false;
        if (col == SV_TYPE_INT && (x < INT32_MIN || x > INT32_MAX)) return false;
        sv_i64_dec(buf, n, x);
        return true;
    }
    if (is_text_type(col) && !v->is_num) {
        char* f = ci ? ci_fold(ev_s(v)) : NULL;
        key_text(buf, n, f ? f : ev_s(v));
        free(f);
        return true;
    }
    return false;
}

static SelectPlan* plan_prepare_ex(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                   char* err, size_t errn, bool arm);

SelectPlan* plan_prepare(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                char* err, size_t errn) {
    return plan_prepare_ex(x, n, depth, outer, ctes, err, errn, false);
}
static bool lateral_open(SelectPlan* p, int k, ASTNode* sub, const TableFunc* tf, const char* alias, BindCtx* outer,
                         const CteScope* scope, char* err, size_t errn);

// sorgente laterale k: (subquery) o funzione-tabella, preparata con le sorgenti 0..k-1 visibili
static bool lateral_open(SelectPlan* p, int k, ASTNode* sub, const TableFunc* tf, const char* alias, BindCtx* outer,
                         const CteScope* scope, char* err, size_t errn) {
    char al[SV_MAX_NAME_LEN];
    sv_strlcpy(al, sizeof(al), alias && alias[0] ? alias : tf ? "table_function" : "lateral");
    Source* s = &p->src[k];
    memset(s, 0, sizeof(*s));
    memcpy(s->name, al, sizeof(s->name));
    memcpy(s->table, al, sizeof(s->table));
    s->lateral = true;
    s->is_view = true;
    s->loaded = true;
    s->tf = tf;
    TableSchema* ts = schema_new(SV_MAX_COLUMNS);     // le colonne si sanno solo dopo il piano della sottoquery
    BindCtx* lb = sv_calloc(1, sizeof(BindCtx));
    if (!ts || !lb) { free(ts); free(lb); snprintf(err, errn, "Out of memory"); return false; }
    s->own_ts = s->ts = ts;
    s->lat_bind = lb;
    sv_strlcpy(ts->name, sizeof(ts->name), s->name);
    lb->src = p->src; lb->nsrc = k; lb->mode = BIND_ROW; lb->x = p->x; lb->outer = outer; lb->clause = "LATERAL";
    lb->depth = p->depth + 1; lb->ctes = scope;
    if (sub) {
        char perr[300] = "";
        s->lat_plan = plan_prepare(p->x, sub, p->depth + 1, lb, scope, perr, sizeof(perr));
        if (!s->lat_plan) { snprintf(err, errn, "LATERAL '%.64s': %.200s", s->name, perr); return false; }
        ts->num_columns = s->lat_plan->nout;
        for (int i = 0; i < s->lat_plan->nout; i++) {
            const char* cn = s->lat_plan->out[i].name;
            const char* dot = strrchr(cn, '.');
            snprintf(ts->columns[i].name, sizeof(ts->columns[i].name), "%.63s", dot ? dot + 1 : cn);
            int st = s->lat_plan->out[i].src_type;
            ts->columns[i].type = st >= 0 ? (DataType)st : SV_TYPE_TEXT;   // le altre: decise dai primi valori
            ts->columns[i].nullable = true;
        }
        s->lat_typed = false;
        return true;
    }
    for (int i = 0; i < tf->nargs; i++) bind_expr(tf->args[i], lb);
    if (lb->err[0]) { snprintf(err, errn, "%.250s", lb->err); return false; }
    if (!strcmp(tf->func, "JSON_TABLE")) {
        if (tf->nout > SV_MAX_COLUMNS) { snprintf(err, errn, "Too many JSON_TABLE columns"); return false; }
        for (int i = 0; i < tf->ncols; i++) {
            const TFCol* tc = &tf->cols[i];
            if (tc->kind == TFC_NESTED) continue;
            Column* c = &ts->columns[ts->num_columns++];
            sv_strlcpy(c->name, sizeof(c->name), tc->out < tf->ncolnames ? tf->colnames[tc->out] : tc->name);
            if (tc->kind == TFC_PATH && !known_type(tc->def.type)) { snprintf(err, errn, "Unknown type '%.32s'", tc->def.type); return false; }
            c->type = tc->kind == TFC_PATH ? parse_type(tc->def.type) : SV_TYPE_BIGINT;
            c->size = tc->def.size;
            if (c->type == SV_TYPE_DECIMAL) c->decimal_prec = tc->def.has_scale ? tc->def.scale + 1 : 0;
            c->nullable = true;
        }
    } else {                                                   // GENERATE_SERIES: una colonna
        Column* c = &ts->columns[ts->num_columns++];
        sv_strlcpy(c->name, sizeof(c->name), tf->ncolnames ? tf->colnames[0] : "generate_series");
        c->type = SV_TYPE_BIGINT;
        c->nullable = true;
    }
    s->lat_typed = true;
    return true;
}

// arm = true: solo questo ramo di UNION / INTERSECT / EXCEPT (i successivi li prepara il primo)
// ── ordine dei join (P1.13) ─────────────────────────────────────
// Un join solo INNER / CROSS fra 3-8 tabelle vere (niente USING / NATURAL / LATERAL / tabelle derivate / CTE)
// si può eseguire in qualunque ordine: le condizioni ON passano nel WHERE (equivalente per un join interno) e
// le tabelle si mettono nell'ordine che il costo stimato preferisce. Greedy: prima la tabella con meno righe
// dopo i suoi filtri, poi ogni volta quella unita da un'uguaglianza che dà il risultato intermedio più piccolo
// (righe dalle statistiche di ANALYZE, altrimenti num_rows e le selettività di default). Lo stesso join scritto
// in un altro ordine finisce nello stesso ordine. SELECT * si espande prima nell'ordine scritto: le colonne del
// risultato (ordine e nomi "tabella.colonna") non cambiano.

typedef struct { const char* name; const char* table; const char* db; TableSchema* ts; } JoSrc;
static bool lit_number(const ASTExpr* e, double* v);

// sorgente di una colonna scritta nel testo (per alias, nome della tabella o, senza, unica tabella che la ha)
static int jo_col_src(const JoSrc* S, int n, const ASTExpr* e) {
    if (!e || e->type != EXPR_COLUMN) return -1;
    int found = -1;
    for (int i = 0; i < n; i++) {
        if (e->table_name[0] && strcasecmp(e->table_name, S[i].name) && strcasecmp(e->table_name, S[i].table)) continue;
        if (catalog_get_col_index(S[i].ts, e->col_name) < 0) continue;
        if (found >= 0) return -2;                        // ambigua
        found = i;
    }
    return found;
}

// sorgenti usate da un'espressione (bit), -1 se c'è qualcosa che non si sa attribuire (subquery, colonna esterna)
static int64_t jo_refs(const JoSrc* S, int n, const ASTExpr* e, int d) {
    if (!e) return 0;
    if (d > 64 || e->type == EXPR_SUBQUERY || e->type == EXPR_WINDOW || e->type == EXPR_AGG) return -1;
    int64_t m = 0;
    if (e->type == EXPR_COLUMN) { int k = jo_col_src(S, n, e); return k < 0 ? -1 : (int64_t)1 << k; }
    int64_t a = jo_refs(S, n, e->left, d + 1), b = jo_refs(S, n, e->right, d + 1);
    if (a < 0 || b < 0) return -1;
    m = a | b;
    for (int i = 0; i < e->nargs; i++) { int64_t c = jo_refs(S, n, e->args[i], d + 1); if (c < 0) return -1; m |= c; }
    return m;
}

static const ColStats* jo_stats(const JoSrc* S, int n, const ASTExpr* e) {
    int k = jo_col_src(S, n, e);
    return k >= 0 ? stats_col(S[k].db, S[k].table, e->col_name) : NULL;
}

// selettività di una condizione su una sola tabella
static double jo_sel(const JoSrc* S, int n, const ASTExpr* c) {
    if (!c) return 1;
    if (c->type == EXPR_BINARY && c->op == OP_AND) return jo_sel(S, n, c->left) * jo_sel(S, n, c->right);
    if (c->type == EXPR_BINARY && c->op == OP_OR) { double a = jo_sel(S, n, c->left), b = jo_sel(S, n, c->right); return a + b - a * b; }
    if (c->type != EXPR_BINARY) return 0.5;
    const ColStats* cs = jo_stats(S, n, c->left);
    const ASTExpr* other = c->right;
    int op = c->op;
    if (!cs) {
        cs = jo_stats(S, n, c->right);
        other = c->left;
        if (op == OP_LT) op = OP_GT; else if (op == OP_GT) op = OP_LT; else if (op == OP_LE) op = OP_GE; else if (op == OP_GE) op = OP_LE;
    }
    double v = 0;
    bool have = lit_number(other, &v);
    switch (op) {
        case OP_EQ: return cs ? stats_sel_eq(cs, have, v) : 0.1;
        case OP_NEQ: return 0.9;
        case OP_LT: return cs && have ? stats_sel_range(cs, '<', v) : 1.0 / 3;
        case OP_LE: return cs && have ? stats_sel_range(cs, 'l', v) : 1.0 / 3;
        case OP_GT: return cs && have ? stats_sel_range(cs, '>', v) : 1.0 / 3;
        case OP_GE: return cs && have ? stats_sel_range(cs, 'g', v) : 1.0 / 3;
        case OP_LIKE: return 0.1;
        default: return 0.5;
    }
}

static ASTExpr* jo_and(ASTExpr* a, ASTExpr* b) {
    if (!a) return b;
    if (!b) return a;
    ASTExpr* e = sv_calloc(1, sizeof(ASTExpr));
    e->type = EXPR_BINARY;
    e->op = OP_AND;
    e->left = a;
    e->right = b;
    e->depth = 1 + (a->depth > b->depth ? a->depth : b->depth);
    return e;
}

static void jo_conj(ASTExpr* e, ASTExpr** out, int* n, int max) {
    if (!e) return;
    if (e->type == EXPR_BINARY && e->op == OP_AND) { jo_conj(e->left, out, n, max); jo_conj(e->right, out, n, max); return; }
    if (*n < max) out[(*n)++] = e;
}

#define JO_MAX 16                                // tabelle che il riordino considera (P3.12: erano 8)
static void join_reorder(ExecCtx* x, ASTNode* n, const CteScope* scope) {
    int nj = n->select_stmt.num_joins, ns = nj + 1;
    if (nj < 2 || ns > JO_MAX || scope || n->select_stmt.set_next || n->select_stmt.from_sub || n->select_stmt.from_tf ||
        !n->select_stmt.table_name[0]) return;
    Database* cur = catalog_current_db(x->catalog);
    JoSrc S[JO_MAX];
    for (int i = 0; i < ns; i++) {
        const char *tn, *al, *tdb;
        if (i == 0) { tn = n->select_stmt.table_name; al = n->select_stmt.table_alias; tdb = n->select_stmt.table_db; }
        else {
            ASTJoin* j = &n->select_stmt.joins[i - 1];
            if ((j->type != JOIN_INNER && j->type != JOIN_CROSS) || j->natural || j->nusing || j->lateral || j->tf || j->sub) return;
            tn = j->table_name; al = j->alias; tdb = j->table_db;
        }
        const char* db = tdb[0] ? tdb : cur ? cur->name : NULL;
        TableSchema* ts = db ? catalog_get_table(x->catalog, db, tn) : NULL;
        if (!ts) return;                                   // vista o tabella che non c'è: come scritto
        S[i] = (JoSrc){ al[0] ? al : tn, tn, db, ts };
    }
    // condizioni: WHERE + tutte le ON
    ASTExpr* conj[128];
    int nc = 0;
    jo_conj(n->select_stmt.where, conj, &nc, 128);
    for (int j = 0; j < nj; j++) jo_conj(n->select_stmt.joins[j].condition, conj, &nc, 128);
    if (nc >= 128) return;
    int64_t refs[128];
    for (int i = 0; i < nc; i++) { refs[i] = jo_refs(S, ns, conj[i], 0); }
    // righe di ogni tabella dopo le sue condizioni
    double base[JO_MAX];
    for (int i = 0; i < ns; i++) {
        const TableStats* st = stats_get(S[i].db, S[i].table);
        base[i] = st ? st->rows : (double)S[i].ts->num_rows;
        if (base[i] < 1) base[i] = 1;
        for (int c = 0; c < nc; c++) if (refs[c] == ((int64_t)1 << i)) base[i] *= jo_sel(S, ns, conj[c]);
        if (base[i] < 1) base[i] = 1;
    }
    // costo di un ordine: somma dei risultati intermedi
    #define JO_COST(ord, outc) do { \
        int64_t in = (int64_t)1 << (ord)[0]; double r = base[(ord)[0]], tot = 0; \
        for (int k = 1; k < ns; k++) { \
            int t = (ord)[k]; double est = r * base[t]; \
            for (int c = 0; c < nc; c++) { \
                if (refs[c] <= 0 || !(refs[c] & ((int64_t)1 << t)) || (refs[c] & ~(in | ((int64_t)1 << t)))) continue; \
                if (refs[c] == ((int64_t)1 << t)) continue; \
                const ASTExpr* e = conj[c]; double sel = 0.5; \
                if (e->type == EXPR_BINARY && e->op == OP_EQ) { \
                    const ColStats* a = jo_stats(S, ns, e->left), *b = jo_stats(S, ns, e->right); \
                    int sa = jo_col_src(S, ns, e->left), sb = jo_col_src(S, ns, e->right); \
                    double da = a ? a->ndv : sa >= 0 ? base[sa] : 0, db2 = b ? b->ndv : sb >= 0 ? base[sb] : 0; \
                    double d = da > db2 ? da : db2; sel = d > 0 ? 1 / d : 1; \
                } \
                est *= sel; \
            } \
            if (est < 1) est = 1; \
            r = est; tot += r; in |= (int64_t)1 << t; \
        } \
        (outc) = tot; \
    } while (0)
    int orig[JO_MAX], best[JO_MAX];
    for (int i = 0; i < ns; i++) orig[i] = i;
    // greedy: la più piccola, poi la prossima che (unita) dà il risultato più piccolo; parità: nome
    bool used[JO_MAX] = {0};
    int first = 0;
    for (int i = 1; i < ns; i++)
        if (base[i] < base[first] || (base[i] == base[first] && strcasecmp(S[i].name, S[first].name) < 0)) first = i;
    best[0] = first; used[first] = true;
    for (int k = 1; k < ns; k++) {
        int pick = -1;
        double pick_cost = 0;
        for (int t = 0; t < ns; t++) {
            if (used[t]) continue;
            int trial[JO_MAX];
            memcpy(trial, best, sizeof(int) * (size_t)k);
            trial[k] = t;
            // costo del prefisso con t aggiunta (le altre ancora fuori)
            int64_t in = 0; double r = 0, tot = 0;
            for (int q = 0; q <= k; q++) {
                int u = trial[q];
                if (q == 0) { r = base[u]; in = (int64_t)1 << u; continue; }
                double est = r * base[u];
                bool joined = false;
                for (int c = 0; c < nc; c++) {
                    if (refs[c] <= 0 || refs[c] == ((int64_t)1 << u) || !(refs[c] & ((int64_t)1 << u)) || (refs[c] & ~(in | ((int64_t)1 << u)))) continue;
                    const ASTExpr* e = conj[c];
                    double sel = 0.5;
                    if (e->type == EXPR_BINARY && e->op == OP_EQ) {
                        const ColStats* a = jo_stats(S, ns, e->left), *b = jo_stats(S, ns, e->right);
                        int sa = jo_col_src(S, ns, e->left), sb = jo_col_src(S, ns, e->right);
                        double da = a ? a->ndv : sa >= 0 ? base[sa] : 0, db2 = b ? b->ndv : sb >= 0 ? base[sb] : 0;
                        double d = da > db2 ? da : db2;
                        sel = d > 0 ? 1 / d : 1;
                        joined = true;
                    }
                    est *= sel;
                }
                if (!joined && q == k) est *= 1e6;         // prodotto cartesiano: solo se non c'è altro
                if (est < 1) est = 1;
                r = est; tot += r; in |= (int64_t)1 << u;
            }
            if (pick < 0 || tot < pick_cost || (tot == pick_cost && strcasecmp(S[t].name, S[pick].name) < 0)) { pick = t; pick_cost = tot; }
        }
        best[k] = pick;
        used[pick] = true;
    }
    double c_orig, c_best;
    JO_COST(orig, c_orig);
    JO_COST(best, c_best);
    #undef JO_COST
    bool same = true;
    for (int i = 0; i < ns; i++) if (best[i] != i) same = false;
    if (same || c_best > c_orig) return;               // già nel miglior ordine (o il greedy non migliora)
    // SELECT *: espanso nell'ordine scritto (stesse colonne, stessi nomi "tabella.colonna")
    int nexp = 0;
    for (int i = 0; i < n->select_stmt.num_cols; i++) {
        ASTExpr* e = n->select_stmt.columns[i];
        if (e->type != EXPR_STAR) { nexp++; continue; }
        for (int k = 0; k < ns; k++)
            if (!e->table_name[0] || !strcasecmp(e->table_name, S[k].name) || !strcasecmp(e->table_name, S[k].table)) nexp += S[k].ts->num_columns;
    }
    // (P3.12 / bug: con cols[64] si saltava il riordino oltre 64 colonne, e la memcpy sotto scriveva oltre la fine
    // di select_stmt.columns, grande quanto l'elenco scritto — "*" = 8 posti: heap overflow trovato con ASan)
    if (nexp > SV_MAX_COLUMNS) return;
    ASTExpr** cols = sv_malloc(sizeof(ASTExpr*) * (size_t)(nexp ? nexp : 1));
    if (!cols) return;
    int nn = 0;
    for (int i = 0; i < n->select_stmt.num_cols; i++) {
        ASTExpr* e = n->select_stmt.columns[i];
        if (e->type != EXPR_STAR) { cols[nn++] = e; continue; }
        for (int k = 0; k < ns; k++) {
            if (e->table_name[0] && strcasecmp(e->table_name, S[k].name) && strcasecmp(e->table_name, S[k].table)) continue;
            for (int c = 0; c < S[k].ts->num_columns; c++) {
                ASTExpr* col = sv_calloc(1, sizeof(ASTExpr));
                col->type = EXPR_COLUMN;
                col->depth = 1;
                sv_strlcpy(col->table_name, sizeof(col->table_name), S[k].name);
                sv_strlcpy(col->col_name, sizeof(col->col_name), S[k].ts->columns[c].name);
                cols[nn++] = col;
            }
        }
        ast_expr_free(e);
    }
    free(n->select_stmt.columns);                      // la lista espansa prende il posto di quella scritta
    n->select_stmt.columns = cols;
    n->select_stmt.num_cols = nn;
    n->select_stmt.cap_cols = nexp ? nexp : 1;
    // le ON nel WHERE, le tabelle nel nuovo ordine (join interni senza condizione propria)
    ASTExpr* where = n->select_stmt.where;
    for (int j = 0; j < nj; j++) { where = jo_and(where, n->select_stmt.joins[j].condition); n->select_stmt.joins[j].condition = NULL; }
    n->select_stmt.where = where;
    char tn[JO_MAX][64], al[JO_MAX][64], tdb[JO_MAX][64];
    for (int i = 0; i < ns; i++) {
        const char* a = i == 0 ? n->select_stmt.table_alias : n->select_stmt.joins[i - 1].alias;
        const char* d = i == 0 ? n->select_stmt.table_db : n->select_stmt.joins[i - 1].table_db;
        sv_strlcpy(tn[i], 64, S[i].table);
        sv_strlcpy(al[i], 64, a);
        sv_strlcpy(tdb[i], 64, d);
    }
    for (int k = 0; k < ns; k++) {
        int i = best[k];
        if (k == 0) {
            sv_strlcpy(n->select_stmt.table_name, sizeof(n->select_stmt.table_name), tn[i]);
            sv_strlcpy(n->select_stmt.table_alias, sizeof(n->select_stmt.table_alias), al[i]);
            sv_strlcpy(n->select_stmt.table_db, sizeof(n->select_stmt.table_db), tdb[i]);
        } else {
            ASTJoin* j = &n->select_stmt.joins[k - 1];
            j->type = JOIN_INNER;
            j->condition = NULL;
            sv_strlcpy(j->table_name, sizeof(j->table_name), tn[i]);
            sv_strlcpy(j->alias, sizeof(j->alias), al[i]);
            sv_strlcpy(j->table_db, sizeof(j->table_db), tdb[i]);
        }
    }
}

// scansioni che possono cedere il motore (P1.17, lettura multipla): quelle della query principale e delle sorgenti
// materializzate mentre la si prepara (viste, tabelle derivate, WITH: girano prima di ogni riga del piano che le usa),
// e dei suoi rami. Mai quelle delle subquery nelle espressioni o laterali, che girano dentro una riga (un'altra
// lettura è a metà)
static SelectPlan* plan_prepare_core(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                     char* err, size_t errn, bool arm);
static SelectPlan* plan_prepare_ex(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                   char* err, size_t errn, bool arm) {
    bool my = depth == 0 || t_mat_yield || (arm && t_prep_yield);
    t_mat_yield = false;
    bool prev = t_prep_yield;
    t_prep_yield = my;
    SelectPlan* p = plan_prepare_core(x, n, depth, outer, ctes, err, errn, arm);
    t_prep_yield = prev;
    if (p) p->may_yield = my;
    return p;
}
static SelectPlan* plan_prepare_core(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                     char* err, size_t errn, bool arm) {
    if (!n || n->type != NODE_SELECT) { snprintf(err, errn, "Expected a SELECT"); return NULL; }
    if (depth > MAX_VIEW_DEPTH * 4) { snprintf(err, errn, "Query is nested too deeply"); return NULL; }
    SelectPlan* p = sv_calloc(1, sizeof(SelectPlan));
    if (!p) { snprintf(err, errn, "Out of memory"); return NULL; }
    p->x = x;
    p->n = n;
    p->depth = depth;
    p->scope.ctes = n->select_stmt.ctes;
    p->scope.n = n->select_stmt.num_ctes;
    p->scope.parent = ctes;
    Database* db = catalog_current_db(x->catalog);
    const CteScope* scope = p->scope.n ? &p->scope : ctes;
    p->compound = !arm && n->select_stmt.set_next != NULL;
    #define FAIL(...) do { snprintf(err, errn, __VA_ARGS__); plan_free(p); return NULL; } while (0)

    if (!p->compound && !arm) join_reorder(x, n, scope);   // join interni: l'ordine che costa meno (P1.13)
    if (n->select_stmt.num_joins + 1 > MAX_SOURCES) FAIL("Too many tables in one SELECT (max %d)", MAX_SOURCES);
    if (!plan_alloc_src(p, n->select_stmt.num_joins + 1)) FAIL("Out of memory");

    // 1. sorgenti (SELECT senza FROM: nessuna, il risultato ha una riga)
    if (n->select_stmt.table_name[0]) {
        bool ok = n->select_stmt.from_tf
            ? lateral_open(p, p->nsrc, NULL, n->select_stmt.from_tf, n->select_stmt.table_alias, outer, scope, err, errn)
            : source_open(x, db, &p->src[p->nsrc], n->select_stmt.table_name, n->select_stmt.table_alias,
                          n->select_stmt.from_sub, depth, scope, err, errn, n->select_stmt.table_db);
        p->nsrc++;
        if (!ok) { plan_free(p); return NULL; }
    }
    for (int j = 0; j < n->select_stmt.num_joins; j++) {
        ASTJoin* jn = &n->select_stmt.joins[j];
        bool ok = jn->lateral ? lateral_open(p, p->nsrc, jn->sub, jn->tf, jn->alias, outer, scope, err, errn)
                              : source_open(x, db, &p->src[p->nsrc], jn->table_name, jn->alias, jn->sub, depth, scope, err, errn, jn->table_db);
        p->nsrc++;
        if (!ok) { plan_free(p); return NULL; }
    }
    for (int a = 0; a < p->nsrc; a++)
        for (int b = 0; b < a; b++)
            if (!strcasecmp(p->src[a].name, p->src[b].name))
                FAIL("Table '%.64s' is used twice: give each one an alias", p->src[a].name);

    // 1b. NATURAL JOIN / USING: uguaglianze sulle colonne comuni con le tabelle precedenti
    for (int j = 0; j < n->select_stmt.num_joins; j++) {
        ASTJoin* jn = &n->select_stmt.joins[j];
        if (!jn->natural && !jn->nusing) continue;
        int k = j + 1;
        Source* R = &p->src[k];
        // puntatori ai nomi (schema / AST, stabili qui): prima copie da 64 byte, 64 KB di stack in una funzione
        // ricorsiva (CR-M1)
        const char* names[SV_MAX_COLUMNS];
        int nn = 0;
        if (jn->natural) {
            for (int c = 0; c < R->ts->num_columns && nn < SV_MAX_COLUMNS; c++)
                for (int q = 0; q < k; q++)
                    if (catalog_get_col_index(p->src[q].ts, R->ts->columns[c].name) >= 0) {
                        names[nn++] = R->ts->columns[c].name;
                        break;
                    }
        } else {
            for (int u = 0; u < jn->nusing && nn < SV_MAX_COLUMNS; u++) names[nn++] = jn->using_cols[u];
        }
        ASTExpr* cond = NULL;
        for (int u = 0; u < nn; u++) {
            int rc = catalog_get_col_index(R->ts, names[u]);
            if (rc < 0) FAIL("Column '%.64s' of USING is not in '%.64s'", names[u], R->name);
            int ls = -1, lc = -1;
            for (int q = 0; q < k; q++) {
                int c = catalog_get_col_index(p->src[q].ts, names[u]);
                if (c < 0) continue;
                if (ls >= 0) FAIL("Column '%.64s' of the join is in more than one table before it", names[u]);
                ls = q; lc = c;
            }
            if (ls < 0) FAIL("Column '%.64s' of USING is not in the tables before the JOIN", names[u]);
            if (!plan_using_set(p, k, rc, BOUND_MAKE(ls, lc))) FAIL("Out of memory");
            if (!jn->using_built) {
                ASTExpr* a = sv_calloc(1, sizeof(ASTExpr));
                ASTExpr* b2 = sv_calloc(1, sizeof(ASTExpr));
                ASTExpr* eq = sv_calloc(1, sizeof(ASTExpr));
                if (!a || !b2 || !eq) { free(a); free(b2); free(eq); ast_expr_free(cond); FAIL("Out of memory"); }
                a->type = b2->type = EXPR_COLUMN;
                sv_strlcpy(a->table_name, sizeof(a->table_name), p->src[ls].name);
                snprintf(a->col_name, sizeof(a->col_name), "%.63s", names[u]);
                sv_strlcpy(b2->table_name, sizeof(b2->table_name), R->name);
                snprintf(b2->col_name, sizeof(b2->col_name), "%.63s", names[u]);
                eq->type = EXPR_BINARY; eq->op = OP_EQ; eq->left = a; eq->right = b2; eq->depth = 1;
                if (!cond) cond = eq;
                else {
                    ASTExpr* and = sv_calloc(1, sizeof(ASTExpr));
                    if (!and) { ast_expr_free(eq); ast_expr_free(cond); FAIL("Out of memory"); }
                    and->type = EXPR_BINARY; and->op = OP_AND; and->left = cond; and->right = eq;
                    and->depth = 1 + (cond->depth > 1 ? cond->depth : 1);
                    cond = and;
                }
            }
        }
        if (!jn->using_built) { jn->condition = cond; jn->using_built = true; }
    }

    // 2. colonne di output (* espanso; le colonne unite da NATURAL / USING compaiono una volta)
    for (int i = 0; i < n->select_stmt.num_cols; i++) {
        ASTExpr* e = n->select_stmt.columns[i];
        if (e->type == EXPR_STAR) {
            bool any = false;
            for (int s = 0; s < p->nsrc; s++) {
                Source* sr = &p->src[s];
                if (e->table_name[0] && strcasecmp(e->table_name, sr->name) && strcasecmp(e->table_name, sr->table)) continue;
                any = true;
                for (int c = 0; c < sr->ts->num_columns; c++) {
                    if (!e->table_name[0] && plan_using_left(p, s, c)) continue;    // copia di destra di una colonna unita
                    if (p->nout >= SV_MAX_COLUMNS) FAIL("Too many columns in the result (max %d)", SV_MAX_COLUMNS);
                    ASTExpr* col = sv_calloc(1, sizeof(ASTExpr));
                    if (!col) FAIL("Out of memory");
                    col->type = EXPR_COLUMN;
                    sv_strlcpy(col->col_name, sizeof(col->col_name), sr->ts->columns[c].name);
                    col->bound = BOUND_MAKE(s, c);
                    src_need(sr, c);
                    // colonna unita con un RIGHT / FULL JOIN successivo: COALESCE(sinistra, destra)
                    int rk = -1, rcol = -1;
                    for (int q = s + 1; !e->table_name[0] && q < p->nsrc && rk < 0; q++)
                        for (int cc = 0; cc < p->src[q].ts->num_columns; cc++)
                            if (plan_using_left(p, q, cc) == BOUND_MAKE(s, c) &&
                                (n->select_stmt.joins[q - 1].type == JOIN_RIGHT || n->select_stmt.joins[q - 1].type == JOIN_FULL)) { rk = q; rcol = cc; break; }
                    if (rk >= 0) {
                        ASTExpr* other = sv_calloc(1, sizeof(ASTExpr));
                        ASTExpr* co = sv_calloc(1, sizeof(ASTExpr));
                        ASTExpr** args = sv_calloc(2, sizeof(ASTExpr*));
                        if (!other || !co || !args) { free(other); free(co); free(args); free(col); FAIL("Out of memory"); }
                        *other = *col;
                        other->bound = BOUND_MAKE(rk, rcol);
                        src_need(&p->src[rk], rcol);
                        co->type = EXPR_FUNC;
                        snprintf(co->func, sizeof(co->func), "COALESCE");
                        co->args = args; co->nargs = 2; args[0] = col; args[1] = other;
                        co->depth = 2;
                        sv_strlcpy(co->col_name, sizeof(co->col_name), col->col_name);
                        OutCol* oc = plan_out_new(p);
                        if (!oc) { ast_expr_free(co); FAIL("Too many columns in the result (max %d)", SV_MAX_COLUMNS); }
                        oc->e = co;
                        oc->owned = true;
                        oc->src_type = (int)sr->ts->columns[c].type;
                        sv_strlcpy(oc->name, sizeof(oc->name), col->col_name);
                        continue;
                    }
                    OutCol* oc = plan_out_new(p);
                    if (!oc) { ast_expr_free(col); FAIL("Too many columns in the result (max %d)", SV_MAX_COLUMNS); }
                    oc->e = col;
                    oc->owned = true;
                    oc->src_type = (int)sr->ts->columns[c].type;
                    if (p->nsrc > 1 && (e->table_name[0] || plan_joined_copy(p, s, c, NULL, NULL) < 0))
                        snprintf(oc->name, sizeof(oc->name), "%.64s.%.64s", sr->name, col->col_name);
                    else             sv_strlcpy(oc->name, sizeof(oc->name), col->col_name);
                }
            }
            if (!any && !p->nsrc) FAIL("SELECT * needs a FROM clause");
            if (!any) FAIL("Unknown table '%.64s' in SELECT", e->table_name);
            continue;
        }
        OutCol* oc = plan_out_new(p);
        if (!oc) FAIL("Too many columns in the result (max %d)", SV_MAX_COLUMNS);
        oc->e = e;
        oc->owned = false;
        oc->src_type = -1;
    }

    // 3. risoluzione dei nomi
    for (int i = 0; i < p->nout; i++) p->sel[i] = p->out[i].e;
    bool has_agg = false;
    {
        BindCtx b;
        memset(&b, 0, sizeof(b));
        b.src = p->src;
        b.x = x;
        b.outer = outer;
        b.plan = p;
        b.depth = depth;
        b.ctes = scope;
        for (int j = 0; j < n->select_stmt.num_joins; j++) {          // ON vede solo le tabelle già unite
            b.nsrc = j + 2; b.mode = BIND_ROW; b.clause = "ON";
            bind_expr(n->select_stmt.joins[j].condition, &b);
        }
        b.nsrc = p->nsrc;
        b.mode = BIND_AGG_OK; b.clause = "SELECT";
        for (int i = 0; i < p->nout; i++) if (!p->out[i].owned) bind_expr(p->out[i].e, &b);
        has_agg = b.saw_agg;
        b.mode = BIND_ROW; b.clause = "WHERE";
        bind_expr(n->select_stmt.where, &b);
        b.sel = p->sel; b.nsel = p->nout;
        b.clause = "GROUP BY";
        for (int i = 0; i < n->select_stmt.num_group; i++) {
            ASTExpr* g = n->select_stmt.group_exprs[i];
            bind_expr(g, &b);
            if (!b.err[0] && g->type == EXPR_COLUMN && g->bound < 0 && expr_has_agg(p->sel[-g->bound - 1]))
                bind_error(&b, "Cannot GROUP BY an aggregate");
        }
        b.mode = BIND_AGG_OK; b.saw_agg = false; b.clause = "HAVING";
        bind_expr(n->select_stmt.having, &b);
        b.clause = "ORDER BY";
        for (int i = 0; !p->compound && i < n->select_stmt.num_order; i++) {
            ASTExpr* o = n->select_stmt.order_exprs[i];
            if (o->type == EXPR_INT) {                                  // ORDER BY 2 = seconda colonna
                if (o->int_val < 1 || o->int_val > p->nout) { bind_error(&b, "ORDER BY position is out of range"); break; }
                continue;
            }
            // un nome che è alias di una colonna di output vale l'alias (come MySQL)
            if (o->type == EXPR_COLUMN && !o->table_name[0]) {
                int k;
                for (k = 0; k < p->nout; k++) if (p->sel[k]->alias[0] && !strcasecmp(p->sel[k]->alias, o->col_name)) break;
                if (k < p->nout) { o->bound = -(k + 1); continue; }
            }
            bind_expr(o, &b);
        }
        if (b.saw_agg) has_agg = true;
        if (b.err[0]) FAIL("%s", b.err);
        // SELECT DISTINCT: l'ordine deve dipendere solo dalle colonne restituite (come MySQL 5.7+ e
        // PostgreSQL); con un'altra espressione ogni riga distinta ne avrebbe più valori e l'ordine
        // sarebbe arbitrario
        for (int i = 0; n->select_stmt.distinct && !p->compound && !g_mysql_mode && i < n->select_stmt.num_order; i++) {
            ASTExpr* o = n->select_stmt.order_exprs[i];
            if (o->type == EXPR_INT || (o->type == EXPR_COLUMN && o->bound < 0)) continue;
            bool found = false;
            for (int k = 0; k < p->nout && !found; k++) found = expr_same(o, p->out[k].e);
            if (!found) {
                char t[128];
                ast_expr_format(o, t, sizeof(t));
                FAIL("ORDER BY %.100s must also appear in the SELECT list when DISTINCT is used", t);
            }
        }
    }
    for (int i = 0; i < p->nout; i++) {
        OutCol* oc = &p->out[i];
        if (oc->owned) continue;
        ASTExpr* e = oc->e;
        if (e->type == EXPR_COLUMN && e->bound > 0 && e->outer == 0) {
            int s = BOUND_SRC(e->bound), c = BOUND_COL(e->bound);
            oc->src_type = (int)p->src[s].ts->columns[c].type;
        }
        if (e->alias[0])                                                   sv_strlcpy(oc->name, sizeof(oc->name), e->alias);
        else if (e->type == EXPR_COLUMN && p->nsrc > 1 && e->outer == 0 && e->bound > 0)
            snprintf(oc->name, sizeof(oc->name), "%.64s.%.64s", p->src[BOUND_SRC(e->bound)].name, e->col_name);
        else if (e->type == EXPR_COLUMN || (e->type == EXPR_FUNC && e->col_name[0]))   // (colonna di USING in un FULL JOIN)
            sv_strlcpy(oc->name, sizeof(oc->name), e->col_name);
        else                                                               ast_expr_format(e, oc->name, sizeof(oc->name));
    }
    p->grouped = has_agg || n->select_stmt.num_group > 0 || n->select_stmt.having;

    // 4. dove applicare le condizioni (quelle che chiamano funzioni dell'utente per ultime: costano
    // un'esecuzione della funzione per riga, meglio dopo i filtri e i join che riducono le righe)
    ExprVec conj = {0};
    collect_conj(n->select_stmt.where, &conj);
    ExprVec costly = {0};
    for (int i = 0; i < conj.n; i++) {
        ASTExpr* c = conj.v[i];
        if (expr_has_udf(c)) { xv_push(&costly, c); continue; }
        uint64_t m = 0; bool o = false, op = false;
        expr_refs(c, &m, &o, &op);
        bool safe = !op && m != 0;
        for (int s = 0; safe && s < p->nsrc; s++) if ((m >> s & 1u) && src_nullable(p, s)) safe = false;
        bool lat = false;                                   // righe calcolate nel join: condizione dopo
        for (int s = 0; s < p->nsrc; s++) if ((m >> s & 1u) && p->src[s].lateral) lat = true;
        if (lat) { xv_push(&p->resid, c); continue; }
        if (safe && popcount_u(m) == 1) {
            int s = highest_bit(m);
            xv_push(o ? &p->pre_dyn[s] : &p->pre_static[s], c);
            continue;
        }
        int k = highest_bit(m);
        if (safe && k >= 1 && (n->select_stmt.joins[k - 1].type == JOIN_INNER || n->select_stmt.joins[k - 1].type == JOIN_CROSS)) {
            xv_push(&p->jcond[k], c);
            continue;
        }
        xv_push(&p->resid, c);
    }
    for (int i = 0; i < costly.n; i++) xv_push(&p->resid, costly.v[i]);
    free(costly.v);
    free(conj.v);
    for (int k = 1; k < p->nsrc; k++) {
        ASTJoin* j = &n->select_stmt.joins[k - 1];
        if (j->type == JOIN_RIGHT || j->type == JOIN_FULL) { if (j->condition) xv_push(&p->jcond[k], j->condition); continue; }
        ExprVec on = {0};
        collect_conj(j->condition, &on);
        for (int i = 0; i < on.n; i++) {
            ASTExpr* c = on.v[i];
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(c, &m, &o, &op);
            // condizione dell'ON solo sulla tabella unita: filtra le sue righe prima del join
            bool pre = !op && m == ((uint64_t)1 << k) && (j->type == JOIN_LEFT || !src_nullable(p, k)) && !p->src[k].lateral;
            xv_push(pre ? (o ? &p->pre_dyn[k] : &p->pre_static[k]) : &p->jcond[k], c);
        }
        free(on.v);
    }
    for (int s = 0; s < p->nsrc; s++) {
        if (p->src[s].is_view) continue;
        find_probe(p, s, &p->pre_dyn[s], true);
        find_probe(p, s, &p->pre_static[s], false);
        if (p->probe_col[s] < 0 || p->probe_dyn[s]) find_range(p, s, &p->pre_static[s]);
    }

    // 5. rami di UNION / INTERSECT / EXCEPT
    if (p->compound) {
        SelectPlan* tail = p;
        for (ASTNode* an = n->select_stmt.set_next; an; an = an->select_stmt.set_next) {
            SelectPlan* ap = plan_prepare_ex(x, an, depth, outer, scope, err, errn, true);
            if (!ap) { plan_free(p); return NULL; }
            tail->next_arm = ap;
            tail = ap;
            if (ap->nout != p->nout)
                FAIL("Each SELECT of %s must have the same number of columns (%d and %d)",
                     n->select_stmt.set_op == SETOP_UNION ? "a UNION" : n->select_stmt.set_op == SETOP_INTERSECT ? "an INTERSECT" : "an EXCEPT",
                     p->nout, ap->nout);
            if (ap->correlated) p->correlated = true;
        }
        for (SelectPlan* a = p->next_arm; a; a = a->next_arm) if (a->correlated) plan_mark_correlated(p);
        // ORDER BY del risultato: posizione o nome di una colonna del risultato
        if (n->select_stmt.num_order && !(p->corder = sv_malloc(sizeof(int) * (size_t)n->select_stmt.num_order))) FAIL("Out of memory");
        for (int i = 0; i < n->select_stmt.num_order; i++) {
            ASTExpr* o = n->select_stmt.order_exprs[i];
            int k = -1;
            if (o->type == EXPR_INT && o->int_val >= 1 && o->int_val <= p->nout) k = (int)o->int_val - 1;
            else if (o->type == EXPR_COLUMN)
                for (int j = 0; j < p->nout && k < 0; j++) {
                    const char* nm = p->out[j].name;
                    const char* dot = strrchr(nm, '.');
                    if (!strcasecmp(nm, o->col_name) || (dot && !strcasecmp(dot + 1, o->col_name))) k = j;
                }
            if (k < 0) FAIL("ORDER BY of a UNION / INTERSECT / EXCEPT must name a result column or give its position");
            p->corder[i] = k;
        }
    }
    #undef FAIL
    return p;
}

// ── lettura delle sorgenti ──

// righe della scansione nella sorgente s (filtri di lettura applicati, testi non usati non copiati), al più
// scan_max (< 0 = tutte); *ended = scansione finita. false = memoria esaurita
// una riga grezza nella vista, poi filtri di lettura, poi copia nell'arena della sorgente (solo le colonne di testo
// che servono dopo): 1 aggiunta, 0 scartata, -1 memoria esaurita. Per la scansione e per le letture per RID (indice,
// intervallo, albero: P1.14, prima deserializzate per intero con più malloc per riga)
// ── filtri veloci: "colonna intera <op> costante intera" valutati sui byte della riga ──
// Un filtro come WHERE anno = 2001 decodificava ogni riga intera (anche i testi) e passava per eval_expr: 43 ns a
// riga, metà del costo di una scansione. Se TUTTI i filtri di lettura di una sorgente hanno questa forma (colonna
// INT o BIGINT con segno di questa sorgente, intero letterale, = <> < <= > >=) si confrontano gli interi letti al
// loro posto nella riga serializzata; NULL non passa (come in SQL). Altrimenti la strada solita
#define FAST_MAX 8
typedef struct { int col; OpType op; int64_t v; } FastPred;
typedef struct { int n; FastPred p[FAST_MAX]; } FastPreds;

static bool fast_preds(const SelectPlan* p, int s, const ExprVec* f, FastPreds* out) {
    out->n = 0;
    const TableSchema* ts = p->src[s].ts;
    if (!ts || !f->n || f->n > FAST_MAX) return false;
    for (int i = 0; i < f->n; i++) {
        const ASTExpr* w = f->v[i];
        if (w->type != EXPR_BINARY || w->op < OP_EQ || w->op > OP_GE) return false;
        const ASTExpr* c = w->left, *k = w->right;
        OpType op = w->op;
        if (c->type != EXPR_COLUMN) {                     // 2001 = anno: girato
            const ASTExpr* t = c; c = k; k = t;
            op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
        }
        if (c->type != EXPR_COLUMN || c->bound <= 0 || c->outer || c->rt_const || BOUND_SRC(c->bound) != s) return false;
        if (k->type != EXPR_INT || k->param) return false;
        int col = BOUND_COL(c->bound);
        if (col < 0 || col >= ts->num_columns) return false;
        DataType t = ts->columns[col].type;
        if ((t != SV_TYPE_INT && t != SV_TYPE_BIGINT) || (ts->columns[col].flags & COLF_UNSIGNED)) return false;
        out->p[out->n++] = (FastPred){ col, op, k->int_val };
    }
    return true;
}

// la riga passa i filtri veloci? -1 = riga non leggibile così (la strada solita decide)
static int fast_pass(const FastPreds* fp, const TableSchema* ts, const uint8_t* d, size_t len) {
    int nb = (ts->num_columns + 7) / 8;
    if ((size_t)nb > len) return -1;
    for (int k = 0; k < fp->n; k++) {
        int col = fp->p[k].col;
        if (d[col / 8] & (1 << (col % 8))) return 0;     // NULL: falso
        size_t pos = (size_t)nb;
        for (int i = 0; i < col; i++) {
            if (d[i / 8] & (1 << (i % 8))) continue;
            switch (ts->columns[i].type) {
                case SV_TYPE_INT:    pos += 4; break;
                case SV_TYPE_BIGINT: case SV_TYPE_FLOAT: pos += 8; break;
                case SV_TYPE_BOOL:   pos += 1; break;
                default: {
                    if (pos + 2 > len) return -1;
                    uint16_t s16;
                    memcpy(&s16, d + pos, 2);
                    pos += 2;
                    uint32_t sl = s16;
                    if (s16 == 0xFFFF) { if (pos + 4 > len) return -1; memcpy(&sl, d + pos, 4); pos += 4; }
                    pos += sl;
                }
            }
        }
        int64_t x;
        if (ts->columns[col].type == SV_TYPE_INT) { int32_t v32; if (pos + 4 > len) return -1; memcpy(&v32, d + pos, 4); x = v32; }
        else { if (pos + 8 > len) return -1; memcpy(&x, d + pos, 8); }
        int64_t v = fp->p[k].v;
        bool ok;
        switch (fp->p[k].op) {
            case OP_EQ: ok = x == v; break;
            case OP_NEQ: ok = x != v; break;
            case OP_LT: ok = x < v; break;
            case OP_GT: ok = x > v; break;
            case OP_LE: ok = x <= v; break;
            default:    ok = x >= v; break;
        }
        if (!ok) return 0;
    }
    return 1;
}

struct TopGate;
static int topg_check(SelectPlan* p, struct TopGate* g, EvalCtx* ec);
static bool topg_add(struct TopGate* g, int row);
static int view_push(SelectPlan* p, int s, EvalCtx* ec, Tuple** cur, int* cap, Tuple* view, const uint8_t* used,
                     const uint8_t* data, size_t len, RID rid, char** sbuf, size_t* scap) {
    Source* S = &p->src[s];
    ExprVec* f = S->fview ? (ExprVec*)S->fview : &p->pre_static[s];   // (intervallo esatto: senza le sue condizioni)
    if (len + 64 > *scap) {                     // riga grande (pagine di overflow): buffer più grande
        char* nb = sv_realloc(*sbuf, len + 64);
        if (!nb) return -1;
        *sbuf = nb;
        *scap = len + 64;
    }
    int fast = S->fast && f == &p->pre_static[s] ? fast_pass((const FastPreds*)S->fast, S->ts, data, len) : -1;
    if (fast == 0) { p->st_scanned[s]++; return 0; }       // scartata senza decodificarla
    if (!tuple_view(view, data, len, S->ts, *sbuf, *scap)) return 0;
    p->st_scanned[s]++;
    if (f->n && fast != 1) {
        cur[s] = view;
        bool keep = xv_all_true(f, ec);
        cur[s] = NULL;
        if (!keep) return 0;
    }
    if (S->topg) {                                         // ORDER BY ... LIMIT: solo se entra fra le migliori
        cur[s] = view;
        int g = topg_check(p, S->topg, ec);
        cur[s] = NULL;
        if (g <= 0) return g;
    }
    Tuple* t = arena_alloc(&S->arena, sizeof(Tuple));
    Value* vals = t ? arena_alloc(&S->arena, sizeof(Value) * (size_t)view->num_values) : NULL;
    if (!vals) return -1;
    S->arena_rows = true;
    t->values = vals;
    t->num_values = view->num_values;
    for (int c = 0; c < view->num_values; c++) {
        vals[c] = view->values[c];
        vals[c].owns_str = false;
        if (!vals[c].is_null && view->values[c].str_val && !is_num_storage(S->ts->columns[c].type) && !used[c]) {
            vals[c].str_val = NULL;            // testo che la query non usa: non copiato (P1.14)
            vals[c].is_null = true;
            continue;
        }
        if (!vals[c].is_null && view->values[c].str_val && !is_num_storage(S->ts->columns[c].type)) {
            size_t l = strlen(view->values[c].str_val) + 1;
            char* cp = arena_alloc(&S->arena, l);
            if (!cp) return -1;
            memcpy(cp, view->values[c].str_val, l);
            vals[c].str_val = cp;
        }
    }
    t->rid = rid;
    if (!source_push(S, t, rid, cap)) return -1;
    if (S->topg && !topg_add(S->topg, S->n - 1)) return -1;
    return 1;
}

// colonne che servono dopo la lettura: tutti i riferimenti meno quelli dei filtri di lettura
static uint8_t* used_after_read(SelectPlan* p, int s) {
    uint8_t* used = sv_malloc(SV_MAX_COLUMNS);
    if (!used) return NULL;
    memcpy(used, p->src[s].needc, SV_MAX_COLUMNS);
    ExprVec* f = &p->pre_static[s];
    for (int i = 0; i < f->n; i++) need_minus(used, s, f->v[i]);
    return used;
}

// righe per RID (indice, intervallo, albero) con la vista e la pagina tenuta fissata fra righe vicine
static bool rids_rows(SelectPlan* p, int s, HeapFile* hf, const RID* rids, int n, EvalCtx* ec, Tuple** cur, int* cap) {
    Source* S = &p->src[s];
    uint8_t* used = used_after_read(p, s);
    Tuple* view = tuple_create(S->ts->num_columns);
    size_t scap = SV_PAGE_SIZE + 64;
    char* sbuf = sv_malloc(scap);
    bool ok = used && view && sbuf;
    HeapKeep hk = {0};
    for (int i = 0; ok && i < n; i++) {
        if (i && !(i & 255) && g_yield_hook && !p->x->trig_depth) g_yield_hook();
        size_t len = 0;
        uint8_t* own = NULL;
        const uint8_t* data = heap_row_kept(hf, rids[i], &hk, &len, &own);
        if (!data) continue;
        if (view_push(p, s, ec, cur, cap, view, used, data, len, rids[i], &sbuf, &scap) < 0) ok = false;
        free(own);
    }
    heap_keep_release(hf, &hk);
    if (view) { for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false; tuple_free(view); }
    free(sbuf);
    free(used);
    return ok;
}

// WHERE colonna_indicizzata = v ORDER BY colonna_intera [DESC] LIMIT n (i commenti di un articolo, gli ordini di un
// cliente): delle righe dell'indice si legge prima solo la colonna dell'ordinamento, poi le righe intere in quell'ordine
// finché n passano i filtri (più quelle a pari merito con l'ultima: l'ordinamento di dopo sceglie fra loro come prima).
// Prima tutte le righe della chiave si valutavano e copiavano (500 righe per 5)
typedef struct { int64_t k; int i; bool null; } PTop;
static int ptop_asc(const void* a, const void* b) {
    const PTop* x = a; const PTop* y = b;
    if (x->k != y->k) return x->k < y->k ? -1 : 1;
    return x->i - y->i;
}
static int ptop_desc(const void* a, const void* b) {
    const PTop* x = a; const PTop* y = b;
    if (x->null != y->null) return x->null ? 1 : -1;      // DESC: i NULL in fondo
    if (x->k != y->k) return x->k > y->k ? -1 : 1;
    return x->i - y->i;
}
// la lista è già in ordine di chiave primaria (RidList.pk_sorted) e si ordina per quella: le righe in ordine (dalla fine
// per DESC) finché need passano i filtri; nessun pari merito (chiave unica)
static bool rids_rows_ordered(SelectPlan* p, int s, HeapFile* hf, const RID* rids, int n, EvalCtx* ec, Tuple** cur, int* cap,
                              bool desc, long need) {
    Source* S = &p->src[s];
    uint8_t* used = used_after_read(p, s);
    Tuple* view = tuple_create(S->ts->num_columns);
    size_t scap = SV_PAGE_SIZE + 64;
    char* sbuf = sv_malloc(scap);
    bool ok = used && view && sbuf;
    HeapKeep hk = {0};
    for (int j = 0; ok && j < n && S->n < need; j++) {
        RID rid = rids[desc ? n - 1 - j : j];
        size_t len = 0;
        uint8_t* own = NULL;
        const uint8_t* data = heap_row_kept(hf, rid, &hk, &len, &own);
        if (!data) continue;
        if (view_push(p, s, ec, cur, cap, view, used, data, len, rid, &sbuf, &scap) < 0) ok = false;
        free(own);
    }
    heap_keep_release(hf, &hk);
    if (view) { for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false; tuple_free(view); }
    free(sbuf);
    free(used);
    return ok;
}

static bool rids_rows_top(SelectPlan* p, int s, HeapFile* hf, const RID* rids, int n, EvalCtx* ec, Tuple** cur, int* cap,
                          int col, bool desc, long need) {
    Source* S = &p->src[s];
    PTop* v = sv_try_malloc(sizeof(PTop) * (size_t)(n ? n : 1));
    Tuple* view = tuple_create(S->ts->num_columns);
    size_t scap = SV_PAGE_SIZE + 64;
    char* sbuf = sv_malloc(scap);
    if (!v || !view || !sbuf) {
        free(v); free(sbuf);
        if (view) tuple_free(view);
        return rids_rows(p, s, hf, rids, n, ec, cur, cap);
    }
    HeapKeep hk = {0};
    int m = 0;
    for (int i = 0; i < n; i++) {
        size_t len = 0;
        uint8_t* own = NULL;
        const uint8_t* data = heap_row_kept(hf, rids[i], &hk, &len, &own);
        if (!data) continue;
        if (len + 64 > scap) {
            char* nb = realloc(sbuf, len + 64);
            if (!nb) { free(own); continue; }
            sbuf = nb;
            scap = len + 64;
        }
        if (tuple_view(view, data, len, S->ts, sbuf, scap)) {
            Value* cv = &view->values[col];
            v[m].null = cv->is_null;
            v[m].k = cv->is_null ? 0 : S->ts->columns[col].type == SV_TYPE_BIGINT ? cv->bigint_val : cv->int_val;
            v[m].i = i;
            m++;
        }
        free(own);
    }
    heap_keep_release(hf, &hk);
    for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false;
    qsort(v, (size_t)m, sizeof(PTop), desc ? ptop_desc : ptop_asc);
    uint8_t* used = used_after_read(p, s);
    bool ok = used != NULL;
    hk = (HeapKeep){0};
    bool have_last = false;
    PTop last = {0};
    for (int j = 0; ok && j < m; j++) {
        if (S->n >= need && have_last && (v[j].null != last.null || v[j].k != last.k)) break;
        size_t len = 0;
        uint8_t* own = NULL;
        const uint8_t* data = heap_row_kept(hf, rids[v[j].i], &hk, &len, &own);
        if (!data) continue;
        int before = S->n;
        if (view_push(p, s, ec, cur, cap, view, used, data, len, rids[v[j].i], &sbuf, &scap) < 0) ok = false;
        if (S->n > before) { last = v[j]; have_last = true; }
        free(own);
    }
    heap_keep_release(hf, &hk);
    for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false;
    tuple_free(view);
    free(sbuf);
    free(used);
    free(v);
    return ok;
}

// righe cambiate da altri con la chiave cercata nella loro versione confermata (key_rows della versione incrementale)
typedef struct { Source* S; ExprVec* f; EvalCtx* ec; Tuple** cur; int s; int* cap; int scanned; bool oom; } KrCtx;
static void kr_push(void* ctx, RID rid, const uint8_t* data, size_t len) {
    KrCtx* k = ctx;
    if (k->oom) return;
    Tuple* t = tuple_deserialize(data, len, k->S->ts);
    if (!t) return;
    t->rid = rid;
    k->scanned++;
    k->cur[k->s] = t;
    if (!xv_all_true(k->f, k->ec)) { tuple_free(t); return; }
    if (!source_push(k->S, t, rid, k->cap)) { tuple_free(t); k->oom = true; }
}

// P1.14: espressione della riga (colonne della query, costanti, funzioni predefinite pure): si può valutare più volte
// sel / nsel: espressioni della SELECT (un alias ha bound = -(k + 1)); depth contro gli alias circolari
static bool expr_pure_row(const ASTExpr* e, ASTExpr* const* sel, int nsel, int depth) {
    if (!e) return true;
    if (depth > 8) return false;
    if (e->type == EXPR_AGG || e->type == EXPR_WINDOW || e->type == EXPR_SUBQUERY || e->type == EXPR_STAR) return false;
    if (e->type == EXPR_COLUMN && (e->outer || e->rt_const)) return false;
    if (e->type == EXPR_COLUMN && e->bound < 0) {
        int k = -e->bound - 1;
        return k < nsel && expr_pure_row(sel[k], sel, nsel, depth + 1);
    }
    if (e->type == EXPR_FUNC && !func_is_pure(e->func)) return false;
    if (!expr_pure_row(e->left, sel, nsel, depth + 1) || !expr_pure_row(e->right, sel, nsel, depth + 1)) return false;
    for (int i = 0; i < e->nargs; i++) if (!expr_pure_row(e->args[i], sel, nsel, depth + 1)) return false;
    return true;
}

typedef struct { SortKey* keys; int nkeys; const bool* desc; const char* nulls; } SortSpec;
static _Thread_local SortSpec g_sort;
static int unit_cmp(const void* pa, const void* pb);

// copia di una riga nell'arena a (come view_push: testi copiati, il resto per valore)
static Tuple* arena_tuple_copy(Arena* a, const Tuple* src, const TableSchema* ts) {
    Tuple* t = arena_alloc(a, sizeof(Tuple));
    Value* vals = t ? arena_alloc(a, sizeof(Value) * (size_t)(src->num_values ? src->num_values : 1)) : NULL;
    if (!vals) return NULL;
    *t = *src;
    t->values = vals;
    for (int c = 0; c < src->num_values; c++) {
        vals[c] = src->values[c];
        vals[c].owns_str = false;
        if (!vals[c].is_null && vals[c].str_val && !is_num_storage(ts->columns[c].type)) {
            size_t l = strlen(src->values[c].str_val) + 1;
            char* cp = arena_alloc(a, l);
            if (!cp) return NULL;
            memcpy(cp, src->values[c].str_val, l);
            vals[c].str_val = cp;
        }
    }
    return t;
}

// P1.14: ORDER BY ... LIMIT senza indice su una tabella letta tutta: un max-heap delle need righe migliori finora per
// (chiavi dell'ordinamento, ordine di arrivo). La chiave di una riga si calcola sulla vista della pagina; se non batte la
// peggiore dell'heap la riga non viene nemmeno copiata. Le righe uscite dall'heap restano nell'arena come "morte" fino
// alla prossima compattazione (stesso ordine di arrivo). Una riga che non è fra le prime need di una parte delle righe
// non lo è nemmeno di tutte, e l'ordine di arrivo resta lo spareggio dell'ordinamento finale (unit_cmp): stesso
// risultato di prima, con memoria per ~need righe invece che per tutta la tabella (1 M righe: +210 MB per 10 righe)
typedef struct TopGate {
    int       nk;
    long      need;
    const bool* desc;
    const char* nulls;
    SortKey*  tmp;          // chiavi della riga candidata
    SortKey*  rk;           // chiavi di ogni riga di S->rows (capk righe x nk)
    bool*     dead;
    int       capk;
    int*      heap;         // indici di riga, la peggiore in cima
    long      hn, ndead;
} TopGate;

static int topg_cmp(const TopGate* g, const SortKey* a, int ia, const SortKey* b, int ib) {
    for (int k = 0; k < g->nk; k++) {
        char nl = g->nulls ? g->nulls[k] : 0;
        if (nl && a[k].null != b[k].null) return (a[k].null == (nl == 'F')) ? -1 : 1;   // come unit_cmp
        int c = key_cmp(&a[k], &b[k]);
        if (c) return g->desc[k] ? -c : c;
    }
    return ia < ib ? -1 : ia > ib;
}
#define TOPG_KEYS(g, r) ((g)->rk + (size_t)(r) * (size_t)(g)->nk)
static void topg_sift_down(TopGate* g, long j) {
    for (;;) {
        long l = 2 * j + 1, r = l + 1, m = j;
        if (l < g->hn && topg_cmp(g, TOPG_KEYS(g, g->heap[l]), g->heap[l], TOPG_KEYS(g, g->heap[m]), g->heap[m]) > 0) m = l;
        if (r < g->hn && topg_cmp(g, TOPG_KEYS(g, g->heap[r]), g->heap[r], TOPG_KEYS(g, g->heap[m]), g->heap[m]) > 0) m = r;
        if (m == j) return;
        int t = g->heap[j]; g->heap[j] = g->heap[m]; g->heap[m] = t;
        j = m;
    }
}

static void topg_free(TopGate* g) {
    if (!g) return;
    for (int k = 0; g->tmp && k < g->nk; k++) free(g->tmp[k].str);
    for (size_t i = 0; g->rk && i < (size_t)g->capk * (size_t)g->nk; i++) free(g->rk[i].str);
    free(g->tmp); free(g->rk); free(g->dead); free(g->heap);
    free(g);
}

static TopGate* topg_new(SelectPlan* p, long need) {
    const ASTNode* n = p->n;
    TopGate* g = sv_try_calloc(1, sizeof(TopGate));
    if (!g) return NULL;
    g->nk = n->select_stmt.num_order;
    g->need = need;
    g->desc = n->select_stmt.order_desc;
    g->nulls = n->select_stmt.order_nulls;
    g->tmp = sv_try_calloc((size_t)g->nk, sizeof(SortKey));
    g->heap = need < INT_MAX ? sv_try_malloc(sizeof(int) * (size_t)(need + 1)) : NULL;
    if (!g->tmp || !g->heap) { topg_free(g); return NULL; }
    return g;
}

// 1 = la riga (vista in cur[s]) entra fra le migliori: le sue chiavi sono in tmp; 0 = scartata; -1 = errore
static int topg_check(SelectPlan* p, TopGate* g, EvalCtx* ec) {
    const ASTNode* n = p->n;
    ASTExpr** sel0 = ec->sel;
    int nsel0 = ec->nsel;
    ec->sel = p->sel;
    ec->nsel = p->nout;
    for (int k = 0; k < g->nk; k++) {
        EvalVal v;
        ASTExpr* o = n->select_stmt.order_exprs[k];
        eval_expr(o->type == EXPR_INT ? p->out[o->int_val - 1].e : o, ec, &v);
        free(g->tmp[k].str);
        g->tmp[k].str = NULL;
        key_set(&g->tmp[k], &v);
    }
    ec->sel = sel0;
    ec->nsel = nsel0;
    if (ec->err[0]) return -1;
    if (g->hn < g->need) return 1;
    // l'ultima arrivata perde i pareggi: entra solo se strettamente migliore della peggiore
    return topg_cmp(g, g->tmp, INT_MAX, TOPG_KEYS(g, g->heap[0]), g->heap[0]) < 0 ? 1 : 0;
}

// la riga appena aggiunta (indice row di S->rows) entra nell'heap con le chiavi di tmp; la peggiore, se di troppo, muore
static bool topg_add(TopGate* g, int row) {
    if (row >= g->capk) {
        int nc = g->capk ? g->capk * 2 : 1024;
        while (nc <= row) nc *= 2;
        SortKey* nk = sv_try_realloc(g->rk, sizeof(SortKey) * (size_t)nc * (size_t)g->nk);
        bool* nd = nk ? sv_try_realloc(g->dead, sizeof(bool) * (size_t)nc) : NULL;
        if (nk) g->rk = nk;
        if (!nk || !nd) return false;
        g->dead = nd;
        memset(g->rk + (size_t)g->capk * (size_t)g->nk, 0, sizeof(SortKey) * (size_t)(nc - g->capk) * (size_t)g->nk);
        memset(g->dead + g->capk, 0, sizeof(bool) * (size_t)(nc - g->capk));
        g->capk = nc;
    }
    memcpy(TOPG_KEYS(g, row), g->tmp, sizeof(SortKey) * (size_t)g->nk);
    memset(g->tmp, 0, sizeof(SortKey) * (size_t)g->nk);           // (i testi ora sono di rk)
    g->dead[row] = false;
    if (g->hn < g->need) {                                        // inserimento nel max-heap
        long j = g->hn++;
        while (j > 0) {
            long up = (j - 1) / 2;
            if (topg_cmp(g, TOPG_KEYS(g, g->heap[up]), g->heap[up], TOPG_KEYS(g, row), row) >= 0) break;
            g->heap[j] = g->heap[up];
            j = up;
        }
        g->heap[j] = row;
        return true;
    }
    int out = g->heap[0];                                         // la peggiore lascia il posto
    g->dead[out] = true;
    g->ndead++;
    for (int k = 0; k < g->nk; k++) { free(TOPG_KEYS(g, out)[k].str); TOPG_KEYS(g, out)[k].str = NULL; }
    g->heap[0] = row;
    topg_sift_down(g, 0);
    return true;
}

// dopo aver tolto le righe morte: map[i] = nuova posizione della riga i (-1 morta), w = righe rimaste. Stesso ordine
// relativo: l'heap resta valido
static void topg_remap(TopGate* g, int n, const int* map, int w) {
    for (int i = 0; i < n; i++) {
        int j = map[i];
        if (j >= 0 && j != i) {
            memcpy(TOPG_KEYS(g, j), TOPG_KEYS(g, i), sizeof(SortKey) * (size_t)g->nk);
            memset(TOPG_KEYS(g, i), 0, sizeof(SortKey) * (size_t)g->nk);
        }
    }
    for (int i = 0; i < n; i++) g->dead[i] = false;
    for (long j = 0; j < g->hn; j++) g->heap[j] = map[g->heap[j]];
    (void)w;
    g->ndead = 0;
}

// toglie le righe morte da S->rows (stesso ordine) e ricostruisce l'arena con le sole vive
static bool topg_compact(Source* S, TopGate* g) {
    if (!g->ndead) return true;
    Arena na = {0};
    int* map = sv_try_malloc(sizeof(int) * (size_t)(S->n ? S->n : 1));
    if (!map) return false;
    int w = 0;
    for (int i = 0; i < S->n; i++) {
        if (g->dead[i]) { map[i] = -1; continue; }
        Tuple* t = arena_tuple_copy(&na, S->rows[i], S->ts);
        if (!t) { arena_free(&na); free(map); return false; }
        map[i] = w;
        S->rows[w] = t;
        S->rids[w] = S->rids[i];
        w++;
    }
    topg_remap(g, S->n, map, w);
    free(map);
    arena_free(&S->arena);
    S->arena = na;
    S->n = w;
    return true;
}

static bool scan_rows(SelectPlan* p, int s, HeapScan* scan, long scan_max, EvalCtx* ec, Tuple** cur, int* cap, bool* ended,
                      long top_need) {
    Source* S = &p->src[s];
                uint8_t* used = used_after_read(p, s);
                // scansione: le righe vengono lette senza allocare e copiate solo se passano i filtri
                Tuple* view = tuple_create(S->ts->num_columns);
                size_t scap = SV_PAGE_SIZE + 64;
                char* sbuf = sv_malloc(scap);
                bool ok = view && sbuf;
                *ended = false;
                RID rid;
                size_t len;
                const uint8_t* data;
                FastPreds fp;
                if (fast_preds(p, s, &p->pre_static[s], &fp)) S->fast = &fp;
                if (top_need > 0 && ok) S->topg = topg_new(p, top_need);    // (senza memoria: la lettura normale)
                unsigned ny = 0;
                while (ok && !(scan_max >= 0 && S->n >= scan_max)) {
                    if (!(++ny & 255) && g_yield_hook && !p->x->trig_depth) g_yield_hook();   // (statement di scrittura)
                    if ((data = heap_scan_next_raw(scan, &rid, &len)) == NULL) { *ended = true; break; }
                    // copia nell'arena della sorgente: nessuna malloc per riga
                    if (view_push(p, s, ec, cur, cap, view, used, data, len, rid, &sbuf, &scap) < 0) ok = false;
                    // ORDER BY ... LIMIT senza indice: righe morte (uscite dall'heap) tolte ogni need + 32 768
                    if (ok && S->topg && ((TopGate*)S->topg)->ndead > top_need + 32768 && !topg_compact(S, S->topg)) ok = false;
                }
                if (ok && S->topg && !topg_compact(S, S->topg)) ok = false;
                topg_free(S->topg);
                S->topg = NULL;
                S->fast = NULL;
                if (view) { for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false; tuple_free(view); }
                free(sbuf);
                free(used);
                return ok;
}

// P1.15: righe nell'ordine dell'albero fino a need (ORDER BY ... LIMIT)
typedef struct { SelectPlan* p; int s; HeapFile* hf; EvalCtx* ec; Tuple** cur; int* cap; HeapKeep hk; uint8_t* used; Tuple* view;
                 char* sbuf; size_t scap; long need; bool ok; } OlimCtx;
static bool olim_cb(void* ctx, const char* key, const RID* rids, int n) {
    (void)key;
    OlimCtx* o = ctx;
    for (int i = 0; i < n && o->ok; i++) {
        size_t len = 0;
        uint8_t* own = NULL;
        const uint8_t* data = heap_row_kept(o->hf, rids[i], &o->hk, &len, &own);
        if (data && view_push(o->p, o->s, o->ec, o->cur, o->cap, o->view, o->used, data, len, rids[i], &o->sbuf, &o->scap) < 0) o->ok = false;
        free(own);
    }
    return o->ok && o->p->src[o->s].n < o->need;
}

// P1.14: gli aggregati dell'espressione, se tutti calcolabili durante la scansione (COUNT / SUM / AVG / MIN / MAX senza
// DISTINCT, su espressioni della tabella senza subquery): posto + 1 in agg_slot. false = no (si fa sui gruppi di righe)
static bool gagg_plain(const ASTExpr* e) {                // nessun aggregato, finestra o subquery dentro
    if (!e) return true;
    if (e->type == EXPR_AGG || e->type == EXPR_WINDOW || e->type == EXPR_SUBQUERY) return false;
    if (e->type == EXPR_COLUMN && (e->outer || e->rt_const)) return false;
    if (!gagg_plain(e->left) || !gagg_plain(e->right)) return false;
    for (int i = 0; i < e->nargs; i++) if (!gagg_plain(e->args[i])) return false;
    return true;
}
static bool gagg_collect(ASTExpr* e, struct GroupAggs* g) {
    if (!e) return true;
    if (e->type == EXPR_WINDOW || e->type == EXPR_SUBQUERY) return false;
    if (e->type == EXPR_AGG) {
        int k = agg_kind(e->func);
        if (k == AGG_OTHER || e->agg_distinct || e->nargs > 1 || (e->nargs == 1 && !gagg_plain(e->args[0]))) return false;
        if (e->nargs == 0 && k != AGG_COUNT) return false;
        for (int i = 0; i < g->nagg; i++) if (g->agg[i] == e) return true;
        if (g->nagg >= 64) return false;
        g->agg[g->nagg++] = e;
        return true;
    }
    if (!gagg_collect(e->left, g) || !gagg_collect(e->right, g)) return false;
    for (int i = 0; i < e->nargs; i++) if (!gagg_collect(e->args[i], g)) return false;
    return true;
}

// la scansione che aggrega: filtri sulla vista, chiave del gruppo (stessi confronti del raggruppamento di arm_exec),
// prima riga di un gruppo nuovo copiata come le altre righe lette, poi un passo per ogni aggregato
static bool gagg_scan(SelectPlan* p, int s, HeapFile* hf, struct GroupAggs* g, EvalCtx* ec, Tuple** cur, int* cap) {
    Source* S = &p->src[s];
    const ASTNode* n = p->n;
    ExprVec* f = &p->pre_static[s];
    int ng = n->select_stmt.num_group;
    uint8_t* used = used_after_read(p, s);
    Tuple* view = tuple_create(S->ts->num_columns);
    size_t scap = SV_PAGE_SIZE + 64;
    char* sbuf = sv_malloc(scap);
    EvalVal* kv = sv_malloc(sizeof(EvalVal) * (size_t)(ng ? ng : 1));
    HeapScan* scan = heap_scan_open(hf, S->ts);
    if (p->may_yield) heap_scan_allow_yield(scan);    // (query principale: può cedere il motore fra le pagine)
    HMap gm = {0};
    SortKey* gk = NULL;
    int capg = 0, ngroups = 0;
    ASTExpr** sel0 = ec->sel;                   // GROUP BY alias: le espressioni della SELECT
    int nsel0 = ec->nsel;
    ec->sel = p->sel;
    ec->nsel = p->nout;
    bool ok = used && view && sbuf && kv && scan;
    RID rid;
    size_t len;
    const uint8_t* data;
    FastPreds fp;
    bool fast = fast_preds(p, s, f, &fp);
    unsigned ny = 0;
    while (ok && (data = heap_scan_next_raw(scan, &rid, &len)) != NULL) {
        if (!(++ny & 255) && g_yield_hook && !p->x->trig_depth) g_yield_hook();
        int fr = fast ? fast_pass(&fp, S->ts, data, len) : -1;
        if (fr == 0) continue;                                 // scartata senza decodificarla
        if (len + 64 > scap) {
            char* nb = sv_realloc(sbuf, len + 64);
            if (!nb) { ok = false; break; }
            sbuf = nb;
            scap = len + 64;
        }
        if (!tuple_view(view, data, len, S->ts, sbuf, scap)) continue;
        cur[s] = view;
        if (f->n && fr != 1 && !xv_all_true(f, ec)) { cur[s] = NULL; continue; }
        uint64_t h = 0x84222325cbf29ce4ULL;
        for (int k = 0; k < ng; k++) {
            eval_expr(n->select_stmt.group_exprs[k], ec, &kv[k]);
            h = mix64(h ^ ev_hash(&kv[k]));
        }
        int found = -1;
        for (size_t j = gm.cap ? h & (gm.cap - 1) : 0; gm.cap && gm.v[j] >= 0; j = (j + 1) & (gm.cap - 1))
            if (gm.h[j] == h) {
                bool eq = true;
                for (int k = 0; k < ng && eq; k++) eq = ev_eq_key(&kv[k], &gk[(size_t)gm.v[j] * (size_t)ng + (size_t)k]);
                if (eq) { found = gm.v[j]; break; }
            }
        if (found < 0) {
            if (ngroups >= capg) {
                int nc = capg ? capg * 2 : 64;
                SortKey* nk = sv_realloc(gk, sizeof(SortKey) * (size_t)nc * (size_t)(ng ? ng : 1));
                if (!nk) { ok = false; break; }
                gk = nk;
                capg = nc;
            }
            for (int k = 0; k < ng; k++) key_set(&gk[(size_t)ngroups * (size_t)ng + (size_t)k], &kv[k]);
            if (!hmap_put(&gm, h, ngroups)) { ok = false; break; }
            if (ngroups / GAGG_BLOCK >= g->nblocks) {                       // un blocco di accumulatori in più
                if (g->nblocks == g->capblocks) {
                    int nc = g->capblocks ? g->capblocks * 2 : 8;
                    AggAcc** nb = sv_realloc(g->blocks, sizeof(AggAcc*) * (size_t)nc);
                    if (!nb) { ok = false; break; }
                    g->blocks = nb;
                    g->capblocks = nc;
                }
                g->blocks[g->nblocks] = sv_malloc(sizeof(AggAcc) * (size_t)GAGG_BLOCK * (size_t)(g->nagg ? g->nagg : 1));
                if (!g->blocks[g->nblocks]) { ok = false; break; }
                g->nblocks++;
            }
            for (int k = 0; k < g->nagg; k++) agg_acc_init(gagg_acc(g, ngroups, k), g->agg[k]);
            found = ngroups++;
            g->ngroups = ngroups;
            cur[s] = NULL;
            // la prima riga del gruppo, come le righe lette normalmente (colonne non aggregate e chiavi del gruppo)
            if (view_push(p, s, ec, cur, cap, view, used, data, len, rid, &sbuf, &scap) < 0) { ok = false; break; }
            cur[s] = view;
        }
        for (int k = 0; k < g->nagg && ok; k++) {
            AggAcc* a = gagg_acc(g, found, k);
            if (g->agg[k]->nargs == 0) { a->count++; continue; }      // COUNT(*)
            EvalVal v;
            eval_expr(g->agg[k]->args[0], ec, &v);
            if (!v.null && !agg_acc_step(a, &v, ec)) ok = false;
        }
        cur[s] = NULL;
        if (ec->err[0]) { sv_strlcpy(p->err, sizeof(p->err), ec->err); ok = false; }
    }
    ec->sel = sel0;
    ec->nsel = nsel0;
    if (scan) heap_scan_close(scan);
    for (size_t i = 0; gk && i < (size_t)ngroups * (size_t)ng; i++) free(gk[i].str);
    free(gk);
    hmap_free(&gm);
    free(kv);
    if (view) { for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false; tuple_free(view); }
    free(sbuf);
    free(used);
    if (ok && (sv_scan_cancelled() || heap_damage(NULL, 0))) { snprintf(p->err, sizeof(p->err), "Query cancelled"); ok = false; }
    return ok;
}

static bool plan_load(SelectPlan* p) {
    if (p->loaded) return true;
    p->loaded = true;
    // colonne lette per indice, non attraverso un'espressione: chiave di ricerca, intervallo, NATURAL / USING
    for (int s = 0; s < p->nsrc; s++) {
        src_need(&p->src[s], p->probe_col[s]);
        src_need(&p->src[s], p->range_col[s]);
        for (int c = 0; c < p->using_n[s]; c++) {
            int v = p->using_left[s] ? p->using_left[s][c] : 0;
            if (v > 0) { src_need(&p->src[s], c); if (BOUND_SRC(v) < p->nsrc) src_need(&p->src[BOUND_SRC(v)], BOUND_COL(v)); }
        }
    }
    // LIMIT senza ORDER BY, raggruppamenti, DISTINCT, finestre, join né condizioni dopo la lettura: la lettura della
    // tabella si ferma a OFFSET + LIMIT righe (prima: letta e copiata tutta, poi tagliata)
    long scan_max = -1;
    {
        const ASTNode* n = p->n;
        if (p->nsrc == 1 && n->select_stmt.has_limit && n->select_stmt.limit >= 0 && n->select_stmt.offset >= 0 &&
            !n->select_stmt.calc_found && !p->grouped && !n->select_stmt.num_order && !n->select_stmt.distinct && !p->nwins &&
            !p->resid.n && !p->pre_dyn[0].n && !p->compound && !p->next_arm && !p->correlated && !p->src[0].lateral)
            scan_max = (long)n->select_stmt.offset + n->select_stmt.limit;
        if (p->batch > 0) scan_max = p->batch;            // a blocchi (mai insieme a LIMIT: vedi plan_streamable)
    }
    // P1.15: ORDER BY colonna intera indicizzata [DESC] LIMIT n su una tabella: le righe nell'ordine dell'albero su
    // disco finché OFFSET + LIMIT passano i filtri (l'ordinamento di dopo le rimette in fila: stesso risultato). Prima
    // si leggeva tutta la tabella (5 milioni di righe: 870 ms per 10 righe). ASC su una colonna che ammette NULL no
    // (i NULL vengono prima e l'albero non li ha); se l'albero finisce prima, la lettura normale
    int olim_col = -1;
    bool olim_desc = false;
    long olim_need = 0;
    {
        const ASTNode* n = p->n;
        const ASTExpr* oe = n->select_stmt.num_order == 1 ? n->select_stmt.order_exprs[0] : NULL;
        if (oe && p->nsrc == 1 && n->select_stmt.has_limit && n->select_stmt.limit >= 0 && n->select_stmt.offset >= 0 &&
            !n->select_stmt.calc_found && !p->grouped && !n->select_stmt.distinct && !p->nwins && !p->resid.n &&
            !p->pre_dyn[0].n && !p->compound && !p->next_arm && !p->correlated && !p->src[0].lateral && p->batch <= 0 &&
            p->probe_col[0] < 0 && p->range_col[0] < 0 && !p->src[0].is_view && p->src[0].ts &&
            oe->type == EXPR_COLUMN && oe->bound > 0 && !oe->outer && BOUND_SRC(oe->bound) == 0 &&
            (!n->select_stmt.order_nulls || !n->select_stmt.order_nulls[0])) {
            int c = BOUND_COL(oe->bound);
            bool desc = n->select_stmt.order_desc && n->select_stmt.order_desc[0];
            const Column* col = &p->src[0].ts->columns[c];
            bool nullable = col->nullable && !col->primary_key;
            if ((col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT) && (desc || !nullable)) {
                olim_col = c;
                olim_desc = desc;
                olim_need = (long)n->select_stmt.offset + n->select_stmt.limit;
            }
        }
    }
    // la stessa forma con una colonna indicizzata = costante: vedi rids_rows_top
    int ptop_col = -1;
    bool ptop_desc_ = false;
    long ptop_need = 0;
    {
        const ASTNode* n = p->n;
        const ASTExpr* oe = n->select_stmt.num_order == 1 ? n->select_stmt.order_exprs[0] : NULL;
        if (olim_col < 0 && oe && p->nsrc == 1 && n->select_stmt.has_limit && n->select_stmt.limit >= 0 && n->select_stmt.offset >= 0 &&
            n->select_stmt.offset + n->select_stmt.limit <= 10000 &&
            !n->select_stmt.calc_found && !p->grouped && !n->select_stmt.distinct && !p->nwins && !p->resid.n &&
            !p->pre_dyn[0].n && !p->compound && !p->next_arm && !p->correlated && !p->src[0].lateral && p->batch <= 0 &&
            p->probe_col[0] >= 0 && !p->probe_dyn[0] && !p->src[0].is_view && p->src[0].ts &&
            oe->type == EXPR_COLUMN && oe->bound > 0 && !oe->outer && BOUND_SRC(oe->bound) == 0 &&
            (!n->select_stmt.order_nulls || !n->select_stmt.order_nulls[0])) {
            int c = BOUND_COL(oe->bound);
            bool desc = n->select_stmt.order_desc && n->select_stmt.order_desc[0];
            const Column* col = &p->src[0].ts->columns[c];
            bool nullable = col->nullable && !col->primary_key;
            if ((col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT) && (desc || !nullable)) {
                ptop_col = c;
                ptop_desc_ = desc;
                ptop_need = (long)n->select_stmt.offset + n->select_stmt.limit;
            }
        }
    }
    // SELECT MIN(c) / MAX(c) FROM t [WHERE ...] con c intera indicizzata: la prima riga dell'albero (crescente per MIN,
    // decrescente per MAX) che passa i filtri basta (i NULL non contano negli aggregati; nessuna riga: la lettura normale)
    {
        const ASTNode* n = p->n;
        const ASTExpr* a = p->nout == 1 ? p->sel[0] : NULL;
        if (olim_col < 0 && a && a->type == EXPR_AGG && (!strcmp(a->func, "MAX") || !strcmp(a->func, "MIN")) && !a->agg_distinct &&
            a->nargs >= 1 && a->args[0] && a->args[0]->type == EXPR_COLUMN && a->args[0]->bound > 0 && !a->args[0]->outer &&
            BOUND_SRC(a->args[0]->bound) == 0 && p->nsrc == 1 && p->grouped && !n->select_stmt.num_group && !n->select_stmt.having &&
            !n->select_stmt.distinct && !p->nwins && !p->resid.n && !p->pre_dyn[0].n && !p->compound && !p->next_arm &&
            !p->correlated && !p->src[0].lateral && p->batch <= 0 && p->probe_col[0] < 0 && p->range_col[0] < 0 &&
            !p->src[0].is_view && p->src[0].ts) {
            int c = BOUND_COL(a->args[0]->bound);
            const Column* col = &p->src[0].ts->columns[c];
            if (col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT) {
                olim_col = c;
                olim_desc = !strcmp(a->func, "MAX");
                olim_need = 1;
            }
        }
    }
    // P1.14: GROUP BY (o solo aggregati) su una tabella, aggregati semplici: per gruppo una riga (la prima, per le colonne
    // non aggregate, come prima) e gli accumulatori, invece di tutte le righe (5 milioni di righe: +858 MB)
    struct GroupAggs* gg = NULL;
    {
        const ASTNode* n = p->n;
        if (olim_col < 0 && p->grouped && p->nsrc == 1 && !n->select_stmt.distinct && !p->nwins && !p->resid.n && !p->pre_dyn[0].n &&
            !p->compound && !p->next_arm && !p->correlated && !p->src[0].lateral && p->batch <= 0 && p->probe_col[0] < 0 &&
            p->range_col[0] < 0 && !p->src[0].is_view && p->src[0].ts && !p->src[0].loaded && !p->src[0].bscan) {
            gg = sv_try_calloc(1, sizeof(*gg));
            bool okg = gg != NULL;
            for (int j = 0; okg && j < p->nout; j++) okg = gagg_collect(p->sel[j], gg);
            okg = okg && gagg_collect(n->select_stmt.having, gg);
            for (int j = 0; okg && j < n->select_stmt.num_order; j++) okg = gagg_collect(n->select_stmt.order_exprs[j], gg);
            for (int j = 0; okg && j < n->select_stmt.num_group; j++) okg = gagg_plain(n->select_stmt.group_exprs[j]);
            // (anche senza aggregati: GROUP BY colonne, una riga per gruppo invece di tutte)
            if (!okg || (!gg->nagg && !n->select_stmt.num_group)) { free(gg); gg = NULL; }
            else for (int j = 0; j < gg->nagg; j++) gg->agg[j]->agg_slot = (int16_t)(j + 1);
        }
    }
    // P1.14: ORDER BY ... LIMIT su una tabella letta tutta, senza indice per l'ordinamento: la scansione tiene solo le
    // righe che possono entrare nelle prime OFFSET + LIMIT (TopGate). Prima tutte: 1 M righe +210 MB per 10 righe
    long top_need = 0;
    {
        const ASTNode* n = p->n;
        // (con olim_col la lettura normale serve solo se l'albero non c'è o non basta: allora vale anche qui)
        if (ptop_col < 0 && !gg && p->nsrc == 1 && n->select_stmt.num_order > 0 && n->select_stmt.has_limit &&
            n->select_stmt.limit > 0 && n->select_stmt.offset >= 0 && !n->select_stmt.calc_found && !p->grouped &&
            !n->select_stmt.distinct && !p->nwins && !p->resid.n && !p->pre_dyn[0].n && !p->compound && !p->next_arm &&
            !p->correlated && !p->src[0].lateral && p->batch <= 0 && p->probe_col[0] < 0 && p->range_col[0] < 0 &&
            !p->src[0].is_view && p->src[0].ts && !p->src[0].loaded && !p->src[0].bscan) {
            bool okt = true;
            for (int k = 0; okt && k < n->select_stmt.num_order; k++) {
                const ASTExpr* o = n->select_stmt.order_exprs[k];
                if (o->type == EXPR_INT) okt = o->int_val >= 1 && o->int_val <= p->nout && expr_pure_row(p->out[o->int_val - 1].e, p->sel, p->nout, 0);
                else okt = expr_pure_row(o, p->sel, p->nout, 0);
            }
            long need = (long)n->select_stmt.offset + n->select_stmt.limit;
            if (okt && need <= (1L << 20)) top_need = need;        // (oltre ~1 M righe da tenere il guadagno è poco)
        }
    }
    Database* db = catalog_current_db(p->x->catalog);
    Tuple* cur[MAX_SOURCES] = {0};
    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.src = p->src; ec.nsrc = p->nsrc; ec.cur = cur; ec.x = p->x;
    for (int s = 0; s < p->nsrc; s++) {
        Source* S = &p->src[s];
        ExprVec* f = &p->pre_static[s];
        if (S->loaded) {                                       // vista / WITH / derivata: filtro sulle righe
            if (f->n) {
                int w = 0;
                for (int i = 0; i < S->n; i++) {
                    cur[s] = S->rows[i];
                    if (xv_all_true(f, &ec)) { S->rows[w] = S->rows[i]; S->rids[w] = S->rids[i]; w++; }
                    else tuple_free(S->rows[i]);
                }
                S->n = w;
                cur[s] = NULL;
            }
        } else if (S->bscan) {                                // lettura a blocchi: il blocco successivo
            S->loaded = true;
            int cap = 0;
            bool ended = true;
            bool ok = scan_rows(p, s, S->bscan, p->batch, &ec, cur, &cap, &ended, 0);
            S->bmore = ok && !ended;
            if (!S->bmore) { heap_scan_close(S->bscan); free(S->bhf); S->bscan = NULL; S->bhf = NULL; }
            if (!ok) { snprintf(p->err, sizeof(p->err), "Out of memory while reading '%.64s'", S->table); return false; }
            cur[s] = NULL;
        } else {
            S->loaded = true;
            // aperta prima senza la mappa delle pagine (che legge tutta la catena): una ricerca per chiave legge solo
            // le pagine delle righe trovate; per l'intervallo e la scansione si riapre completa qui sotto
            HeapFile* hf = heap_open_read(p->x->bp, S->ts->root_page_id, S->ts->num_pages);
            if (!hf) { snprintf(p->err, sizeof(p->err), "Failed to read table '%.64s'", S->table); return false; }
            int cap = 0;
            bool done = false;
            if (s == 0 && gg) {
                free(hf);
                hf = heap_open(p->x->bp, S->ts->root_page_id, S->ts->num_pages);
                if (!hf) { gaggs_free(gg); snprintf(p->err, sizeof(p->err), "Failed to read table '%.64s'", S->table); return false; }
                if (!gagg_scan(p, s, hf, gg, &ec, cur, &cap)) { gaggs_free(gg); free(hf); if (!p->err[0]) snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                gaggs_free(p->gaggs);
                p->gaggs = gg;
                gg = NULL;
                done = true;
            }
            if (s == 0 && olim_col >= 0 && db) {
                int ti = tree_for(S->ts, olim_col);
                MemIndex* have = ti >= 0 ? mi_peek(S->db[0] ? S->db : db->name, S->ts->name, S->ts->columns[olim_col].name) : NULL;
                if (ti >= 0 && (S->ts->tree_ci[ti] & TREE_ORD) && !heap_snapshot_active(S->ts->root_page_id) && (!have || have->base_root)) {
                    OlimCtx oc = { p, s, hf, &ec, cur, &cap, {0}, used_after_read(p, s), tuple_create(S->ts->num_columns),
                                   NULL, SV_PAGE_SIZE + 64, olim_need, true };
                    oc.sbuf = sv_malloc(oc.scap);
                    if (oc.used && oc.view && oc.sbuf) {
                        bool read = bpt_range(p->x->bp, S->ts->tree_root[ti], NULL, NULL, olim_desc, olim_cb, &oc);
                        if (read && oc.ok && S->n >= olim_need) { done = true; p->used_index[s] = true; p->used_tree[s] = true; }
                        else S->n = 0;                     // l'albero non basta (NULL, errore): la lettura normale
                    }
                    heap_keep_release(hf, &oc.hk);
                    if (oc.view) { for (int c = 0; c < oc.view->num_values; c++) oc.view->values[c].owns_str = false; tuple_free(oc.view); }
                    free(oc.sbuf);
                    free(oc.used);
                    if (!oc.ok) { free(hf); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                }
            }
            // P1.18: versione confermata (altre transazioni hanno righe aperte nella tabella) e ricerca per chiave con un
            // indice già in memoria: le righe dell'indice nella loro versione confermata (quelle nuove non confermate
            // spariscono), più quelle che altri hanno modificato (la loro versione confermata può avere la chiave
            // cercata anche se quella attuale no) e quelle che altri hanno cancellato; tutte passano dal filtro, che
            // contiene l'uguaglianza. Prima si leggeva tutta la tabella (su una tabella grande, secondi per una riga)
            const HeapSnapshot* snp = p->probe_col[s] >= 0 && !p->probe_dyn[s] && db ? heap_snapshot_of(S->ts->root_page_id) : NULL;
            if (snp && col_is_indexed(S->ts, p->probe_col[s])) {
                EvalVal kv;
                eval_expr(p->probe_key[s], &ec, &kv);
                char key[KEY_BUF];
                bool keyed = probe_text_ci(&kv, S->ts->columns[p->probe_col[s]].type, key, sizeof(key), col_is_ci(S->ts, p->probe_col[s]));
                MemIndex* ix = keyed ? mi_peek(S->db[0] ? S->db : db->name, S->ts->name, S->ts->columns[p->probe_col[s]].name) : NULL;
                const RidList* l = ix ? mi_lookup(ix, key) : NULL;
                int ln = l ? l->n : 0;
                if (ix && snp->inc && snp->key_rows && ln <= 256 && range_worth(S, ln)) {
                    // versione confermata incrementale: le righe dell'indice non toccate da altri, più quelle cambiate la
                    // cui versione confermata ha la chiave (key_rows: mappa chiave -> origini, senza passare tutte le righe)
                    bool oom = false;
                    int st = 0;
                    for (int i = 0; i < ln && !oom; i++) {
                        const uint8_t* rd = NULL;
                        size_t rl = 0;
                        if (heap_snapshot_lookup(snp, l->r[i], &rd, &rl) != 0) continue;   // nuova o cambiata: sotto
                        Tuple* t = heap_get(hf, l->r[i], S->ts);
                        if (!t) continue;
                        st++;
                        cur[s] = t;
                        if (!xv_all_true(f, &ec)) { tuple_free(t); continue; }
                        if (!source_push(S, t, l->r[i], &cap)) { tuple_free(t); oom = true; }
                    }
                    KrCtx kc = { S, f, &ec, cur, s, &cap, 0, false };
                    int kn = oom ? 0 : snp->key_rows(snp->inc, S->ts, p->probe_col[s], key, kr_push, &kc);
                    oom = oom || kc.oom;
                    cur[s] = NULL;
                    if (kn >= 0) {                                        // (-1: memoria, si legge come sotto)
                        done = true;
                        p->used_index[s] = true;
                        p->probe_rows[s] = ln;
                        p->st_scanned[s] += st + kc.scanned;
                        if (oom) { free(hf); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                    } else {
                        for (int i = 0; i < S->n; i++) tuple_free(S->rows[i]);
                        S->n = 0;
                    }
                }
                if (!done && ix && !snp->inc && ln <= 256 && range_worth(S, ln + snp->nrepl + snp->nextra)) {
                    done = true;
                    p->used_index[s] = true;
                    p->probe_rows[s] = ln;
                    bool oom = false;
                    for (int i = 0; i < ln && !oom; i++) {
                        Tuple* t = heap_get(hf, l->r[i], S->ts);           // versione confermata, NULL se nuova
                        if (!t) continue;
                        p->st_scanned[s]++;
                        cur[s] = t;
                        if (!xv_all_true(f, &ec)) { tuple_free(t); continue; }
                        if (!source_push(S, t, l->r[i], &cap)) { tuple_free(t); oom = true; }
                    }
                    for (int k = 0; k < snp->nrepl && !oom; k++) {         // modificate da altri, fuori dall'elenco
                        bool seen = false;
                        for (int i = 0; i < ln && !seen; i++)
                            seen = l->r[i].page_id == snp->repl_rid[k].page_id && l->r[i].slot_id == snp->repl_rid[k].slot_id;
                        if (seen) continue;
                        Tuple* t = tuple_deserialize(snp->repl[k], snp->repl_len[k], S->ts);
                        if (!t) continue;
                        t->rid = snp->repl_rid[k];
                        p->st_scanned[s]++;
                        cur[s] = t;
                        if (!xv_all_true(f, &ec)) { tuple_free(t); continue; }
                        if (!source_push(S, t, snp->repl_rid[k], &cap)) { tuple_free(t); oom = true; }
                    }
                    for (int k = 0; k < snp->nextra && !oom; k++) {        // cancellate da altri
                        Tuple* t = tuple_deserialize(snp->extra[k], snp->extra_len[k], S->ts);
                        if (!t) continue;
                        RID xr = { 0xFFFFFFFFu, (uint16_t)k };
                        t->rid = xr;
                        p->st_scanned[s]++;
                        cur[s] = t;
                        if (!xv_all_true(f, &ec)) { tuple_free(t); continue; }
                        if (!source_push(S, t, xr, &cap)) { tuple_free(t); oom = true; }
                    }
                    cur[s] = NULL;
                    if (oom) { free(hf); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                }
            }
            // accesso con indice: colonna indicizzata = costante
            if (!done && !snp && p->probe_col[s] >= 0 && !p->probe_dyn[s] && db && col_is_indexed(S->ts, p->probe_col[s])) {
                EvalVal kv;
                eval_expr(p->probe_key[s], &ec, &kv);
                char key[KEY_BUF];
                bool keyed = probe_text_ci(&kv, S->ts->columns[p->probe_col[s]].type, key, sizeof(key), col_is_ci(S->ts, p->probe_col[s]));
                // albero su disco (P1.6): radice e foglia invece di costruire l'indice leggendo tutta la tabella
                bool tree_answered = false;          // l'albero ha risposto (anche "troppe righe": si legge tutto)
                if (keyed) {
                    RID* tr = NULL;
                    int tn = 0;
                    int tf = tree_probe(p->x, S->db[0] ? S->db : db->name, S->ts, p->probe_col[s], key, &tr, &tn);
                    if (tf >= 0) { p->probe_rows[s] = tn; tree_answered = true; }
                    if (tf >= 0 && range_worth(S, tn)) {
                        done = true;
                        p->used_index[s] = true;
                        p->used_tree[s] = true;
                        bool rok = s == 0 && ptop_col >= 0 && tn > 2 * ptop_need + 8
                                   ? rids_rows_top(p, s, hf, tr, tn, &ec, cur, &cap, ptop_col, ptop_desc_, ptop_need)
                                   : rids_rows(p, s, hf, tr, tn, &ec, cur, &cap);
                        if (!rok) { free(tr); free(hf); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                    }
                    free(tr);
                }
                // un valore che non diventa una chiave della colonna (testo contro numero, ...): si legge tutto
                MemIndex* ix = !done && !tree_answered && (keyed || kv.null) ? mi_get(p->x, S->db[0] ? S->db : db->name, S->ts, p->probe_col[s]) : NULL;
                const RidList* l = ix && keyed ? mi_lookup(ix, key) : NULL;
                if (ix) p->probe_rows[s] = l ? l->n : 0;
                // un valore frequente (più di un quarto delle righe, come per gli intervalli): leggere tutte le
                // pagine in ordine costa meno di saltare da una riga all'altra (P1.13)
                if (ix && l && !range_worth(S, l->n)) ix = NULL;
                if (ix) {
                    done = true;
                    p->used_index[s] = true;
                    bool rok = !l || (s == 0 && ptop_col >= 0 && ptop_col == ix->pkcol && l->pk_sorted
                                      ? rids_rows_ordered(p, s, hf, l->r, l->n, &ec, cur, &cap, ptop_desc_, ptop_need)
                                      : s == 0 && ptop_col >= 0 && l->n > 2 * ptop_need + 8
                                      ? rids_rows_top(p, s, hf, l->r, l->n, &ec, cur, &cap, ptop_col, ptop_desc_, ptop_need)
                                      : rids_rows(p, s, hf, l->r, l->n, &ec, cur, &cap));
                    if (!rok) { free(hf); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                }
            }
            if (!done) {
                free(hf);
                hf = heap_open(p->x->bp, S->ts->root_page_id, S->ts->num_pages);
                if (!hf) { snprintf(p->err, sizeof(p->err), "Failed to read table '%.64s'", S->table); return false; }
            }
            // scansione per intervallo con l'indice ordinato
            if (!done && p->range_col[s] >= 0) {
                RID* rids = NULL;
                int nr = 0;
                if (range_rids(p, s, &ec, &rids, &nr)) {
                    p->range_rows[s] = nr;
                    if (range_worth(S, nr)) {
                        done = true;
                        p->used_index[s] = true;
                        // colonna intera, estremi interi esatti e condizioni inclusive: l'indice dà proprio quelle righe, le
                        // due condizioni non si ricontrollano riga per riga (un intervallo di 1 000 righe: un quarto del tempo)
                        ExprVec fx = {0};
                        ASTExpr* fxv[64];
                        if (is_int_type(S->ts->columns[p->range_col[s]].type) && f->n <= 64) {
                            bool exact = true;
                            for (int k = 0; k < 2 && exact; k++) {
                                ASTExpr* b = k ? p->range_hi[s] : p->range_lo[s];
                                if (!b) continue;
                                if (!S->rcond[k]) { exact = false; break; }
                                EvalVal bv;
                                eval_expr(b, &ec, &bv);
                                exact = !bv.null && bv.is_int;
                            }
                            if (exact) {
                                fx.v = fxv;
                                for (int k = 0; k < f->n; k++) if (f->v[k] != S->rcond[0] && f->v[k] != S->rcond[1]) fxv[fx.n++] = f->v[k];
                                S->fview = &fx;
                            }
                        }
                        bool rok = rids_rows(p, s, hf, rids, nr, &ec, cur, &cap);
                        S->fview = NULL;
                        if (!rok) {
                            free(rids); free(hf);
                            snprintf(p->err, sizeof(p->err), "Out of memory");
                            return false;
                        }
                    }
                    free(rids);
                }
            }
            if (!done) {
                HeapScan* scan = heap_scan_open(hf, S->ts);
                if (p->may_yield) heap_scan_allow_yield(scan);
                bool ended = true;
                bool ok = scan && scan_rows(p, s, scan, scan_max, &ec, cur, &cap, &ended, s == 0 ? top_need : 0);
                if (ok && p->batch > 0 && !ended) {           // lettura a blocchi: la scansione continua dopo
                    S->bscan = scan;
                    S->bhf = hf;
                    S->bmore = true;
                    hf = NULL;
                } else if (scan) heap_scan_close(scan);
                if (!ok) { free(hf); snprintf(p->err, sizeof(p->err), "Out of memory while reading '%.64s'", S->table); return false; }
            }
            free(hf);
            cur[s] = NULL;
        }
        if (ec.err[0]) { sv_strlcpy(p->err, sizeof(p->err), ec.err); return false; }
        if (S->is_view && !p->st_scanned[s]) p->st_scanned[s] = S->n;
        p->st_loaded[s] = S->n;
        // subquery correlata: tabella hash sulla colonna di ricerca, costruita una volta
        if (p->probe_col[s] >= 0 && p->probe_dyn[s]) {
            int col = p->probe_col[s];
            DataType kt = S->ts->columns[col].type;
            p->pnext[s] = sv_malloc(sizeof(int) * (size_t)(S->n ? S->n : 1));
            if (!p->pnext[s]) { snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
            for (int r = S->n - 1; r >= 0; r--) {
                char key[KEY_BUF];
                p->pnext[s][r] = -1;
                if (!join_key(S->rows[r], col, kt, key, sizeof(key), col_is_ci(S->ts, col))) continue;
                SMSlot* sl = sm_slot(&p->pmap[s], key, true);
                if (!sl) { snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
                p->pnext[s][r] = sl->val;
                sl->val = r;
            }
        }
    }
    if (sv_scan_cancelled()) { snprintf(p->err, sizeof(p->err), "Query cancelled"); return false; }
    return true;
}

// ── combinazioni di righe (una tupla per sorgente), in un unico array ──

typedef struct { Tuple** v; int n, cap, w; } Combos;

#define COMBO(c, i) ((c)->v + (size_t)(i) * (size_t)(c)->w)

static void combos_free(Combos* c) { free(c->v); c->v = NULL; c->n = c->cap = 0; }

static bool combos_push(Combos* c, Tuple** base, int k, Tuple* row) {
    if (c->n >= MAX_JOIN_ROWS) return false;
    if (c->n >= c->cap) {
        int nc = c->cap ? c->cap * 2 : 256;
        Tuple** nv = sv_realloc(c->v, sizeof(Tuple*) * (size_t)nc * (size_t)c->w);
        if (!nv) return false;
        c->v = nv;
        c->cap = nc;
    }
    Tuple** t = COMBO(c, c->n);
    if (base) memcpy(t, base, sizeof(Tuple*) * (size_t)c->w);
    else memset(t, 0, sizeof(Tuple*) * (size_t)c->w);
    if (k >= 0) t[k] = row;
    c->n++;
    return true;
}

// "colonna della sorgente k = colonna di una sorgente precedente", con tipi confrontabili per testo
static bool find_hash_cond(ExprVec* conds, int k, Source* src, int* nk_col, int* other_src, int* other_col) {
    for (int i = 0; i < conds->n; i++) {
        ASTExpr* on = conds->v[i];
        if (on->type != EXPR_BINARY || on->op != OP_EQ || on->left->type != EXPR_COLUMN || on->right->type != EXPR_COLUMN) continue;
        if (on->left->bound <= 0 || on->right->bound <= 0 || on->left->outer || on->right->outer) continue;
        int ls = BOUND_SRC(on->left->bound), lc = BOUND_COL(on->left->bound);
        int rs = BOUND_SRC(on->right->bound), rc = BOUND_COL(on->right->bound);
        if (rs == k && ls < k) { int ts = ls, tc = lc; ls = rs; lc = rc; rs = ts; rc = tc; }
        if (ls != k || rs >= k) continue;
        DataType a = src[ls].ts->columns[lc].type, b = src[rs].ts->columns[rc].type;
        bool same_class = (is_int_type(a) && is_int_type(b)) || (is_text_type(a) && is_text_type(b));
        if (!same_class) continue;
        *nk_col = lc; *other_src = rs; *other_col = rc;
        return true;
    }
    return false;
}

// unisce le righe rows (della sorgente k) alle combinazioni correnti
static const char* join_step(EvalCtx* ec, Combos* in, Combos* out, int k, JoinType jt, ExprVec* conds,
                             Tuple** rows, int nrows) {
    bool keep_right = jt == JOIN_RIGHT || jt == JOIN_FULL, keep_left = jt == JOIN_LEFT || jt == JOIN_FULL;
    bool* right_hit = (keep_right && nrows) ? sv_calloc((size_t)nrows, sizeof(bool)) : NULL;
    if (keep_right && nrows && !right_hit) return "Out of memory";

    // hash join quando le condizioni contengono un'uguaglianza fra colonne confrontabili: tabella
    // hash -> prima riga, righe con lo stesso hash in catena (l'uguaglianza la verificano le condizioni)
    int kc, os, oc;
    HMap map = {0};
    int* next = NULL;
    bool hci = false;
    bool hashed = find_hash_cond(conds, k, ec->src, &kc, &os, &oc);
    if (hashed) {
        next = sv_malloc(sizeof(int) * (size_t)(nrows ? nrows : 1));
        if (!next) { free(right_hit); return "Out of memory"; }
        DataType kt = ec->src[k].ts->columns[kc].type;
        hci = col_is_ci(ec->src[k].ts, kc) || col_is_ci(ec->src[os].ts, oc);
        for (int r = nrows - 1; r >= 0; r--) {          // in ordine: la catena parte dalla prima riga
            uint64_t h;
            next[r] = -1;
            if (!col_hash(rows[r], kc, kt, &h, hci)) continue;
            size_t j = map.cap ? h & (map.cap - 1) : 0;
            while (map.cap && map.v[j] >= 0 && map.h[j] != h) j = (j + 1) & (map.cap - 1);
            if (map.cap && map.v[j] >= 0) { next[r] = map.v[j]; map.v[j] = r; continue; }
            if (!hmap_put(&map, h, r)) { hmap_free(&map); free(next); free(right_hit); return "Out of memory"; }
        }
    }
    const char* fail = NULL;
    DataType ot = hashed ? ec->src[os].ts->columns[oc].type : SV_TYPE_INT;
    for (int i = 0; i < in->n && !fail; i++) {
        if ((i & 1023) == 0 && sv_scan_cancelled()) { fail = "Query cancelled"; break; }
        Tuple** base = COMBO(in, i);
        ec->cur = base;
        bool matched = false;
        int r = 0;
        if (hashed) {
            uint64_t h;
            r = -1;
            if (col_hash(base[os], oc, ot, &h, hci) && map.cap) {
                size_t j = h & (map.cap - 1);
                while (map.v[j] >= 0 && map.h[j] != h) j = (j + 1) & (map.cap - 1);
                r = map.v[j];
            }
        }
        for (; hashed ? r >= 0 : r < nrows; r = hashed ? next[r] : r + 1) {
            base[k] = rows[r];
            bool ok = xv_all_true(conds, ec);
            base[k] = NULL;
            if (!ok) continue;
            matched = true;
            if (right_hit) right_hit[r] = true;
            if (!combos_push(out, base, k, rows[r])) { fail = out->n >= MAX_JOIN_ROWS ? "The JOIN produces too many rows (over 10 million)" : "Out of memory"; break; }
            base = COMBO(in, i);
        }
        if (!fail && !matched && keep_left && !combos_push(out, base, k, NULL)) fail = "Out of memory";
    }
    if (!fail && right_hit)
        for (int r = 0; r < nrows && !fail; r++)
            if (!right_hit[r] && !combos_push(out, NULL, k, rows[r])) fail = "Out of memory";
    hmap_free(&map);
    free(next);
    free(right_hit);
    ec->cur = NULL;
    return fail;
}

// ── join in pipeline (P1.14) ──
// Ogni combinazione completa va subito a un "pozzo" invece di riempire un array per passo: con GROUP BY / soli aggregati
// semplici il pozzo tiene una combinazione e gli accumulatori per gruppo, con LIMIT senza ordinamento si ferma a
// OFFSET + LIMIT. Prima COUNT(*) di un join da 200 milioni di combinazioni falliva ("over 10 million") e un LIMIT 10 su
// un join grande le costruiva tutte. L'ordine delle combinazioni è quello di join_step passo per passo: per ogni riga a
// sinistra le sue corrispondenze in ordine; le righe a destra senza corrispondenza (RIGHT / FULL) di un passo entrano nel
// passo dopo alla fine, come quando erano in fondo al suo array.
typedef struct JoinSink {
    int (*emit)(struct JoinSink* k, Tuple** combo);      // 1 avanti, 0 basta così, -1 errore (in fail)
    const char* fail;
} JoinSink;

typedef struct {
    Tuple** rows;
    int     nrows;
    bool    keep_left, hashed, hci;
    int     kc, os, oc;
    DataType ot, kt;
    HMap    map;
    int*    next;
    bool*   right_hit;
    ExprVec* conds;
    long    out;                                          // combinazioni prodotte dal passo (EXPLAIN ANALYZE)
} JStep;

typedef struct {
    EvalCtx* ec;
    JStep    st[MAX_SOURCES];
    int      nsteps, w;                                   // passi 1..nsteps (sorgenti 1..nsteps)
    JoinSink* sink;
    unsigned long tick;
    int      rc;                                          // 1 avanti, 0 fermato dal pozzo, -1 errore
    const char* fail;
} JPipe;

static void jpipe_free(JPipe* jp) {
    for (int k = 1; k <= jp->nsteps; k++) { hmap_free(&jp->st[k].map); free(jp->st[k].next); free(jp->st[k].right_hit); }
}

static bool jpipe_init(JPipe* jp, EvalCtx* ec, SelectPlan* p, Tuple*** frows, const int* fn, JoinSink* sink) {
    const ASTNode* n = p->n;
    memset(jp, 0, sizeof(*jp));
    jp->ec = ec;
    jp->nsteps = n->select_stmt.num_joins;
    jp->w = p->nsrc ? p->nsrc : 1;
    jp->sink = sink;
    jp->rc = 1;
    for (int k = 1; k <= jp->nsteps; k++) {
        JStep* S = &jp->st[k];
        JoinType jt = n->select_stmt.joins[k - 1].type;
        S->rows = frows[k];
        S->nrows = fn[k];
        S->conds = &p->jcond[k];
        S->keep_left = jt == JOIN_LEFT || jt == JOIN_FULL;
        if ((jt == JOIN_RIGHT || jt == JOIN_FULL) && S->nrows) {
            S->right_hit = sv_calloc((size_t)S->nrows, sizeof(bool));
            if (!S->right_hit) return false;
        }
        S->hashed = find_hash_cond(S->conds, k, ec->src, &S->kc, &S->os, &S->oc);
        if (!S->hashed) continue;
        S->next = sv_malloc(sizeof(int) * (size_t)(S->nrows ? S->nrows : 1));
        if (!S->next) return false;
        S->kt = ec->src[k].ts->columns[S->kc].type;
        S->ot = ec->src[S->os].ts->columns[S->oc].type;
        S->hci = col_is_ci(ec->src[k].ts, S->kc) || col_is_ci(ec->src[S->os].ts, S->oc);
        for (int r = S->nrows - 1; r >= 0; r--) {           // come join_step: la catena parte dalla prima riga
            uint64_t h;
            S->next[r] = -1;
            if (!col_hash(S->rows[r], S->kc, S->kt, &h, S->hci)) continue;
            HMap* m = &S->map;
            size_t j = m->cap ? h & (m->cap - 1) : 0;
            while (m->cap && m->v[j] >= 0 && m->h[j] != h) j = (j + 1) & (m->cap - 1);
            if (m->cap && m->v[j] >= 0) { S->next[r] = m->v[j]; m->v[j] = r; continue; }
            if (!hmap_put(m, h, r)) return false;
        }
    }
    return true;
}

// base: combinazione con le sorgenti < k impostate (le altre NULL); passo k e seguenti, poi il pozzo
static void jpipe_feed(JPipe* jp, int k, Tuple** base) {
    if (jp->rc <= 0) return;
    if ((++jp->tick & 4095) == 0 && sv_scan_cancelled()) { jp->rc = -1; jp->fail = "Query cancelled"; return; }
    if (k > jp->nsteps) {
        int r = jp->sink->emit(jp->sink, base);
        if (r <= 0) { jp->rc = r; if (r < 0) jp->fail = jp->sink->fail; }   // (NULL: errore in ec->err o memoria)
        jp->ec->cur = NULL;
        return;
    }
    JStep* S = &jp->st[k];
    EvalCtx* ec = jp->ec;
    bool matched = false;
    int r = 0;
    if (S->hashed) {
        uint64_t h;
        r = -1;
        if (col_hash(base[S->os], S->oc, S->ot, &h, S->hci) && S->map.cap) {
            size_t j = h & (S->map.cap - 1);
            while (S->map.v[j] >= 0 && S->map.h[j] != h) j = (j + 1) & (S->map.cap - 1);
            r = S->map.v[j];
        }
    }
    for (; jp->rc > 0 && (S->hashed ? r >= 0 : r < S->nrows); r = S->hashed ? S->next[r] : r + 1) {
        base[k] = S->rows[r];
        ec->cur = base;
        bool ok = xv_all_true(S->conds, ec);
        if (ec->err[0]) { jp->rc = -1; jp->fail = NULL; base[k] = NULL; return; }
        if (!ok) { base[k] = NULL; continue; }
        matched = true;
        if (S->right_hit) S->right_hit[r] = true;
        S->out++;
        jpipe_feed(jp, k + 1, base);
        base[k] = NULL;
    }
    if (jp->rc > 0 && !matched && S->keep_left) { base[k] = NULL; S->out++; jpipe_feed(jp, k + 1, base); }
}

// esegue il join di p dalle righe frows (dopo i filtri) verso il pozzo. NULL = finito (anche fermato dal pozzo)
static const char* jpipe_run(SelectPlan* p, EvalCtx* ec, Tuple*** frows, const int* fn, JoinSink* sink) {
    JPipe jp;
    if (!jpipe_init(&jp, ec, p, frows, fn, sink)) { jpipe_free(&jp); return "Out of memory"; }
    Tuple* base[MAX_SOURCES];
    memset(base, 0, sizeof(base));
    for (int i = 0; jp.rc > 0 && i < fn[0]; i++) { base[0] = frows[0][i]; jpipe_feed(&jp, 1, base); base[0] = NULL; }
    for (int k = 1; jp.rc > 0 && k <= jp.nsteps; k++) {   // RIGHT / FULL: le righe del passo k mai unite, in ordine
        JStep* S = &jp.st[k];
        for (int r = 0; S->right_hit && jp.rc > 0 && r < S->nrows; r++) {
            if (S->right_hit[r]) continue;
            memset(base, 0, sizeof(base));
            base[k] = S->rows[r];
            S->out++;
            jpipe_feed(&jp, k + 1, base);
        }
    }
    for (int k = 1; k <= jp.nsteps; k++) p->st_join[k] += jp.st[k].out;
    const char* f = jp.rc < 0 ? (jp.fail ? jp.fail : ec->err[0] ? NULL : "Out of memory") : NULL;
    jpipe_free(&jp);
    ec->cur = NULL;
    return f;
}

// pozzo con LIMIT (o EXISTS): il resto della WHERE, poi le combinazioni fino a need
typedef struct { JoinSink k; EvalCtx* ec; ExprVec* resid; Combos* out; long need; } LimitSink;
static int limit_emit(JoinSink* k, Tuple** combo) {
    LimitSink* s = (LimitSink*)k;
    s->ec->cur = combo;
    if (s->resid->n && !xv_all_true(s->resid, s->ec)) return s->ec->err[0] ? -1 : 1;
    if (s->ec->err[0]) return -1;
    if (!combos_push(s->out, combo, -1, NULL)) { k->fail = s->out->n >= MAX_JOIN_ROWS ? "The JOIN produces too many rows (over 10 million)" : "Out of memory"; return -1; }
    return s->out->n >= s->need ? 0 : 1;
}

// pozzo che aggrega: il resto della WHERE, la chiave del gruppo (stessi confronti del raggruppamento di arm_exec), la
// prima combinazione di un gruppo nuovo tenuta in out, poi un passo per ogni aggregato (come gagg_scan)
typedef struct {
    JoinSink k;
    EvalCtx* ec;
    SelectPlan* p;
    ExprVec* resid;
    Combos* out;
    struct GroupAggs* g;
    HMap gm;
    SortKey* gk;
    EvalVal* kv;
    int capg, ng;
} AggSink;
static int agg_emit(JoinSink* k, Tuple** combo) {
    AggSink* s = (AggSink*)k;
    EvalCtx* ec = s->ec;
    struct GroupAggs* g = s->g;
    int ng = s->ng;
    ec->cur = combo;
    if (s->resid->n && !xv_all_true(s->resid, ec)) return ec->err[0] ? -1 : 1;
    uint64_t h = 0x84222325cbf29ce4ULL;
    for (int i = 0; i < ng; i++) {
        eval_expr(s->p->n->select_stmt.group_exprs[i], ec, &s->kv[i]);
        h = mix64(h ^ ev_hash(&s->kv[i]));
    }
    if (ec->err[0]) return -1;
    int found = -1;
    for (size_t j = s->gm.cap ? h & (s->gm.cap - 1) : 0; s->gm.cap && s->gm.v[j] >= 0; j = (j + 1) & (s->gm.cap - 1))
        if (s->gm.h[j] == h) {
            bool eq = true;
            for (int i = 0; i < ng && eq; i++) eq = ev_eq_key(&s->kv[i], &s->gk[(size_t)s->gm.v[j] * (size_t)ng + (size_t)i]);
            if (eq) { found = s->gm.v[j]; break; }
        }
    if (found < 0) {
        int ngroups = g->ngroups;
        if (ngroups >= s->capg) {
            int nc = s->capg ? s->capg * 2 : 64;
            SortKey* nk = sv_realloc(s->gk, sizeof(SortKey) * (size_t)nc * (size_t)(ng ? ng : 1));
            if (!nk) return -1;
            s->gk = nk;
            s->capg = nc;
        }
        if (ngroups / GAGG_BLOCK >= g->nblocks) {                        // un blocco di accumulatori in più
            if (g->nblocks == g->capblocks) {
                int nc = g->capblocks ? g->capblocks * 2 : 8;
                AggAcc** nb = sv_realloc(g->blocks, sizeof(AggAcc*) * (size_t)nc);
                if (!nb) return -1;
                g->blocks = nb;
                g->capblocks = nc;
            }
            g->blocks[g->nblocks] = sv_malloc(sizeof(AggAcc) * (size_t)GAGG_BLOCK * (size_t)(g->nagg ? g->nagg : 1));
            if (!g->blocks[g->nblocks]) return -1;
            g->nblocks++;
        }
        if (!combos_push(s->out, combo, -1, NULL)) { k->fail = s->out->n >= MAX_JOIN_ROWS ? "Too many groups (over 10 million)" : "Out of memory"; return -1; }
        for (int i = 0; i < ng; i++) key_set(&s->gk[(size_t)ngroups * (size_t)ng + (size_t)i], &s->kv[i]);
        if (!hmap_put(&s->gm, h, ngroups)) return -1;
        for (int i = 0; i < g->nagg; i++) agg_acc_init(gagg_acc(g, ngroups, i), g->agg[i]);
        found = ngroups;
        g->ngroups = ngroups + 1;
        ec->cur = combo;
    }
    for (int i = 0; i < g->nagg; i++) {
        AggAcc* a = gagg_acc(g, found, i);
        if (g->agg[i]->nargs == 0) { a->count++; continue; }          // COUNT(*)
        EvalVal v;
        eval_expr(g->agg[i]->args[0], ec, &v);
        if (!v.null && !agg_acc_step(a, &v, ec)) return -1;
    }
    return ec->err[0] ? -1 : 1;
}

// pozzo con ORDER BY ... LIMIT (P1.14): il resto della WHERE, poi le combinazioni che entrano fra le prime need per
// (chiavi, ordine di arrivo) con lo stesso heap della lettura di una tabella (TopGate). Le combinazioni sono puntatori
// alle righe delle sorgenti: tenerle costa w puntatori, scartarle niente. Le uscite dall'heap si tolgono ogni need + 32 768
typedef struct { JoinSink k; EvalCtx* ec; SelectPlan* p; ExprVec* resid; Combos* out; TopGate* g; } TopSink;
static bool topsink_compact(TopSink* s) {
    TopGate* g = s->g;
    if (!g->ndead) return true;
    int* map = sv_try_malloc(sizeof(int) * (size_t)(s->out->n ? s->out->n : 1));
    if (!map) return false;
    int w = 0;
    for (int i = 0; i < s->out->n; i++) {
        if (g->dead[i]) { map[i] = -1; continue; }
        map[i] = w;
        if (w != i) memcpy(COMBO(s->out, w), COMBO(s->out, i), sizeof(Tuple*) * (size_t)s->out->w);
        w++;
    }
    topg_remap(g, s->out->n, map, w);
    free(map);
    s->out->n = w;
    return true;
}
static int top_emit(JoinSink* k, Tuple** combo) {
    TopSink* s = (TopSink*)k;
    s->ec->cur = combo;
    if (s->resid->n && !xv_all_true(s->resid, s->ec)) return s->ec->err[0] ? -1 : 1;
    if (s->ec->err[0]) return -1;
    int r = topg_check(s->p, s->g, s->ec);
    if (r < 0) return -1;
    if (r == 0) return 1;                                  // scartata: avanti (0 fermerebbe la pipeline)
    if (!combos_push(s->out, combo, -1, NULL)) { k->fail = "Out of memory"; return -1; }
    if (!topg_add(s->g, s->out->n - 1)) return -1;
    if (s->g->ndead > s->g->need + 32768 && !topsink_compact(s)) return -1;
    return 1;
}

// pozzo DISTINCT: il resto della WHERE, poi la prima combinazione per ogni riga d'output diversa (stessa firma della
// deduplicazione di arm_exec, che dopo non trova più doppioni); need > 0: basta così a need righe (LIMIT senza ORDER BY)
typedef struct { JoinSink k; EvalCtx* ec; SelectPlan* p; ExprVec* resid; Combos* out; StrMap seen; OVal* row; char* sig;
                 size_t sigcap; long need; } DistinctSink;
static int distinct_emit(JoinSink* k, Tuple** combo) {
    DistinctSink* s = (DistinctSink*)k;
    EvalCtx* ec = s->ec;
    ec->cur = combo;
    if (s->resid->n && !xv_all_true(s->resid, ec)) return ec->err[0] ? -1 : 1;
    int nout = s->p->nout;
    for (int j = 0; j < nout; j++) { EvalVal v; eval_expr(s->p->out[j].e, ec, &v); free(s->row[j].str); s->row[j].str = NULL; key_set(&s->row[j], &v); }
    if (ec->err[0]) return -1;
    row_sig(s->row, nout, s->sig, s->sigcap);
    SMSlot* sl = sm_slot(&s->seen, s->sig, true);
    if (!sl) return -1;
    if (sl->val >= 0) return 1;                             // già vista
    sl->val = s->out->n;
    if (!combos_push(s->out, combo, -1, NULL)) { k->fail = s->out->n >= MAX_JOIN_ROWS ? "The JOIN produces too many rows (over 10 million)" : "Out of memory"; return -1; }
    return s->need > 0 && s->out->n >= s->need ? 0 : 1;
}

// aggregati del piano calcolabili nel pozzo (COUNT / SUM / AVG / MIN / MAX senza DISTINCT su espressioni delle righe):
// GroupAggs con i posti assegnati, NULL = no
static struct GroupAggs* join_gaggs(SelectPlan* p) {
    const ASTNode* n = p->n;
    struct GroupAggs* gg = sv_try_calloc(1, sizeof(*gg));
    bool okg = gg != NULL;
    for (int j = 0; okg && j < p->nout; j++) okg = gagg_collect(p->sel[j], gg);
    okg = okg && gagg_collect(n->select_stmt.having, gg);
    for (int j = 0; okg && j < n->select_stmt.num_order; j++) okg = gagg_collect(n->select_stmt.order_exprs[j], gg);
    for (int j = 0; okg && j < n->select_stmt.num_group; j++) okg = gagg_plain(n->select_stmt.group_exprs[j]);
    if (!okg || (!gg->nagg && !n->select_stmt.num_group)) { free(gg); return NULL; }   // (GROUP BY senza aggregati: sì)
    for (int j = 0; j < gg->nagg; j++) gg->agg[j]->agg_slot = (int16_t)(j + 1);
    return gg;
}

// ── sorgenti laterali ──

static const char* strdup_static(const char* m) {             // messaggio che resta valido dopo la funzione
    static _Thread_local char buf[300];
    sv_strlcpy(buf, sizeof(buf), m);
    return buf;
}

static bool pool_add(Source* S, Tuple* t) {
    if (S->npool == S->cappool) {
        int nc = S->cappool ? S->cappool * 2 : 64;
        Tuple** nv = sv_realloc(S->pool, sizeof(Tuple*) * (size_t)nc);
        if (!nv) return false;
        S->pool = nv; S->cappool = nc;
    }
    S->pool[S->npool++] = t;
    return true;
}

static void pool_reset(Source* S) {
    for (int i = 0; i < S->npool; i++) tuple_free(S->pool[i]);
    S->npool = 0;
}

// valore di testo (NULL = SQL NULL) nella colonna c della tupla
static void lat_set(Tuple* t, const TableSchema* ts, int c, const char* text) {
    column_set_from_text(&t->values[c], &ts->columns[c], text);
}

// testo di un valore JSON (stringhe senza virgolette, null -> NULL); malloc'd o NULL
static char* json_scalar_text(const char* v, size_t len, bool* is_null) {
    *is_null = false;
    if (len == 4 && !strncmp(v, "null", 4)) { *is_null = true; return NULL; }
    return sj_unquote(v, len);
}

// JSON_TABLE: elementi indicati da un percorso (prefisso[*]resto: ogni elemento dell'array; senza [*]: il
// valore, se c'è). Array malloc'd di testi malloc'd; *n = -1 se manca la memoria
static char** jt_elems(const char* doc, const char* path, long* n) {
    *n = 0;
    const char* star = strstr(path, "[*]");
    char prefix[512], rest[512] = "";
    if (star) {
        snprintf(prefix, sizeof(prefix), "%.*s", (int)(star - path), path);
        sv_strlcpy(rest, sizeof(rest), star + 3);
    } else sv_strlcpy(prefix, sizeof(prefix), path);
    const char* arr; size_t al;
    if (!sj_extract(doc, prefix, &arr, &al)) return NULL;
    long nel = star ? (*arr == '[' ? sj_length(arr, al) : 0) : 1;
    if (nel > 10000000) nel = 10000000;
    char** out = sv_malloc(sizeof(char*) * (size_t)(nel ? nel : 1));
    char* arrc = sv_malloc(al + 1);
    if (!out || !arrc) { free(out); free(arrc); *n = -1; return NULL; }
    memcpy(arrc, arr, al); arrc[al] = '\0';
    long k = 0;
    for (long i = 0; i < nel; i++) {
        const char* ev = arrc; size_t el = al;
        if (star) {
            char ip[600];
            snprintf(ip, sizeof(ip), "$[%ld]%s", i, rest);
            if (!sj_extract(arrc, ip, &ev, &el)) continue;
        }
        char* e = sv_malloc(el + 1);
        if (!e) { for (long j = 0; j < k; j++) free(out[j]); free(out); free(arrc); *n = -1; return NULL; }
        memcpy(e, ev, el); e[el] = '\0';
        out[k++] = e;
    }
    free(arrc);
    *n = k;
    return out;
}

static void jt_free_elems(char** el, long n) {
    for (long i = 0; i < n; i++) free(el[i]);
    free(el);
}

typedef struct {
    Source*      S;
    TableSchema* ts;
    char**       vals;          // testo di ogni colonna prodotta (NULL = SQL NULL)
    char*        err;
    size_t       errn;
} JtGen;

// azzera le colonne prodotte dalle voci [a, b)
static void jt_clear(JtGen* g, int a, int b) {
    for (int i = a; i < b; i++) {
        const TFCol* c = &g->S->tf->cols[i];
        if (c->kind != TFC_NESTED) { free(g->vals[c->out]); g->vals[c->out] = NULL; }
    }
}

static const char* jt_emit(JtGen* g) {
    Tuple* t = tuple_create(g->ts->num_columns);
    if (!t || !pool_add(g->S, t)) { tuple_free(t); return "Out of memory"; }
    for (int c = 0; c < g->ts->num_columns; c++) {
        if (!g->vals[c]) t->values[c].is_null = true;
        else lat_set(t, g->ts, c, g->vals[c]);
    }
    return NULL;
}

// il testo è accettabile per il tipo della colonna? (numeri e booleani)
static bool jt_fits(DataType ty, const char* v, bool composite) {
    if (composite) return ty == SV_TYPE_TEXT || ty == SV_TYPE_VARCHAR || ty == SV_TYPE_CHAR || ty == SV_TYPE_BLOB;
    if (ty == SV_TYPE_INT || ty == SV_TYPE_BIGINT || ty == SV_TYPE_FLOAT || ty == SV_TYPE_DECIMAL) {
        char* e; strtod(v, &e);
        while (*e == ' ') e++;
        return e != v && !*e;
    }
    if (ty == SV_TYPE_BOOL) return !strcmp(v, "true") || !strcmp(v, "false") || !strcmp(v, "0") || !strcmp(v, "1");
    return true;
}

// valore di una colonna PATH per l'elemento elem, con ON EMPTY / ON ERROR
static const char* jt_value(JtGen* g, const TFCol* c, const char* elem) {
    char** dst = &g->vals[c->out];
    const char* vs; size_t vl;
    if (!sj_extract(elem, c->path, &vs, &vl)) {
        if (c->on_empty == TFE_ERROR) { snprintf(g->err, g->errn, "Missing value for JSON_TABLE column '%.64s'", c->name); return g->err; }
        if (c->on_empty == TFE_DEFAULT && !(*dst = sv_strdup(c->def_empty))) return "Out of memory";
        return NULL;
    }
    bool isnull;
    char* txt = json_scalar_text(vs, vl, &isnull);
    if (isnull) return NULL;
    if (!txt) return "Out of memory";
    DataType ty = g->ts->columns[c->out].type;
    if (!jt_fits(ty, txt, *vs == '{' || *vs == '[')) {
        free(txt);
        if (c->on_error == TFE_ERROR) { snprintf(g->err, g->errn, "Can't store the value of JSON_TABLE column '%.64s'", c->name); return g->err; }
        if (c->on_error == TFE_DEFAULT && !(*dst = sv_strdup(c->def_error))) return "Out of memory";
        return NULL;
    }
    if (ty == SV_TYPE_BOOL && (!strcmp(txt, "true") || !strcmp(txt, "false"))) { txt[0] = txt[0] == 't' ? '1' : '0'; txt[1] = '\0'; }
    *dst = txt;
    return NULL;
}

// righe delle voci [a, b) per l'elemento elem (ord: la sua posizione, per FOR ORDINALITY). I NESTED PATH
// fratelli si uniscono (le righe di uno hanno NULL nelle colonne degli altri); se nessuno ha elementi
// resta una riga con NULL
static const char* jt_gen(JtGen* g, int a, int b, const char* elem, long ord) {
    const TFCol* cols = g->S->tf->cols;
    bool nested = false;
    for (int i = a; i < b; i++) {
        const TFCol* c = &cols[i];
        if (c->kind == TFC_NESTED) { nested = true; i = c->nend - 1; continue; }
        char** dst = &g->vals[c->out];
        free(*dst); *dst = NULL;
        if (c->kind == TFC_ORDINALITY) {
            char nb[32]; snprintf(nb, sizeof(nb), "%ld", ord);
            if (!(*dst = sv_strdup(nb))) return "Out of memory";
        } else if (c->kind == TFC_EXISTS) {
            const char* vs; size_t vl;
            if (!(*dst = sv_strdup(sj_extract(elem, c->path, &vs, &vl) ? "1" : "0"))) return "Out of memory";
        } else {
            const char* f = jt_value(g, c, elem);
            if (f) return f;
        }
    }
    if (!nested) return jt_emit(g);
    long total = 0;
    for (int i = a; i < b; i++) {
        const TFCol* c = &cols[i];
        if (c->kind != TFC_NESTED) continue;
        long n;
        char** el = jt_elems(elem, c->path, &n);
        if (n < 0) return "Out of memory";
        const char* f = NULL;
        for (long j = 0; !f && j < n; j++) {
            if (g->S->npool > 10000000) f = "JSON_TABLE produces too many rows (max 10 million)";
            else f = jt_gen(g, i + 1, c->nend, el[j], j + 1);
            jt_clear(g, i + 1, c->nend);
        }
        jt_free_elems(el, n);
        if (f) return f;
        total += n;
        i = c->nend - 1;
    }
    return total ? NULL : jt_emit(g);
}

// righe della sorgente laterale k per la combinazione base (sorgenti 0..k-1); *rows: array malloc'd
static const char* lateral_rows(SelectPlan* p, int k, Tuple** base, EvalCtx* outer, Tuple*** rows, int* nrows, char* err, size_t errn) {
    Source* S = &p->src[k];
    TableSchema* ts = S->ts;
    *rows = NULL;
    *nrows = 0;
    int start = S->npool;
    EvalCtx lec;
    memset(&lec, 0, sizeof(lec));
    lec.src = p->src; lec.nsrc = k; lec.cur = base; lec.x = p->x; lec.outer = outer;
    if (S->lat_plan) {                                          // LATERAL (subquery)
        ORows res = {0};
        if (!query_exec(S->lat_plan, &lec, 0, &res)) { snprintf(err, errn, "LATERAL '%.64s': %.200s", S->name, S->lat_plan->err); orows_free(&res); return err; }
        if (!S->lat_typed && res.nrows > 0) {                   // tipi delle colonne calcolate: dai primi valori
            for (int c = 0; c < ts->num_columns; c++) {
                if (S->lat_plan->out[c].src_type >= 0) continue;
                DataType t = parse_type(out_type_name(S->lat_plan, c, &res, true));
                ts->columns[c].type = t == SV_TYPE_INT ? SV_TYPE_BIGINT : t;
            }
            S->lat_typed = true;
        }
        for (int i = 0; i < res.nrows; i++) {
            Tuple* t = tuple_create(ts->num_columns);
            if (!t || !pool_add(S, t)) { tuple_free(t); orows_free(&res); return "Out of memory"; }
            for (int c = 0; c < ts->num_columns; c++) {
                const OVal* o = &orow(&res, i)[c];
                if (o->null) { t->values[c].is_null = true; continue; }
                EvalVal ev;
                ev_from_oval(&ev, o);
                lat_set(t, ts, c, ev_s(&ev));
            }
        }
        orows_free(&res);
    } else if (!strcmp(S->tf->func, "GENERATE_SERIES")) {
        EvalVal a[3];
        for (int i = 0; i < 3; i++) { if (i < S->tf->nargs) eval_expr(S->tf->args[i], &lec, &a[i]); else ev_int(&a[i], 1); }
        if (lec.err[0]) { snprintf(err, errn, "%.250s", lec.err); return err; }
        if (!a[0].null && !a[1].null && !a[2].null) {
            int64_t from = (int64_t)ev_as_num(&a[0]), to = (int64_t)ev_as_num(&a[1]), step = (int64_t)ev_as_num(&a[2]);
            if (step == 0) { snprintf(err, errn, "GENERATE_SERIES step cannot be zero"); return err; }
            int64_t count = step > 0 ? (to >= from ? (to - from) / step + 1 : 0) : (from >= to ? (from - to) / -step + 1 : 0);
            if (count > 10000000) { snprintf(err, errn, "GENERATE_SERIES produces too many rows (max 10 million)"); return err; }
            for (int64_t i = 0, v = from; i < count; i++, v += step) {
                Tuple* t = tuple_create(1);
                if (!t || !pool_add(S, t)) { tuple_free(t); return "Out of memory"; }
                t->values[0].bigint_val = v;
            }
        }
    } else {                                                    // JSON_TABLE(doc, 'percorso' COLUMNS (...))
        EvalVal dv, pv;
        eval_expr(S->tf->args[0], &lec, &dv);
        eval_expr(S->tf->args[1], &lec, &pv);
        if (lec.err[0]) { snprintf(err, errn, "%.250s", lec.err); return err; }
        if (!dv.null && !pv.null) {
            char* doc = sv_strdup(ev_s(&dv));
            char* path = sv_strdup(ev_s(&pv));
            if (!doc || !path) { free(doc); free(path); return "Out of memory"; }
            if (!sj_valid(doc)) { free(doc); free(path); snprintf(err, errn, "JSON_TABLE: the document is not valid JSON"); return err; }
            JtGen g = { S, ts, NULL, err, errn };
            g.vals = sv_calloc((size_t)(S->tf->nout ? S->tf->nout : 1), sizeof(char*));
            const char* f = g.vals ? NULL : "Out of memory";
            long nel = 0;
            char** el = f ? NULL : jt_elems(doc, path, &nel);
            if (!f && nel < 0) f = "Out of memory";
            for (long i = 0; !f && i < nel; i++) {
                jt_clear(&g, 0, S->tf->ncols);
                f = jt_gen(&g, 0, S->tf->ncols, el[i], i + 1);
            }
            jt_free_elems(el, nel);
            if (g.vals) { jt_clear(&g, 0, S->tf->ncols); free(g.vals); }
            if (f) { free(doc); free(path); return f; }
            free(doc);
            free(path);
        }
    }
    int n = S->npool - start;
    *rows = sv_malloc(sizeof(Tuple*) * (size_t)(n ? n : 1));
    if (!*rows) return "Out of memory";
    for (int i = 0; i < n; i++) (*rows)[i] = S->pool[start + i];
    *nrows = n;
    return NULL;
}

// join con una sorgente laterale: le sue righe si calcolano per ogni combinazione a sinistra
static const char* lateral_join_step(SelectPlan* p, EvalCtx* ec, Combos* in, Combos* out, int k, JoinType jt, ExprVec* conds) {
    bool keep_left = jt == JOIN_LEFT;
    char err[300];
    for (int i = 0; i < in->n; i++) {
        if ((i & 255) == 0 && sv_scan_cancelled()) return "Query cancelled";
        Tuple** base = COMBO(in, i);
        Tuple** rows = NULL;
        int nr = 0;
        const char* f = lateral_rows(p, k, base, ec->outer, &rows, &nr, err, sizeof(err));
        if (f) { free(rows); return f == err ? strdup_static(f) : f; }
        bool matched = false;
        for (int r = 0; r < nr; r++) {
            base = COMBO(in, i);
            ec->cur = base;
            base[k] = rows[r];
            bool ok = xv_all_true(conds, ec);
            base[k] = NULL;
            if (!ok) continue;
            matched = true;
            if (!combos_push(out, base, k, rows[r])) { free(rows); return out->n >= MAX_JOIN_ROWS ? "The JOIN produces too many rows (over 10 million)" : "Out of memory"; }
        }
        free(rows);
        if (!matched && keep_left && !combos_push(out, COMBO(in, i), k, NULL)) return "Out of memory";
    }
    ec->cur = NULL;
    return NULL;
}

// ── ordinamento ──

static int unit_cmp(const void* pa, const void* pb) {
    int ia = *(const int*)pa, ib = *(const int*)pb;
    const SortKey* a = &g_sort.keys[(size_t)ia * (size_t)g_sort.nkeys];
    const SortKey* b = &g_sort.keys[(size_t)ib * (size_t)g_sort.nkeys];
    for (int k = 0; k < g_sort.nkeys; k++) {
        char nl = g_sort.nulls ? g_sort.nulls[k] : 0;
        if (nl && a[k].null != b[k].null) return (a[k].null == (nl == 'F')) ? -1 : 1;   // NULLS FIRST / LAST
        int c = key_cmp(&a[k], &b[k]);
        if (c) return g_sort.desc[k] ? -c : c;
    }
    return ia < ib ? -1 : ia > ib;   // stabile
}

// ── esecuzione di un ramo ──

typedef struct {
    Combos     combos;
    Tuple**    frows[MAX_SOURCES];
    bool       fown[MAX_SOURCES];
    int        fn[MAX_SOURCES];
    Tuple***   groups_buf;
    int*       group_start;
    int*       group_size;
    int*       units;
    SortKey*   keys;
    int        nkeys_alloc;
    Tuple**    null_combo;
    SortKey*   winv[16];      // valori delle funzioni finestra, per unità
    int        nwinv;          // unità per funzione
} ArmState;

static void arm_state_free(ArmState* st, int nsrc) {
    combos_free(&st->combos);
    for (int s = 0; s < nsrc; s++) if (st->fown[s]) free(st->frows[s]);
    free(st->groups_buf); free(st->group_start); free(st->group_size); free(st->units);
    for (int i = 0; i < st->nkeys_alloc; i++) free(st->keys[i].str);
    free(st->keys);
    free(st->null_combo);
    for (int w = 0; w < 16; w++) {
        if (!st->winv[w]) continue;
        for (int i = 0; i < st->nwinv; i++) free(st->winv[w][i].str);
        free(st->winv[w]);
    }
}

static void arm_set_unit(SelectPlan* p, ArmState* st, EvalCtx* ec, int u) {
    if (p->grouped) {
        ec->grp  = st->group_size[u] ? &st->groups_buf[st->group_start[u]] : &st->null_combo;
        ec->ngrp = st->group_size[u];
        ec->cur  = st->group_size[u] ? st->groups_buf[st->group_start[u]] : st->null_combo;
    } else {
        ec->cur = COMBO(&st->combos, u);
        ec->grp = NULL;
        ec->ngrp = 0;
    }
    ec->win_row = u;
}

// ── funzioni finestra ──
// Le unità vengono ordinate per (PARTITION BY, ORDER BY). Con ORDER BY il frame va dall'inizio
// della partizione alla riga corrente compresi i suoi pari (righe con le stesse chiavi), come il
// RANGE predefinito di SQL; senza ORDER BY è l'intera partizione.

// (_Thread_local: qsort gira nel thread che ordina, e più SELECT in parallelo ordinano insieme)
static _Thread_local struct { const SortKey* keys; int K, npart; const bool* desc; } g_wsort;

static int wsort_cmp(const void* a, const void* b) {
    int ia = *(const int*)a, ib = *(const int*)b;
    const SortKey* x = &g_wsort.keys[(size_t)ia * (size_t)g_wsort.K];
    const SortKey* y = &g_wsort.keys[(size_t)ib * (size_t)g_wsort.K];
    for (int k = 0; k < g_wsort.K; k++) {
        int c = key_cmp(&x[k], &y[k]);
        if (c) return (k >= g_wsort.npart && g_wsort.desc[k - g_wsort.npart]) ? -c : c;
    }
    return ia < ib ? -1 : ia > ib;
}

static bool keys_equal(const SortKey* x, const SortKey* y, int from, int to) {
    for (int k = from; k < to; k++) if (key_cmp(&x[k], &y[k])) return false;
    return true;
}

static void oval_copy(SortKey* dst, const SortKey* src) {
    free(dst->str);
    *dst = *src;
    dst->str = src->str ? sv_strdup(src->str) : NULL;
}

typedef struct { int64_t count, isum; double dsum; bool all_int, overflow; const SortKey* best;
                 Dec ddec; bool any_dec, dec_bad; int scale; } WinAcc;

// decimale esatto di un valore conservato (decimale o intero)
static bool key_get_dec(const SortKey* v, Dec* d) {
    if (v->null || !v->is_num) return false;
    if (v->is_int) { dec_from_i64(v->inum, d); return true; }
    return v->is_dec && v->str && dec_parse(v->str, d);
}

static void wacc_add(WinAcc* a, const char* f, const SortKey* v, bool star) {
    if (star) { a->count++; return; }
    if (v->null) return;
    a->count++;
    if (!strcmp(f, "SUM") || !strcmp(f, "AVG")) {
        Dec vd;
        if (a->count == 1) dec_from_i64(0, &a->ddec);
        if (!a->dec_bad && key_get_dec(v, &vd)) {
            if (v->is_dec) a->any_dec = true;
            if (vd.scale > a->scale) a->scale = vd.scale;
            if (!dec_add(&a->ddec, &vd, &a->ddec)) a->dec_bad = true;
        } else a->dec_bad = true;
        a->dsum += v->is_num ? v->num : 0;
        if (v->is_int && !a->overflow) { if (__builtin_add_overflow(a->isum, v->inum, &a->isum)) a->overflow = true; }
        else a->all_int = false;
    } else if (!strcmp(f, "MIN") || !strcmp(f, "MAX")) {
        int c = a->best ? key_cmp(v, a->best) : 0;
        if (!a->best || (f[1] == 'I' ? c < 0 : c > 0)) a->best = v;
    }
}

static void wacc_result(const WinAcc* a, const char* f, SortKey* out) {
    free(out->str);
    memset(out, 0, sizeof(*out));
    out->is_dec = false;
    if (!strcmp(f, "COUNT")) { out->is_num = out->is_int = true; out->inum = a->count; out->num = (double)a->count; return; }
    if (a->count == 0) { out->null = true; return; }
    if (!strcmp(f, "SUM") && a->all_int && !a->overflow) { out->is_num = out->is_int = true; out->inum = a->isum; out->num = (double)a->isum; return; }
    if (((a->any_dec && !strcmp(f, "SUM")) || ((a->any_dec || (a->all_int && !a->overflow)) && !strcmp(f, "AVG"))) && !a->dec_bad) {   // decimali (e AVG di interi): esatti
        Dec r = a->ddec, cnt;
        dec_from_i64(a->count, &cnt);
        if (!strcmp(f, "SUM") || dec_div(&a->ddec, &cnt, a->scale + DEC_DIV_INC, &r)) {
            char t[DEC_LIMBS * 9 + 80];
            dec_format(&r, t, sizeof(t));
            out->is_num = true; out->is_dec = true; out->num = dec_to_double(&r); out->str = sv_strdup(t);
            return;
        }
    }
    if (!strcmp(f, "SUM")) { out->is_num = true; out->num = a->dsum; return; }
    if (!strcmp(f, "AVG")) { out->is_num = true; out->num = a->dsum / (double)a->count; return; }
    if (a->best) oval_copy(out, a->best);
    else out->null = true;
}

// valore numerico della chiave di ORDER BY per i frame RANGE con distanza (date: secondi); false se NULL
static bool range_key(const SortKey* k, bool time, double* out) {
    if (k->null) return false;
    if (!time) {
        if (k->is_num) { *out = k->num; return true; }
        return k->str && text_is_number(k->str, out);
    }
    MyDT t;
    if (!k->str || !mydt_parse(k->str, &t) || !t.has_date) return false;
    int64_t y = t.y - (t.mo <= 2), era = (y >= 0 ? y : y - 399) / 400;   // giorni dal 1970-01-01 (calendario civile)
    int64_t yoe = y - era * 400, mp = (t.mo + 9) % 12, doy = (153 * mp + 2) / 5 + t.d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy, days = era * 146097 + doe - 719468;
    *out = (double)(days * 86400 + t.h * 3600 + t.mi * 60 + t.s);
    return true;
}

// Funzione finestra con un frame esplicito su una partizione [start, end) (posizioni in idx).
// Gli estremi del frame [lo, hi] non diminuiscono mai passando alla riga successiva: il
// frame "scorre" e ogni riga entra ed esce una volta sola (somme e conteggi aggiornati,
// MIN / MAX con una coda monotona), quindi il costo è lineare anche con frame grandi.
static bool window_frame(const WindowSpec* ws, const char* f, bool star, int start, int end, const int* idx,
                         const SortKey* keys, int K, const SortKey* argv, const int* units, SortKey* vals, int* dq) {
    #define KEY(r) (&keys[(size_t)idx[r] * (size_t)K])
    #define ARG(r) (&argv[(size_t)idx[r] * 3])
    bool is_min = !strcmp(f, "MIN"), is_max = !strcmp(f, "MAX");
    int64_t count = 0, isum = 0;
    double dsum = 0;
    int nonint = 0;
    bool overflow = false;
    int qh = 0, qt = 0;                         // coda monotona di MIN / MAX: dq[qh..qt)
    int cl = start, ch = start - 1;             // frame attuale [cl, ch]
    int pg = start, pge = start;                // gruppo di pari della riga (RANGE)
    // RANGE n PRECEDING / FOLLOWING: estremi per valore della chiave (che cresce con r, anche con DESC
    // contando il segno); le righe con la chiave NULL formano un gruppo a parte
    bool by_value = ws->frame == FRAME_RANGE && (ws->fs == FB_PREC || ws->fs == FB_FOLL || ws->fe == FB_PREC || ws->fe == FB_FOLL);
    double sgn = ws->nord > 0 && ws->desc[0] ? -1.0 : 1.0;
    int va = start, vb = start;                 // righe con la chiave non NULL: [va, vb)
    if (by_value) {
        double x;
        while (va < end && !range_key(&KEY(va)[ws->npart], ws->range_time, &x)) va++;
        vb = va;
        while (vb < end && range_key(&KEY(vb)[ws->npart], ws->range_time, &x)) vb++;
    }
    int lp = va, hp = va - 1;                   // estremi che avanzano
    #define RV(i) (range_key(&KEY(i)[ws->npart], ws->range_time, &rvtmp), sgn * rvtmp)
    double rvtmp = 0;
    for (int r = start; r < end; r++) {
        if (r >= pge) {
            pg = r;
            pge = r + 1;
            while (pge < end && keys_equal(KEY(pg), KEY(pge), ws->npart, K)) pge++;
        }
        int64_t lo, hi;
        if (by_value) {
            double cv;
            if (r < va || r >= vb || !range_key(&KEY(r)[ws->npart], ws->range_time, &cv)) { lo = pg; hi = pge - 1; }
            else {
                cv *= sgn;
                if (ws->fs == FB_UNB_PREC) lo = start;
                else if (ws->fs == FB_CURRENT) lo = pg;
                else {
                    double target = ws->fs == FB_PREC ? cv - (double)ws->fs_off : cv + (double)ws->fs_off;
                    while (lp < vb && RV(lp) < target) lp++;
                    lo = lp;
                }
                if (ws->fe == FB_UNB_FOLL) hi = end - 1;
                else if (ws->fe == FB_CURRENT) hi = pge - 1;
                else {
                    double target = ws->fe == FB_PREC ? cv - (double)ws->fe_off : cv + (double)ws->fe_off;
                    while (hp + 1 < vb && RV(hp + 1) <= target) hp++;
                    hi = hp;
                }
            }
            goto have_bounds;
        }
        switch (ws->fs) {
            case FB_UNB_PREC: lo = start; break;
            case FB_PREC:     lo = (int64_t)r - ws->fs_off; break;
            case FB_FOLL:     lo = (int64_t)r + ws->fs_off; break;
            default:          lo = ws->frame == FRAME_RANGE ? pg : r; break;
        }
        switch (ws->fe) {
            case FB_UNB_FOLL: hi = end - 1; break;
            case FB_PREC:     hi = (int64_t)r - ws->fe_off; break;
            case FB_FOLL:     hi = (int64_t)r + ws->fe_off; break;
            default:          hi = ws->frame == FRAME_RANGE ? pge - 1 : r; break;
        }
    have_bounds:
        if (lo < start) lo = start;
        if (hi > end - 1) hi = end - 1;
        if (lo > end) lo = end;
        if (hi < start - 1) hi = start - 1;
        while (ch < hi) {                       // righe che entrano
            const SortKey* v = ARG(++ch);
            if (star) { count++; continue; }
            if (v->null) continue;
            count++;
            if (v->is_num) dsum += v->num;
            if (v->is_int) { if (!overflow && __builtin_add_overflow(isum, v->inum, &isum)) overflow = true; }
            else nonint++;
            if (is_min || is_max) {
                while (qt > qh) {
                    int c = key_cmp(ARG(dq[qt - 1]), v);
                    if (is_min ? c > 0 : c < 0) qt--; else break;
                }
                dq[qt++] = ch;
            }
        }
        while (cl < lo) {                       // righe che escono
            if (cl <= ch) {
                const SortKey* v = ARG(cl);
                if (star) count--;
                else if (!v->null) {
                    count--;
                    if (v->is_num) dsum -= v->num;
                    if (v->is_int) { if (!overflow && __builtin_sub_overflow(isum, v->inum, &isum)) overflow = true; }
                    else nonint--;
                    if (qt > qh && dq[qh] == cl) qh++;
                }
            }
            cl++;
        }
        if (ch < cl - 1) ch = cl - 1;           // frame vuoto oltre la riga attuale
        SortKey* o = &vals[units[idx[r]]];
        free(o->str);
        memset(o, 0, sizeof(*o));
        bool empty = lo > hi;
        o->is_dec = false;
        if (!strcmp(f, "COUNT")) { o->is_num = o->is_int = true; o->inum = count; o->num = (double)count; }
        else if (!strcmp(f, "FIRST_VALUE")) { if (empty) o->null = true; else oval_copy(o, ARG(lo)); }
        else if (!strcmp(f, "LAST_VALUE"))  { if (empty) o->null = true; else oval_copy(o, ARG(hi)); }
        else if (count == 0) o->null = true;
        else if (is_min || is_max) oval_copy(o, ARG(dq[qh]));
        else if (!strcmp(f, "SUM") && !nonint && !overflow) { o->is_num = o->is_int = true; o->inum = isum; o->num = (double)isum; }
        else if (!strcmp(f, "SUM")) { o->is_num = true; o->num = dsum; }
        else { o->is_num = true; o->num = dsum / (double)count; }   // AVG
    }
    #undef RV
    #undef KEY
    #undef ARG
    return true;
}

static bool window_compute(SelectPlan* p, ArmState* st, EvalCtx* ec, ASTExpr* w, const int* units, int n, SortKey* vals) {
    WindowSpec* ws = w->win;
    const char* f = w->func;
    int K = ws->npart + ws->nord;
    SortKey* keys = sv_calloc((size_t)n * (size_t)(K ? K : 1) + 1, sizeof(SortKey));
    SortKey* argv = sv_calloc((size_t)n * 3 + 1, sizeof(SortKey));      // argomenti 1, 2, 3 di ogni riga
    int* idx = sv_malloc(sizeof(int) * (size_t)(n ? n : 1));
    bool ok = keys && argv && idx;
    for (int i = 0; ok && i < n; i++) {
        arm_set_unit(p, st, ec, units[i]);
        for (int k = 0; k < K; k++) {
            EvalVal v;
            eval_expr(k < ws->npart ? ws->part[k] : ws->ord[k - ws->npart], ec, &v);
            key_set(&keys[(size_t)i * (size_t)K + (size_t)k], &v);
        }
        for (int a = 0; a < w->nargs && a < 3; a++) {
            EvalVal v;
            eval_expr(w->args[a], ec, &v);
            key_set(&argv[(size_t)i * 3 + (size_t)a], &v);
        }
        idx[i] = i;
    }
    if (ok && ec->err[0]) ok = false;
    if (ok && K) {
        g_wsort.keys = keys; g_wsort.K = K; g_wsort.npart = ws->npart; g_wsort.desc = ws->desc;
        qsort(idx, (size_t)n, sizeof(int), wsort_cmp);
    }
    #define KEY(r) (&keys[(size_t)idx[r] * (size_t)K])
    #define ARG(r, a) (&argv[(size_t)idx[r] * 3 + (a)])
    #define OUT(r) (&vals[units[idx[r]]])
    bool star = !strcmp(f, "COUNT") && w->nargs == 0;
    bool aggregate = !strcmp(f, "COUNT") || !strcmp(f, "SUM") || !strcmp(f, "AVG") || !strcmp(f, "MIN") || !strcmp(f, "MAX");
    // frame esplicito (ROWS / RANGE BETWEEN ...): aggregati e FIRST_VALUE / LAST_VALUE
    bool framed = ws->frame && (aggregate || !strcmp(f, "FIRST_VALUE") || !strcmp(f, "LAST_VALUE"));
    int* dq = framed ? sv_malloc(sizeof(int) * (size_t)(n ? n : 1)) : NULL;
    if (framed && !dq) ok = false;
    for (int start = 0; ok && start < n; ) {
        int end = start + 1;
        while (end < n && keys_equal(KEY(start), KEY(end), 0, ws->npart)) end++;
        if (framed) {
            if (!window_frame(ws, f, star, start, end, idx, keys, K, argv, units, vals, dq)) { ok = false; break; }
            start = end;
            continue;
        }
        int dense = 0;
        WinAcc acc;
        memset(&acc, 0, sizeof(acc));
        acc.all_int = true;
        if (aggregate && ws->nord == 0) {                     // tutta la partizione
            for (int r = start; r < end; r++) wacc_add(&acc, f, ARG(r, 0), star);
            for (int r = start; r < end; r++) wacc_result(&acc, f, OUT(r));
        }
        for (int g = start; g < end; ) {                      // gruppi di pari
            int ge = g + 1;
            while (ge < end && keys_equal(KEY(g), KEY(ge), ws->npart, K)) ge++;
            dense++;
            if (aggregate && ws->nord) {
                for (int r = g; r < ge; r++) wacc_add(&acc, f, ARG(r, 0), star);
                for (int r = g; r < ge; r++) wacc_result(&acc, f, OUT(r));
            }
            for (int r = g; r < ge && !aggregate; r++) {
                SortKey* o = OUT(r);
                free(o->str);
                memset(o, 0, sizeof(*o));
                int64_t iv = 0;
                bool is_int = true;
                if (!strcmp(f, "ROW_NUMBER")) iv = r - start + 1;
                else if (!strcmp(f, "RANK")) iv = g - start + 1;
                else if (!strcmp(f, "DENSE_RANK")) iv = dense;
                else if (!strcmp(f, "NTILE")) {
                    const SortKey* b = ARG(start, 0);
                    int64_t buckets = b->is_num ? (int64_t)b->num : 0;
                    if (buckets < 1) { snprintf(ec->err, sizeof(ec->err), "NTILE needs a positive number of groups"); ok = false; break; }
                    int64_t cnt = end - start, size = cnt / buckets, extra = cnt % buckets, pos = r - start;
                    iv = pos < extra * (size + 1) ? pos / (size + 1) + 1 : extra + (size ? (pos - extra * (size + 1)) / size : 0) + 1;
                } else {
                    is_int = false;
                    if (!strcmp(f, "LAG") || !strcmp(f, "LEAD")) {
                        const SortKey* ov = ARG(r, 1);
                        int64_t off = w->nargs > 1 ? (ov->is_num ? (int64_t)ov->num : 0) : 1;
                        int64_t t = !strcmp(f, "LAG") ? r - off : r + off;
                        if (t >= start && t < end) oval_copy(o, ARG(t, 0));
                        else if (w->nargs > 2) oval_copy(o, ARG(r, 2));
                        else o->null = true;
                    } else if (!strcmp(f, "FIRST_VALUE")) oval_copy(o, ARG(start, 0));
                    else if (!strcmp(f, "PERCENT_RANK")) { o->is_num = true; o->num = end - start > 1 ? (double)(g - start) / (double)(end - start - 1) : 0; }
                    else if (!strcmp(f, "CUME_DIST"))    { o->is_num = true; o->num = (double)(ge - start) / (double)(end - start); }
                    else if (!strcmp(f, "NTH_VALUE")) {      // n-esima riga della finestra (fino ai pari della riga corrente)
                        const SortKey* nv = ARG(r, 1);
                        int64_t nth = nv->is_num ? (int64_t)nv->num : 0;
                        int last = ws->nord ? ge - 1 : end - 1;
                        if (nth < 1) { snprintf(ec->err, sizeof(ec->err), "NTH_VALUE needs a positive row number"); ok = false; break; }
                        if (start + nth - 1 <= last) oval_copy(o, ARG(start + nth - 1, 0)); else o->null = true;
                    }
                    else oval_copy(o, ARG(ws->nord ? ge - 1 : end - 1, 0));      // LAST_VALUE
                }
                if (is_int) { o->is_num = o->is_int = true; o->inum = iv; o->num = (double)iv; }
            }
            g = ge;
        }
        start = end;
    }
    #undef KEY
    #undef ARG
    #undef OUT
    free(dq);
    for (size_t i = 0; keys && i < (size_t)n * (size_t)K; i++) free(keys[i].str);
    for (size_t i = 0; argv && i < (size_t)n * 3; i++) free(argv[i].str);
    free(keys);
    free(argv);
    free(idx);
    return ok;
}

static bool arm_exec(SelectPlan* p, EvalCtx* outer, int stop_after, bool apply_order, ORows* res) {
    ASTNode* n = p->n;
    ArmState st;
    memset(&st, 0, sizeof(st));
    p->err[0] = '\0';
    p->execs++;
    res->ncols = p->nout;
    if (!plan_load(p)) return false;

    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.src = p->src; ec.nsrc = p->nsrc; ec.sel = p->sel; ec.nsel = p->nout;
    ec.x = p->x; ec.outer = outer;
    ec.gaggs = p->gaggs;                                   // aggregati già calcolati durante la scansione (P1.14)
    int w = p->nsrc ? p->nsrc : 1;
    st.combos.w = w;
    Tuple* cur[MAX_SOURCES] = {0};
    #define AFAIL(...) do { snprintf(p->err, sizeof(p->err), __VA_ARGS__); arm_state_free(&st, p->nsrc); return false; } while (0)
    // annullamento: controllato a ogni esecuzione, così si fermano anche le subquery
    // correlate (eseguite una volta per riga esterna)
    if (sv_scan_cancelled()) AFAIL("Query cancelled");

    // 1. righe di ogni sorgente che passano i filtri dipendenti dalla query esterna
    for (int s = 0; s < p->nsrc; s++) {
        Source* S = &p->src[s];
        bool dyn = p->pre_dyn[s].n > 0;
        if (!dyn) { st.frows[s] = S->rows; st.fn[s] = S->n; continue; }
        st.frows[s] = sv_malloc(sizeof(Tuple*) * (size_t)(S->n ? S->n : 1));
        if (!st.frows[s]) AFAIL("Out of memory");
        st.fown[s] = true;
        ec.cur = cur;
        if (p->probe_col[s] >= 0 && p->probe_dyn[s]) {
            EvalVal kv;
            eval_expr(p->probe_key[s], &ec, &kv);
            char key[KEY_BUF];
            bool pci = col_is_ci(S->ts, p->probe_col[s]);
            SMSlot* sl = probe_text_ci(&kv, S->ts->columns[p->probe_col[s]].type, key, sizeof(key), pci) ? sm_slot(&p->pmap[s], key, false) : NULL;
            if (!probe_text_ci(&kv, S->ts->columns[p->probe_col[s]].type, key, sizeof(key), pci) && !kv.null) {
                // tipo non confrontabile per chiave: si provano tutte le righe
                for (int r = 0; r < S->n; r++) { cur[s] = S->rows[r]; if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r]; }
            } else {
                for (int r = sl ? sl->val : -1; r >= 0; r = p->pnext[s][r]) {
                    cur[s] = S->rows[r];
                    if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r];
                }
            }
        } else {
            for (int r = 0; r < S->n; r++) { cur[s] = S->rows[r]; if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r]; }
        }
        cur[s] = NULL;
        ec.cur = NULL;
        p->st_dyn[s] += st.fn[s];
        if (ec.err[0]) AFAIL("%s", ec.err);
    }

    // 2. combinazioni (JOIN) e resto della WHERE
    for (int s = 0; s < p->nsrc; s++) if (p->src[s].lateral) pool_reset(&p->src[s]);   // righe dell'esecuzione precedente
    if (p->nsrc == 0 && !g_describe) {                         // (descrizione: nessuna riga, niente da valutare)
        if (!combos_push(&st.combos, NULL, -1, NULL)) AFAIL("Out of memory");
    }
    if (g_describe) {}
    else if (p->nsrc > 0 && p->src[0].lateral) {               // FROM GENERATE_SERIES(...) / JSON_TABLE(...)
        Tuple** lrows = NULL;
        int lnr = 0;
        char lerr[300];
        Tuple* none[MAX_SOURCES] = {0};
        const char* f = lateral_rows(p, 0, none, outer, &lrows, &lnr, lerr, sizeof(lerr));
        if (f) { free(lrows); AFAIL("%s", f); }
        for (int i = 0; i < lnr; i++)
            if (!combos_push(&st.combos, NULL, 0, lrows[i])) { free(lrows); AFAIL("%s", st.combos.n >= MAX_JOIN_ROWS ? "Too many rows" : "Out of memory"); }
        free(lrows);
    }
    // P1.14: join in pipeline verso un pozzo quando il resto non ha bisogno di tutte le combinazioni (vedi JoinSink)
    bool resid_done = false;
    int sink_mode = 0;                                         // 1 = LIMIT / EXISTS, 2 = aggregati
    long sink_need = 0;
    if (!g_describe && n->select_stmt.num_joins > 0 && p->nsrc == n->select_stmt.num_joins + 1 && !p->correlated &&
        !p->compound && !p->next_arm && !p->nwins && !n->select_stmt.calc_found) {
        bool lat = false;
        for (int s = 0; s < p->nsrc; s++) if (p->src[s].lateral) lat = true;
        if (lat) {}
        else if (n->select_stmt.distinct) {
            // SELECT DISTINCT senza raggruppamenti: una combinazione per riga d'output (espressioni pure: la firma si
            // ricalcola dopo e deve essere la stessa)
            bool okd = !p->grouped && apply_order;
            for (int j = 0; okd && j < p->nout; j++) okd = expr_pure_row(p->out[j].e, p->sel, p->nout, 0);
            if (okd) {
                sink_mode = 4;
                if (!n->select_stmt.num_order && n->select_stmt.has_limit && n->select_stmt.limit >= 0 && n->select_stmt.offset >= 0)
                    sink_need = (long)n->select_stmt.offset + n->select_stmt.limit;
                if (stop_after > 0 && !n->select_stmt.num_order && !n->select_stmt.has_limit) sink_need = stop_after;
            }
        }
        else if (!p->grouped && stop_after > 0 && (!apply_order || (!n->select_stmt.num_order && !n->select_stmt.has_limit))) {
            sink_mode = 1;
            sink_need = stop_after;
        } else if (!p->grouped && apply_order && !n->select_stmt.num_order && n->select_stmt.has_limit &&
                   n->select_stmt.limit >= 0 && n->select_stmt.offset >= 0) {
            sink_mode = 1;
            sink_need = (long)n->select_stmt.offset + n->select_stmt.limit;
        } else if (p->grouped) {
            struct GroupAggs* gg = join_gaggs(p);
            if (gg) { gaggs_free(p->gaggs); p->gaggs = gg; sink_mode = 2; }
        } else if (apply_order && n->select_stmt.num_order > 0 && n->select_stmt.has_limit && n->select_stmt.limit > 0 &&
                   n->select_stmt.offset >= 0 && (long)n->select_stmt.offset + n->select_stmt.limit <= (1L << 20)) {
            bool okt = true;                                   // ORDER BY ... LIMIT: espressioni pure (TopGate)
            for (int k = 0; okt && k < n->select_stmt.num_order; k++) {
                const ASTExpr* o = n->select_stmt.order_exprs[k];
                if (o->type == EXPR_INT) okt = o->int_val >= 1 && o->int_val <= p->nout && expr_pure_row(p->out[o->int_val - 1].e, p->sel, p->nout, 0);
                else okt = expr_pure_row(o, p->sel, p->nout, 0);
            }
            if (okt) { sink_mode = 3; sink_need = (long)n->select_stmt.offset + n->select_stmt.limit; }
        }
    }
    if (g_describe || (p->nsrc > 0 && p->src[0].lateral)) {}
    else if (sink_mode == 1 && sink_need <= 0) resid_done = true;     // LIMIT 0: nessuna combinazione
    else if (sink_mode == 1) {
        LimitSink ls = { { limit_emit, NULL }, &ec, &p->resid, &st.combos, sink_need };
        const char* f = jpipe_run(p, &ec, st.frows, st.fn, &ls.k);
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
        resid_done = true;
    } else if (sink_mode == 4 && n->select_stmt.has_limit && !n->select_stmt.num_order && sink_need <= 0) {
        resid_done = true;                                     // DISTINCT ... LIMIT 0
    } else if (sink_mode == 4) {
        DistinctSink ds;
        memset(&ds, 0, sizeof(ds));
        ds.k.emit = distinct_emit;
        ds.ec = &ec; ds.p = p; ds.resid = &p->resid; ds.out = &st.combos; ds.need = sink_need;
        ds.sigcap = (size_t)(p->nout ? p->nout : 1) * (EV_STR_MAX + 24) + 1;
        ds.sig = sv_malloc(ds.sigcap);
        ds.row = sv_calloc((size_t)(p->nout ? p->nout : 1), sizeof(OVal));
        const char* f = ds.sig && ds.row ? jpipe_run(p, &ec, st.frows, st.fn, &ds.k) : "Out of memory";
        for (int j = 0; ds.row && j < p->nout; j++) free(ds.row[j].str);
        free(ds.row);
        free(ds.sig);
        sm_free(&ds.seen);
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
        resid_done = true;
    } else if (sink_mode == 3) {
        TopSink ts = { { top_emit, NULL }, &ec, p, &p->resid, &st.combos, topg_new(p, sink_need) };
        if (!ts.g) AFAIL("Out of memory");
        const char* f = jpipe_run(p, &ec, st.frows, st.fn, &ts.k);
        bool cok = !f && !ec.err[0] && topsink_compact(&ts);
        topg_free(ts.g);
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
        if (!cok) AFAIL("Out of memory");
        resid_done = true;
    } else if (sink_mode == 2) {
        p->gaggs->ngroups = 0;
        AggSink as;
        memset(&as, 0, sizeof(as));
        as.k.emit = agg_emit;
        as.ec = &ec; as.p = p; as.resid = &p->resid; as.out = &st.combos; as.g = p->gaggs;
        as.ng = n->select_stmt.num_group;
        as.kv = sv_malloc(sizeof(EvalVal) * (size_t)(as.ng ? as.ng : 1));
        ASTExpr** sel0 = ec.sel;                               // GROUP BY alias: le espressioni della SELECT
        int nsel0 = ec.nsel;
        ec.sel = p->sel; ec.nsel = p->nout;
        const char* f = as.kv ? jpipe_run(p, &ec, st.frows, st.fn, &as.k) : "Out of memory";
        ec.sel = sel0; ec.nsel = nsel0;
        for (size_t i = 0; as.gk && i < (size_t)p->gaggs->ngroups * (size_t)as.ng; i++) free(as.gk[i].str);
        free(as.gk);
        free(as.kv);
        hmap_free(&as.gm);
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
        ec.gaggs = p->gaggs;
        resid_done = true;
    } else
    for (int i = 0; p->nsrc > 0 && i < st.fn[0]; i++)
        if (!combos_push(&st.combos, NULL, 0, st.frows[0][i])) AFAIL("%s", st.combos.n >= MAX_JOIN_ROWS ? "Too many rows" : "Out of memory");
    for (int j = 0; !resid_done && j < n->select_stmt.num_joins; j++) {
        Combos next = { NULL, 0, 0, w };
        const char* f = p->src[j + 1].lateral
            ? lateral_join_step(p, &ec, &st.combos, &next, j + 1, n->select_stmt.joins[j].type, &p->jcond[j + 1])
            : join_step(&ec, &st.combos, &next, j + 1, n->select_stmt.joins[j].type, &p->jcond[j + 1],
                        st.frows[j + 1], st.fn[j + 1]);
        combos_free(&st.combos);
        st.combos = next;
        p->st_join[j + 1] += next.n;
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
    }
    bool quick = stop_after > 0 && !p->grouped && !n->select_stmt.distinct && (!apply_order || !n->select_stmt.num_order) &&
                 (!apply_order || !n->select_stmt.has_limit);
    if (!resid_done && (p->resid.n || quick)) {
        int kept = 0;
        for (int i = 0; i < st.combos.n; i++) {
            ec.cur = COMBO(&st.combos, i);
            if (p->resid.n && !xv_all_true(&p->resid, &ec)) continue;
            if (kept != i) memcpy(COMBO(&st.combos, kept), COMBO(&st.combos, i), sizeof(Tuple*) * (size_t)w);
            kept++;
            if (quick && kept >= stop_after) break;                 // EXISTS: basta una riga
        }
        st.combos.n = kept;
        ec.cur = NULL;
        if (ec.err[0]) AFAIL("%s", ec.err);
    }
    p->st_resid += st.combos.n;

    // 3. unità di output: combinazioni o gruppi
    st.null_combo = sv_calloc((size_t)w, sizeof(Tuple*));
    if (!st.null_combo) AFAIL("Out of memory");
    int nunits = 0, nunits_total = 0;
    if (p->grouped) {
        int ngroups = 0;
        // gruppi con una tabella hash sui valori (tipizzati: niente conversione in testo per riga)
        int ng = n->select_stmt.num_group;
        int* group_of = sv_malloc(sizeof(int) * (size_t)(st.combos.n ? st.combos.n : 1));
        EvalVal* kv = sv_malloc(sizeof(EvalVal) * (size_t)(ng ? ng : 1));
        HMap gm = {0};
        SortKey* gk = NULL;                       // chiavi di ogni gruppo
        int capg = 0;
        bool ok = group_of && kv;
        for (int i = 0; ok && i < st.combos.n; i++) {
            ec.cur = COMBO(&st.combos, i);
            uint64_t h = 0x84222325cbf29ce4ULL;
            for (int g = 0; g < ng; g++) {
                eval_expr(n->select_stmt.group_exprs[g], &ec, &kv[g]);
                h = mix64(h ^ ev_hash(&kv[g]));
            }
            int found = -1;
            for (size_t j = gm.cap ? h & (gm.cap - 1) : 0; gm.cap && gm.v[j] >= 0; j = (j + 1) & (gm.cap - 1))
                if (gm.h[j] == h) {
                    bool eq = true;
                    for (int g = 0; g < ng && eq; g++) eq = ev_eq_key(&kv[g], &gk[(size_t)gm.v[j] * (size_t)ng + (size_t)g]);
                    if (eq) { found = gm.v[j]; break; }
                }
            if (found < 0) {
                if (ngroups >= capg) {
                    int nc = capg ? capg * 2 : 64;
                    SortKey* nk = sv_realloc(gk, sizeof(SortKey) * (size_t)nc * (size_t)(ng ? ng : 1));
                    if (!nk) { ok = false; break; }
                    gk = nk;
                    capg = nc;
                }
                for (int g = 0; g < ng; g++) key_set(&gk[(size_t)ngroups * (size_t)ng + (size_t)g], &kv[g]);
                if (!hmap_put(&gm, h, ngroups)) { ok = false; break; }
                found = ngroups++;
            }
            group_of[i] = found;
        }
        for (size_t i = 0; gk && i < (size_t)ngroups * (size_t)ng; i++) free(gk[i].str);
        free(gk);
        free(kv);
        hmap_free(&gm);
        ec.cur = NULL;
        if (ok && n->select_stmt.num_group == 0 && ngroups == 0) ngroups = 1;   // solo aggregati: un gruppo anche vuoto
        st.group_start = sv_calloc((size_t)ngroups + 1, sizeof(int));
        st.group_size  = sv_calloc((size_t)ngroups + 1, sizeof(int));
        st.groups_buf  = sv_malloc(sizeof(Tuple**) * (size_t)(st.combos.n ? st.combos.n : 1));
        int* fill = sv_calloc((size_t)ngroups + 1, sizeof(int));
        if (!ok || !st.group_start || !st.group_size || !st.groups_buf || !fill) { free(group_of); free(fill); AFAIL("Out of memory"); }
        if (ec.err[0]) { free(group_of); free(fill); AFAIL("%s", ec.err); }
        for (int i = 0; i < st.combos.n; i++) st.group_size[group_of[i]]++;
        for (int g = 1; g < ngroups; g++) st.group_start[g] = st.group_start[g - 1] + st.group_size[g - 1];
        for (int i = 0; i < st.combos.n; i++) {
            int g = group_of[i];
            st.groups_buf[st.group_start[g] + fill[g]++] = COMBO(&st.combos, i);
        }
        free(fill);
        free(group_of);
        st.units = sv_malloc(sizeof(int) * (size_t)(ngroups ? ngroups : 1));
        if (!st.units) AFAIL("Out of memory");
        for (int u = 0; u < ngroups; u++) st.units[nunits++] = u;
        nunits_total = ngroups;
        p->st_groups += ngroups;
    } else {
        st.units = sv_malloc(sizeof(int) * (size_t)(st.combos.n ? st.combos.n : 1));
        if (!st.units) AFAIL("Out of memory");
        for (int i = 0; i < st.combos.n; i++) st.units[nunits++] = i;
        nunits_total = st.combos.n;
    }

    #define SET_UNIT(u) arm_set_unit(p, &st, &ec, (u))


    // HAVING
    if (p->grouped && n->select_stmt.having) {
        int kept = 0;
        for (int i = 0; i < nunits; i++) {
            SET_UNIT(st.units[i]);
            if (eval_cond(n->select_stmt.having, &ec)) st.units[kept++] = st.units[i];
        }
        nunits = kept;
        if (ec.err[0]) AFAIL("%s", ec.err);
    }
    p->st_having += nunits;

    // funzioni finestra: calcolate su tutte le unità rimaste, prima di DISTINCT / ORDER BY
    if (p->nwins) {
        int total = nunits_total;
        st.nwinv = total;
        for (int wi = 0; wi < p->nwins; wi++) {
            st.winv[wi] = sv_calloc((size_t)(total ? total : 1), sizeof(SortKey));
            if (!st.winv[wi]) AFAIL("Out of memory");
            if (!window_compute(p, &st, &ec, p->wins[wi], st.units, nunits, st.winv[wi])) AFAIL("%s", ec.err[0] ? ec.err : "Out of memory");
        }
        ec.win = st.winv;
    }

    // 4. DISTINCT, ORDER BY, OFFSET / LIMIT; le colonne si calcolano solo per le righe che restano
    int nkeys = apply_order ? n->select_stmt.num_order : 0;
    bool distinct = n->select_stmt.distinct;
    ORows all = {0};
    all.ncols = p->nout;
    int* order = sv_malloc(sizeof(int) * (size_t)(nunits ? nunits : 1));   // indici in units (o in all con DISTINCT)
    if (!order) AFAIL("Out of memory");
    int nkeep = 0;
    if (distinct) {
        StrMap seen = {0};
        char* sig = sv_malloc((size_t)(p->nout ? p->nout : 1) * (EV_STR_MAX + 24) + 1);
        bool ok = sig != NULL;
        int* unit_of = sv_malloc(sizeof(int) * (size_t)(nunits ? nunits : 1));
        if (!unit_of) ok = false;
        for (int i = 0; ok && i < nunits; i++) {
            if ((i & 1023) == 0 && sv_scan_cancelled()) { ok = false; break; }
            SET_UNIT(st.units[i]);
            OVal* row = orows_add(&all);
            if (!row) { ok = false; break; }
            for (int j = 0; j < p->nout; j++) { EvalVal v; eval_expr(p->out[j].e, &ec, &v); key_set(&row[j], &v); }
            row_sig(row, p->nout, sig, (size_t)(p->nout ? p->nout : 1) * (EV_STR_MAX + 24) + 1);
            SMSlot* sl = sm_slot(&seen, sig, true);
            if (!sl) { ok = false; break; }
            if (sl->val >= 0) { for (int j = 0; j < p->nout; j++) free(row[j].str); all.nrows--; continue; }
            sl->val = all.nrows - 1;
            unit_of[all.nrows - 1] = st.units[i];
            order[nkeep++] = all.nrows - 1;
        }
        free(sig);
        sm_free(&seen);
        if (ok) { for (int i = 0; i < nkeep; i++) st.units[i] = unit_of[i]; }
        free(unit_of);
        if (!ok) { free(order); orows_free(&all); AFAIL("%s", sv_scan_cancelled() ? "Query cancelled" : "Out of memory"); }
        nunits = nkeep;
    } else {
        for (int i = 0; i < nunits; i++) order[nkeep++] = i;
    }
    if (ec.err[0]) { free(order); orows_free(&all); AFAIL("%s", ec.err); }
    enum { MAX_OUT_KEYS = 256 };
    int out_key[MAX_OUT_KEYS];                                 // colonna d'output -> chiave dell'ordinamento che la contiene
    int key_col[64];                                           // chiave -> colonna d'output (-1 = calcolata a parte)
    for (int j = 0; j < MAX_OUT_KEYS; j++) out_key[j] = -1;
    for (int k = 0; k < 64; k++) key_col[k] = -1;
    if (nkeys) {
        st.keys = sv_calloc((size_t)nunits * (size_t)nkeys + 1, sizeof(SortKey));
        if (!st.keys) { free(order); orows_free(&all); AFAIL("Out of memory"); }
        st.nkeys_alloc = nunits * nkeys;
        // ORDER BY alias / posizione di una colonna d'output non pura (RAND(), UUID(), una funzione dell'utente): la chiave
        // è il valore della colonna, calcolato una volta sola per riga come in MySQL. Prima si calcolava una volta per
        // ordinare e un'altra per l'output (SELECT RAND() AS r ... ORDER BY r LIMIT 2 mostrava 0,36 e 0,79 su un milione
        // di righe). Con DISTINCT il valore è quello della riga già fatta; senza, lo riusa il passo 5 (out_key)
        for (int k = 0; k < nkeys; k++) {
            const ASTExpr* o = n->select_stmt.order_exprs[k];
            int j = o->type == EXPR_INT ? o->int_val - 1 : (o->type == EXPR_COLUMN && o->bound < 0) ? -o->bound - 1 : -1;
            if (k < 64 && j >= 0 && j < p->nout && j < MAX_OUT_KEYS && out_key[j] < 0 && !expr_pure_row(p->out[j].e, p->sel, p->nout, 0)) {
                out_key[j] = k;
                key_col[k] = j;
            }
        }
        for (int i = 0; i < nunits; i++) {
            SET_UNIT(st.units[i]);
            for (int k = 0; k < nkeys; k++) {
                SortKey* dk = &st.keys[(size_t)i * (size_t)nkeys + (size_t)k];
                int kc = k < 64 ? key_col[k] : -1;
                if (kc >= 0 && distinct) { oval_copy(dk, &orow(&all, i)[kc]); continue; }
                EvalVal v;
                ASTExpr* o = n->select_stmt.order_exprs[k];
                eval_expr(o->type == EXPR_INT ? p->out[o->int_val - 1].e : kc >= 0 ? p->out[kc].e : o, &ec, &v);
                key_set(dk, &v);
            }
        }
        g_sort.keys = st.keys;
        g_sort.nkeys = nkeys;
        g_sort.desc = n->select_stmt.order_desc;
        g_sort.nulls = n->select_stmt.order_nulls;
        long want = apply_order && n->select_stmt.has_limit && !n->select_stmt.calc_found ? (long)n->select_stmt.offset + n->select_stmt.limit : -1;
        if (want >= 0 && want < nkeep / 4) {
            // ORDER BY ... LIMIT k: le prime k righe con un heap (O(n log k)), poi si ordinano solo quelle
            int k = (int)want, hn = 0;
            for (int i = 0; i < nkeep; i++) {
                int x = order[i];
                if (hn < k) {                                        // inserisce nel max-heap
                    int j = hn++;
                    while (j > 0 && unit_cmp(&order[(j - 1) / 2], &x) < 0) { order[j] = order[(j - 1) / 2]; j = (j - 1) / 2; }
                    order[j] = x;
                } else if (k > 0 && unit_cmp(&x, &order[0]) < 0) {   // più piccolo del massimo: lo sostituisce
                    int j = 0;
                    for (;;) {
                        int l = 2 * j + 1, r = l + 1, m = j;
                        const int* cand = &x;
                        if (l < hn && unit_cmp(&order[l], cand) > 0) { m = l; cand = &order[l]; }
                        if (r < hn && unit_cmp(&order[r], cand) > 0) { m = r; }
                        if (m == j) break;
                        order[j] = order[m];
                        j = m;
                    }
                    order[j] = x;
                }
            }
            nkeep = hn;
        }
        qsort(order, (size_t)nkeep, sizeof(int), unit_cmp);
    }
    int first = 0, count = nkeep;
    if (apply_order) {
        g_select_total = nkeep;                                  // righe prima di LIMIT (SQL_CALC_FOUND_ROWS)
        first = n->select_stmt.offset < nkeep ? n->select_stmt.offset : nkeep;
        count = nkeep - first;
        if (n->select_stmt.has_limit && n->select_stmt.limit < count) count = n->select_stmt.limit;
    }
    if (stop_after > 0 && count > stop_after) count = stop_after;

    // 5. risultato (testi nell'arena del risultato se è vuoto e le righe si calcolano qui; con DISTINCT passano già fatte)
    if (!distinct && res->nrows == 0 && !res->sarena) res->sarena = true;
    for (int i = 0; i < count && !ec.err[0]; i++) {
        int k = order[first + i];
        OVal* row = orows_add(res);
        if (!row) { free(order); orows_free(&all); AFAIL("Out of memory"); }
        if (distinct) {
            memcpy(row, orow(&all, k), sizeof(OVal) * (size_t)p->nout);
            memset(orow(&all, k), 0, sizeof(OVal) * (size_t)p->nout);   // passati al risultato
        } else {
            SET_UNIT(st.units[k]);
            for (int j = 0; j < p->nout; j++) {
                EvalVal v;
                if (j < MAX_OUT_KEYS && out_key[j] >= 0) ev_from_oval(&v, &st.keys[(size_t)k * (size_t)nkeys + (size_t)out_key[j]]);
                else eval_expr(p->out[j].e, &ec, &v);
                orows_set(res, &row[j], &v);
            }
        }
    }
    free(order);
    orows_free(&all);
    ec.cur = NULL;
    ec.grp = NULL;
    if (ec.err[0]) AFAIL("%s", ec.err);
    if (sv_scan_cancelled()) AFAIL("Query cancelled");
    #undef SET_UNIT
    #undef AFAIL
    p->st_out += res->nrows;
    arm_state_free(&st, p->nsrc);
    return true;
}

// ── UNION / INTERSECT / EXCEPT ──

static bool rows_append(ORows* dst, ORows* src, int i) {
    OVal* row = orows_add(dst);
    if (!row) return false;
    memcpy(row, orow(src, i), sizeof(OVal) * (size_t)dst->ncols);
    memset(orow(src, i), 0, sizeof(OVal) * (size_t)dst->ncols);
    if (src->sarena != dst->sarena || (src->sarena && src != dst))   // testi dell'arena di src: copie di dst
        for (int j = 0; j < dst->ncols; j++) {
            if (!row[j].str) continue;
            const char* t = row[j].str;
            if (dst->sarena) {
                size_t n = strlen(t) + 1;
                char* d = arena_alloc(&dst->sa, n);
                if (!d) return false;
                memcpy(d, t, n);
                row[j].str = d;
            } else row[j].str = sv_strdup(t);
            if (!src->sarena) free((char*)t);
        }
    return true;
}

// a op b -> out (a e b vengono consumati)
static bool set_combine(ORows* a, ORows* b, int op, bool all, ORows* out) {
    int nc = a->ncols;
    size_t cap = (size_t)(nc ? nc : 1) * (EV_STR_MAX + 24) + 1;
    char* sig = sv_malloc(cap);
    StrMap inb = {0}, seen = {0};
    bool ok = sig != NULL;
    out->ncols = nc;
    if (ok && op != SETOP_UNION)
        for (int i = 0; ok && i < b->nrows; i++) {
            row_sig(orow(b, i), nc, sig, cap);
            if (!sm_slot(&inb, sig, true)) ok = false;
        }
    for (int pass = 0; ok && pass < (op == SETOP_UNION ? 2 : 1); pass++) {
        ORows* r = pass ? b : a;
        for (int i = 0; ok && i < r->nrows; i++) {
            if (op == SETOP_UNION && all) { ok = rows_append(out, r, i); continue; }
            row_sig(orow(r, i), nc, sig, cap);
            if (op == SETOP_INTERSECT && !sm_slot(&inb, sig, false)) continue;
            if (op == SETOP_EXCEPT && sm_slot(&inb, sig, false)) continue;
            SMSlot* sl = sm_slot(&seen, sig, true);
            if (!sl) { ok = false; break; }
            if (sl->val >= 0) continue;                          // duplicato
            sl->val = 1;
            ok = rows_append(out, r, i);
        }
    }
    free(sig);
    sm_free(&inb);
    sm_free(&seen);
    orows_free(a);
    orows_free(b);
    return ok;
}

static _Thread_local const OVal* g_cmp_rows_base;
static _Thread_local int g_cmp_ncols, g_cmp_nkeys;
static _Thread_local const int* g_cmp_cols;
static _Thread_local const bool* g_cmp_desc;

static int compound_cmp(const void* pa, const void* pb) {
    int ia = *(const int*)pa, ib = *(const int*)pb;
    for (int k = 0; k < g_cmp_nkeys; k++) {
        int c = key_cmp(&g_cmp_rows_base[(size_t)ia * (size_t)g_cmp_ncols + (size_t)g_cmp_cols[k]],
                        &g_cmp_rows_base[(size_t)ib * (size_t)g_cmp_ncols + (size_t)g_cmp_cols[k]]);
        if (c) return g_cmp_desc[k] ? -c : c;
    }
    return ia < ib ? -1 : ia > ib;
}

static double now_ms_exec(void) { return sv_get_time_ms(); }   // portabile (MinGW senza clock_gettime)

static bool query_exec_inner(SelectPlan* p, EvalCtx* outer, int stop_after, ORows* res);

bool query_exec(SelectPlan* p, EvalCtx* outer, int stop_after, ORows* res) {
    double t0 = now_ms_exec();
    bool ok = query_exec_inner(p, outer, stop_after, res);
    p->st_ms += now_ms_exec() - t0;
    return ok;
}

static bool query_exec_inner(SelectPlan* p, EvalCtx* outer, int stop_after, ORows* res) {
    if (!p->compound) return arm_exec(p, outer, stop_after, true, res);
    ASTNode* n = p->n;
    // INTERSECT lega più di UNION ed EXCEPT: prima i tratti di INTERSECT, poi da sinistra a destra
    ORows acc = {0}, seg = {0};
    acc.ncols = seg.ncols = p->nout;
    int pending = SETOP_NONE;
    bool pending_all = false;
    bool ok = arm_exec(p, outer, 0, false, &seg);
    const SelectPlan* errp = p;
    SelectPlan* a = p;
    while (ok && a->next_arm) {
        int op = a->n->select_stmt.set_op;
        bool all = a->n->select_stmt.set_all;
        SelectPlan* b = a->next_arm;
        ORows r = {0};
        r.ncols = p->nout;
        if (!arm_exec(b, outer, 0, false, &r)) { ok = false; errp = b; orows_free(&r); break; }
        if (op == SETOP_INTERSECT) {
            ORows t = {0};
            ok = set_combine(&seg, &r, SETOP_INTERSECT, false, &t);
            seg = t;
        } else {
            if (pending == SETOP_NONE) { acc = seg; }
            else { ORows t = {0}; ok = set_combine(&acc, &seg, pending, pending_all, &t); acc = t; }
            pending = op;
            pending_all = all;
            seg = r;
        }
        a = b;
    }
    if (ok) {
        if (pending == SETOP_NONE) acc = seg;
        else { ORows t = {0}; ok = set_combine(&acc, &seg, pending, pending_all, &t); acc = t; }
        seg.v = NULL;
    }
    if (!ok) {
        orows_free(&acc);
        orows_free(&seg);
        if (errp != p && errp->err[0]) sv_strlcpy(p->err, sizeof(p->err), errp->err);
        else if (!p->err[0]) snprintf(p->err, sizeof(p->err), "Out of memory");
        return false;
    }
    // ORDER BY / OFFSET / LIMIT del risultato
    int nr = acc.nrows;
    int* order = sv_malloc(sizeof(int) * (size_t)(nr ? nr : 1));
    if (!order) { orows_free(&acc); snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
    for (int i = 0; i < nr; i++) order[i] = i;
    if (n->select_stmt.num_order) {
        g_cmp_rows_base = acc.v; g_cmp_ncols = acc.ncols; g_cmp_nkeys = n->select_stmt.num_order;
        g_cmp_cols = p->corder; g_cmp_desc = n->select_stmt.order_desc;
        qsort(order, (size_t)nr, sizeof(int), compound_cmp);
    }
    int first = n->select_stmt.offset < nr ? n->select_stmt.offset : nr;
    int count = nr - first;
    g_select_total = nr;
    if (n->select_stmt.has_limit && n->select_stmt.limit < count) count = n->select_stmt.limit;
    if (stop_after > 0 && count > stop_after) count = stop_after;
    res->ncols = acc.ncols;
    for (int i = 0; ok && i < count; i++) ok = rows_append(res, &acc, order[first + i]);
    free(order);
    orows_free(&acc);
    if (!ok) { snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
    return true;
}

// ── subquery nelle espressioni ──

// confronto a op b con la logica a tre valori: 1 vero, 0 falso, -1 sconosciuto
static int cmp_truth(OpType op, const EvalVal* a, const EvalVal* b) {
    if (a->null || b->null) return -1;
    int c = ev_cmp(a, b);
    switch (op) {
        case OP_EQ: return c == 0;  case OP_NEQ: return c != 0;
        case OP_LT: return c < 0;   case OP_GT: return c > 0;
        case OP_LE: return c <= 0;  case OP_GE: return c >= 0;
        default: return -1;
    }
}

// classe di un valore per la tabella hash di IN: 1 numero, 2 testo
static int val_class(const EvalVal* v) { return v->is_num ? 1 : 2; }

void eval_subquery(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    SelectPlan* p = e->subq ? (SelectPlan*)e->subq->plan : NULL;
    if (!p) { ctx_error(c, "%s", "Subquery was not prepared"); ev_null(out); return; }
    int stop = e->subkind == SUBQ_EXISTS ? 1 : e->subkind == SUBQ_SCALAR ? 2 : 0;
    ORows tmp = {0};
    ORows* rows;
    bool cached = !p->correlated;
    if (cached && p->cache_ok && (p->cache_stop == 0 || (stop && stop <= p->cache_stop))) {
        rows = &p->cache;
    } else {
        ORows* dst = cached ? &p->cache : &tmp;
        if (cached) { orows_free(dst); p->inset_built = false; sm_free(&p->inset); }
        if (!query_exec(p, c, stop, dst)) {
            ctx_error(c, "%.250s", p->err[0] ? p->err : "Subquery failed");
            orows_free(&tmp);
            ev_null(out);
            return;
        }
        if (cached) { p->cache_ok = true; p->cache_stop = stop; }
        rows = dst;
    }

    switch (e->subkind) {
        case SUBQ_EXISTS:
            ev_int(out, rows->nrows > 0);
            break;
        case SUBQ_SCALAR:
            if (rows->nrows == 0) { ev_null(out); break; }
            if (rows->nrows > 1) { ctx_error(c, "%s", "Subquery used as a value returned more than one row"); ev_null(out); break; }
            ev_from_oval(out, orow(rows, 0));
            if (!cached && !out->null && out->str) {         // le righe vengono liberate: il testo va copiato (un NULL resta NULL)
                bool num = out->is_num, isint = out->is_int, dc = out->is_dec;
                if (!ev_text_long(out, out->str, strlen(out->str))) { ctx_error(c, "%s", "Out of memory"); ev_null(out); }
                else { out->is_num = num; out->is_int = isint; out->is_dec = dc; }
            }
            break;
        default: {                                            // ANY / ALL (IN, NOT IN)
            EvalVal a;
            eval_expr(e->left, c, &a);
            bool any = e->subkind == SUBQ_ANY;
            if (rows->nrows == 0) { ev_int(out, any ? 0 : 1); break; }
            if (a.null) { ev_null(out); break; }
            bool eq_set = (any && e->op == OP_EQ) || (!any && e->op == OP_NEQ);
            if (cached && eq_set) {
                // IN / NOT IN con subquery non correlata: tabella hash dei valori, costruita una volta
                if (!p->inset_built) {
                    p->inset_built = true;
                    p->inset_class = 0;
                    p->inset_null = false;
                    p->inset_ci = false;
                    for (int i = 0; i < rows->nrows; i++) {
                        const OVal* o = orow(rows, i);
                        if (o->null) { p->inset_null = true; continue; }
                        if (o->ci) p->inset_ci = true;
                        int cl = o->is_num ? 1 : 2;
                        p->inset_class = p->inset_class == 0 ? cl : p->inset_class == cl ? cl : 3;
                        char key[KEY_BUF];
                        oval_key(o, key, sizeof(key));
                        if (!sm_slot(&p->inset, key, true)) { p->inset_class = 3; break; }
                    }
                }
                // collation diverse fra il valore e la subquery: confronto riga per riga (sotto)
                if ((p->inset_class == val_class(&a) || p->inset_class == 0) && (a.ci && !a.is_num) == p->inset_ci) {
                    OVal o;
                    memset(&o, 0, sizeof(o));
                    o.null = false; o.is_num = a.is_num; o.is_int = a.is_int; o.inum = a.inum; o.num = a.num; o.ci = a.ci && !a.is_num;
                    o.is_dec = a.is_dec;
                    o.str = (char*)(a.is_num && !a.is_dec ? NULL : ev_s(&a));
                    char key[KEY_BUF];
                    oval_key(&o, key, sizeof(key));
                    bool found = p->inset_class != 0 && sm_slot(&p->inset, key, false) != NULL;
                    if (found) ev_int(out, any ? 1 : 0);
                    else if (p->inset_null) ev_null(out);
                    else ev_int(out, any ? 0 : 1);
                    break;
                }
            }
            bool saw_null = false, decided = false;
            for (int i = 0; i < rows->nrows && !decided; i++) {
                EvalVal b;
                ev_from_oval(&b, orow(rows, i));
                int t = cmp_truth(e->op, &a, &b);
                if (t < 0) saw_null = true;
                else if (any && t == 1) { ev_int(out, 1); decided = true; }
                else if (!any && t == 0) { ev_int(out, 0); decided = true; }
            }
            if (!decided) { if (saw_null) ev_null(out); else ev_int(out, any ? 0 : 1); }
            break;
        }
    }
    orows_free(&tmp);
}

// ── EXPLAIN ──
// Stime delle righe: dalle statistiche di ANALYZE TABLE quando ci sono (valori distinti, NULL, istogramma:
// src/query/stats.h), altrimenti le selettività di default di System R (colonna = costante 1/10, intervallo
// 1/3, LIKE 1/10, altro 1/2). Equi-join R ⋈ S: |R|·|S| / max(distinti delle due colonne), o senza statistiche
// |R|·|S| / max(|R|, |S|) (come un join su chiave esterna).

// statistiche della colonna di una sorgente (NULL: vista, colonna esterna, mai analizzata)
static const ColStats* src_col_stats(const SelectPlan* p, const ASTExpr* e) {
    if (!p || !e || e->type != EXPR_COLUMN || e->bound <= 0 || e->outer) return NULL;
    int s = BOUND_SRC(e->bound), c = BOUND_COL(e->bound);
    if (s >= p->nsrc || p->src[s].is_view || !p->src[s].ts || c >= p->src[s].ts->num_columns) return NULL;
    const Source* S = &p->src[s];
    const char* db = S->db;
    if (!db[0]) { Database* d = catalog_current_db(p->x->catalog); db = d ? d->name : ""; }
    return stats_col(db, S->table, S->ts->columns[c].name);
}

static bool lit_number(const ASTExpr* e, double* v) {
    if (!e) return false;
    if (e->type == EXPR_INT) { *v = (double)e->int_val; return true; }
    if (e->type == EXPR_FLOAT) { *v = e->float_val; return true; }
    if (e->type == EXPR_UNARY && e->op == OP_NEG && lit_number(e->left, v)) { *v = -*v; return true; }
    return false;
}

static double cond_selectivity(const SelectPlan* p, const ASTExpr* c) {
    if (!c) return 1;
    if (c->type == EXPR_BINARY) {
        if (c->op == OP_AND) return cond_selectivity(p, c->left) * cond_selectivity(p, c->right);
        if (c->op == OP_OR) { double a = cond_selectivity(p, c->left), b = cond_selectivity(p, c->right); return a + b - a * b; }
        // colonna op costante (in un verso o nell'altro), o colonna = colonna
        const ColStats* ls = src_col_stats(p, c->left), *rs = src_col_stats(p, c->right);
        const ColStats* cs = ls ? ls : rs;
        const ASTExpr* other = ls ? c->right : c->left;
        double v = 0;
        bool have = lit_number(other, &v);
        int op = c->op;
        if (rs && !ls) {                                   // costante a sinistra: si gira il confronto
            if (op == OP_LT) op = OP_GT; else if (op == OP_GT) op = OP_LT;
            else if (op == OP_LE) op = OP_GE; else if (op == OP_GE) op = OP_LE;
        }
        switch (op) {
            case OP_EQ:
                if (ls && rs) { double d = ls->ndv > rs->ndv ? ls->ndv : rs->ndv; return d > 0 ? 1 / d : 1; }
                return cs ? stats_sel_eq(cs, have, v) : 0.1;
            case OP_NEQ: return cs && !(ls && rs) ? 1 - cs->null_frac - stats_sel_eq(cs, have, v) : 0.9;
            case OP_LT: return cs && have && !(ls && rs) ? stats_sel_range(cs, '<', v) : 1.0 / 3;
            case OP_LE: return cs && have && !(ls && rs) ? stats_sel_range(cs, 'l', v) : 1.0 / 3;
            case OP_GT: return cs && have && !(ls && rs) ? stats_sel_range(cs, '>', v) : 1.0 / 3;
            case OP_GE: return cs && have && !(ls && rs) ? stats_sel_range(cs, 'g', v) : 1.0 / 3;
            case OP_LIKE: return 0.1;
            case OP_NOT_LIKE: return 0.9;
            default: return 0.5;
        }
    }
    if (c->type == EXPR_UNARY && c->op == OP_NOT) return 1 - cond_selectivity(p, c->left);
    if (c->type == EXPR_UNARY && c->op == OP_IS_NULL) { const ColStats* cs = src_col_stats(p, c->left); return cs ? cs->null_frac : 0.1; }
    if (c->type == EXPR_SUBQUERY) return 0.5;
    return 0.5;
}

static double xv_selectivity(const SelectPlan* p, const ExprVec* xv) {
    double s = 1;
    for (int i = 0; i < xv->n; i++) s *= cond_selectivity(p, xv->v[i]);
    return s;
}

// equi-join con le statistiche: |R|·|S| / max(distinti); -1 se la condizione non è una colonna = colonna analizzata
static double join_card(const SelectPlan* p, const ExprVec* jc, double left, double right) {
    for (int i = 0; i < jc->n; i++) {
        const ASTExpr* c = jc->v[i];
        if (c->type != EXPR_BINARY || c->op != OP_EQ) continue;
        const ColStats* a = src_col_stats(p, c->left), *b = src_col_stats(p, c->right);
        if (!a || !b) continue;
        double d = a->ndv > b->ndv ? a->ndv : b->ndv;
        double r = left * right / (d > 0 ? d : 1);
        for (int k = 0; k < jc->n; k++) if (k != i) r *= cond_selectivity(p, jc->v[k]);
        return r;
    }
    return -1;
}

static void xv_format(const ExprVec* xv, char* buf, size_t n) {
    size_t len = 0;
    buf[0] = '\0';
    for (int i = 0; i < xv->n && len + 8 < n; i++) {
        char t[400];
        ast_expr_format(xv->v[i], t, sizeof(t));
        len += (size_t)snprintf(buf + len, n - len, "%s%s", i ? " AND " : "", t);
    }
}

typedef struct { QueryResult* r; bool analyze; } PlanOut;

static void plan_row_a(PlanOut* po, const char* indent, const char* op, const char* detail, double est, long actual);

static void plan_row(PlanOut* po, const char* indent, const char* op, const char* detail, double est) {
    plan_row_a(po, indent, op, detail, est, -1);
}

static void plan_row_a(PlanOut* po, const char* indent, const char* op, const char* detail, double est, long actual) {
    QueryResult* r = po->r;
    if (r->num_rows >= 256) return;
    Row* pr = &r->rows[r->num_rows++];
    char c0[16], c1[512], c2[512], c3[32], c4[32];
    snprintf(c0, sizeof(c0), "%d", r->num_rows);
    snprintf(c1, sizeof(c1), "%s%s", indent, op);
    sv_strlcpy(c2, sizeof(c2), detail);
    snprintf(c3, sizeof(c3), "%.0f", est < 1 && est > 0 ? 1 : est);
    snprintf(c4, sizeof(c4), "%ld", actual);
    const char* vals[5] = { c0, c1, c2, est < 0 ? NULL : c3, actual < 0 ? NULL : c4 };
    static const CellType types[5] = { CELL_TYPE_INT, CELL_TYPE_STRING, CELL_TYPE_STRING, CELL_TYPE_INT, CELL_TYPE_INT };
    if (!db_row_set(pr, r->num_cols < 5 ? r->num_cols : 5, vals, types)) { r->num_rows--; return; }
}

static void explain_subqueries(PlanOut* po, const ASTExpr* e, const char* indent, int depth);
static double explain_arm(PlanOut* po, SelectPlan* p, const char* indent, int depth);

static void explain_subqueries(PlanOut* po, const ASTExpr* e, const char* indent, int depth) {
    if (!e || depth > 8) return;
    if (e->type == EXPR_SUBQUERY && e->subq && e->subq->plan) {
        SelectPlan* sp = e->subq->plan;
        char d[600], f[200];
        ast_expr_format(e, f, sizeof(f));
        const char* how = sp->correlated ? "correlated: executed again for every row of the outer query"
                                         : (e->subkind == SUBQ_ANY && e->op == OP_EQ) || (e->subkind == SUBQ_ALL && e->op == OP_NEQ)
                                           ? "computed once, values kept in a hash table"
                                           : "computed once";
        if (po->analyze) snprintf(d, sizeof(d), "%s (%s; executed %ld time%s in %.2f ms, actual rows are totals)", f, how,
                                  sp->execs, sp->execs == 1 ? "" : "s", sp->st_ms);
        else             snprintf(d, sizeof(d), "%s (%s)", f, how);
        plan_row(po, indent, "Subquery", d, -1);
        char ind[64];
        snprintf(ind, sizeof(ind), "%s    ", indent);
        explain_arm(po, sp, ind, depth + 1);
        return;
    }
    explain_subqueries(po, e->left, indent, depth);
    explain_subqueries(po, e->right, indent, depth);
    for (int i = 0; i < e->nargs; i++) explain_subqueries(po, e->args[i], indent, depth);
}

// riga del piano per una sorgente con un intervallo su una colonna indicizzata: con EXPLAIN
// l'indice viene interrogato per sapere quante righe trova, come farà l'esecuzione
static bool range_explain(PlanOut* po, SelectPlan* p, int s, const char* indent, double* est) {
    Source* S = &p->src[s];
    long found = p->range_rows[s];
    if (found < 0) {
        EvalCtx ec;
        Tuple* cur[MAX_SOURCES] = {0};
        memset(&ec, 0, sizeof(ec));
        ec.src = p->src; ec.nsrc = p->nsrc; ec.cur = cur; ec.x = p->x;
        RID* rids = NULL;
        int n = 0;
        if (!range_rids(p, s, &ec, &rids, &n)) return false;
        free(rids);
        found = n;
    }
    const char* col = S->ts->columns[p->range_col[s]].name;
    char det[400];
    if (range_worth(S, (int)found)) {
        *est = (double)found;
        snprintf(det, sizeof(det), "%.64s using %.64s.%.64s (ordered in-memory index: %ld row%s in the range, read in page order)",
                 S->name, S->table, col, found, found == 1 ? "" : "s");
        plan_row_a(po, indent, "Index range scan", det, *est, po->analyze ? p->st_scanned[s] : -1);
    } else {
        *est = (double)S->ts->num_rows;
        snprintf(det, sizeof(det), "%.64s (about %llu rows; the index on %.64s finds %ld, too many: reading every page in order is cheaper)",
                 S->name, (unsigned long long)S->ts->num_rows, col, found);
        plan_row_a(po, indent, "Table scan", det, *est, po->analyze ? p->st_scanned[s] : -1);
    }
    return true;
}

// righe che la ricerca per chiave di s troverebbe nell'indice (-1 se non si può sapere), senza eseguire
static long probe_count(SelectPlan* p, int s) {
    Source* S = &p->src[s];
    Database* db = catalog_current_db(p->x->catalog);
    if (!db) return -1;
    EvalCtx ec;
    Tuple* cur[MAX_SOURCES] = {0};
    memset(&ec, 0, sizeof(ec));
    ec.src = p->src; ec.nsrc = p->nsrc; ec.cur = cur; ec.x = p->x;
    EvalVal kv;
    eval_expr(p->probe_key[s], &ec, &kv);
    char key[KEY_BUF];
    if (!probe_text_ci(&kv, S->ts->columns[p->probe_col[s]].type, key, sizeof(key), col_is_ci(S->ts, p->probe_col[s]))) return -1;
    RID* tr = NULL;
    int tn = 0;
    int tf = tree_probe(p->x, S->db[0] ? S->db : db->name, S->ts, p->probe_col[s], key, &tr, &tn);
    free(tr);
    if (tf >= 0) { p->used_tree[s] = true; return tn; }
    MemIndex* ix = mi_get(p->x, S->db[0] ? S->db : db->name, S->ts, p->probe_col[s]);
    if (!ix) return -1;
    const RidList* l = mi_lookup(ix, key);
    return l ? l->n : 0;
}

// la condizione w è già nel conteggio dell'indice di s (la chiave della ricerca o un estremo dell'intervallo)?
static bool index_counted(const SelectPlan* p, int s, const ASTExpr* w) {
    if (w->type != EXPR_BINARY) return false;
    const ASTExpr* k[3] = { p->probe_col[s] >= 0 && !p->probe_dyn[s] ? p->probe_key[s] : NULL, p->range_lo[s], p->range_hi[s] };
    for (int i = 0; i < 3; i++) if (k[i] && (w->left == k[i] || w->right == k[i])) return true;
    return false;
}

static double explain_arm(PlanOut* po, SelectPlan* p, const char* indent, int depth) {
    ASTNode* n = p->n;
    char buf[400], det[700];
    double rows = 1;
    bool est_probe_done[MAX_SOURCES] = {0};
    for (int s = 0; s < p->nsrc; s++) {
        Source* S = &p->src[s];
        double est;
        if (S->is_view) {
            est = (double)S->n;
            snprintf(det, sizeof(det), "%.64s (%d rows, computed)", S->name, S->n);
            plan_row_a(po, indent, "View", det, est, po->analyze ? p->st_scanned[s] : -1);
        } else if (p->probe_col[s] >= 0 && !p->probe_dyn[s] && col_is_indexed(S->ts, p->probe_col[s])) {
            // come l'esecuzione: l'indice dice quante righe trova la chiave, e con troppe si legge tutto
            long found = p->probe_rows[s] >= 0 ? p->probe_rows[s] : probe_count(p, s);
            const char* cn = S->ts->columns[p->probe_col[s]].name;
            if (found >= 0 && !range_worth(S, (int)found)) {
                est = (double)S->ts->num_rows;
                snprintf(det, sizeof(det), "%.64s (about %llu rows; the index on %.64s finds %ld, too many: reading every page in order is cheaper)",
                         S->name, (unsigned long long)S->ts->num_rows, cn, found);
                plan_row_a(po, indent, "Table scan", det, est, po->analyze ? p->st_scanned[s] : -1);
                est = (double)found;                       // dopo il filtro restano le righe che l'indice ha contato
            } else {
                est = found >= 0 ? (double)found : S->ts->columns[p->probe_col[s]].primary_key ? 1 : (double)S->ts->num_rows * 0.1;
                snprintf(det, sizeof(det), "%.64s using %.64s.%.64s (%s)", S->name, S->table, cn,
                         p->used_tree[s] ? "B+tree on disk" : "in-memory index");
                plan_row_a(po, indent, "Index lookup", det, est, po->analyze ? p->st_scanned[s] : -1);
            }
            // la condizione della ricerca è già nel conteggio: il filtro sotto non la ricalcola
            est_probe_done[s] = true;
        } else if (p->range_col[s] >= 0 && range_explain(po, p, s, indent, &est)) {
            // scansione per intervallo (righe e scelta dell'accesso in range_explain): con l'indice, le condizioni
            // dell'intervallo sono già nel conteggio
            if (est < (double)S->ts->num_rows || range_worth(S, (int)est)) est_probe_done[s] = true;
        } else {
            est = (double)S->ts->num_rows;
            snprintf(det, sizeof(det), "%.64s (about %llu rows)", S->name, (unsigned long long)S->ts->num_rows);
            plan_row_a(po, indent, "Table scan", det, est, po->analyze ? p->st_scanned[s] : -1);
        }
        ExprVec* pf[2] = { &p->pre_static[s], &p->pre_dyn[s] };
        for (int q = 0; q < 2; q++) {
            if (!pf[q]->n) continue;
            if (q == 0 && est_probe_done[s]) {                    // l'indice le ha già contate: solo le altre condizioni
                for (int i = 0; i < pf[q]->n; i++) if (!index_counted(p, s, pf[q]->v[i])) est *= cond_selectivity(p, pf[q]->v[i]);
            } else est *= xv_selectivity(p, pf[q]);
            xv_format(pf[q], buf, sizeof(buf));
            if (q == 1 && p->probe_col[s] >= 0 && p->probe_dyn[s])
                snprintf(det, sizeof(det), "WHERE %s (on %.64s: lookup by %.64s in a hash table built once)", buf, S->name,
                         S->ts->columns[p->probe_col[s]].name);
            else
                snprintf(det, sizeof(det), "WHERE %s (on %.64s, before the joins)", buf, S->name);
            plan_row_a(po, indent, "Filter", det, est, !po->analyze ? -1 : q == 0 ? p->st_loaded[s] : p->st_dyn[s]);
        }
        if (s == 0) { rows = est; continue; }
        ASTJoin* j = &n->select_stmt.joins[s - 1];
        int a1, a2, a3;
        const char* kind = j->type == JOIN_LEFT ? "LEFT" : j->type == JOIN_RIGHT ? "RIGHT" : j->type == JOIN_FULL ? "FULL" :
                           j->type == JOIN_CROSS ? "CROSS" : "INNER";
        bool hashed = find_hash_cond(&p->jcond[s], s, p->src, &a1, &a2, &a3);
        if (p->jcond[s].n) xv_format(&p->jcond[s], buf, sizeof(buf)); else snprintf(buf, sizeof(buf), "every combination");
        if (j->type == JOIN_CROSS && p->jcond[s].n) kind = "INNER";
        snprintf(det, sizeof(det), "%s JOIN %.64s ON %s", kind, S->name, buf);
        double jr = join_card(p, &p->jcond[s], rows, est);
        if (jr < 0) jr = hashed ? rows * est / (rows > est ? (rows > 0 ? rows : 1) : (est > 0 ? est : 1))
                                : rows * est * xv_selectivity(p, &p->jcond[s]);
        if (j->type == JOIN_LEFT && jr < rows) jr = rows;
        if ((j->type == JOIN_RIGHT || j->type == JOIN_FULL) && jr < est) jr = est;
        if (j->type == JOIN_FULL && jr < rows + est) jr = jr < rows ? rows + est : jr;
        rows = jr;
        plan_row_a(po, indent, hashed ? "Hash join" : "Nested loop join", det, rows, po->analyze ? p->st_join[s] : -1);
    }
    if (p->resid.n) {
        rows *= xv_selectivity(p, &p->resid);
        xv_format(&p->resid, buf, sizeof(buf));
        snprintf(det, sizeof(det), "WHERE %s", buf);
        plan_row_a(po, indent, "Filter", det, rows, po->analyze ? p->st_resid : -1);
    }
    if (p->grouped) {
        buf[0] = '\0';
        for (int i = 0; i < n->select_stmt.num_group; i++) {
            char g[200];
            ast_expr_format(n->select_stmt.group_exprs[i], g, sizeof(g));
            snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s%s", i ? ", " : "", g);
        }
        rows = n->select_stmt.num_group ? (rows > 10 ? rows / 10 : rows) : 1;
        plan_row_a(po, indent, "Aggregate", n->select_stmt.num_group ? buf : "all rows as one group", rows, po->analyze ? p->st_groups : -1);
    }
    if (n->select_stmt.having) {
        ast_expr_format(n->select_stmt.having, buf, sizeof(buf));
        rows *= cond_selectivity(p, n->select_stmt.having);
        snprintf(det, sizeof(det), "HAVING %s", buf);
        plan_row_a(po, indent, "Filter groups", det, rows, po->analyze ? p->st_having : -1);
    }
    buf[0] = '\0';
    for (int i = 0; i < p->nout; i++) snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s%s", i ? ", " : "", p->out[i].name);
    for (int w = 0; w < p->nwins; w++) {
        char wf[300];
        ast_expr_format(p->wins[w], wf, sizeof(wf));
        plan_row_a(po, indent, "Window", wf, rows, po->analyze ? (p->grouped ? p->st_having : p->st_resid) : -1);
    }
    // le colonne si calcolano per tutte le righe solo con DISTINCT; altrimenti dopo ORDER BY / LIMIT
    long projected = n->select_stmt.distinct ? (p->grouped ? p->st_having : p->st_resid) : p->st_out;
    plan_row_a(po, indent, "Projection", buf, rows, po->analyze ? projected : -1);
    if (n->select_stmt.distinct) plan_row_a(po, indent, "Distinct", "remove duplicate rows", rows, po->analyze && !p->compound ? p->st_out : -1);
    // subquery usate nella query
    for (int i = 0; i < p->nout; i++) if (!p->out[i].owned) explain_subqueries(po, p->out[i].e, indent, depth);
    explain_subqueries(po, n->select_stmt.where, indent, depth);
    explain_subqueries(po, n->select_stmt.having, indent, depth);
    for (int j = 0; j < n->select_stmt.num_joins; j++) explain_subqueries(po, n->select_stmt.joins[j].condition, indent, depth);
    if (!p->compound) {
        if (n->select_stmt.num_order) {
            buf[0] = '\0';
            for (int i = 0; i < n->select_stmt.num_order; i++) {
                char o[200];
                ast_expr_format(n->select_stmt.order_exprs[i], o, sizeof(o));
                snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s%s%s", i ? ", " : "", o, n->select_stmt.order_desc[i] ? " DESC" : "");
            }
            plan_row_a(po, indent, "Sort", buf, rows, -1);
        }
        if (n->select_stmt.has_limit) {
            snprintf(det, sizeof(det), "%d rows, skipping %d", n->select_stmt.limit, n->select_stmt.offset);
            if (n->select_stmt.limit < rows) rows = n->select_stmt.limit;
            plan_row_a(po, indent, "Limit", det, rows, po->analyze ? p->st_out : -1);
        }
    }
    return rows;
}

static QueryResult* plan_explain(SelectPlan* p, bool analyze, long result_rows) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    int nc = analyze ? 5 : 4;
    r->success = true;
    r->num_cols = nc;
    r->col_names = sv_calloc(5, sizeof(char*));
    r->col_types = sv_calloc(5, sizeof(char*));
    r->rows = sv_calloc(256, sizeof(Row));
    if (!r->col_names || !r->col_types || !r->rows) { db_result_free(r); return NULL; }
    const char* names[5] = { "Step", "Operation", "Details", "Est. rows", "Actual rows" };
    const char* types[5] = { "INT", "VARCHAR", "VARCHAR", "INT", "INT" };
    for (int i = 0; i < nc; i++) { r->col_names[i] = sv_strdup(names[i]); r->col_types[i] = sv_strdup(types[i]); }
    PlanOut po = { r, analyze };
    char tm[160];
    snprintf(tm, sizeof(tm), "%ld rows in %.3f ms", result_rows, p->st_ms);
    if (!p->compound) {
        explain_arm(&po, p, "", 0);
        if (analyze) plan_row_a(&po, "", "Result", tm, -1, result_rows);
        return r;
    }
    double total = 0;
    int k = 0;
    for (SelectPlan* a = p; a; a = a->next_arm, k++) {
        char d[64];
        snprintf(d, sizeof(d), "SELECT #%d", k + 1);
        plan_row(&po, "", "Branch", d, -1);
        total += explain_arm(&po, a, "    ", 0);
        if (a->next_arm) {
            int op = a->n->select_stmt.set_op;
            plan_row(&po, "", op == SETOP_UNION ? (a->n->select_stmt.set_all ? "Union all" : "Union") :
                              op == SETOP_INTERSECT ? "Intersect" : "Except",
                     op == SETOP_UNION && a->n->select_stmt.set_all ? "append the rows" : "hash of the rows, duplicates removed", -1);
        }
    }
    ASTNode* n = p->n;
    char buf[400];
    if (n->select_stmt.num_order) {
        buf[0] = '\0';
        for (int i = 0; i < n->select_stmt.num_order; i++)
            snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "%s%s%s", i ? ", " : "", p->out[p->corder[i]].name,
                     n->select_stmt.order_desc[i] ? " DESC" : "");
        plan_row(&po, "", "Sort", buf, total);
    }
    if (n->select_stmt.has_limit) {
        snprintf(buf, sizeof(buf), "%d rows, skipping %d", n->select_stmt.limit, n->select_stmt.offset);
        plan_row(&po, "", "Limit", buf, n->select_stmt.limit < total ? n->select_stmt.limit : total);
    }
    if (analyze) plan_row_a(&po, "", "Result", tm, -1, result_rows);
    return r;
}

// ── SELECT di primo livello: risultato per la GUI ──

// righe calcolate -> QueryResult (nomi, tipi, origine delle colonne, testi); NULL senza memoria
// one_block: celle e testi di tutte le righe in due allocazioni (blocchi in streaming: create e liberate qui dentro,
// prima una malloc e una free per riga: un intervallo di 1 000 righe sul protocollo passava il 12 % lì)
static QueryResult* rows_result_ex(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows, bool one_block);
static QueryResult* rows_result(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows) {
    return rows_result_ex(ctx, p, n, depth, rows, true);
}
static QueryResult* rows_result_ex(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows, bool one_block) {
    int nout = p->nout;
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    bool ok = r != NULL;
    if (ok) {
        r->success = true;
        r->num_cols = nout;
        r->col_names = sv_calloc((size_t)nout + 1, sizeof(char*));
        r->col_types = sv_calloc((size_t)nout + 1, sizeof(char*));
        r->rows = sv_calloc((size_t)(rows->nrows ? rows->nrows : 1), sizeof(Row));
        ok = r->col_names && r->col_types && r->rows;
    }
    // origine delle colonne: solo se ogni riga del risultato è una riga di una tabella
    if (ok && depth == 0 && !p->grouped && !p->compound && !n->select_stmt.distinct && nout > 0) {
        Database* cdb = catalog_current_db(ctx->catalog);
        r->col_tables = sv_calloc((size_t)nout, sizeof(char*));
        r->col_columns = sv_calloc((size_t)nout, sizeof(char*));
        if (!r->col_tables || !r->col_columns) ok = false;
        if (cdb) sv_strlcpy(r->source_db, sizeof(r->source_db), cdb->name);
        for (int j = 0; ok && j < nout; j++) {
            const ASTExpr* e = p->out[j].e;
            if (!e || e->type != EXPR_COLUMN || e->bound <= 0 || e->outer) continue;
            int s = BOUND_SRC(e->bound), c = BOUND_COL(e->bound);
            if (s < 0 || s >= p->nsrc || p->src[s].is_view || !p->src[s].ts || c >= p->src[s].ts->num_columns) continue;
            r->col_tables[j] = sv_strdup(p->src[s].table);
            r->col_columns[j] = sv_strdup(p->src[s].ts->columns[c].name);
        }
    }
    for (int j = 0; ok && j < nout; j++) {
        r->col_names[j] = sv_strdup(p->out[j].name);
        r->col_types[j] = sv_strdup(out_type_name(p, j, rows, false));
    }
    // ogni riga è un solo blocco: le celle seguite dai testi, scritti prima in un buffer di appoggio
    size_t tcap = one_block ? (size_t)rows->nrows * (size_t)(nout ? nout : 1) * 12 + 4096 : 4096;   // (a blocco: tutte le righe)
    size_t* toff = sv_malloc(sizeof(size_t) * (size_t)(nout ? nout : 1));
    char* tbuf = sv_malloc(tcap);
    CellType* ttype = sv_malloc(sizeof(CellType) * (size_t)(nout ? nout : 1));
    if (!toff || !tbuf || !ttype) ok = false;
    size_t ncells = (size_t)(nout ? nout : 1);
    Cell* allc = one_block && ok ? sv_try_malloc(sizeof(Cell) * ncells * (size_t)(rows->nrows ? rows->nrows : 1)) : NULL;
    if (one_block && !allc) one_block = false;
    size_t tlen = 0;                                   // (one_block: testi di tutte le righe di seguito in tbuf)
    for (int i = 0; ok && i < rows->nrows; i++) {
        if (!one_block) tlen = 0;
        for (int j = 0; ok && j < nout; j++) {
            EvalVal v;
            const OVal* o = &orow(rows, i)[j];
            ev_from_oval(&v, o);
            const char* s = v.null ? "NULL" : ev_s(&v);
            size_t l = strlen(s);
            if (tlen + l + 1 > tcap) {
                while (tlen + l + 1 > tcap) tcap *= 2;
                char* nb = sv_realloc(tbuf, tcap);
                if (!nb) { ok = false; break; }
                tbuf = nb;
            }
            memcpy(tbuf + tlen, s, l + 1);
            toff[j] = tlen;
            tlen += l + 1;
            int st = o->null ? -1 : p->out[j].src_type;
            ttype[j] = v.null ? CELL_TYPE_NULL : st >= 0 ? cell_type_of((DataType)st)
                     : v.is_int ? CELL_TYPE_INT : v.is_num ? CELL_TYPE_FLOAT : CELL_TYPE_STRING;
        }
        if (!ok) break;
        Row* row = &r->rows[i];
        if (one_block) {                               // testi come posizioni in tbuf: puntatori alla fine
            row->cells = allc + (size_t)i * ncells;
            row->num_cells = nout;
            r->num_rows = i + 1;
            for (int j = 0; j < nout; j++) {
                row->cells[j].value = (char*)(uintptr_t)toff[j];
                row->cells[j].type = ttype[j];
                row->cells[j].is_null = ttype[j] == CELL_TYPE_NULL;
            }
            continue;
        }
        size_t head = sizeof(Cell) * (size_t)(nout ? nout : 1);
        char* block = sv_malloc(head + tlen);
        if (!block) { ok = false; break; }
        memcpy(block + head, tbuf, tlen);
        row->cells = (Cell*)block;
        row->num_cells = nout;
        r->num_rows = i + 1;
        for (int j = 0; j < nout; j++) {
            row->cells[j].value = block + head + toff[j];
            row->cells[j].type = ttype[j];
            row->cells[j].is_null = ttype[j] == CELL_TYPE_NULL;
        }
    }
    if (one_block) {
        if (ok) {
            for (int i = 0; i < r->num_rows; i++)
                for (int j = 0; j < nout; j++) r->rows[i].cells[j].value = tbuf + (uintptr_t)r->rows[i].cells[j].value;
            r->block_cells = allc;
            r->block_text = tbuf;
            tbuf = NULL;
        } else { free(allc); r->num_rows = 0; }
    }
    free(toff); free(tbuf); free(ttype);
    if (!ok) { db_result_free(r); return NULL; }
    return r;
}

// ── COUNT(*) in memoria costante (P1.14) ──
// SELECT COUNT(*) FROM t [WHERE filtri della tabella]: le righe si contano durante la scansione, sulla vista della
// pagina, senza copiarle (prima: ogni riga che passava il filtro copiata e tenuta fino alla fine)
static bool plan_count_only(const SelectPlan* p) {
    const ASTNode* n = p->n;
    if (p->nsrc != 1 || p->src[0].is_view || p->src[0].lateral || p->compound || p->next_arm || p->correlated) return false;
    if (!p->grouped || n->select_stmt.num_group || n->select_stmt.having || p->nwins || n->select_stmt.distinct) return false;
    if (p->nout != 1 || p->resid.n || p->pre_dyn[0].n || p->probe_col[0] >= 0 || p->range_col[0] >= 0) return false;
    if (n->select_stmt.num_order || n->select_stmt.calc_found) return false;
    if (n->select_stmt.has_limit && (n->select_stmt.limit < 1 || n->select_stmt.offset != 0)) return false;
    const ASTExpr* e = p->sel[0];
    return e && e->type == EXPR_AGG && !strcmp(e->func, "COUNT") && !e->agg_distinct && !strcmp(e->col_name, "*");
}

static bool count_scan(SelectPlan* p, long long* out) {
    Source* S = &p->src[0];
    ExprVec* f = &p->pre_static[0];
    HeapFile* hf = heap_open(p->x->bp, S->ts->root_page_id, S->ts->num_pages);
    HeapScan* scan = hf ? heap_scan_open(hf, S->ts) : NULL;
    if (p->may_yield) heap_scan_allow_yield(scan);
    Tuple* view = f->n ? tuple_create(S->ts->num_columns) : NULL;
    size_t scap = SV_PAGE_SIZE + 64;
    char* sbuf = f->n ? sv_malloc(scap) : NULL;
    bool ok = scan && (!f->n || (view && sbuf));
    Tuple* cur[MAX_SOURCES] = {0};
    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.src = p->src; ec.nsrc = p->nsrc; ec.cur = cur; ec.x = p->x;
    long long n = 0;
    RID rid;
    size_t len;
    const uint8_t* data;
    FastPreds fp;
    bool fast = fast_preds(p, 0, f, &fp);
    if (ok && !f->n) {                                   // senza filtri: gli slot vivi pagina per pagina
        long long c = heap_scan_count(scan);
        if (c >= 0) { n = c; p->st_scanned[0] += c; ok = false; }   // (ok = false: salta il ciclo sotto)
        else if (scan->done) ok = false;                 // annullata
    }
    bool counted = !ok && scan && !f->n;
    while (ok && (data = heap_scan_next_raw(scan, &rid, &len)) != NULL) {
        p->st_scanned[0]++;
        int fr = fast ? fast_pass(&fp, S->ts, data, len) : -1;
        if (fr == 0) continue;
        if (f->n && fr != 1) {
            if (len + 64 > scap) {
                char* nb = sv_realloc(sbuf, len + 64);
                if (!nb) { ok = false; break; }
                sbuf = nb;
                scap = len + 64;
            }
            if (!tuple_view(view, data, len, S->ts, sbuf, scap)) continue;
            cur[0] = view;
            bool keep = xv_all_true(f, &ec);
            cur[0] = NULL;
            if (!keep) continue;
        }
        n++;
    }
    if (view) { for (int c = 0; c < view->num_values; c++) view->values[c].owns_str = false; tuple_free(view); }
    free(sbuf);
    if (scan) heap_scan_close(scan);
    free(hf);
    if (counted) ok = true;
    if (ec.err[0]) { sv_strlcpy(p->err, sizeof(p->err), ec.err); return false; }
    if (sv_scan_cancelled()) { snprintf(p->err, sizeof(p->err), "Query cancelled"); return false; }
    if (!ok) { snprintf(p->err, sizeof(p->err), "Out of memory while reading '%.64s'", S->table); return false; }
    p->st_loaded[0] = n;
    *out = n;
    return true;
}

// ── risultati in streaming (P1.14) ──
// Una SELECT di primo livello su una tabella sola, senza ordinamento, raggruppamenti, DISTINCT, finestre, LIMIT né
// correlazioni, si esegue a blocchi di STREAM_BATCH righe lette: ogni blocco passa per la stessa pipeline e va al
// sink, poi le sue righe si liberano. La memoria resta quella di un blocco qualunque sia la tabella.
#define STREAM_BATCH 2048

static _Thread_local ExecRowSink* g_stream_sink;
void executor_set_stream_sink(ExecRowSink* sink) { g_stream_sink = sink; }

static bool plan_streamable(const SelectPlan* p) {
    const ASTNode* n = p->n;
    return p->nsrc == 1 && !p->src[0].is_view && !p->src[0].lateral && !p->grouped && !p->compound && !p->next_arm &&
           !p->correlated && !n->select_stmt.num_order && !n->select_stmt.distinct && !p->nwins &&
           !n->select_stmt.has_limit && !n->select_stmt.calc_found && !p->pre_dyn[0].n;
}

static QueryResult* stream_select(ExecCtx* ctx, SelectPlan* p, ASTNode* n, ExecRowSink* sink) {
    p->batch = STREAM_BATCH;
    long long total = 0;
    int ncols = p->nout;
    bool first = true;
    char err[300] = "";
    for (;;) {
        ORows rows = {0};
        if (!query_exec(p, ctx->trig_eval, 0, &rows)) {
            sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
            orows_free(&rows);
            break;
        }
        QueryResult* r = rows_result_ex(ctx, p, n, 0, &rows, true);
        orows_free(&rows);
        if (!r) { snprintf(err, sizeof(err), "Out of memory"); break; }
        bool go = (!first || sink->begin(sink->ud, r)) && sink->rows(sink->ud, r);
        first = false;
        total += r->num_rows;
        db_result_free(r);
        if (!go) { snprintf(err, sizeof(err), "The result could not be sent"); break; }
        Source* S = &p->src[0];
        if (!S->bmore) break;
        arena_free(&S->arena);                      // il blocco successivo: le righe di questo non servono più
        free(S->rows);
        free(S->rids);
        S->rows = NULL;
        S->rids = NULL;
        S->n = 0;
        S->arena_rows = false;
        S->loaded = false;
        p->loaded = false;
    }
    plan_free(p);
    if (err[0]) {
        QueryResult* e = result_error_msg(err);
        if (e && !first) e->streamed = true;        // righe già mandate: chi chiama chiude il resultset con l'errore
        return e;
    }
    QueryResult* res = sv_calloc(1, sizeof(QueryResult));
    if (!res) return result_error_msg("Out of memory");
    res->success = true;
    res->streamed = true;
    res->streamed_rows = total;                     // colonne e righe già consegnate al sink (num_cols resta 0)
    (void)ncols;
    return res;
}

QueryResult* run_select_ex(ExecCtx* ctx, ASTNode* n, int depth, bool explain, bool analyze) {
    char err[300] = "";
    SelectPlan* p = plan_prepare(ctx, n, depth, ctx->trig_bind, NULL, err, sizeof(err));
    if (!p) return result_error_msg(err);
    if (explain) {
        long nr = -1;
        if (analyze) {                          // esegue la query: righe reali di ogni passo
            ORows rows = {0};
            if (!query_exec(p, ctx->trig_eval, 0, &rows)) {
                sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
                orows_free(&rows);
                plan_free(p);
                return result_error_msg(err);
            }
            nr = rows.nrows;
            orows_free(&rows);
        }
        QueryResult* r = plan_explain(p, analyze, nr);
        plan_free(p);
        return r ? r : result_error_msg("Out of memory");
    }
    ExecRowSink* sink = depth == 0 ? g_stream_sink : NULL;
    g_stream_sink = NULL;                               // solo per lo statement principale
    if (sink && plan_streamable(p)) return stream_select(ctx, p, n, sink);
    if (plan_count_only(p)) {
        long long cnt = 0;
        if (!count_scan(p, &cnt)) {
            sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
            plan_free(p);
            return result_error_msg(err);
        }
        ORows crow = {0};
        crow.ncols = 1;
        OVal* o = orows_add(&crow);
        EvalVal cv;
        ev_int(&cv, cnt);
        if (o) key_set(o, &cv);
        QueryResult* cr = o ? rows_result(ctx, p, n, depth, &crow) : NULL;
        orows_free(&crow);
        plan_free(p);
        return cr ? cr : result_error_msg("Out of memory");
    }
    ORows rows = {0};
    if (!query_exec(p, ctx->trig_eval, 0, &rows)) {
        sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
        orows_free(&rows);
        plan_free(p);
        return result_error_msg(err);
    }
    QueryResult* r = rows_result(ctx, p, n, depth, &rows);
    orows_free(&rows);
    plan_free(p);
    if (!r) return result_error_msg("Out of memory");
    return r;
}

QueryResult* run_select(ExecCtx* ctx, ASTNode* n, int depth, bool explain) {
    return run_select_ex(ctx, n, depth, explain, false);
}
