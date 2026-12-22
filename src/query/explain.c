/*
SCOPO: EXPLAIN / EXPLAIN ANALYZE: il piano di una SELECT come righe (stime e conteggi veri).
       Diviso da select.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"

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

bool lit_number(const ASTExpr* e, double* v) {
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
    if (p->ft_match[s] && range_worth(S, (int)found)) {
        *est = (double)found;
        snprintf(det, sizeof(det), "%.64s using %.64s.%.64s (in-memory inverted index: %ld candidate row%s with the search words)",
                 S->name, S->table, col, found, found == 1 ? "" : "s");
        plan_row_a(po, indent, "Full-text index scan", det, *est, po->analyze ? p->st_scanned[s] : -1);
    } else if (p->spat_key[s] && range_worth(S, (int)found)) {
        *est = (double)found;
        snprintf(det, sizeof(det), "%.64s using %.64s.%.64s (in-memory R-tree: %ld candidate row%s whose bounding box meets the geometry's)",
                 S->name, S->table, col, found, found == 1 ? "" : "s");
        plan_row_a(po, indent, "Spatial index scan", det, *est, po->analyze ? p->st_scanned[s] : -1);
    } else if (range_worth(S, (int)found)) {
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
            // (R-tree: i candidati non sono ancora il risultato, la condizione resta nella stima)
            if (!p->spat_key[s] && !p->ft_match[s] && (est < (double)S->ts->num_rows || range_worth(S, (int)est))) est_probe_done[s] = true;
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
        ASTExpr* he;
        bool hashed = find_hash_cond(&p->jcond[s], s, p->src, &a1, &a2, &a3) || find_hash_expr(&p->jcond[s], s, p->src, &a1, &he);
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

QueryResult* plan_explain(SelectPlan* p, bool analyze, long result_rows) {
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


