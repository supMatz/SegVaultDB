/*
SCOPO: piano di una SELECT: vettori di espressioni, WITH RECURSIVE, analisi delle condizioni (filtri, chiavi, intervalli), ordine dei join.
       Diviso da select.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"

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

bool xv_all_true(const ExprVec* xv, EvalCtx* c) {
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


#define PLAN_SRC_FIELDS(X) X(Source, src) X(ExprVec, pre_static) X(ExprVec, pre_dyn) X(ExprVec, jcond) X(int, probe_col) X(ASTExpr*, probe_key) X(bool, probe_dyn) X(bool, used_index) X(bool, used_tree) X(int, range_col) X(ASTExpr*, range_lo) X(ASTExpr*, range_hi) X(ASTExpr*, spat_key) X(ASTExpr*, ft_match) X(long, range_rows) X(long, probe_rows) X(StrMap, pmap) X(int*, pnext) X(int*, using_left) X(int, using_n) X(long, st_scanned) X(long, st_loaded) X(long, st_dyn) X(long, st_join)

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

void gaggs_free(struct GroupAggs* g) {
    if (!g) return;
    for (int gi = 0; gi < g->ngroups; gi++)                     // (DISTINCT, GROUP_CONCAT: memoria degli accumulatori)
        for (int k = 0; k < g->nagg; k++) agg_acc_free(gagg_acc(g, gi, k));
    for (int b = 0; b < g->nblocks; b++) free(g->blocks[b]);
    free(g->blocks);
    free(g);
}

void plan_free(SelectPlan* p) {
    while (p) {
        SelectPlan* nx = p->next_arm;
        join_stream_free(p);
        join_agg_free(p);
        sm_free(&p->jdist);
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

bool arm_exec(SelectPlan* p, EvalCtx* outer, int stop_after, bool apply_order, ORows* res);
bool rows_append(ORows* dst, ORows* src, int i);
static SelectPlan* plan_prepare_ex(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                   char* err, size_t errn, bool arm);

// tipo (nome) della colonna j del risultato: dallo schema, dalla funzione o dai valori
const char* out_type_name(const SelectPlan* p, int j, const ORows* rows, bool for_schema) {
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
    if (!sp || !query_exec_all(sp, NULL, &rows)) {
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
            sv_strlcpy(ts->columns[i].name, sizeof(ts->columns[i].name), dot ? dot + 1 : cn);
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
            sv_strlcpy(ts->columns[j].name, sizeof(ts->columns[j].name), dot ? dot + 1 : cn);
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
        int sys = db ? 0 : catalog_sys_schema(tdb);
        if (sys) {                                           // mysql.user, performance_schema.x, sys.x (P4.5)
            sv_strlcpy(s->table, sizeof(s->table), table);
            sv_strlcpy(s->name, sizeof(s->name), alias && alias[0] ? alias : table);
            return sysschema_open(x, s, sys, table, err, errn);
        }
        if (!db) { snprintf(err, errn, "Unknown database '%s'", tdb); return false; }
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
    if (g_infoschema && !s->db[0]) return sysschema_open(x, s, g_infoschema, table, err, errn);   // USE <schema di sistema>
    if (!db) { snprintf(err, errn, "No database selected"); return false; }
    s->ts = catalog_get_table(x->catalog, db->name, table);
    if (s->ts) {
        if (!executor_priv_ok(x, db->name, s->ts->name, AUTH_SELECT, err, errn)) {
            if (!(auth_col_any(x->user, db->name, s->ts->name) & AUTH_SELECT)) { s->ts = NULL; return false; }
            s->chkdb = db->name;            // SELECT solo su alcune colonne: si controllano quelle usate a piano pronto
            err[0] = 0;
        }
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
            if (is_int_type(t) && !int_signed_order(&ts->columns[ci])) continue;   // BIGINT UNSIGNED: chiavi da 2^63 negative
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

// P4.2: "relazione spaziale fra una colonna con indice SPATIAL di s e una geometria costante" (MBRContains,
// ST_Intersects, ...): ogni relazione tranne il disgiungimento vuole i riquadri (chiusi) che si toccano, e le righe
// candidate vengono dall'R-tree; la condizione si ricontrolla riga per riga
static void find_spatial(SelectPlan* p, int s, ExprVec* conds) {
    static const char* const rel[] = { "MBRCONTAINS", "MBRWITHIN", "MBRINTERSECTS", "MBRCOVERS", "MBRCOVEREDBY", "MBREQUALS",
                                       "MBROVERLAPS", "MBRTOUCHES", "ST_CONTAINS", "ST_WITHIN", "ST_INTERSECTS", "ST_EQUALS" };
    const TableSchema* ts = p->src[s].ts;
    for (int i = 0; i < conds->n && p->range_col[s] < 0; i++) {
        ASTExpr* w = conds->v[i];
        if (w->type != EXPR_FUNC || w->nargs != 2) continue;
        bool known = false;
        for (size_t r = 0; r < sizeof(rel) / sizeof(rel[0]) && !known; r++) known = !strcasecmp(w->func, rel[r]);
        if (!known) continue;
        for (int side = 0; side < 2; side++) {
            ASTExpr* col = w->args[side], * key = w->args[1 - side];
            if (col->type != EXPR_COLUMN || col->bound <= 0 || col->outer || BOUND_SRC(col->bound) != s) continue;
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(key, &m, &o, &op);
            if (m || o || op) continue;
            int ci = BOUND_COL(col->bound);
            if (!col_is_spatial(ts, ci)) continue;
            p->range_col[s] = ci;
            p->spat_key[s] = key;
            break;
        }
    }
}

// P4.3: "MATCH(colonne di s) AGAINST(ricerca costante)" con un indice FULLTEXT proprio su quelle colonne: le righe
// candidate vengono dall'indice invertito, la condizione si ricontrolla riga per riga
// shortcut: solo MATCH come condizione intera (non MATCH(...) > 0); riconoscere i confronti se servono
static void find_fulltext(SelectPlan* p, int s, ExprVec* conds) {
    for (int i = 0; i < conds->n && p->range_col[s] < 0; i++) {
        ASTExpr* w = conds->v[i];
        int nc = w->nargs - 2, cols[SV_MAX_KEY_COLS];
        if (w->type != EXPR_FUNC || strcasecmp(w->func, "MATCH_AGAINST") || nc < 1 || nc > SV_MAX_KEY_COLS) continue;
        bool ok = true;
        for (int k = 0; k < nc && ok; k++) {
            ASTExpr* col = w->args[k];
            ok = col->type == EXPR_COLUMN && col->bound > 0 && !col->outer && BOUND_SRC(col->bound) == s;
            if (ok) cols[k] = BOUND_COL(col->bound);
        }
        for (int k = nc; k < w->nargs && ok; k++) {
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(w->args[k], &m, &o, &op);
            ok = !m && !o && !op;
        }
        if (!ok || !fti_covers(p->src[s].ts, cols, nc)) continue;
        p->range_col[s] = cols[0];
        p->ft_match[s] = w;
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

bool range_rids(SelectPlan* p, int s, EvalCtx* ec, RID** rids, int* n) {
    Source* S = &p->src[s];
    Database* db = S->db[0] ? catalog_get_db(p->x->catalog, S->db) : catalog_current_db(p->x->catalog);
    int ci = p->range_col[s];
    if (!db || ci < 0) return false;
    if (p->ft_match[s]) return ft_match_rids(p->x, S->db[0] ? S->db : db->name, S->ts, p->ft_match[s], ec, rids, n);
    if (p->spat_key[s]) {                                              // P4.2: candidati dall'R-tree
        EvalVal g;
        eval_expr(p->spat_key[s], ec, &g);
        if (g.null) { *rids = NULL; *n = 0; return true; }            // relazione con NULL: nessuna riga
        if (g.is_num) return false;
        const char* gs = ev_s(&g);
        double q[4];
        uint32_t srid;
        if (!geo_blob_mbr(gs, strlen(gs), q, &srid)) return false;     // geometria non valida o vuota: l'errore lo dà la lettura
        return sp_query(p->x, S->db[0] ? S->db : db->name, S->ts, ci, q, srid, rids, n);
    }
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
    // P1.15: albero su disco con chiavi ordinate (intere TREE_ORD, di testo TREE_TXT) e nessun indice completo in memoria
    // (dopo un riavvio): l'intervallo dall'albero, senza costruire l'indice leggendo tutta la tabella (5 milioni di righe:
    // 340 ms per 1 000 righe). Dopo una scrittura l'albero vive nell'indice pigro (base + modifiche in memoria): da lì
    uint8_t want = numeric ? TREE_ORD : TREE_TXT;
    bool fold = col_is_ci(S->ts, ci);                                  // piegata: la chiave cercata deve essere UTF-8 corretto
    if (!numeric && fold && ((bx[0] && !tkey_txt_ok(keep[0], true)) || (bx[1] && !tkey_txt_ok(keep[1], true)))) want = 0;
    int ti = want ? tree_for(S->ts, ci) : -1;
    MemIndex* have = want ? mi_peek(S->db[0] ? S->db : db->name, S->ts->name, S->ts->columns[ci].name) : NULL;
    bool lazy = have && have->base_root && (have->base_fl & want);
    if ((lazy || (!have && ti >= 0 && (S->ts->tree_ci[ti] & want))) && !heap_snapshot_active(S->ts->root_page_id)) {
        bool dups = lazy ? (have->base_fl & TREE_DUPS) != 0 : (S->ts->tree_ci[ti] & TREE_DUPS) != 0;
        char lb[24], hb[EV_STR_MAX + 1 + sizeof(TREE_DUPS_HI)];
        const char* lk = NULL, *hk = NULL;
        if (bx[0] && numeric) {
            double d = lo.is_int ? (double)lo.inum : ceil(lo.num);
            long long v = lo.is_int ? lo.inum : d <= -9.2e18 ? LLONG_MIN : d >= 9.2e18 ? LLONG_MAX : (long long)d;
            snprintf(lb, sizeof(lb), "%016llx", (unsigned long long)v ^ 0x8000000000000000ULL);
            lk = lb;
        } else if (bx[0]) lk = keep[0];                                // (con una voce per riga: chiave + \x01..., dopo)
        if (bx[1] && numeric) {
            double d = hi.is_int ? (double)hi.inum : floor(hi.num);
            long long v = hi.is_int ? hi.inum : d <= -9.2e18 ? LLONG_MIN : d >= 9.2e18 ? LLONG_MAX : (long long)d;
            snprintf(hb, sizeof(hb), "%016llx%s", (unsigned long long)v ^ 0x8000000000000000ULL, dups ? TREE_DUPS_HI : "");
            hk = hb;
        } else if (bx[1]) {
            snprintf(hb, sizeof(hb), "%s%s", keep[1], dups ? TREE_DUPS_HI : "");
            hk = hb;
        }
        RidAcc acc = { NULL, 0, 0, false };
        bool read = lazy ? mi_tree_walk(have, lk, hk, false, rid_acc_cb, &acc)
                         : bpt_range(p->x->bp, S->ts->tree_root[ti], lk, hk, false, rid_acc_cb, &acc);
        if (read && !acc.oom) {
            *rids = acc.r;
            *n = acc.n;
            return true;
        }
        free(acc.r);
        if (!lazy && !read) tree_mark_bad(S->ts->tree_root[ti]);
        return false;
    }
    MemIndex* ix = mi_get(p->x, db->name, S->ts, ci);
    return ix && mi_range(ix, numeric, bx[0] ? &lo : NULL, bx[1] ? &hi : NULL, rids, n);
}

// conviene leggere le righe con l'indice? Ogni riga trovata costa un accesso alla sua
// pagina; la scansione legge tutte le pagine in sequenza. Sopra 1/4 della tabella vince la scansione.
bool range_worth(const Source* S, int n) {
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
            sv_strlcpy(ts->columns[i].name, sizeof(ts->columns[i].name), dot ? dot + 1 : cn);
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
bool lit_number(const ASTExpr* e, double* v);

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

static int jo_count(const ASTExpr* e) {
    if (!e) return 0;
    if (e->type == EXPR_BINARY && e->op == OP_AND) return jo_count(e->left) + jo_count(e->right);
    return 1;
}

static void jo_conj(ASTExpr* e, ASTExpr** out, int* n, int max) {
    if (!e) return;
    if (e->type == EXPR_BINARY && e->op == OP_AND) { jo_conj(e->left, out, n, max); jo_conj(e->right, out, n, max); return; }
    if (*n < max) out[(*n)++] = e;
}

#define JO_MAX 16                                // tabelle che il riordino considera (P3.12: erano 8)
static void join_reorder_apply(ExecCtx* x, ASTNode* n, JoSrc* S, int ns, int nj, ASTExpr** conj, int64_t* refs, int nc);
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
    // (P3.12 #7: erano array da 128 e oltre 128 congiunti il riordino si saltava; ora quanti ce ne sono)
    int cap = jo_count(n->select_stmt.where);
    for (int j = 0; j < nj; j++) cap += jo_count(n->select_stmt.joins[j].condition);
    ASTExpr* conj_stack[128];
    int64_t refs_stack[128];
    ASTExpr** conj = conj_stack;
    int64_t* refs = refs_stack;
    if (cap > 128) {
        conj = sv_malloc(sizeof(ASTExpr*) * (size_t)cap);
        refs = sv_malloc(sizeof(int64_t) * (size_t)cap);
        if (!conj || !refs) { free(conj); free(refs); return; }
    }
    int nc = 0;
    jo_conj(n->select_stmt.where, conj, &nc, cap);
    for (int j = 0; j < nj; j++) jo_conj(n->select_stmt.joins[j].condition, conj, &nc, cap);
    for (int i = 0; i < nc; i++) { refs[i] = jo_refs(S, ns, conj[i], 0); }
    join_reorder_apply(x, n, S, ns, nj, conj, refs, nc);
    if (conj != conj_stack) { free(conj); free(refs); }
}

static void join_reorder_apply(ExecCtx* x, ASTNode* n, JoSrc* S, int ns, int nj, ASTExpr** conj, int64_t* refs, int nc) {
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
        // cppcheck-suppress negativeIndex ; ns > k tables, so one is still unused and pick >= 0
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
                if (S[k].ts->columns[c].flags & COLF_HIDDEN) continue;   // colonna di un indice funzionale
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
    char tn[JO_MAX][SV_MAX_NAME_LEN], al[JO_MAX][SV_MAX_NAME_LEN], tdb[JO_MAX][SV_MAX_NAME_LEN];
    for (int i = 0; i < ns; i++) {
        const char* a = i == 0 ? n->select_stmt.table_alias : n->select_stmt.joins[i - 1].alias;
        const char* d = i == 0 ? n->select_stmt.table_db : n->select_stmt.joins[i - 1].table_db;
        sv_strlcpy(tn[i], SV_MAX_NAME_LEN, S[i].table);
        sv_strlcpy(al[i], SV_MAX_NAME_LEN, a);
        sv_strlcpy(tdb[i], SV_MAX_NAME_LEN, d);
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
// P4.29: le sorgenti con SELECT solo su alcune colonne leggono soltanto quelle (needc è contato dal binder, subquery comprese)
static bool plan_cols_ok(const ExecCtx* x, const SelectPlan* p, char* err, size_t errn) {
    for (int k = 0; k < p->nsrc; k++) {
        const Source* s = &p->src[k];
        if (!s->chkdb || !s->ts) continue;
        for (int c = 0; c < s->ts->num_columns; c++) {
            if (!s->needc[c] || (s->ts->columns[c].flags & COLF_HIDDEN)) continue;
            const char* nm = s->ts->columns[c].name;
            if (!executor_cols_ok(x, s->chkdb, s->ts, AUTH_SELECT, &nm, 1, err, errn)) return false;
        }
    }
    return true;
}
static SelectPlan* plan_prepare_ex(ExecCtx* x, ASTNode* n, int depth, BindCtx* outer, const CteScope* ctes,
                                   char* err, size_t errn, bool arm) {
    bool my = depth == 0 || t_mat_yield || (arm && t_prep_yield);
    t_mat_yield = false;
    bool prev = t_prep_yield;
    t_prep_yield = my;
    SelectPlan* p = plan_prepare_core(x, n, depth, outer, ctes, err, errn, arm);
    t_prep_yield = prev;
    if (p && !plan_cols_ok(x, p, err, errn)) { plan_free(p); return NULL; }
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
                for (int q = 0; q < k && !(R->ts->columns[c].flags & COLF_HIDDEN); q++)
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
                snprintf(a->col_name, sizeof(a->col_name), "%s", names[u]);
                sv_strlcpy(b2->table_name, sizeof(b2->table_name), R->name);
                snprintf(b2->col_name, sizeof(b2->col_name), "%s", names[u]);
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
                    if (sr->ts->columns[c].flags & COLF_HIDDEN) continue;           // colonna di un indice funzionale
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
                    oc->qualified = p->nsrc > 1 && (e->table_name[0] || plan_joined_copy(p, s, c, NULL, NULL) < 0);
                    if (oc->qualified) snprintf(oc->name, sizeof(oc->name), "%.64s.%.64s", sr->name, col->col_name);
                    else               sv_strlcpy(oc->name, sizeof(oc->name), col->col_name);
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
        func_index_rewrite(&n->select_stmt.where, &b);              // WHERE a + 1 = 5 → colonna dell'indice ((a + 1))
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
                for (k = 0; k < p->nout; k++) if (p->sel[k]->alias[0] && !p->sel[k]->alias_auto && !strcasecmp(p->sel[k]->alias, o->col_name)) break;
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
        else if (e->type == EXPR_COLUMN && p->nsrc > 1 && e->outer == 0 && e->bound > 0) {
            snprintf(oc->name, sizeof(oc->name), "%s.%s", p->src[BOUND_SRC(e->bound)].name, e->col_name);
            oc->qualified = true;
        }
        else if (e->type == EXPR_COLUMN || (e->type == EXPR_FUNC && e->col_name[0]))   // (colonna di USING in un FULL JOIN)
            sv_strlcpy(oc->name, sizeof(oc->name), e->col_name);
        else                                                               ast_expr_format(e, oc->name, sizeof(oc->name));
    }
    p->grouped = has_agg || n->select_stmt.num_group > 0 || n->select_stmt.having;
    p->row_having = !has_agg && !n->select_stmt.num_group && n->select_stmt.having;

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
        if (p->range_col[s] < 0 && (p->probe_col[s] < 0 || p->probe_dyn[s])) find_spatial(p, s, &p->pre_static[s]);
        if (p->range_col[s] < 0 && (p->probe_col[s] < 0 || p->probe_dyn[s])) find_fulltext(p, s, &p->pre_static[s]);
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

// "colonna della sorgente k = colonna di una sorgente precedente", con tipi confrontabili per testo
bool find_hash_cond(ExprVec* conds, int k, Source* src, int* nk_col, int* other_src, int* other_col) {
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

// espressione deterministica sulle sole sorgenti < k (niente funzioni, sottoquery, aggregati, colonne esterne)
static bool hash_expr_ok(const ASTExpr* e, int k) {
    if (!e) return true;
    if (e->nargs) return false;
    switch (e->type) {
    case EXPR_COLUMN: return e->bound > 0 && !e->outer && BOUND_SRC(e->bound) < k;
    case EXPR_INT: case EXPR_FLOAT: case EXPR_STRING: case EXPR_NULL: return true;
    case EXPR_BINARY: case EXPR_UNARY: return hash_expr_ok(e->left, k) && hash_expr_ok(e->right, k);
    default: return false;
    }
}

// "colonna INT/BIGINT della sorgente k = espressione delle sorgenti precedenti" (b.id = a.id + 4000): hash sulla
// colonna, l'espressione si calcola per combinazione (expr_hash). Solo se find_hash_cond non trova nulla
bool find_hash_expr(ExprVec* conds, int k, Source* src, int* nk_col, ASTExpr** oe) {
    for (int i = 0; i < conds->n; i++) {
        ASTExpr* on = conds->v[i];
        if (on->type != EXPR_BINARY || on->op != OP_EQ) continue;
        for (int side = 0; side < 2; side++) {
            ASTExpr* c = side ? on->right : on->left, *o = side ? on->left : on->right;
            if (!c || c->type != EXPR_COLUMN || c->bound <= 0 || c->outer || BOUND_SRC(c->bound) != k) continue;
            DataType t = src[k].ts->columns[BOUND_COL(c->bound)].type;
            if ((t != SV_TYPE_INT && t != SV_TYPE_BIGINT) || !hash_expr_ok(o, k)) continue;
            *nk_col = BOUND_COL(c->bound); *oe = o;
            return true;
        }
    }
    return false;
}
