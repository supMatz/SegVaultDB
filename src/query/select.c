// SELECT: piano (sorgenti, binding, filtri, indici, riordino dei join), esecuzione (JOIN, GROUP BY, finestre, DISTINCT, ORDER BY, LIMIT, UNION), EXPLAIN, risultati in streaming
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"
#include "select_sort.h"

// ═════════════════════════════════════════════════════════════════
//  SELECT: sorgenti -> JOIN -> WHERE -> GROUP BY / HAVING -> proiezione
//          -> DISTINCT -> ORDER BY -> OFFSET / LIMIT
// ═════════════════════════════════════════════════════════════════


bool is_text_type(DataType t) {
    return t == SV_TYPE_VARCHAR || t == SV_TYPE_CHAR || t == SV_TYPE_TEXT || t == SV_TYPE_DATE || t == SV_TYPE_DATETIME;
}
// tipi conservati come numeri nella tupla (gli altri sono testo)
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
void key_set(SortKey* k, const EvalVal* v) {
    k->null = v->null; k->is_num = v->is_num; k->is_int = v->is_int; k->inum = v->inum; k->num = v->num; k->ci = v->ci && !v->is_num;
    k->is_dec = !v->null && v->is_dec;
    k->is_unsigned = !v->null && v->is_unsigned;
    k->str = (v->null || (v->is_num && !v->str)) ? NULL : sv_strdup(ev_s(v));
}

void ev_from_oval(EvalVal* v, const OVal* o) {
    if (o->null) { ev_null(v); return; }
    v->null = false; v->is_num = o->is_num; v->is_int = o->is_int; v->inum = o->inum; v->num = o->num;
    v->str = o->str ? o->str : (o->is_num ? NULL : "");
    v->ci = o->ci;
    v->is_dec = o->is_dec && v->str;
    v->is_unsigned = o->is_unsigned;
}

// P1.15: colonna che un albero su disco può dare in ordine (ORDER BY ... LIMIT, MIN/MAX): interi (chiavi TREE_ORD;
// BIGINT UNSIGNED no: da 2^63 i valori sono salvati negativi e l'albero li darebbe per primi) e testo (TREE_TXT)
static bool tree_order_col(const Column* col) {
    return int_signed_order(col) || is_text_type(col->type);
}

int key_cmp(const SortKey* a, const SortKey* b) {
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

OVal* orows_add(ORows* r) {
    int w = r->ncols > 0 ? r->ncols : 1;
    if (r->nrows >= r->cap) {
        int nc = r->cap ? r->cap * 2 : 8;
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
void orows_set(ORows* r, SortKey* k, const EvalVal* v) { orows_put(r, k, v, false); }
void orows_put(ORows* r, SortKey* k, const EvalVal* v, bool ref) {
    if (!r->sarena) { key_set(k, v); return; }
    k->null = v->null; k->is_num = v->is_num; k->is_int = v->is_int; k->inum = v->inum; k->num = v->num; k->ci = v->ci && !v->is_num;
    k->is_dec = !v->null && v->is_dec;
    k->is_unsigned = !v->null && v->is_unsigned;
    k->str = NULL;
    if (v->null || (v->is_num && !v->str)) return;
    if (ref && v->str && (v->str < v->buf || v->str > v->buf + EV_STR_MAX)) { k->str = (char*)v->str; return; }   // non il buf locale
    const char* t = ev_s(v);
    size_t n = strlen(t) + 1;
    char* d = arena_alloc(&r->sa, n);
    if (!d) { k->null = true; return; }               // (memoria esaurita: come sv_strdup fallita)
    memcpy(d, t, n);
    k->str = d;
}

size_t row_sig(const OVal* row, int ncols, char* buf, size_t cap) {
    size_t len = 0;
    buf[0] = '\0';
    for (int j = 0; j < ncols && len + 1 < cap; j++) len += oval_key(&row[j], buf + len, cap - len);
    return len;
}

// stessa espressione (dopo il binding): stesse colonne, operatori, funzioni e costanti
bool expr_same(const ASTExpr* a, const ASTExpr* b) {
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

// buffer delle stringhe di una riga letta: parte entro la tcache di glibc (<= 1032 B) e raddoppia con le righe grandi (R6)
#define SBUF0 1024
#define SBUF_GROW(c, len) ((len) + 64 > (c) * 2 ? (len) + 64 : (c) * 2)
struct TopGate;
static int topg_check(SelectPlan* p, struct TopGate* g, EvalCtx* ec);
static bool topg_add(struct TopGate* g, int row);
static int view_push(SelectPlan* p, int s, EvalCtx* ec, Tuple** cur, int* cap, Tuple* view, const uint8_t* used,
                     const uint8_t* data, size_t len, RID rid, char** sbuf, size_t* scap) {
    Source* S = &p->src[s];
    ExprVec* f = S->fview ? (ExprVec*)S->fview : &p->pre_static[s];   // (intervallo esatto: senza le sue condizioni)
    if (len + 64 > *scap) {                     // riga grande (pagine di overflow): buffer più grande
        size_t nc = SBUF_GROW(*scap, len);
        char* nb = sv_realloc(*sbuf, nc);
        if (!nb) return -1;
        *sbuf = nb;
        *scap = nc;
    }
    int fast = S->fast && f == &p->pre_static[s] ? fast_pass((const FastPreds*)S->fast, S->ts, data, len) : -1;
    if (fast == 0) { p->st_scanned[s]++; return 0; }       // scartata senza decodificarla
    if (!tuple_view(view, data, len, S->ts, *sbuf, *scap)) return 0;
    p->st_scanned[s]++;
    if (p->jparts > 1 && (s == 0 || s == p->jsrc)) {      // P6: solo la partizione di questa passata (NULL nella prima)
        uint64_t h;
        int c = p->jkc[s ? 1 : 0];
        if (col_hash(view, c, S->ts->columns[c].type, &h, false) ? (int)((h >> 32) % (uint64_t)p->jparts) != p->jpass : p->jpass != 0)
            return 0;
    }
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
    if (S->direct) return direct_row(S->direct, view);     // C2: sole colonne, la riga va nel risultato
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
    size_t scap = SBUF0;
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
    size_t scap = SBUF0;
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
    size_t scap = SBUF0;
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
            size_t nc = SBUF_GROW(scap, len);
            char* nb = realloc(sbuf, nc);
            if (!nb) { free(own); continue; }
            sbuf = nb;
            scap = nc;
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

// scan_rows fallita: l'errore di un'espressione (ORDER BY ... LIMIT la calcola leggendo), altrimenti la memoria
static void scan_fail(SelectPlan* p, const EvalCtx* ec, const Source* S) {
    if (ec->err[0]) sv_strlcpy(p->err, sizeof(p->err), ec->err);
    else snprintf(p->err, sizeof(p->err), "Out of memory while reading '%.64s'", S->table);
}

static bool scan_rows(SelectPlan* p, int s, HeapScan* scan, long scan_max, EvalCtx* ec, Tuple** cur, int* cap, bool* ended,
                      long top_need) {
    Source* S = &p->src[s];
                uint8_t* used = used_after_read(p, s);
                // scansione: le righe vengono lette senza allocare e copiate solo se passano i filtri
                Tuple* view = tuple_create(S->ts->num_columns);
                size_t scap = SBUF0;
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
        // anche DISTINCT e GROUP_CONCAT, con o senza ORDER BY (agg_streamable); argomenti senza aggregati né subquery
        if (!agg_streamable(e)) return false;
        for (int i = 0; i < e->nargs; i++) if (!gagg_plain(e->args[i])) return false;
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
    size_t scap = SBUF0;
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
            size_t nc = SBUF_GROW(scap, len);
            char* nb = sv_realloc(sbuf, nc);
            if (!nb) { ok = false; break; }
            sbuf = nb;
            scap = nc;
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
        for (int k = 0; k < g->nagg && ok; k++)
            if (!agg_acc_row(gagg_acc(g, found, k), g->agg[k], ec)) ok = false;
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
        if (p->batch > 0) scan_max = p->batch;            // a blocchi (mai insieme a LIMIT: vedi plan_streamable in select_stream.c)
    }
    // P1.15: ORDER BY colonna intera o di testo indicizzata [DESC] LIMIT n su una tabella: le righe nell'ordine dell'albero su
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
            if (tree_order_col(col) && (desc || !nullable)) {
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
            if (int_signed_order(col) && (desc || !nullable)) {   // (PTop: int64 con segno)
                ptop_col = c;
                ptop_desc_ = desc;
                ptop_need = (long)n->select_stmt.offset + n->select_stmt.limit;
            }
        }
    }
    // SELECT MIN(c) / MAX(c) FROM t [WHERE ...] con c intera o di testo indicizzata: la prima riga dell'albero (crescente per MIN,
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
            if (tree_order_col(col)) {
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
        if (s > 0 && p->stream_next) continue;                 // streaming: le altre sorgenti sono già pronte
        if (s > 0 && p->jpass > 0 && s != p->jsrc) continue;   // P6, passata dopo la prima: si rilegge solo la divisa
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
            if (!ok) { scan_fail(p, &ec, S); return false; }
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
                MemIndex* have = mi_peek(S->db[0] ? S->db : db->name, S->ts->name, S->ts->columns[olim_col].name);
                bool lazy = have && have->base_root && (have->base_fl & (TREE_ORD | TREE_TXT));   // dopo una scrittura: base + memoria
                if ((lazy || (!have && ti >= 0 && (S->ts->tree_ci[ti] & (TREE_ORD | TREE_TXT)))) && !heap_snapshot_active(S->ts->root_page_id)) {
                    OlimCtx oc = { p, s, hf, &ec, cur, &cap, {0}, used_after_read(p, s), tuple_create(S->ts->num_columns),
                                   NULL, SBUF0, olim_need, true };
                    oc.sbuf = sv_malloc(oc.scap);
                    if (oc.used && oc.view && oc.sbuf) {
                        bool read = lazy ? mi_tree_walk(have, NULL, NULL, olim_desc, olim_cb, &oc)
                                         : bpt_range(p->x->bp, S->ts->tree_root[ti], NULL, NULL, olim_desc, olim_cb, &oc);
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
                bool ok = scan && scan_rows(p, s, scan, s == 0 ? scan_max : -1, &ec, cur, &cap, &ended, s == 0 ? top_need : 0);
                if (ok && s == 0 && p->batch > 0 && !ended) {           // lettura a blocchi: la scansione continua dopo
                    S->bscan = scan;
                    S->bhf = hf;
                    S->bmore = true;
                    hf = NULL;
                } else if (scan) heap_scan_close(scan);
                if (!ok) { free(hf); scan_fail(p, &ec, S); return false; }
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


static void combos_free(Combos* c) { free(c->v); c->v = NULL; c->n = c->cap = 0; }

const char* combos_full_msg(const Combos* c, bool groups) {
    static _Thread_local char m[96];
    snprintf(m, sizeof(m), groups ? "Too many groups (over %d million)" : "The JOIN produces too many rows (over %d million)",
             combos_max(c) / 1000000);
    return m;
}

bool combos_push(Combos* c, Tuple** base, int k, Tuple* row) {
    if (combos_full(c)) return false;
    if (c->n >= c->cap) {
        int mx = combos_max(c);
        int nc = c->cap ? (c->cap > mx / 2 ? mx : c->cap * 2) : 8;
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

// 1 = hash in *h, 0 = nessuna riga può essere uguale (NULL), -1 = non intero o errore: provare tutte le righe
static int expr_hash(ASTExpr* e, EvalCtx* ec, uint64_t* h) {
    EvalVal v;
    eval_expr(e, ec, &v);
    if (ec->err[0]) return -1;                                 // lo riporta la verifica delle condizioni
    if (v.null) return 0;
    if (!v.is_int || v.is_dec) return -1;
    *h = mix64((uint64_t)v.inum);                              // come col_hash per INT e BIGINT
    return 1;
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
    ASTExpr* oe = NULL;
    bool hashed = find_hash_cond(conds, k, ec->src, &kc, &os, &oc) || find_hash_expr(conds, k, ec->src, &kc, &oe);
    if (hashed) {
        next = sv_malloc(sizeof(int) * (size_t)(nrows ? nrows : 1));
        if (!next) { free(right_hit); return "Out of memory"; }
        DataType kt = ec->src[k].ts->columns[kc].type;
        hci = !oe && (col_is_ci(ec->src[k].ts, kc) || col_is_ci(ec->src[os].ts, oc));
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
    DataType ot = hashed && !oe ? ec->src[os].ts->columns[oc].type : SV_TYPE_INT;
    unsigned tick = 0;
    for (int i = 0; i < in->n && !fail; i++) {
        if (sv_yield_cancelled(ec->may_yield)) { fail = "Query cancelled"; break; }
        Tuple** base = COMBO(in, i);
        ec->cur = base;
        bool matched = false;
        int r = 0;
        bool chain = hashed;
        if (hashed) {
            uint64_t h;
            r = -1;
            int got = !map.cap ? 0 : oe ? expr_hash(oe, ec, &h) : col_hash(base[os], oc, ot, &h, hci);
            if (got < 0) { chain = false; r = 0; }
            else if (got) {
                size_t j = h & (map.cap - 1);
                while (map.v[j] >= 0 && map.h[j] != h) j = (j + 1) & (map.cap - 1);
                r = map.v[j];
            }
        }
        for (; chain ? r >= 0 : r < nrows; r = chain ? next[r] : r + 1) {
            if ((++tick & 63) == 0 && sv_yield_cancelled(ec->may_yield)) { fail = "Query cancelled"; break; }
            base[k] = rows[r];
            bool ok = xv_all_true(conds, ec);
            base[k] = NULL;
            if (!ok) continue;
            matched = true;
            if (right_hit) right_hit[r] = true;
            if (!combos_push(out, base, k, rows[r])) { fail = combos_full(out) ? combos_full_msg(out, false) : "Out of memory"; break; }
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
    ASTExpr* oe;                                          // hash su espressione (find_hash_expr), altrimenti NULL
    long    out;                                          // combinazioni prodotte dal passo (EXPLAIN ANALYZE)
} JStep;

typedef struct JPipe {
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
        S->hashed = find_hash_cond(S->conds, k, ec->src, &S->kc, &S->os, &S->oc)
                 || find_hash_expr(S->conds, k, ec->src, &S->kc, &S->oe);
        if (!S->hashed) continue;
        S->next = sv_malloc(sizeof(int) * (size_t)(S->nrows ? S->nrows : 1));
        if (!S->next) return false;
        S->kt = ec->src[k].ts->columns[S->kc].type;
        if (!S->oe) {
            S->ot = ec->src[S->os].ts->columns[S->oc].type;
            S->hci = col_is_ci(ec->src[k].ts, S->kc) || col_is_ci(ec->src[S->os].ts, S->oc);
        }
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
    bool chain = S->hashed;
    if (S->hashed) {
        uint64_t h;
        r = -1;
        ec->cur = base;
        int got = !S->map.cap ? 0 : S->oe ? expr_hash(S->oe, ec, &h) : col_hash(base[S->os], S->oc, S->ot, &h, S->hci);
        if (got < 0) { chain = false; r = 0; }
        else if (got) {
            size_t j = h & (S->map.cap - 1);
            while (S->map.v[j] >= 0 && S->map.h[j] != h) j = (j + 1) & (S->map.cap - 1);
            r = S->map.v[j];
        }
    }
    for (; jp->rc > 0 && (chain ? r >= 0 : r < S->nrows); r = chain ? S->next[r] : r + 1) {
        // per riga provata, non per chiamata: un passo senza condizioni proprie prova tutte le righe del successivo
        if ((++jp->tick & 63) == 0 && sv_yield_cancelled(jp->ec->may_yield)) { jp->rc = -1; jp->fail = "Query cancelled"; return; }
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

// righe rows0 della sorgente 0 attraverso i passi; tails: poi le righe a destra mai unite (RIGHT / FULL) di ogni passo,
// in ordine. NULL = finito (anche fermato dal pozzo)
static const char* jpipe_drive(JPipe* jp, SelectPlan* p, Tuple** rows0, int n0, bool tails) {
    Tuple* base[MAX_SOURCES];
    memset(base, 0, sizeof(base));
    for (int i = 0; jp->rc > 0 && i < n0; i++) { base[0] = rows0[i]; jpipe_feed(jp, 1, base); base[0] = NULL; }
    for (int k = 1; tails && jp->rc > 0 && k <= jp->nsteps; k++) {
        JStep* S = &jp->st[k];
        for (int r = 0; S->right_hit && jp->rc > 0 && r < S->nrows; r++) {
            if (S->right_hit[r]) continue;
            memset(base, 0, sizeof(base));
            base[k] = S->rows[r];
            S->out++;
            jpipe_feed(jp, k + 1, base);
        }
    }
    for (int k = 1; k <= jp->nsteps; k++) { p->st_join[k] += jp->st[k].out; jp->st[k].out = 0; }
    jp->ec->cur = NULL;
    return jp->rc < 0 ? (jp->fail ? jp->fail : jp->ec->err[0] ? NULL : "Out of memory") : NULL;
}

// esegue il join di p dalle righe frows (dopo i filtri) verso il pozzo. NULL = finito (anche fermato dal pozzo)
static const char* jpipe_run(SelectPlan* p, EvalCtx* ec, Tuple*** frows, const int* fn, JoinSink* sink) {
    JPipe jp;
    if (!jpipe_init(&jp, ec, p, frows, fn, sink)) { jpipe_free(&jp); return "Out of memory"; }
    const char* f = jpipe_drive(&jp, p, frows[0], fn[0], true);
    jpipe_free(&jp);
    return f;
}

// join a blocchi della sorgente 0 (risultati in streaming): le sorgenti 1.. restano caricate fra un blocco e l'altro,
// così le loro tabelle hash si costruiscono al primo blocco e restano in p->jstream (prima: ricostruite a ogni blocco
// sarebbero costate una lettura della tabella a destra ogni 2048 righe). Le righe a destra mai unite (RIGHT / FULL)
// escono dopo l'ultimo blocco: stesso ordine del join tutto insieme
static const char* jpipe_block(SelectPlan* p, EvalCtx* ec, Tuple*** frows, const int* fn, JoinSink* sink, bool last) {
    JPipe* jp = p->jstream;
    if (!jp) {
        jp = sv_malloc(sizeof(*jp));
        if (!jp) return "Out of memory";
        if (!jpipe_init(jp, ec, p, frows, fn, sink)) { jpipe_free(jp); free(jp); return "Out of memory"; }
        p->jstream = jp;
    }
    jp->ec = ec;                                          // (contesto e pozzo di questa esecuzione)
    jp->sink = sink;
    return jpipe_drive(jp, p, frows[0], fn[0], last);
}

void join_stream_free(SelectPlan* p) {
    if (!p->jstream) return;
    jpipe_free(p->jstream);
    free(p->jstream);
    p->jstream = NULL;
}

// pozzo con LIMIT (o EXISTS): il resto della WHERE, poi le combinazioni fino a need
typedef struct { JoinSink k; EvalCtx* ec; ExprVec* resid; Combos* out; long need; } LimitSink;
static int limit_emit(JoinSink* k, Tuple** combo) {
    LimitSink* s = (LimitSink*)k;
    s->ec->cur = combo;
    if (s->resid->n && !xv_all_true(s->resid, s->ec)) return s->ec->err[0] ? -1 : 1;
    if (s->ec->err[0]) return -1;
    if (!combos_push(s->out, combo, -1, NULL)) { k->fail = combos_full(s->out) ? combos_full_msg(s->out, false) : "Out of memory"; return -1; }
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
    bool copy;                                            // P10: combinazioni copiate (le righe del blocco si liberano)
} AggSink;

// P10: GROUP BY su un join a blocchi (p->batch > 0): tabella dei gruppi, chiavi e una combinazione copiata per gruppo
// restano fra un blocco e l'altro; gli accumulatori sono in p->gaggs. I gruppi escono dopo l'ultimo blocco
typedef struct JoinAgg { HMap gm; SortKey* gk; int capg, ng; Combos out; } JoinAgg;
void join_agg_free(SelectPlan* p) {
    JoinAgg* j = p->jagg;
    if (!j) return;
    for (size_t i = 0; i < (size_t)j->out.n * (size_t)j->out.w; i++) tuple_free(j->out.v[i]);
    free(j->out.v);
    for (size_t i = 0; j->gk && i < (size_t)j->out.n * (size_t)j->ng; i++) free(j->gk[i].str);
    free(j->gk);
    hmap_free(&j->gm);
    free(j);
    p->jagg = NULL;
}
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
        Tuple* cp[MAX_SOURCES];
        Tuple** keep = combo;
        if (s->copy) {
            for (int i = 0; i < s->out->w; i++)
                if (!(cp[i] = combo[i] ? tuple_clone(combo[i], s->p->src[i].ts) : NULL) && combo[i]) {
                    while (i--) tuple_free(cp[i]);
                    return -1;
                }
            keep = cp;
        }
        if (!combos_push(s->out, keep, -1, NULL)) {
            for (int i = 0; s->copy && i < s->out->w; i++) tuple_free(cp[i]);
            k->fail = combos_full(s->out) ? combos_full_msg(s->out, true) : "Out of memory";
            return -1;
        }
        for (int i = 0; i < ng; i++) key_set(&s->gk[(size_t)ngroups * (size_t)ng + (size_t)i], &s->kv[i]);
        if (!hmap_put(&s->gm, h, ngroups)) return -1;
        for (int i = 0; i < g->nagg; i++) agg_acc_init(gagg_acc(g, ngroups, i), g->agg[i]);
        found = ngroups;
        g->ngroups = ngroups + 1;
        ec->cur = combo;
    }
    for (int i = 0; i < g->nagg; i++)
        if (!agg_acc_row(gagg_acc(g, found, i), g->agg[i], ec)) return -1;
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
    if (!combos_push(s->out, combo, -1, NULL)) { k->fail = combos_full(s->out) ? combos_full_msg(s->out, false) : "Out of memory"; return -1; }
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
// SELECT DISTINCT di un join calcolabile nel pozzo: niente raggruppamenti, espressioni d'output pure
bool join_distinct_ok(SelectPlan* p) {
    if (p->grouped) return false;
    for (int j = 0; j < p->nout; j++) if (!expr_pure_row(p->out[j].e, p->sel, p->nout, 0)) return false;
    return true;
}
bool join_gaggs_ok(SelectPlan* p) {
    struct GroupAggs* g = join_gaggs(p);
    if (!g) return false;
    gaggs_free(g);
    return true;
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

void arm_set_unit(SelectPlan* p, ArmState* st, EvalCtx* ec, int u) {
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

// ── esecuzione di un ramo: arm_exec ──
bool arm_exec(SelectPlan* p, EvalCtx* outer, int stop_after, bool apply_order, ORows* res) {
    ASTNode* n = p->n;
    ArmState st;
    memset(&st, 0, sizeof(st));
    p->err[0] = '\0';
    p->execs++;
    res->ncols = p->nout + (p->sort_keys_out && apply_order ? p->n->select_stmt.num_order : 0);   // (+ chiavi in coda)
    if (!plan_load(p)) return false;

    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.src = p->src; ec.nsrc = p->nsrc; ec.sel = p->sel; ec.nsel = p->nout;
    ec.x = p->x; ec.outer = outer; ec.may_yield = p->may_yield;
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
                for (int r = 0; r < S->n && !sv_yield_cancelled(p->may_yield); r++) { cur[s] = S->rows[r]; if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r]; }
            } else {
                for (int r = sl ? sl->val : -1; r >= 0; r = p->pnext[s][r]) {
                    cur[s] = S->rows[r];
                    if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r];
                }
            }
        } else {
            for (int r = 0; r < S->n && !sv_yield_cancelled(p->may_yield); r++) { cur[s] = S->rows[r]; if (xv_all_true(&p->pre_dyn[s], &ec)) st.frows[s][st.fn[s]++] = S->rows[r]; }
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
            if (!combos_push(&st.combos, NULL, 0, lrows[i])) { free(lrows); AFAIL("%s", combos_full(&st.combos) ? combos_full_msg(&st.combos, false) : "Out of memory"); }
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
        else if (p->batch > 0 && !p->grouped && !n->select_stmt.distinct) sink_mode = 5;   // risultati in streaming: un blocco della sorgente 0
        else if (n->select_stmt.distinct) {
            // SELECT DISTINCT senza raggruppamenti: una combinazione per riga d'output (espressioni pure: la firma si
            // ricalcola dopo e deve essere la stessa)
            bool okd = apply_order && join_distinct_ok(p);
            if (!okd && p->batch > 0) AFAIL("Internal error: DISTINCT over a streamed join");   // (plan_streamable l'ha già provato)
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
        } else if (p->grouped && p->batch > 0 && p->jagg) sink_mode = 2;      // P10: blocco successivo, stessi gruppi
        else if (p->grouped) {
            struct GroupAggs* gg = join_gaggs(p);
            if (gg) { gaggs_free(p->gaggs); p->gaggs = gg; sink_mode = 2; }
            else if (p->batch > 0) AFAIL("Out of memory");     // (plan_streamable ha già provato join_gaggs)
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
    } else if (sink_mode == 5) {
        LimitSink ls = { { limit_emit, NULL }, &ec, &p->resid, &st.combos, LONG_MAX };
        const char* f = jpipe_block(p, &ec, st.frows, st.fn, &ls.k, !p->src[0].bmore);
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
        if (p->batch > 0) ds.seen = p->jdist;                  // P10: righe uscite dai blocchi prima
        ds.sigcap = (size_t)(p->nout ? p->nout : 1) * (EV_STR_MAX + 24) + 1;
        ds.sig = sv_malloc(ds.sigcap);
        ds.row = sv_calloc((size_t)(p->nout ? p->nout : 1), sizeof(OVal));
        const char* f = !ds.sig || !ds.row ? "Out of memory"
                      : p->batch > 0 ? jpipe_block(p, &ec, st.frows, st.fn, &ds.k, !p->src[0].bmore)
                      : jpipe_run(p, &ec, st.frows, st.fn, &ds.k);
        for (int j = 0; ds.row && j < p->nout; j++) free(ds.row[j].str);
        free(ds.row);
        free(ds.sig);
        if (p->batch > 0) p->jdist = ds.seen;                  // (liberata a fine streaming o con il piano)
        else sm_free(&ds.seen);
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
        if (!p->jagg) p->gaggs->ngroups = 0;
        if (p->batch > 0 && !p->jagg) {
            if (!(p->jagg = sv_try_calloc(1, sizeof(JoinAgg)))) AFAIL("Out of memory");
            p->jagg->out.w = w;
            p->jagg->ng = n->select_stmt.num_group;
        }
        JoinAgg* ja = p->batch > 0 ? p->jagg : NULL;
        AggSink as;
        memset(&as, 0, sizeof(as));
        as.k.emit = agg_emit;
        as.ec = &ec; as.p = p; as.resid = &p->resid; as.out = &st.combos; as.g = p->gaggs;
        as.ng = n->select_stmt.num_group;
        if (ja) { as.gm = ja->gm; as.gk = ja->gk; as.capg = ja->capg; as.out = &ja->out; as.copy = true; }
        as.kv = sv_malloc(sizeof(EvalVal) * (size_t)(as.ng ? as.ng : 1));
        ASTExpr** sel0 = ec.sel;                               // GROUP BY alias: le espressioni della SELECT
        int nsel0 = ec.nsel;
        ec.sel = p->sel; ec.nsel = p->nout;
        const char* f = !as.kv ? "Out of memory"
                      : ja ? jpipe_block(p, &ec, st.frows, st.fn, &as.k, !p->src[0].bmore)
                      : jpipe_run(p, &ec, st.frows, st.fn, &as.k);
        ec.sel = sel0; ec.nsel = nsel0;
        free(as.kv);
        if (ja) { ja->gm = as.gm; ja->gk = as.gk; ja->capg = as.capg; }       // (liberati da join_agg_free)
        else {
            for (size_t i = 0; as.gk && i < (size_t)p->gaggs->ngroups * (size_t)as.ng; i++) free(as.gk[i].str);
            free(as.gk);
            hmap_free(&as.gm);
        }
        if (f) AFAIL("%s", f);
        if (ec.err[0]) AFAIL("%s", ec.err);
        if (ja && (p->src[0].bmore || p->jpass + 1 < p->jparts)) {           // P10: i gruppi escono dopo l'ultimo blocco
            arm_state_free(&st, p->nsrc);
            return true;
        }
        for (int i = 0; ja && i < ja->out.n; i++)
            if (!combos_push(&st.combos, COMBO(&ja->out, i), -1, NULL)) AFAIL("Out of memory");
        ec.gaggs = p->gaggs;
        resid_done = true;
    } else
    for (int i = 0; p->nsrc > 0 && i < st.fn[0]; i++)
        if (!combos_push(&st.combos, NULL, 0, st.frows[0][i])) AFAIL("%s", combos_full(&st.combos) ? combos_full_msg(&st.combos, false) : "Out of memory");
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
        for (int i = 0; i < st.combos.n && !sv_yield_cancelled(p->may_yield); i++) {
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
        if (ok && p->row_having) for (int i = 0; i < st.combos.n; i++) group_of[i] = ngroups++;
        for (int i = 0; ok && !p->row_having && i < st.combos.n; i++) {
            if (sv_yield_cancelled(p->may_yield)) { ok = false; break; }   // (group_of resta a metà)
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
        if (ok && n->select_stmt.num_group == 0 && !p->row_having && ngroups == 0) ngroups = 1;   // solo aggregati: un gruppo anche vuoto
        st.group_start = sv_calloc((size_t)ngroups + 1, sizeof(int));
        st.group_size  = sv_calloc((size_t)ngroups + 1, sizeof(int));
        st.groups_buf  = sv_malloc(sizeof(Tuple**) * (size_t)(st.combos.n ? st.combos.n : 1));
        int* fill = sv_calloc((size_t)ngroups + 1, sizeof(int));
        if (!ok || !st.group_start || !st.group_size || !st.groups_buf || !fill) { free(group_of); free(fill); AFAIL("%s", sv_scan_cancelled() ? "Query cancelled" : "Out of memory"); }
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
        for (int i = 0; i < nunits && !sv_yield_cancelled(p->may_yield); i++) {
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
            if (sv_yield_cancelled(p->may_yield)) { ok = false; break; }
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
        for (int i = 0; i < nunits && !sv_yield_cancelled(p->may_yield); i++) {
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
        if (sv_scan_cancelled()) { free(order); orows_free(&all); AFAIL("Query cancelled"); }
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
        if (!p->sort_keys_out) qsort(order, (size_t)nkeep, sizeof(int), unit_cmp);   // (le ordina select_sort.c)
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
    for (int i = 0; i < count && !ec.err[0] && !sv_yield_cancelled(p->may_yield); i++) {
        if (i && !(i & 4095) && g_yield_hook && !p->x->trig_depth) g_yield_hook();   // (INSERT … SELECT: niente scritto ancora)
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
                orows_put(res, &row[j], &v, res->sref && p->out[j].e && p->out[j].e->type == EXPR_COLUMN && !p->out[j].e->outer && p->out[j].e->bound > 0 && !p->out[j].e->rt_const);
            }
            if (p->sort_keys_out)
                for (int kk = 0; kk < nkeys; kk++) {
                    EvalVal v;
                    ev_from_oval(&v, &st.keys[(size_t)k * (size_t)nkeys + (size_t)kk]);
                    orows_set(res, &row[p->nout + kk], &v);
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

bool rows_append(ORows* dst, ORows* src, int i) {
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
    if (!p->x->timed) return query_exec_inner(p, outer, stop_after, res);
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

// (a, b) IN / NOT IN (SELECT x, y ...) (P4.31): una riga è uguale se lo sono tutte le colonne, con i NULL di MySQL
static void row_in_rows(const ASTExpr* e, EvalCtx* c, const ORows* rows, EvalVal* out) {
    const ASTExpr* l = e->left;
    bool any = e->subkind == SUBQ_ANY;
    if (rows->nrows == 0) { ev_int(out, any ? 0 : 1); return; }
    if (rows->ncols != l->nargs) { char n[16]; snprintf(n, sizeof n, "%d", l->nargs); ctx_error(c, "Operand should contain %s column(s)", n); ev_null(out); return; }
    bool saw_null = false;
    for (int i = 0; i < rows->nrows; i++) {
        const OVal* r = orow(rows, i);
        int eq = 1;                                          // 1 uguali, 0 diversi, -1 sconosciuto
        for (int k = 0; k < l->nargs && eq != 0; k++) {
            EvalVal a, b;
            eval_expr(l->args[k], c, &a);
            ev_from_oval(&b, &r[k]);
            int t = cmp_truth(OP_EQ, &a, &b);
            if (t <= 0) eq = t;
        }
        if (eq == 1) { ev_int(out, any ? 1 : 0); return; }
        if (eq < 0) saw_null = true;
    }
    if (saw_null) ev_null(out); else ev_int(out, any ? 0 : 1);
}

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
                bool num = out->is_num, isint = out->is_int, dc = out->is_dec, us = out->is_unsigned;
                if (!ev_text_long(out, out->str, strlen(out->str))) { ctx_error(c, "%s", "Out of memory"); ev_null(out); }
                else { out->is_num = num; out->is_int = isint; out->is_dec = dc; out->is_unsigned = us; }
            }
            break;
        default: {                                            // ANY / ALL (IN, NOT IN)
            if (e->left->type == EXPR_FUNC && !strcmp(e->left->func, "__ROW")) { row_in_rows(e, c, rows, out); break; }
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
                    o.is_dec = a.is_dec; o.is_unsigned = a.is_unsigned;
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

// ── SELECT di primo livello: risultato per la GUI ──

// righe calcolate -> QueryResult (nomi, tipi, origine delle colonne, testi); NULL senza memoria
// one_block: celle e testi di tutte le righe in due allocazioni (blocchi in streaming: create e liberate qui dentro,
// prima una malloc e una free per riga: un intervallo di 1 000 righe sul protocollo passava il 12 % lì)
static QueryResult* rows_result(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows) {
    return rows_result_ex(ctx, p, n, depth, rows, true);
}
QueryResult* rows_result_ex(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth, ORows* rows, bool one_block) {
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
        if (p->out[j].qualified && !r->col_qualified) r->col_qualified = sv_calloc((size_t)nout, sizeof(bool));
        if (p->out[j].qualified && r->col_qualified) r->col_qualified[j] = true;
    }
    // ogni riga è un solo blocco: le celle seguite dai testi, scritti prima in un buffer di appoggio
    size_t tcap = one_block ? (size_t)rows->nrows * (size_t)(nout ? nout : 1) * 12 + 256 : 256;   // (a blocco: tutte le righe)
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
    size_t scap = SBUF0;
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
                size_t nc = SBUF_GROW(scap, len);
            char* nb = sv_realloc(sbuf, nc);
                if (!nb) { ok = false; break; }
                sbuf = nb;
                scap = nc;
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
    QueryResult* sr = stream_select_try(ctx, p, n, depth);   // al client a blocchi (select_stream.c)
    if (sr) return sr;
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
    rows.sref = p->nsrc == 1 && !p->src[0].is_view && !p->compound && !p->next_arm && !p->grouped && !p->correlated && !p->nwins;   // (righe vive fino a plan_free)
    struct DirectOut* d = rows.sref ? (p->src[0].direct = direct_try(p)) : NULL;
    if (!query_exec(p, ctx->trig_eval, 0, &rows)) {
        sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
        orows_free(&rows); direct_free(d); plan_free(p);
        return result_error_msg(err);
    }
    QueryResult* r = rows_result(ctx, p, n, depth, &rows);
    if (r && d && !direct_attach(d, r)) { db_result_free(r); r = NULL; }
    orows_free(&rows); direct_free(d); plan_free(p);
    if (!r) return result_error_msg("Out of memory");
    return r;
}

QueryResult* run_select(ExecCtx* ctx, ASTNode* n, int depth, bool explain) {
    return run_select_ex(ctx, n, depth, explain, false);
}
