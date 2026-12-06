/*
SCOPO: sorgenti laterali: LATERAL (subquery), JSON_TABLE, GENERATE_SERIES, ricalcolate per ogni combinazione a sinistra.
       Diviso da select.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"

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

void pool_reset(Source* S) {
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
const char* lateral_rows(SelectPlan* p, int k, Tuple** base, EvalCtx* outer, Tuple*** rows, int* nrows, char* err, size_t errn) {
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
const char* lateral_join_step(SelectPlan* p, EvalCtx* ec, Combos* in, Combos* out, int k, JoinType jt, ExprVec* conds) {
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


