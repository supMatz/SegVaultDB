// Trigger, stored procedure e funzioni dell'utente: esecuzione dei corpi (BEGIN ... END, variabili, cursori, handler)
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"

// ═════════════════════════════════════════════════════════════════
//  Trigger (basi di dati attive): regole evento-condizione-azione
//  CREATE TRIGGER nome {BEFORE | AFTER} {INSERT | UPDATE [OF colonne] | DELETE} ON tabella
//      [FOR EACH ROW | FOR EACH STATEMENT] [WHEN (condizione)] corpo
//  - FOR EACH ROW: eseguito per ogni riga, con NEW (riga nuova) e OLD (riga precedente)
//  - BEFORE: prima dei controlli dei vincoli; può cambiare la riga con SET NEW.col = ...
//    o rifiutarla con SIGNAL 'messaggio'
//  - AFTER: dopo la modifica; le sue istruzioni possono attivare altri trigger
//  Se un trigger fallisce lo statement che lo ha attivato viene annullato per intero.
// ═════════════════════════════════════════════════════════════════


Tuple* rt_scope_row(void* routine, int s, const TableSchema** ts) {
    TrigScope* sc = routine;
    if (!sc || s < 0 || s > 2) return NULL;
    *ts = sc->src[s].ts;
    return sc->cur[s];
}

static void trig_scope_init(TrigScope* sc, ExecCtx* ctx, TableSchema* ts, Tuple* newt, Tuple* oldt) {
    memset(sc, 0, sizeof(*sc));
    const char* names[2] = { "NEW", "OLD" };
    for (int i = 0; i < 2; i++) {
        sv_strlcpy(sc->src[i].name, sizeof(sc->src[i].name), names[i]);
        sv_strlcpy(sc->src[i].table, sizeof(sc->src[i].table), names[i]);
        sc->src[i].ts = ts;
    }
    sc->cur[0] = newt;
    sc->cur[1] = oldt;
    sc->vts = schema_new(0);                           // variabili: aggiunte da rt_add_var (la lista cresce)
    if (sc->vts) sc->vts->own_columns = 1;
    sc->src[2].ts = sc->vts;
    sc->src[2].name[0] = '\0';                         // non qualificabile: v, non x.v
    sc->b.src = sc->src; sc->b.nsrc = sc->vts ? 3 : 2; sc->b.mode = BIND_ROW; sc->b.x = ctx; sc->b.clause = "the trigger";
    sc->b.rt_scope = true;
    sc->e.src = sc->src; sc->e.nsrc = sc->vts ? 3 : 2; sc->e.cur = sc->cur; sc->e.x = ctx;
}

static void trig_scope_free(TrigScope* sc) {
    if (!sc) return;
    if (sc->vrow) tuple_free(sc->vrow);
    for (int i = 0; i < sc->ncurs; i++) db_result_free(sc->curs[i].res);
    free(sc->curs);
    schema_release(sc->vts);
    free(sc->vts);
    if (sc->last) db_result_free(sc->last);
    sc->vrow = NULL; sc->curs = NULL; sc->vts = NULL; sc->last = NULL;
}

// una variabile in più (parametro o DECLARE); un nome già visto è la stessa variabile
static bool rt_add_var(TrigScope* sc, const char* name, const ColumnDef* d, char* msg, size_t mn) {
    if (!sc->vts) { snprintf(msg, mn, "Out of memory"); return false; }
    if (catalog_get_col_index(sc->vts, name) >= 0) return true;
    if (sc->vts->num_columns >= SV_MAX_COLUMNS) { snprintf(msg, mn, "Too many variables in a routine (max %d)", SV_MAX_COLUMNS); return false; }
    if (d && d->type[0] && !known_type(d->type)) { snprintf(msg, mn, "Unknown type '%.32s' for variable '%.64s'", d->type, name); return false; }
    Column* c = schema_add_column(sc->vts);
    if (!c) { snprintf(msg, mn, "Out of memory"); return false; }
    sv_strlcpy(c->name, sizeof(c->name), name);
    c->type = d && d->type[0] ? parse_type(d->type) : SV_TYPE_TEXT;
    c->size = d ? d->size : 0;
    c->nullable = true;
    if (d) sv_strlcpy(c->sqltype, sizeof(c->sqltype), d->sqltype);
    if (c->type == SV_TYPE_DECIMAL && d) c->decimal_prec = d->has_scale ? d->scale + 1 : d->size > 0 ? 1 : 0;
    return true;
}

// le DECLARE di tutto il corpo (anche dei blocchi annidati), prima di eseguire
static bool rt_collect_vars(TrigScope* sc, TrigStmt** v, int n, char* msg, size_t mn) {
    for (int i = 0; i < n; i++) {
        TrigStmt* t = v[i];
        if (t->kind == TS_DECLARE)
            for (int k = 0; k < t->nnames; k++) if (!rt_add_var(sc, t->names[k], t->vdef, msg, mn)) return false;
        if (!rt_collect_vars(sc, t->then_v, t->nthen, msg, mn) || !rt_collect_vars(sc, t->else_v, t->nelse, msg, mn)) return false;
    }
    return true;
}

// riga dei valori (tutti NULL) dopo aver raccolto le variabili
static bool rt_vars_ready(TrigScope* sc) {
    if (!sc->vts) return false;
    sc->vrow = tuple_create(sc->vts->num_columns > 0 ? sc->vts->num_columns : 1);
    if (!sc->vrow) return false;
    for (int i = 0; i < sc->vrow->num_values; i++) sc->vrow->values[i].is_null = true;
    sc->cur[2] = sc->vrow;
    return true;
}

// valore di una variabile locale (testo NULL = SQL NULL)
bool rt_set_var(TrigScope* sc, const char* name, const EvalVal* v) {
    int ci = sc && sc->vts ? catalog_get_col_index(sc->vts, name) : -1;
    if (ci < 0 || !sc->vrow) return false;
    Column* c = &sc->vts->columns[ci];
    char nb[64];
    const char* tx = v->null ? NULL : ev_s(v);
    if (!v->null && v->is_num && !v->is_int && (c->type == SV_TYPE_INT || c->type == SV_TYPE_BIGINT)) {
        snprintf(nb, sizeof(nb), "%lld", (long long)llround(v->num));   // intero: arrotondato come MySQL
        tx = nb;
    }
    if (c->type == SV_TYPE_BOOL && tx && v->is_num) { snprintf(nb, sizeof(nb), "%d", v->num != 0); tx = nb; }
    column_set_from_text(&sc->vrow->values[ci], c, tx);
    return true;
}


// codice d'errore MySQL dal messaggio (i driver ne usano alcuni: 1062 duplicato, 1146 tabella, ...)
unsigned sv_errcode(const char* m, const char** state) {
    *state = "HY000";
    if (strstr(m, "You must reset your password")) { *state = "HY000"; return 1820; }
    if (strstr(m, "has exceeded the '")) { *state = "42000"; return 1226; }
    if (strstr(m, "'max_user_connections' active")) { *state = "42000"; return 1203; }
    if (strstr(m, "Access denied")) { *state = "42000"; return 1142; }
    if (strstr(m, "Deadlock found")) { *state = "40001"; return 1213; }
    if (strstr(m, "Lock wait timeout")) { *state = "HY000"; return 1205; }
    if (strstr(m, "NOWAIT is set")) { *state = "HY000"; return 3572; }   // (ER_LOCK_NOWAIT)
    if (strstr(m, "Duplicate") || strstr(m, "duplicate") || strstr(m, "UNIQUE")) { *state = "23000"; return 1062; }
    if (strstr(m, "FOREIGN KEY") || strstr(m, "foreign key")) { *state = "23000"; return 1452; }
    if (strstr(m, "cannot be NULL") || strstr(m, "NOT NULL")) { *state = "23000"; return 1048; }
    if (strstr(m, "Unknown column")) { *state = "42S22"; return 1054; }
    if (strstr(m, "Unknown database") || strstr(m, "Database not found") || strstr(m, "database not found")) { *state = "42000"; return 1049; }
    if ((strstr(m, "Table") || strstr(m, "table")) && strstr(m, "not found")) { *state = "42S02"; return 1146; }
    if (strstr(m, "already exists")) { *state = "42S01"; return 1050; }
    if (strstr(m, "Expected") || strstr(m, "Unexpected") || strstr(m, "syntax")) { *state = "42000"; return 1064; }
    return 1105;
}

// destinazione di SET / INTO / FETCH: @x, variabile locale, NEW.colonna
static const char* rt_assign(ExecCtx* ctx, TrigScope* sc, TableSchema* ts, Tuple* newt, const char* name, const EvalVal* v,
                             char* msg, size_t mn) {
    (void)ctx;
    if (name[0] == '@') { uservar_set(name + 1, v); return NULL; }
    if (!strncasecmp(name, "NEW.", 4)) {
        int ci = ts ? catalog_get_col_index(ts, name + 4) : -1;
        if (ci < 0 || !newt) { snprintf(msg, mn, "Cannot set %.64s here", name); return msg; }
        const char* tx = v->null ? NULL : ev_s(v);
        if (tx && check_value(&ts->columns[ci], tx, msg, mn)) return msg;
        column_set_from_text(&newt->values[ci], &ts->columns[ci], tx);
        return NULL;
    }
    if (!rt_set_var(sc, name, v)) { snprintf(msg, mn, "Undeclared variable: %.64s", name); return msg; }
    return NULL;
}

// CREATE / DROP TABLE nel corpo (non ammessi nei trigger e nelle funzioni)
static bool trig_has_ddl(TrigStmt** v, int n) {
    for (int i = 0; i < n; i++) {
        if (v[i]->kind == TS_SQL && v[i]->sql && (v[i]->sql->type == NODE_CREATE_TABLE || v[i]->sql->type == NODE_DROP_TABLE)) return true;
        if (trig_has_ddl(v[i]->then_v, v[i]->nthen) || trig_has_ddl(v[i]->else_v, v[i]->nelse)) return true;
    }
    return false;
}

static bool trig_has_set(TrigStmt** v, int n) {
    for (int i = 0; i < n; i++) {
        if (v[i]->kind == TS_SET) return true;
        if (v[i]->kind == TS_ASSIGN)
            for (int k = 0; k < v[i]->nnames; k++) if (!strncasecmp(v[i]->names[k], "NEW.", 4)) return true;
        if (trig_has_set(v[i]->then_v, v[i]->nthen) || trig_has_set(v[i]->else_v, v[i]->nelse)) return true;
    }
    return false;
}

// controlla le espressioni del corpo (WHEN, SET, IF, cicli, RETURN, ...) contro NEW / OLD / variabili
static const char* trig_bind_all(TrigScope* sc, TableSchema* ts, TrigStmt** v, int n, char* msg, size_t mn) {
    for (int i = 0; i < n; i++) {
        TrigStmt* t = v[i];
        sc->b.err[0] = '\0';
        switch (t->kind) {
            case TS_SET:
                if (catalog_get_col_index(ts, t->col) < 0) { snprintf(msg, mn, "Unknown column 'NEW.%.64s'", t->col); return msg; }
                bind_expr(t->expr, &sc->b);
                break;
            case TS_ASSIGN:
                for (int k = 0; k < t->nnames; k++) {
                    const char* nm = t->names[k];
                    if (nm[0] != '@' && strncasecmp(nm, "NEW.", 4) && catalog_get_col_index(sc->vts, nm) < 0) {
                        snprintf(msg, mn, "Undeclared variable: %.64s", nm);
                        return msg;
                    }
                    if (!strncasecmp(nm, "NEW.", 4) && catalog_get_col_index(ts, nm + 4) < 0) { snprintf(msg, mn, "Unknown column '%.64s'", nm); return msg; }
                    bind_expr(t->exprs[k], &sc->b);
                }
                break;
            case TS_FETCH:
                for (int k = 0; k < t->nnames; k++)
                    if (t->names[k][0] != '@' && strncasecmp(t->names[k], "NEW.", 4) && catalog_get_col_index(sc->vts, t->names[k]) < 0) {
                        snprintf(msg, mn, "Undeclared variable: %.64s", t->names[k]);
                        return msg;
                    }
                break;
            case TS_SIGNAL: case TS_RETURN: case TS_DECLARE:
                bind_expr(t->expr, &sc->b);
                break;
            case TS_IF: case TS_WHILE: case TS_REPEAT:
                bind_expr(t->cond, &sc->b);
                break;
            default: break;
        }
        if (sc->b.err[0]) { snprintf(msg, mn, "%.250s", sc->b.err); return msg; }
        if (t->kind == TS_RETURN && !sc->is_function) { snprintf(msg, mn, "RETURN is only allowed in a FUNCTION"); return msg; }
        if (trig_bind_all(sc, ts, t->then_v, t->nthen, msg, mn)) return msg;
        if (trig_bind_all(sc, ts, t->else_v, t->nelse, msg, mn)) return msg;
    }
    return NULL;
}

static RtCursor* rt_cursor(TrigScope* sc, const char* name) {
    for (int i = 0; i < sc->ncurs; i++) if (!strcasecmp(sc->curs[i].name, name)) return &sc->curs[i];
    return NULL;
}

// handler per l'errore (o la condizione NOT FOUND), dal più interno; -1 se nessuno
static int rt_find_handler(TrigScope* sc, const char* err) {
    bool nf = strstr(err, RT_NOT_FOUND) != NULL;
    for (int i = sc->nh - 1; i >= 0; i--) {
        TrigStmt* h = sc->hs[i].h;
        for (int k = 0; k < h->nconds; k++) {
            const char* c = h->conds[k];
            if (!strcmp(c, "NOTFOUND") ? nf : !strcmp(c, "SQLWARNING") ? false : !nf) return i;
        }
    }
    return -1;
}


// GET DIAGNOSTICS: l'area dei messaggi è l'errore che l'handler sta trattando (una sola condizione)
static const char* rt_diag(ExecCtx* ctx, TrigScope* sc, TableSchema* ts, Tuple* newt, TrigStmt* t, char* msg, size_t mn) {
    const char* err = sc->last_err;
    if (t->cond) {
        EvalVal n;
        eval_expr(t->cond, &sc->e, &n);
        if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
        if (!err[0] || n.null || ev_as_num(&n) != 1) { sv_strlcpy(msg, mn, "Invalid condition number"); return msg; }
    }
    for (int k = 0; k < t->nnames; k++) {
        const char* it = t->conds[k];
        const char* state;
        unsigned code = sv_errcode(err, &state);
        if (strstr(err, RT_NOT_FOUND)) { code = 1329; state = "02000"; }
        EvalVal v;
        if (!strcmp(it, "NUMBER")) ev_int(&v, err[0] ? 1 : 0);
        else if (!strcmp(it, "ROW_COUNT")) ev_int(&v, sc->affected);   // shortcut: righe toccate dalla routine finora, non solo dall'ultima istruzione
        else if (!strcmp(it, "MESSAGE_TEXT")) ev_text(&v, err, strlen(err));
        else if (!strcmp(it, "MYSQL_ERRNO")) ev_int(&v, code);
        else ev_text(&v, state, strlen(state));
        const char* f = rt_assign(ctx, sc, ts, newt, t->names[k], &v, msg, mn);
        if (f) return f;
    }
    return NULL;
}

static const char* trig_run(ExecCtx* ctx, TrigScope* sc, TableSchema* ts, TrigStmt** v, int n, Tuple* newt,
                            char* msg, size_t mn);

// esito di un'istruzione SQL del corpo: errore, ultima SELECT come risultato di CALL, righe toccate
static const char* rt_result(ExecCtx* ctx, TrigScope* sc, QueryResult* r, bool is_select, char* msg, size_t mn) {
    if (!r || !r->success) {
        snprintf(msg, mn, "%.280s", r ? r->error : "statement failed");
        db_result_free(r);
        return msg;
    }
    if (sc->is_function && r->num_cols > 0) {
        db_result_free(r);
        snprintf(msg, mn, "Not allowed to return a result set from a function (use SELECT ... INTO)");
        return msg;
    }
    if (sc->proc) {
        if (!is_select) sc->affected += r->rows_affected;
        if (r->num_cols > 0) {                       // il risultato di CALL è l'ultima SELECT
            if (sc->last) db_result_free(sc->last);
            sc->last = r;
            r = NULL;
        }
    }
    db_result_free(r);
    if (ctx->rt_notfound) { ctx->rt_notfound = false; sv_strlcpy(msg, mn, RT_NOT_FOUND); return msg; }
    return NULL;
}

// un'istruzione
static const char* rt_exec(ExecCtx* ctx, TrigScope* sc, TableSchema* ts, TrigStmt* t, Tuple* newt, char* msg, size_t mn) {
    sc->e.err[0] = '\0';
    switch (t->kind) {
        case TS_NOOP: case TS_CURSOR: case TS_HANDLER: return NULL;   // registrati da trig_run
        case TS_SQL: {
            // INSERT / UPDATE / DELETE su altro.t: l'istruzione gira nel database dei suoi nomi (come exec_one in db_api)
            int prev_db = -2;
            bool switched = false;
            if (t->sql->qual_db[0] && strcasecmp(t->sql->qual_db, "information_schema")) {
                int q = -1;
                for (int i = 0; i < ctx->catalog->num_databases; i++)
                    if (!strcasecmp(ctx->catalog->databases[i].name, t->sql->qual_db)) q = i;
                if (q < 0) { snprintf(msg, mn, "Unknown database '%s'", t->sql->qual_db); return msg; }
                Database* cur = catalog_current_db(ctx->catalog);
                if (!cur || q != (int)(cur - ctx->catalog->databases)) {
                    if (t->sql->qual_mixed) {
                        snprintf(msg, mn, "Tables of different databases in one statement are not supported yet: qualify every table with '%s.'",
                                 t->sql->qual_db);
                        return msg;
                    }
                    prev_db = catalog_get_thread_db();
                    catalog_set_thread_db(q);
                    switched = true;
                }
            }
            if (sc->proc && ctx->auth_hook && !ctx->auth_hook(t->sql, msg, mn)) { if (switched) catalog_set_thread_db(prev_db); return msg; }
            ctx->rt_notfound = false;
            int ty = t->sql->type;
            bool tx = ty == NODE_BEGIN || ty == NODE_COMMIT || ty == NODE_ROLLBACK || ty == NODE_SAVEPOINT || ty == NODE_ROLLBACK_TO;
            if (tx && (sc->is_function || !sc->proc)) {
                if (switched) catalog_set_thread_db(prev_db);
                sv_strlcpy(msg, mn, "Explicit or implicit commit is not allowed in stored function or trigger.");
                return msg;
            }
            QueryResult* r = tx && ctx->tx_hook ? ctx->tx_hook(t->sql) : executor_run(ctx, t->sql);
            if (switched) catalog_set_thread_db(prev_db);
            return rt_result(ctx, sc, r, t->sql->type == NODE_SELECT, msg, mn);
        }
        case TS_DYN: {
            if (sc->is_function || !sc->proc) { sv_strlcpy(msg, mn, "Dynamic SQL is not allowed in stored function or trigger"); return msg; }
            if (!ctx->dyn_hook) { sv_strlcpy(msg, mn, "Dynamic SQL is not available here"); return msg; }
            ctx->rt_notfound = false;
            QueryResult* r = ctx->dyn_hook(ctx, t->expr->str_val);
            return rt_result(ctx, sc, r, r && r->num_cols > 0, msg, mn);
        }
        case TS_DIAG: return rt_diag(ctx, sc, ts, newt, t, msg, mn);
        case TS_SET: {
            int ci = catalog_get_col_index(ts, t->col);
            if (ci < 0 || !newt) { snprintf(msg, mn, "Cannot set NEW.%.64s here", t->col); return msg; }
            EvalVal v2;
            eval_expr(t->expr, &sc->e, &v2);
            if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
            const char* tx = v2.null ? NULL : ev_s(&v2);     // v2 vive fino a value_set_from_text (che copia)
            if (tx && check_value(&ts->columns[ci], tx, msg, mn)) return msg;
            column_set_from_text(&newt->values[ci], &ts->columns[ci], tx);
            return NULL;
        }
        case TS_ASSIGN:
            for (int k = 0; k < t->nnames; k++) {
                EvalVal v2;
                eval_expr(t->exprs[k], &sc->e, &v2);
                if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
                const char* f = rt_assign(ctx, sc, ts, newt, t->names[k], &v2, msg, mn);
                if (f) return f;
            }
            return NULL;
        case TS_DECLARE: {
            EvalVal v2;
            if (t->expr) eval_expr(t->expr, &sc->e, &v2);
            else ev_null(&v2);
            if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
            for (int k = 0; k < t->nnames; k++) rt_set_var(sc, t->names[k], &v2);
            return NULL;
        }
        case TS_SIGNAL: {
            if (!t->expr) {                                    // RESIGNAL
                snprintf(msg, mn, "%.280s", sc->last_err[0] ? sc->last_err : "RESIGNAL outside of a handler");
                return msg;
            }
            EvalVal v2;
            eval_expr(t->expr, &sc->e, &v2);
            snprintf(msg, mn, "%.280s", v2.null ? "Error raised by a trigger" : ev_s(&v2));
            return msg;
        }
        case TS_RETURN: {
            EvalVal v2;
            eval_expr(t->expr, &sc->e, &v2);
            if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
            ev_copy(&sc->ret, &v2);
            if (!sc->ret.null && !sc->ret.is_num && sc->ret.str && sc->ret.str != sc->ret.buf) {   // testo che non vive oltre: copia
                size_t l = strlen(sc->ret.str);
                if (l > EV_STR_MAX) l = EV_STR_MAX;
                char tmp[EV_STR_MAX + 1];
                memcpy(tmp, sc->ret.str, l); tmp[l] = '\0';
                ev_text(&sc->ret, tmp, l);
            }
            sc->has_ret = true;
            sc->ctl = CTL_RETURN;
            return NULL;
        }
        case TS_IF: {
            bool c = eval_cond(t->cond, &sc->e);
            if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
            return c ? trig_run(ctx, sc, ts, t->then_v, t->nthen, newt, msg, mn)
                     : trig_run(ctx, sc, ts, t->else_v, t->nelse, newt, msg, mn);
        }
        case TS_BLOCK: {
            sc->level++;
            int my = sc->level;
            const char* f = trig_run(ctx, sc, ts, t->then_v, t->nthen, newt, msg, mn);
            sc->level--;
            if (f) return f;
            if (sc->ctl == CTL_LEAVE && t->label[0] && !strcasecmp(sc->ctl_label, t->label)) sc->ctl = CTL_NONE;
            if (sc->ctl == CTL_EXIT && sc->exit_level == my) sc->ctl = CTL_NONE;
            return NULL;
        }
        case TS_WHILE: case TS_REPEAT: case TS_LOOP: {
            for (long long iter = 0;; iter++) {
                if ((iter & 255) == 0 && sv_scan_cancelled()) { snprintf(msg, mn, "Query cancelled"); return msg; }
                if (t->kind == TS_WHILE) {
                    bool c = eval_cond(t->cond, &sc->e);
                    if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
                    if (!c) break;
                }
                const char* f = trig_run(ctx, sc, ts, t->then_v, t->nthen, newt, msg, mn);
                if (f) return f;
                if (sc->ctl == CTL_ITERATE && !strcasecmp(sc->ctl_label, t->label)) { sc->ctl = CTL_NONE; continue; }
                if (sc->ctl == CTL_LEAVE && !strcasecmp(sc->ctl_label, t->label)) { sc->ctl = CTL_NONE; break; }
                if (sc->ctl) break;                            // RETURN, uscita verso un'etichetta esterna
                if (t->kind == TS_REPEAT) {
                    bool c = eval_cond(t->cond, &sc->e);
                    if (sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); return msg; }
                    if (c) break;
                }
            }
            return NULL;
        }
        case TS_LEAVE: case TS_ITERATE:
            sc->ctl = t->kind == TS_LEAVE ? CTL_LEAVE : CTL_ITERATE;
            sv_strlcpy(sc->ctl_label, sizeof(sc->ctl_label), t->label);
            return NULL;
        case TS_OPEN: {
            RtCursor* c = rt_cursor(sc, t->label);
            if (!c) { snprintf(msg, mn, "Undefined CURSOR: %.64s", t->label); return msg; }
            if (c->open) { snprintf(msg, mn, "Cursor is already open: %.64s", t->label); return msg; }
            if (sc->proc && ctx->auth_hook && !ctx->auth_hook(c->sql, msg, mn)) return msg;
            QueryResult* r = executor_run(ctx, c->sql);
            if (!r || !r->success) { snprintf(msg, mn, "%.280s", r ? r->error : "statement failed"); db_result_free(r); return msg; }
            c->res = r; c->pos = 0; c->open = true;
            return NULL;
        }
        case TS_FETCH: {
            RtCursor* c = rt_cursor(sc, t->label);
            if (!c) { snprintf(msg, mn, "Undefined CURSOR: %.64s", t->label); return msg; }
            if (!c->open) { snprintf(msg, mn, "Cursor is not open: %.64s", t->label); return msg; }
            if (t->nnames != c->res->num_cols) { snprintf(msg, mn, "Incorrect number of FETCH variables"); return msg; }
            if (c->pos >= c->res->num_rows) { sv_strlcpy(msg, mn, RT_NOT_FOUND); return msg; }
            for (int k = 0; k < t->nnames; k++) {
                const Cell* cell = &c->res->rows[c->pos].cells[k];
                EvalVal v2;
                if (cell->is_null) ev_null(&v2);
                else { v2.null = false; v2.is_num = v2.is_int = false; v2.ci = false; v2.is_dec = false; v2.is_unsigned = false; v2.str = cell->value ? cell->value : ""; }
                const char* f = rt_assign(ctx, sc, ts, newt, t->names[k], &v2, msg, mn);
                if (f) return f;
            }
            c->pos++;
            return NULL;
        }
        case TS_CLOSE: {
            RtCursor* c = rt_cursor(sc, t->label);
            if (!c) { snprintf(msg, mn, "Undefined CURSOR: %.64s", t->label); return msg; }
            if (!c->open) { snprintf(msg, mn, "Cursor is not open: %.64s", t->label); return msg; }
            db_result_free(c->res);
            c->res = NULL; c->open = false;
            return NULL;
        }
    }
    return NULL;
}

// esegue una lista di istruzioni: dichiarazioni di cursori e handler, errori passati agli handler,
// LEAVE / ITERATE / RETURN propagati con sc->ctl
static const char* trig_run(ExecCtx* ctx, TrigScope* sc, TableSchema* ts, TrigStmt** v, int n, Tuple* newt,
                            char* msg, size_t mn) {
    int hs_base = sc->nh;
    const char* fail = NULL;
    for (int i = 0; i < n && !fail; i++) {
        TrigStmt* t = v[i];
        if (t->kind == TS_HANDLER) {
            if (sc->nh >= RT_MAX_HANDLERS) { snprintf(msg, mn, "Too many handlers"); fail = msg; break; }
            sc->hs[sc->nh].h = t;
            sc->hs[sc->nh].level = sc->level;
            sc->nh++;
            continue;
        }
        if (t->kind == TS_CURSOR) {
            RtCursor* c = rt_cursor(sc, t->label);
            if (!c) {
                RtCursor* nc = sv_realloc(sc->curs, sizeof(RtCursor) * (size_t)(sc->ncurs + 1));
                if (!nc) { snprintf(msg, mn, "Out of memory"); fail = msg; break; }
                sc->curs = nc;
                c = &sc->curs[sc->ncurs++];
                memset(c, 0, sizeof(*c));
                sv_strlcpy(c->name, sizeof(c->name), t->label);
            }
            c->sql = t->sql;
            continue;
        }
        const char* f = rt_exec(ctx, sc, ts, t, newt, msg, mn);
        if (f) {
            int h = rt_find_handler(sc, f);
            if (h < 0) { fail = f; break; }
            RtHandler hd = sc->hs[h];
            char saved[300];
            sv_strlcpy(saved, sizeof(saved), sc->last_err);
            snprintf(sc->last_err, sizeof(sc->last_err), "%.290s", f);
            int nh_save = sc->nh;
            sc->nh = h;                                        // dentro l'handler valgono solo quelli più esterni
            const char* f2 = trig_run(ctx, sc, ts, hd.h->then_v, hd.h->nthen, newt, msg, mn);
            sc->nh = nh_save;
            sv_strlcpy(sc->last_err, sizeof(sc->last_err), saved);
            if (f2) { fail = f2; break; }
            if (hd.h->exit_handler && !sc->ctl) { sc->ctl = CTL_EXIT; sc->exit_level = hd.level; }
        }
        if (sc->ctl) break;
    }
    sc->nh = hs_base;
    return fail;
}

// esegue i trigger della tabella per l'evento; NULL se tutto va bene, altrimenti il messaggio
const char* fire_triggers(ExecCtx* ctx, Database* db, TableSchema* ts, const char* event, bool before, bool row,
                                 Tuple* oldt, Tuple* newt, const int* set_ci, int nset, char* msg, size_t mn) {
    if (!db || !db->num_triggers || executor_no_triggers()) return NULL;
    for (int i = 0; i < db->num_triggers; i++) {
        TriggerSchema* tg = &db->triggers[i];
        if (tg->before != before || strcasecmp(tg->table_name, ts->name) || strcasecmp(tg->event, event)) continue;
        TokenList* tk = lexer_tokenize(tg->body);
        TrigProgram* prog = tk ? parser_parse_trigger(tk) : NULL;
        if (!prog || !prog->success) {
            snprintf(msg, mn, "Trigger '%.64s' cannot be read: %.180s", tg->name, prog ? prog->error : "out of memory");
            trig_program_free(prog);
            lexer_free(tk);
            return msg;
        }
        bool skip = prog->for_each_row != row;
        if (!skip && prog->n_of > 0 && set_ci) {                  // UPDATE OF colonne
            skip = true;
            for (int k = 0; k < prog->n_of && skip; k++)
                for (int j = 0; j < nset; j++)
                    if (!strcasecmp(ts->columns[set_ci[j]].name, prog->of_cols[k])) skip = false;
        }
        const char* fail = NULL;
        if (!skip) {
            if (ctx->trig_depth >= MAX_TRIGGER_DEPTH) fail = "Triggers are nested too deeply (a trigger keeps activating itself?)";
            TrigScope* sc = fail ? NULL : sv_malloc(sizeof(TrigScope));
            if (!fail && !sc) fail = "Out of memory";
            if (sc) {
                trig_scope_init(sc, ctx, ts, row ? newt : NULL, row ? oldt : NULL);
                if (!rt_collect_vars(sc, prog->v, prog->n, msg, mn)) fail = msg;
                else if (!rt_vars_ready(sc)) fail = "Out of memory";
                bool go = !fail;
                if (prog->when) {
                    bind_expr(prog->when, &sc->b);
                    if (sc->b.err[0]) { snprintf(msg, mn, "%.250s", sc->b.err); fail = msg; }
                    else go = eval_cond(prog->when, &sc->e);
                    if (!fail && sc->e.err[0]) { snprintf(msg, mn, "%.250s", sc->e.err); fail = msg; }
                }
                if (!fail && go) fail = trig_bind_all(sc, ts, prog->v, prog->n, msg, mn);
                if (!fail && go) {
                    struct BindCtx* sb = ctx->trig_bind;
                    struct EvalCtx* se = ctx->trig_eval;
                    void* sr = ctx->routine;
                    ctx->trig_bind = &sc->b;
                    ctx->trig_eval = &sc->e;
                    ctx->routine = sc;
                    ctx->trig_depth++;
                    fail = trig_run(ctx, sc, ts, prog->v, prog->n, before ? newt : NULL, msg, mn);
                    ctx->trig_depth--;
                    ctx->trig_bind = sb;
                    ctx->trig_eval = se;
                    ctx->routine = sr;
                }
                trig_scope_free(sc);
                free(sc);
            }
        }
        trig_program_free(prog);
        lexer_free(tk);
        if (fail) {
            if (!strncmp(fail, "Trigger '", 9)) { if (fail != msg) sv_strlcpy(msg, mn, fail); return msg; }   // dal trigger più interno
            char inner[300];
            sv_strlcpy(inner, sizeof(inner), fail);
            snprintf(msg, mn, "Trigger '%.64s': %.220s", tg->name, inner);
            return msg;
        }
        // la tabella può essere cambiata (indirizzo) solo con DDL, non ammessi nei trigger
    }
    return NULL;
}

QueryResult* exec_create_trigger(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    char msg[300];
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->create_trigger.table_name);
    if (!ts) { snprintf(msg, sizeof(msg), "Table '%.64s' not found (triggers are defined on tables)", n->create_trigger.table_name); return result_error_msg(msg); }
    for (int i = 0; i < db->num_triggers; i++)
        if (!strcasecmp(db->triggers[i].name, n->create_trigger.name)) {
            snprintf(msg, sizeof(msg), "Trigger '%.64s' already exists", n->create_trigger.name);
            return result_error_msg(msg);
        }
    TokenList* tk = lexer_tokenize(n->create_trigger.body);
    TrigProgram* prog = tk ? parser_parse_trigger(tk) : NULL;
    const char* fail = NULL;
    if (!prog || !prog->success) { snprintf(msg, sizeof(msg), "Invalid trigger: %.250s", prog ? prog->error : "out of memory"); fail = msg; }
    if (!fail && trig_has_ddl(prog->v, prog->n)) fail = "A trigger cannot create or drop tables";
    if (!fail && trig_has_set(prog->v, prog->n) && (!n->create_trigger.before || !prog->for_each_row))
        fail = "SET NEW.column is only allowed in BEFORE ... FOR EACH ROW triggers";
    if (!fail && trig_has_set(prog->v, prog->n) && !strcasecmp(n->create_trigger.event, "DELETE"))
        fail = "A DELETE trigger has no NEW row to change";
    for (int k = 0; !fail && prog && k < prog->n_of; k++)
        if (catalog_get_col_index(ts, prog->of_cols[k]) < 0) { snprintf(msg, sizeof(msg), "Unknown column '%.64s' after OF", prog->of_cols[k]); fail = msg; }
    if (!fail) {
        TrigScope* sc = sv_malloc(sizeof(TrigScope));
        if (!sc) fail = "Out of memory";
        else {
            trig_scope_init(sc, ctx, ts, NULL, NULL);
            if (!rt_collect_vars(sc, prog->v, prog->n, msg, sizeof(msg))) fail = msg;
            if (!fail && prog->when) { bind_expr(prog->when, &sc->b); if (sc->b.err[0]) { snprintf(msg, sizeof(msg), "%.250s", sc->b.err); fail = msg; } }
            if (!fail) fail = trig_bind_all(sc, ts, prog->v, prog->n, msg, sizeof(msg));
            trig_scope_free(sc);
            free(sc);
        }
    }
    trig_program_free(prog);
    lexer_free(tk);
    if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    if (!sv_name_ok(n->create_trigger.name)) return bad_name_error("trigger");
    TriggerSchema* tg = catalog_new_trigger(db);            // lista dinamica (P1.11: prima 64 al massimo)
    if (!tg) return result_error_msg("Out of memory");
    sv_strlcpy(tg->name, sizeof(tg->name), n->create_trigger.name);
    sv_strlcpy(tg->table_name, sizeof(tg->table_name), ts->name);
    tg->before = n->create_trigger.before;
    sv_strlcpy(tg->event, sizeof(tg->event), n->create_trigger.event);
    sv_strlcpy(tg->body, sizeof(tg->body), n->create_trigger.body);
    return result_ok_msg(0);
}

// ═════════════════════════════════════════════════════════════════
//  Stored procedure e funzioni (come MySQL):
//    CREATE PROCEDURE nome([IN | OUT | INOUT] p tipo, ...) corpo        CALL nome(valori, @out, ...)
//    CREATE FUNCTION nome(p tipo, ...) RETURNS tipo [DETERMINISTIC ...] corpo     SELECT nome(x)
//  Il corpo è un'istruzione o BEGIN ... END con variabili, cicli, cursori e handler (vedi parser.h).
//  I parametri e le DECLARE sono variabili tipizzate; il risultato di CALL è quello dell'ultima SELECT.
// ═════════════════════════════════════════════════════════════════

static TableSchema g_no_table;                 // NEW / OLD di una routine: nessuna colonna

static RoutineSchema* find_routine(Database* db, const char* name, bool is_function) {
    for (int i = 0; db && i < db->num_routines; i++)
        if (db->routines[i].is_function == is_function && !strcasecmp(db->routines[i].name, name)) return &db->routines[i];
    return NULL;
}

RoutineSchema* find_procedure(Database* db, const char* name) { return find_routine(db, name, false); }

static bool trig_has_return(TrigStmt** v, int n) {
    for (int i = 0; i < n; i++)
        if (v[i]->kind == TS_RETURN || trig_has_return(v[i]->then_v, v[i]->nthen) || trig_has_return(v[i]->else_v, v[i]->nelse)) return true;
    return false;
}

static RoutineDef* routine_parse(const RoutineSchema* rt, TokenList** tk_out, char* msg, size_t mn) {
    TokenList* tk = lexer_tokenize(rt->body);
    if (!tk) { snprintf(msg, mn, "Out of memory"); return NULL; }
    RoutineDef* d = parser_parse_routine(tk, rt->is_function);
    if (!d || !d->success) {
        snprintf(msg, mn, "%s '%.64s' cannot be read: %.180s", rt->is_function ? "Function" : "Procedure", rt->name, d ? d->error : "out of memory");
        routine_def_free(d);
        lexer_free(tk);
        return NULL;
    }
    *tk_out = tk;
    return d;
}

// prepara l'ambiente (parametri con i valori, DECLARE) ed esegue il corpo. Ritorna NULL o l'errore;
// sc resta da leggere (OUT, risultato, RETURN) e da liberare con trig_scope_free
static const char* routine_run(ExecCtx* ctx, const RoutineSchema* rt, RoutineDef* d, const EvalVal* argv, TrigScope* sc,
                               char* msg, size_t mn) {
    trig_scope_init(sc, ctx, &g_no_table, NULL, NULL);       // sempre: chi chiama libera sc
    if (ctx->trig_depth >= MAX_TRIGGER_DEPTH)
        return rt->is_function ? "Functions are nested too deeply (a function keeps calling itself?)"
                               : "Procedures are nested too deeply (a procedure keeps calling itself?)";
    sc->proc = true;
    sc->is_function = rt->is_function;
    sc->b.clause = rt->is_function ? "the function" : "the procedure";
    for (int k = 0; k < d->nparams; k++) if (!rt_add_var(sc, d->params[k].name, &d->params[k].def, msg, mn)) return msg;
    if (!rt_collect_vars(sc, d->prog->v, d->prog->n, msg, mn)) return msg;
    if (!rt_vars_ready(sc)) return "Out of memory";
    for (int k = 0; k < d->nparams; k++)
        if (d->params[k].mode != PARAM_OUT) rt_set_var(sc, d->params[k].name, &argv[k]);
    const char* fail = trig_bind_all(sc, &g_no_table, d->prog->v, d->prog->n, msg, mn);
    if (fail) return fail;
    struct BindCtx* sb = ctx->trig_bind;
    struct EvalCtx* se = ctx->trig_eval;
    void* sr = ctx->routine;
    ctx->trig_bind = &sc->b;
    ctx->trig_eval = &sc->e;
    ctx->routine = sc;
    ctx->trig_depth++;
    fail = trig_run(ctx, sc, &g_no_table, d->prog->v, d->prog->n, NULL, msg, mn);
    ctx->trig_depth--;
    ctx->trig_bind = sb;
    ctx->trig_eval = se;
    ctx->routine = sr;
    if (!fail && rt->is_function && !sc->has_ret) { snprintf(msg, mn, "No RETURN found in function"); fail = msg; }
    if (!fail && sc->ctl == CTL_LEAVE && sc->ctl_label[0]) {}   // LEAVE dell'etichetta del corpo
    return fail;
}

// tabelle TEMPORARY create dentro le routine: eliminate alla fine della CALL più esterna
static _Thread_local char (*g_rt_temps)[2][SV_MAX_NAME_LEN];
static _Thread_local int g_rt_ntemps;


static void rt_temps_cleanup(ExecCtx* ctx) {
    if (!g_rt_ntemps) return;
    ASTNode* dn = sv_calloc(1, sizeof(ASTNode));
    int saved = ctx->catalog->current_db;
    for (int i = 0; dn && i < g_rt_ntemps; i++) {
        for (int d = 0; d < ctx->catalog->num_databases; d++)
            if (!strcasecmp(ctx->catalog->databases[d].name, g_rt_temps[i][0])) { ctx->catalog->current_db = d; break; }
        if (!catalog_get_table(ctx->catalog, g_rt_temps[i][0], g_rt_temps[i][1])) continue;
        memset(dn, 0, sizeof(*dn));
        dn->type = NODE_DROP_TABLE;
        sv_strlcpy(dn->drop_table.table_name, sizeof(dn->drop_table.table_name), g_rt_temps[i][1]);
        db_result_free(exec_drop_table(ctx, dn));
    }
    ctx->catalog->current_db = saved;
    free(dn);
    free(g_rt_temps);
    g_rt_temps = NULL;
    g_rt_ntemps = 0;
}

void rt_temp_created(const char* db, const char* table) {
    char (*nt)[2][SV_MAX_NAME_LEN] = sv_realloc(g_rt_temps, sizeof(*g_rt_temps) * (size_t)(g_rt_ntemps + 1));
    if (!nt) return;
    g_rt_temps = nt;
    sv_strlcpy(g_rt_temps[g_rt_ntemps][0], SV_MAX_NAME_LEN, db);
    sv_strlcpy(g_rt_temps[g_rt_ntemps][1], SV_MAX_NAME_LEN, table);
    g_rt_ntemps++;
}

bool rt_is_temp(const char* db, const char* table) {
    for (int i = 0; i < g_rt_ntemps; i++)
        if (!strcasecmp(g_rt_temps[i][0], db) && !strcasecmp(g_rt_temps[i][1], table)) return true;
    return false;
}

QueryResult* exec_create_procedure(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    bool is_function = n->create_trigger.before;
    const char* what = is_function ? "Function" : "Procedure";
    char msg[300];
    if (find_routine(db, n->create_trigger.name, is_function)) {
        if (n->if_exists) return result_ok_msg(0);
        snprintf(msg, sizeof(msg), "%s '%.64s' already exists", what, n->create_trigger.name);
        return result_error_msg(msg);
    }
    RoutineSchema tmp;
    memset(&tmp, 0, sizeof(tmp));
    sv_strlcpy(tmp.name, sizeof(tmp.name), n->create_trigger.name);
    tmp.is_function = is_function;
    sv_strlcpy(tmp.body, sizeof(tmp.body), n->create_trigger.body);
    TokenList* tk = NULL;
    RoutineDef* d = routine_parse(&tmp, &tk, msg, sizeof(msg));
    if (!d) return result_error_msg(msg);
    const char* fail = NULL;
    if (is_function && !trig_has_return(d->prog->v, d->prog->n)) fail = "No RETURN found in function";
    if (!fail && is_function && trig_has_ddl(d->prog->v, d->prog->n)) fail = "A function cannot create or drop tables";
    if (!fail && is_function && !known_type(d->ret.type)) { snprintf(msg, sizeof(msg), "Unknown type '%.32s' after RETURNS", d->ret.type); fail = msg; }
    for (int k = 0; !fail && k < d->nparams; k++)
        if (!known_type(d->params[k].def.type)) { snprintf(msg, sizeof(msg), "Unknown type '%.32s' for parameter '%.64s'", d->params[k].def.type, d->params[k].name); fail = msg; }
    if (!fail) {                                         // variabili e dichiarazioni coerenti
        TrigScope* sc = sv_malloc(sizeof(TrigScope));
        if (!sc) fail = "Out of memory";
        else {
            trig_scope_init(sc, ctx, &g_no_table, NULL, NULL);
            for (int k = 0; !fail && k < d->nparams; k++) if (!rt_add_var(sc, d->params[k].name, &d->params[k].def, msg, sizeof(msg))) fail = msg;
            if (!fail && !rt_collect_vars(sc, d->prog->v, d->prog->n, msg, sizeof(msg))) fail = msg;
            trig_scope_free(sc);
            free(sc);
        }
    }
    char rtype[64] = "";
    if (is_function) sv_strlcpy(rtype, sizeof(rtype), d->ret.sqltype[0] ? d->ret.sqltype : d->ret.type);
    routine_def_free(d);
    lexer_free(tk);
    if (fail) {
        if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail);
        char full[400];
        snprintf(full, sizeof(full), "Invalid %s: %.300s", is_function ? "function" : "procedure", msg);
        return result_error_msg(full);
    }
    if (!sv_name_ok(tmp.name)) return bad_name_error(is_function ? "function" : "procedure");
    RoutineSchema* rt = catalog_new_routine(db);            // lista dinamica (P1.11: prima 64 al massimo)
    if (!rt) return result_error_msg("Out of memory");
    *rt = tmp;
    sv_strlcpy(rt->return_type, sizeof(rt->return_type), rtype);
    return result_ok_msg(0);
}

QueryResult* exec_drop_procedure(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    bool is_function = n->drop_trigger.is_function;
    RoutineSchema* rt = find_routine(db, n->drop_trigger.name, is_function);
    char msg[200];
    if (!rt) { snprintf(msg, sizeof(msg), "%s '%.64s' not found", is_function ? "Function" : "Procedure", n->drop_trigger.name); return result_error_msg(msg); }
    int i = (int)(rt - db->routines);
    memmove(&db->routines[i], &db->routines[i + 1], sizeof(RoutineSchema) * (size_t)(db->num_routines - i - 1));
    db->num_routines--;
    return result_ok_msg(0);
}

// valore di un parametro / variabile della routine terminata
static void rt_var_value(TrigScope* sc, const char* name, EvalVal* out) {
    int ci = catalog_get_col_index(sc->vts, name);
    if (ci < 0 || !sc->vrow) { ev_null(out); return; }
    ev_from_col(out, &sc->vrow->values[ci], &sc->vts->columns[ci]);
}

QueryResult* exec_call(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    char msg[400], inner[300];
    RoutineSchema* rt = find_procedure(db, n->call.name);
    RoutineSchema* ev_rt = NULL;                          // P4.1: CALL `\x1enome` = il corpo dell'evento (pianificatore)
    if (!rt && n->call.name[0] == '\x1e') {
        const EventSchema* ev = NULL;
        for (int i = 0; i < db->num_events && !ev; i++) if (!strcasecmp(db->events[i].name, n->call.name + 1)) ev = &db->events[i];
        if (!ev) { snprintf(msg, sizeof(msg), "Unknown event '%.64s'", n->call.name + 1); return result_error_msg(msg); }
        if (!(ev_rt = sv_calloc(1, sizeof(RoutineSchema)))) return result_error_msg("Out of memory");
        snprintf(ev_rt->name, sizeof(ev_rt->name), "%s", ev->name);
        memcpy(ev_rt->body, "() ", 3);                    // (il corpo è al massimo SV_MAX_SQL_LEN - 4: ev_apply)
        sv_strlcpy(ev_rt->body + 3, sizeof(ev_rt->body) - 3, ev->body);
        rt = ev_rt;
    }
    if (!rt) {
        snprintf(msg, sizeof(msg), find_routine(db, n->call.name, true) ? "'%.64s' is a function: use SELECT %.64s(...)" : "Procedure '%.64s' not found",
                 n->call.name, n->call.name);
        return result_error_msg(msg);
    }
    bool outermost = ctx->trig_depth == 0;
    char pname[SV_MAX_NAME_LEN];
    sv_strlcpy(pname, sizeof(pname), rt->name);
    TokenList* tk = NULL;
    RoutineDef* d = routine_parse(rt, &tk, msg, sizeof(msg));
    if (!d) { free(ev_rt); return result_error_msg(msg); }
    const char* fail = NULL;
    if (d->nparams != n->call.nargs) {
        snprintf(inner, sizeof(inner), "expects %d argument%s, got %d", d->nparams, d->nparams == 1 ? "" : "s", n->call.nargs);
        fail = inner;
    }
    // argomenti IN / INOUT: valutati una volta (vedono le variabili della routine che chiama); OUT e INOUT
    // devono essere variabili (@x o locali)
    EvalVal* av = sv_calloc((size_t)(d->nparams > 0 ? d->nparams : 1), sizeof(EvalVal));
    if (!fail && !av) fail = "Out of memory";
    TrigScope* caller = ctx->routine;
    if (!fail) {
        BindCtx b;
        memset(&b, 0, sizeof(b));
        b.mode = BIND_ROW; b.clause = "CALL"; b.x = ctx; b.outer = ctx->trig_bind;
        EvalCtx ec;
        memset(&ec, 0, sizeof(ec));
        ec.x = ctx; ec.outer = ctx->trig_eval;
        for (int k = 0; k < d->nparams && !fail; k++) {
            ASTExpr* a = n->call.args[k];
            if (d->params[k].mode != PARAM_IN) {
                bool uv = a->type == EXPR_FUNC && !strcmp(a->func, "__UVAR");
                bool lv = a->type == EXPR_COLUMN && !a->table_name[0] && caller && catalog_get_col_index(caller->vts, a->col_name) >= 0;
                if (!uv && !lv) {
                    snprintf(inner, sizeof(inner), "OUT or INOUT argument %d for routine %.64s is not a variable", k + 1, pname);
                    fail = inner;
                    break;
                }
            }
            if (d->params[k].mode == PARAM_OUT) { ev_null(&av[k]); continue; }
            bind_expr(a, &b);
            if (b.err[0]) { snprintf(inner, sizeof(inner), "%.250s", b.err); fail = inner; break; }
            EvalVal v;
            eval_expr(a, &ec, &v);
            if (ec.err[0]) { snprintf(inner, sizeof(inner), "%.250s", ec.err); fail = inner; break; }
            if (v.null) ev_null(&av[k]);
            else if (v.is_num) ev_copy(&av[k], &v);
            else { const char* sv = ev_s(&v); size_t l = strlen(sv); if (l > EV_STR_MAX) l = EV_STR_MAX; ev_text(&av[k], sv, l); }
        }
    }
    TrigScope* sc = NULL;
    if (!fail) {
        sc = sv_calloc(1, sizeof(TrigScope));
        if (!sc) fail = "Out of memory";
        else fail = routine_run(ctx, rt, d, av, sc, inner, sizeof(inner));
    }
    // OUT / INOUT: i valori finali tornano alle variabili di chi chiama
    for (int k = 0; !fail && sc && k < d->nparams; k++) {
        if (d->params[k].mode == PARAM_IN) continue;
        EvalVal v;
        rt_var_value(sc, d->params[k].name, &v);
        ASTExpr* a = n->call.args[k];
        if (a->type == EXPR_FUNC) uservar_set(a->args[0]->str_val, &v);
        else rt_set_var(caller, a->col_name, &v);
    }
    QueryResult* r;
    if (fail) {
        if (!strncmp(fail, "Procedure '", 11) || !strncmp(fail, "Function '", 10)) sv_strlcpy(msg, sizeof(msg), fail);   // dalla routine più interna
        else snprintf(msg, sizeof(msg), "%s '%.64s': %.300s", ev_rt ? "Event" : "Procedure", pname, fail);
        r = result_error_msg(msg);
    } else if (sc->last) { r = sc->last; sc->last = NULL; }
    else r = result_ok_msg(sc->affected);
    if (sc) { trig_scope_free(sc); free(sc); }
    free(av);
    routine_def_free(d);
    lexer_free(tk);
    free(ev_rt);
    if (outermost) rt_temps_cleanup(ctx);
    return r;
}

// funzione definita dall'utente in un'espressione: argomenti valutati nella riga corrente
void rt_eval_function(ASTExpr* e, EvalCtx* c, EvalVal* out) {
    ExecCtx* ctx = c->x;
    Database* db = ctx ? catalog_current_db(ctx->catalog) : NULL;
    RoutineSchema* rt = find_routine(db, e->func, true);
    char msg[300];
    if (!rt) { ctx_error(c, "Function '%s' not found", e->func); ev_null(out); return; }
    if (ctx->user && ctx->user[0] && ctx->priv_off <= 0 && !auth_routine_ok(ctx->user, db->name, rt->name, true, AUTH_EXECUTE)) {
        snprintf(msg, sizeof(msg), "Access denied for user '%.63s': EXECUTE on %.64s.%.64s", ctx->user, db->name, rt->name);
        ctx_error(c, "%.250s", msg);
        ev_null(out);
        return;
    }
    TokenList* tk = NULL;
    RoutineDef* d = routine_parse(rt, &tk, msg, sizeof(msg));
    if (!d) { ctx_error(c, "%.250s", msg); ev_null(out); return; }
    if (d->nparams != e->nargs) {
        snprintf(msg, sizeof(msg), "Function '%.64s' expects %d argument%s, got %d", rt->name, d->nparams, d->nparams == 1 ? "" : "s", e->nargs);
        ctx_error(c, "%.250s", msg);
        routine_def_free(d); lexer_free(tk); ev_null(out);
        return;
    }
    EvalVal* av = sv_calloc((size_t)(e->nargs > 0 ? e->nargs : 1), sizeof(EvalVal));
    TrigScope* sc = av ? sv_calloc(1, sizeof(TrigScope)) : NULL;
    const char* fail = sc ? NULL : "Out of memory";
    for (int k = 0; !fail && k < e->nargs; k++) {
        EvalVal v;
        eval_expr(e->args[k], c, &v);
        if (c->err[0]) { fail = c->err; break; }
        if (v.null) ev_null(&av[k]);
        else if (v.is_num) ev_copy(&av[k], &v);
        else { const char* sv = ev_s(&v); size_t l = strlen(sv); if (l > EV_STR_MAX) l = EV_STR_MAX; ev_text(&av[k], sv, l); }
    }
    char name[SV_MAX_NAME_LEN];
    sv_strlcpy(name, sizeof(name), rt->name);
    bool ctx_err = fail != NULL;
    if (!fail) {
        // la funzione esegue le sue query con il proprio ambiente: lo stato della query che la usa si salva
        bool nf = ctx->rt_notfound;
        fail = routine_run(ctx, rt, d, av, sc, msg, sizeof(msg));
        ctx->rt_notfound = nf;
    }
    if (fail) {
        if (!ctx_err) {
            if (!strncmp(fail, "Function '", 10) || !strncmp(fail, "Procedure '", 11)) ctx_error(c, "%.250s", fail);
            else { char full[400]; snprintf(full, sizeof(full), "Function '%.64s': %.300s", name, fail); ctx_error(c, "%.250s", full); }
        }
        ev_null(out);
    } else {
        // RETURN convertito nel tipo dichiarato (RETURNS DECIMAL(5,2), INT, ...)
        Column col;
        memset(&col, 0, sizeof(col));
        col.type = parse_type(d->ret.type);
        col.size = d->ret.size;
        if (col.type == SV_TYPE_DECIMAL) col.decimal_prec = d->ret.has_scale ? d->ret.scale + 1 : d->ret.size > 0 ? 1 : 0;
        if (sc->ret.null) ev_null(out);
        else {
            EvalVal r = sc->ret;
            if (r.is_num && !r.is_int && (col.type == SV_TYPE_INT || col.type == SV_TYPE_BIGINT)) ev_int(out, llround(r.num));
            else if (r.is_num && (col.type == SV_TYPE_INT || col.type == SV_TYPE_BIGINT || col.type == SV_TYPE_FLOAT)) ev_copy(out, &r);
            else {
                Value tv;
                memset(&tv, 0, sizeof(tv));
                column_set_from_text(&tv, &col, ev_s(&sc->ret));
                EvalVal tmp;
                ev_from_value(&tmp, &tv, col.type);
                if (tmp.null) ev_null(out);
                else if (tmp.str && tmp.str != tmp.buf) {          // testo nella Value temporanea: copiato
                    const char* tx = tmp.str;
                    ev_set_text(c, out, tx, strlen(tx));
                    out->is_num = tmp.is_num; out->is_int = tmp.is_int; out->num = tmp.num; out->inum = tmp.inum; out->is_dec = tmp.is_dec;
                    out->is_unsigned = tmp.is_unsigned;
                } else ev_copy(out, &tmp);
                if (tv.owns_str) free(tv.str_val);
            }
        }
    }
    if (sc) { trig_scope_free(sc); free(sc); }
    free(av);
    routine_def_free(d);
    lexer_free(tk);
}

QueryResult* exec_drop_trigger(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    for (int i = 0; i < db->num_triggers; i++)
        if (!strcasecmp(db->triggers[i].name, n->drop_trigger.name)) {
            memmove(&db->triggers[i], &db->triggers[i + 1], sizeof(TriggerSchema) * (size_t)(db->num_triggers - i - 1));
            db->num_triggers--;
            return result_ok_msg(0);
        }
    char msg[200];
    snprintf(msg, sizeof(msg), "Trigger '%.64s' not found", n->drop_trigger.name);
    return result_error_msg(msg);
}

// trigger per riga delle modifiche fatte dalle azioni delle chiavi esterne (CASCADE, SET NULL, ...)
const char* fire_cascaded(ExecCtx* ctx, Database* db, ChangeSet* cs, bool before, char* msg, size_t mn) {
    if (!db->num_triggers) return NULL;
    for (int i = 0; i < cs->n; i++) {
        Change* ch = &cs->v[i];
        if (ch->direct) continue;
        int changed[SV_MAX_COLUMNS] = {0}, nch = 0;
        for (int c = 0; ch->nt && c < ch->ts->num_columns; c++) {
            char a[KEY_BUF], b[KEY_BUF];
            const Value* x = &ch->old->values[c];
            const Value* y = &ch->nt->values[c];
            bool diff = x->is_null != y->is_null;
            if (!diff && !x->is_null) {
                mi_key(x, ch->ts->columns[c].type, a, sizeof(a), col_is_ci(ch->ts, c));
                mi_key(y, ch->ts->columns[c].type, b, sizeof(b), col_is_ci(ch->ts, c));
                diff = strcmp(a, b) != 0;
            }
            if (diff) changed[nch++] = c;
        }
        const char* f = fire_triggers(ctx, db, ch->ts, ch->nt ? "UPDATE" : "DELETE", before, true, ch->old, ch->nt,
                                      ch->nt ? changed : NULL, nch, msg, mn);
        if (f) return f;
    }
    return NULL;
}

// api_endpoints.definer: chi ha scritto la riga, sempre l'utente della sessione ("" = root / token /


// ── P4.1: eventi (CREATE / ALTER / DROP EVENT) ──

static atomic_int g_events_gen;
static atomic_bool g_event_sched = true;
int  executor_events_gen(void) { return atomic_load(&g_events_gen); }
void executor_set_event_scheduler(bool on) { atomic_store(&g_event_sched, on); atomic_fetch_add(&g_events_gen, 1); }
bool executor_event_scheduler(void) { return atomic_load(&g_event_sched); }

// passo di un intervallo: secondi fissi o mesi (MONTH, QUARTER, YEAR, YEAR_MONTH). false = non valido o non positivo
static bool ev_step(const char* qty, const char* unit, long long* secs, long long* months) {
    long long v[4] = { 0, 0, 0, 0 };
    int nv = 0;
    bool neg = false;
    for (const char* p = qty; *p && nv < 4; ) {
        if (*p == '-' && nv == 0 && !(p > qty && isdigit((unsigned char)p[-1]))) { neg = true; p++; continue; }
        if (isdigit((unsigned char)*p)) {
            long long x = 0;
            while (isdigit((unsigned char)*p)) { if (x < 100000000000LL) x = x * 10 + (*p - '0'); p++; }
            v[nv++] = x;
            if (*p == '.' && nv == 1 && !strchr(qty, ':')) break;          // EVERY 1.5 HOUR: la parte intera, come MySQL
        } else p++;
    }
    if (neg || nv == 0) return false;
    // le parti mancanti sono quelle a sinistra (MySQL: '1:30' DAY_SECOND = 1 minuto e 30 secondi)
    static const struct { const char* u; int n; long long mul[4]; bool mon; } U[] = {
        { "SECOND", 1, { 1 }, false }, { "MINUTE", 1, { 60 }, false }, { "HOUR", 1, { 3600 }, false },
        { "DAY", 1, { 86400 }, false }, { "WEEK", 1, { 604800 }, false },
        { "MONTH", 1, { 1 }, true }, { "QUARTER", 1, { 3 }, true }, { "YEAR", 1, { 12 }, true }, { "YEAR_MONTH", 2, { 12, 1 }, true },
        { "DAY_HOUR", 2, { 86400, 3600 }, false }, { "DAY_MINUTE", 3, { 86400, 3600, 60 }, false },
        { "DAY_SECOND", 4, { 86400, 3600, 60, 1 }, false }, { "HOUR_MINUTE", 2, { 3600, 60 }, false },
        { "HOUR_SECOND", 3, { 3600, 60, 1 }, false }, { "MINUTE_SECOND", 2, { 60, 1 }, false },
    };
    for (size_t k = 0; k < sizeof(U) / sizeof(U[0]); k++) {
        if (strcasecmp(unit, U[k].u)) continue;
        if (nv > U[k].n) return false;
        long long tot = 0;
        for (int i = 0; i < nv; i++) tot += v[i] * U[k].mul[U[k].n - nv + i];
        if (tot <= 0 || tot > 100LL * 366 * 86400) return false;
        *secs = U[k].mon ? 0 : tot;
        *months = U[k].mon ? tot : 0;
        return true;
    }
    return false;
}

static int64_t ev_add_months(int64_t t0, long long months) {
    time_t t = (time_t)t0;
    struct tm tm = {0};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    long long m = (long long)tm.tm_year * 12 + tm.tm_mon + months;
    int y = (int)(m / 12), mo = (int)(m % 12);
    static const int DAYS[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int yy = y + 1900;
    int dim = DAYS[mo] + (mo == 1 && ((yy % 4 == 0 && yy % 100) || yy % 400 == 0));
    tm.tm_year = y; tm.tm_mon = mo;
    if (tm.tm_mday > dim) tm.tm_mday = dim;               // 31 gennaio + 1 mese = 28/29 febbraio, come MySQL
    tm.tm_isdst = -1;
    return (int64_t)mktime(&tm);
}

// la prima esecuzione di un evento periodico dopo "after" (esclusa)
static int64_t ev_occurrence_after(const EventSchema* e, int64_t after) {
    long long secs = 0, months = 0;
    if (!ev_step(e->interval, e->unit, &secs, &months)) return 0;
    if (after < e->starts) return e->starts;
    if (secs) return e->starts + ((after - e->starts) / secs + 1) * secs;
    long long k = (after - e->starts) / (31LL * 86400);
    while (ev_add_months(e->starts, k) <= after) k++;
    return ev_add_months(e->starts, k);
}

long long executor_event_next(const void* event, long long since) {
    const EventSchema* e = event;
    if (e->status != 1) return 0;
    if (!e->unit[0]) return e->last_executed ? -1 : e->execute_at;          // AT: una volta sola
    int64_t base = e->created > e->altered ? e->created : e->altered;
    if (since > base) base = since;
    int64_t nx = ev_occurrence_after(e, e->last_executed ? e->last_executed : base - 1);
    if (!nx) return 0;
    if (e->ends && nx > e->ends) return -1;
    return nx;
}

// valore di un'espressione dello schedule (costante: CURRENT_TIMESTAMP + INTERVAL 1 HOUR, '2027-01-01 00:00:00')
static bool ev_value(ExecCtx* ctx, ASTExpr* a, char* out, size_t n, char* msg, size_t mn) {
    BindCtx b;
    memset(&b, 0, sizeof(b));
    b.mode = BIND_ROW; b.clause = "ON SCHEDULE"; b.x = ctx; b.outer = ctx->trig_bind;
    bind_expr(a, &b);
    if (b.err[0]) { snprintf(msg, mn, "%.250s", b.err); return false; }
    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.x = ctx; ec.outer = ctx->trig_eval;
    EvalVal v;
    eval_expr(a, &ec, &v);
    if (ec.err[0]) { snprintf(msg, mn, "%.250s", ec.err); return false; }
    if (v.null) { snprintf(msg, mn, "Incorrect ON SCHEDULE value: NULL"); return false; }
    sv_strlcpy(out, n, ev_s(&v));
    return true;
}

static bool ev_time(ExecCtx* ctx, ASTExpr* a, int64_t* out, char* msg, size_t mn) {
    char s[80];
    if (!ev_value(ctx, a, s, sizeof(s), msg, mn)) return false;
    MyDT d;
    if (!mydt_parse(s, &d) || !d.has_date) { snprintf(msg, mn, "Incorrect ON SCHEDULE value: '%.60s'", s); return false; }
    struct tm tm = {0};
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = d.y - 1900; tm.tm_mon = d.mo - 1; tm.tm_mday = d.d;
    tm.tm_hour = d.h; tm.tm_min = d.mi; tm.tm_sec = d.s; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1 || d.y < 1970 || d.y > 2037 + 1000) { snprintf(msg, mn, "Incorrect ON SCHEDULE value: '%.60s'", s); return false; }
    *out = (int64_t)t;
    return true;
}

static EventSchema* find_event(Database* db, const char* name) {
    for (int i = 0; db && i < db->num_events; i++) if (!strcasecmp(db->events[i].name, name)) return &db->events[i];
    return NULL;
}

// schedule, ON COMPLETION, stato, commento e corpo di n su e (CREATE parte da un evento vuoto)
static const char* ev_apply(ExecCtx* ctx, ASTNode* n, EventSchema* e, int64_t now, char* msg, size_t mn) {
    if (n->event.has_schedule) {
        if (n->event.at) {
            int64_t t;
            if (!ev_time(ctx, n->event.at, &t, msg, mn)) return msg;
            e->execute_at = t;
            e->interval[0] = e->unit[0] = '\0';
            e->starts = e->ends = 0;
        } else {
            char q[64];
            long long secs, months;
            if (!ev_value(ctx, n->event.every, q, sizeof(q), msg, mn)) return msg;
            if (!ev_step(q, n->event.unit, &secs, &months)) return "INTERVAL is either not positive or too big";
            snprintf(e->interval, sizeof(e->interval), "%.31s", q);
            snprintf(e->unit, sizeof(e->unit), "%s", n->event.unit);
            e->execute_at = 0;
            e->starts = now;
            e->ends = 0;
            if (n->event.starts && !ev_time(ctx, n->event.starts, &e->starts, msg, mn)) return msg;
            if (n->event.ends && !ev_time(ctx, n->event.ends, &e->ends, msg, mn)) return msg;
            if (e->ends && e->ends < e->starts) return "ENDS is either invalid or before STARTS";
        }
        e->last_executed = 0;
    }
    if (n->event.preserve >= 0) e->preserve = (uint8_t)n->event.preserve;
    if (n->event.status >= 0) e->status = (uint8_t)n->event.status;
    if (n->event.comment) snprintf(e->comment, sizeof(e->comment), "%s", n->event.comment);
    if (n->event.body) {
        if (strlen(n->event.body) + 4 > sizeof(e->body)) return "The statement of the event is too long";
        snprintf(e->body, sizeof(e->body), "%s", n->event.body);
    }
    return NULL;
}

QueryResult* exec_event(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    char msg[400];
    EventSchema* e = find_event(db, n->event.name);
    int64_t now = (int64_t)time(NULL);
    if (n->event.op == 2) {                               // DROP
        if (!e) {
            if (n->if_exists) return result_ok_msg(0);
            snprintf(msg, sizeof(msg), "Unknown event '%.64s'", n->event.name);
            return result_error_msg(msg);
        }
        int i = (int)(e - db->events);
        memmove(&db->events[i], &db->events[i + 1], sizeof(EventSchema) * (size_t)(db->num_events - i - 1));
        db->num_events--;
        atomic_fetch_add(&g_events_gen, 1);
        return result_ok_msg(0);
    }
    if (n->event.op == 0) {                               // CREATE
        if (e) {
            if (n->if_exists) return result_ok_msg(0);
            snprintf(msg, sizeof(msg), "Event '%.64s' already exists", n->event.name);
            return result_error_msg(msg);
        }
        EventSchema* t = sv_calloc(1, sizeof(EventSchema));
        if (!t) return result_error_msg("Out of memory");
        snprintf(t->name, sizeof(t->name), "%s", n->event.name);
        snprintf(t->definer, sizeof(t->definer), "%s", n->event.definer);
        t->status = 1;
        t->created = t->altered = now;
        const char* fail = ev_apply(ctx, n, t, now, msg, sizeof(msg));
        if (fail) { free(t); return result_error_msg(fail); }
        if (!t->unit[0] && t->execute_at < now) {
            // nel passato: MySQL lo toglie subito (NOT PRESERVE, nota 1588) o lo crea disattivato
            if (!t->preserve) { free(t); return result_ok_msg(0); }
            t->status = 0;
        }
        EventSchema* slot = catalog_new_event(db);
        if (!slot) { free(t); return result_error_msg("Out of memory"); }
        *slot = *t;
        free(t);
        atomic_fetch_add(&g_events_gen, 1);
        return result_ok_msg(0);
    }
    if (!e) {                                             // ALTER
        snprintf(msg, sizeof(msg), "Unknown event '%.64s'", n->event.name);
        return result_error_msg(msg);
    }
    if (n->event.rename[0] && strcasecmp(n->event.rename, e->name) && find_event(db, n->event.rename)) {
        snprintf(msg, sizeof(msg), "Event '%.64s' already exists", n->event.rename);
        return result_error_msg(msg);
    }
    EventSchema* t = sv_malloc(sizeof(EventSchema));
    if (!t) return result_error_msg("Out of memory");
    *t = *e;
    const char* fail = ev_apply(ctx, n, t, now, msg, sizeof(msg));
    if (fail) { free(t); return result_error_msg(fail); }
    if (n->event.rename[0]) snprintf(t->name, sizeof(t->name), "%s", n->event.rename);
    t->altered = now;
    *e = *t;
    free(t);
    atomic_fetch_add(&g_events_gen, 1);
    return result_ok_msg(0);
}
