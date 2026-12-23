/*
SCOPO: DML: INSERT (anche ON DUPLICATE KEY / REPLACE / IGNORE di MySQL), UPDATE, DELETE, anche su più tabelle, colonne generate, SELECT INTO.
       Diviso da executor.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "common.h"
#include "sv_alloc.h"
#include "sv_strbuf.h"
#include "executor.h"
#include "u8case.h"
#include "../platform_lock.h"
#include "../table/overflow.h"
#include "../table/binesc.h"
#include "sqljson.h"
#include "regex.h"
#include "stats.h"
#include "decimal.h"
#include "../bridge/auth.h"
#include "../bridge/locks.h"
#include "platform_compat.h"
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>
#include "exec_int.h"

// P4.6: true mentre il motore esegue un LOAD DATA LOCAL il cui file è arrivato dal client sul protocollo MySQL
static _Thread_local bool g_client_local_infile;
void executor_client_local_infile(bool on) { g_client_local_infile = on; }

// P4.5: avviso di MySQL per un valore corretto senza strict, come SHOW WARNINGS lo mostra (codice da coerce_value)
static void warn_coerced(const Column* c, const char* v, int row, int code) {
    if (!code) return;
    switch (code) {
        case 1264: executor_warning(code, "Out of range value for column '%s' at row %d", c->name, row); break;
        case 1292: executor_warning(code, "Incorrect %s value: '%s' for column '%s' at row %d",
                                    c->type == SV_TYPE_DATE ? "date" : "datetime", v, c->name, row); break;
        case 1366: executor_warning(code, "Incorrect integer value: '%s' for column '%s' at row %d", v, c->name, row); break;
        default:   executor_warning(1265, "Data truncated for column '%s' at row %d", c->name, row); break;
    }
}

// ── DML: INSERT / UPDATE / DELETE ──
// nessun utente), dopo i trigger BEFORE: il server esegue l'endpoint con i suoi permessi (P0.2)
static void definer_force(const ExecCtx* ctx, TableSchema* ts, Tuple* t) {
    if (!name_eq(ts->name, AUTH_ENDPOINTS_TABLE)) return;
    int ci = catalog_get_col_index(ts, "definer");
    if (ci < 0 || ci >= t->num_values) return;
    column_set_from_text(&t->values[ci], &ts->columns[ci], ctx->user ? ctx->user : "");
}

bool has_generated(const TableSchema* ts) {
    for (int i = 0; i < ts->num_columns; i++) if (ts->columns[i].flags & COLF_GENERATED) return true;
    return false;
}

// colonne calcolate della riga t (in ordine: una può usare quelle prima); NULL o il messaggio
const char* gen_compute(ExecCtx* ctx, TableSchema* ts, Tuple* t, char* msg, size_t mn) {
    Source s;
    memset(&s, 0, sizeof(s));
    sv_strlcpy(s.name, sizeof(s.name), ts->name);
    sv_strlcpy(s.table, sizeof(s.table), ts->name);
    s.ts = ts;
    for (int i = 0; i < ts->num_columns; i++) {
        Column* c = &ts->columns[i];
        if (!(c->flags & COLF_GENERATED)) continue;
        TokenList* tk = lexer_tokenize(c->comment);
        char err[256] = "";
        ASTExpr* e = tk ? parser_parse_expr(tk, err, sizeof(err)) : NULL;
        if (!e) { if (tk) lexer_free(tk); snprintf(msg, mn, "Generated column '%.64s': %.200s", c->name, err[0] ? err : "out of memory"); return msg; }
        BindCtx b;
        memset(&b, 0, sizeof(b));
        b.src = &s; b.nsrc = 1; b.mode = BIND_ROW; b.x = NULL; b.clause = "a generated column";
        bind_expr(e, &b);
        if (b.err[0]) { snprintf(msg, mn, "Generated column '%.64s': %.200s", c->name, b.err); ast_expr_free(e); lexer_free(tk); return msg; }
        EvalCtx ec;
        memset(&ec, 0, sizeof(ec));
        Tuple* cur[1] = { t };
        ec.src = &s; ec.nsrc = 1; ec.cur = cur; ec.x = ctx;
        EvalVal v;
        eval_expr(e, &ec, &v);
        const char* fail = NULL;
        if (ec.err[0]) { snprintf(msg, mn, "Generated column '%.64s': %.200s", c->name, ec.err); fail = msg; }
        else {
            const char* tx = v.null ? NULL : ev_s(&v);
            char nb[64];
            if (tx && v.is_num && !v.is_int && (c->type == SV_TYPE_INT || c->type == SV_TYPE_BIGINT)) { snprintf(nb, sizeof(nb), "%lld", (long long)llround(v.num)); tx = nb; }
            if (!tx && !c->nullable) { snprintf(msg, mn, "Column '%.64s' cannot be NULL", c->name); fail = msg; }
            else if (tx && check_value(c, tx, msg, mn)) fail = msg;
            else column_set_from_text(&t->values[i], c, tx);
        }
        ast_expr_free(e);
        lexer_free(tk);
        if (fail) return fail;
    }
    return NULL;
}

// buffer per colonna di exec_insert (P1.11: erano array di 64 sullo stack, una tabella più larga li sforava),
// allocati dentro e liberati dal chiamante: la funzione ha molte uscite
typedef struct {
    int* map; char (*vals)[EV_STR_MAX + 1]; char (*now_buf)[24];
    const char** text; bool* given; bool* direct; Value* dv;
    char** coerced; int ncoerced;                // valori corretti senza strict (P4.5), liberati a ogni riga
} InsScratch;

static QueryResult* exec_insert_in(ExecCtx* ctx, ASTNode* n, InsScratch* S);

QueryResult* exec_insert(ExecCtx* ctx, ASTNode* n) {
    InsScratch S;
    memset(&S, 0, sizeof(S));
    QueryResult* r = exec_insert_in(ctx, n, &S);
    for (int i = 0; i < S.ncoerced; i++) free(S.coerced[i]);
    free(S.map); free(S.vals); free(S.now_buf); free(S.text); free(S.given); free(S.direct); free(S.dv); free(S.coerced);
    return r;
}

static QueryResult* exec_insert_in(ExecCtx* ctx, ASTNode* n, InsScratch* S) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->insert_stmt.table_name);
    if (!ts) {
        if (catalog_get_view(ctx->catalog, db->name, n->insert_stmt.table_name))
            return result_error_msg("Cannot INSERT into a view");
        return result_error_msg("Table not found");
    }
    char msg[300];
    if (!executor_cols_ok(ctx, db->name, ts, AUTH_INSERT, (const char* const*)n->insert_stmt.columns, n->insert_stmt.num_cols, msg, sizeof(msg)))
        return result_error_msg(msg);
    int nc = ts->num_columns;

    // colonne indicate
    // VALUES () / DEFAULT VALUES: nessun valore, ogni colonna prende il suo default
    bool all_default = n->insert_stmt.num_cols == 0 && n->insert_stmt.num_values == 0 && !n->insert_stmt.select;
    int nvis = 0;                                        // INSERT posizionale: le colonne nascoste (P4.26) non contano
    for (int c = 0; c < nc; c++) nvis += !(ts->columns[c].flags & COLF_HIDDEN);
    int ncols = n->insert_stmt.num_cols > 0 ? n->insert_stmt.num_cols : all_default ? 0 : nvis;
    size_t ncap = (size_t)(nc > 0 ? nc : 1);
    int* map = S->map = sv_malloc(sizeof(int) * (size_t)(ncols > 0 ? ncols : 1));   // colonne indicate
    char (*now_buf)[24] = S->now_buf = sv_malloc(24 * ncap);   // DEFAULT CURRENT_TIMESTAMP della riga in costruzione
    char (*vals)[EV_STR_MAX + 1] = S->vals = sv_malloc((EV_STR_MAX + 1) * ncap);   // testi della riga corrente
    const char** text = S->text = sv_malloc(sizeof(char*) * ncap);
    bool* given = S->given = sv_malloc(ncap);
    bool* direct = S->direct = sv_malloc(ncap);           // numero già pronto (niente conversione in testo e ritorno)
    Value* dv = S->dv = sv_malloc(sizeof(Value) * ncap);
    char** coerced = S->coerced = sv_calloc(ncap, sizeof(char*));
    for (int i = 0, pos = 0; i < ncols; i++) {
        if (n->insert_stmt.num_cols == 0) {
            while (ts->columns[pos].flags & COLF_HIDDEN) pos++;
            map[i] = pos++;
            continue;
        }
        int ci = catalog_get_col_index(ts, n->insert_stmt.columns[i]);
        if (ci < 0) return unknown_column_error(n->insert_stmt.columns[i], "INSERT");
        for (int k = 0; k < i; k++)
            if (map[k] == ci) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is listed twice", ts->columns[ci].name);
                return result_error_msg(msg);
            }
        map[i] = ci;
    }
    // INSERT ... SELECT: prima si calcola tutta la SELECT (che può leggere la stessa tabella)
    ORows srows = {0};
    bool from_select = n->insert_stmt.select != NULL;
    if (from_select) {
        char perr[300] = "";
        SelectPlan* sp = plan_prepare(ctx, n->insert_stmt.select, 0, ctx->trig_bind, NULL, perr, sizeof(perr));
        if (!sp) return result_error_msg(perr);
        if (sp->nout != ncols) {
            snprintf(msg, sizeof(msg), "Column count doesn't match: %d column%s, the SELECT returns %d",
                     ncols, ncols == 1 ? "" : "s", sp->nout);
            plan_free(sp);
            return result_error_msg(msg);
        }
        if (!query_exec(sp, ctx->trig_eval, 0, &srows)) {
            sv_strlcpy(msg, sizeof(msg), sp->err);
            plan_free(sp);
            orows_free(&srows);
            return result_error_msg(msg);
        }
        plan_free(sp);
    } else if (n->insert_stmt.num_values != ncols) {
        snprintf(msg, sizeof(msg), "Column count doesn't match value count: %d column%s, %d value%s",
                 ncols, ncols == 1 ? "" : "s", n->insert_stmt.num_values, n->insert_stmt.num_values == 1 ? "" : "s");
        return result_error_msg(msg);
    }
    int nrows = from_select ? srows.nrows : n->insert_stmt.num_rows;

    // i valori sono espressioni senza colonne (numeri, testi, funzioni come NOW(), subquery)
    BindCtx b;
    memset(&b, 0, sizeof(b));
    b.mode = BIND_ROW;
    b.clause = "VALUES";
    b.x = ctx;
    b.outer = ctx->trig_bind;
    for (int i = 0; !from_select && i < nrows * ncols; i++) {
        ASTExpr* e = n->insert_stmt.values[i];
        if (!e || !e->slab) bind_expr(e, &b);      // i letterali non hanno niente da risolvere
    }
    if (b.err[0]) return result_error_msg(b.err);

    int ai = -1;
    for (int i = 0; i < nc; i++) if (ts->columns[i].auto_increment) { ai = i; break; }
    int64_t auto_next = 0;
    int64_t last_generated = 0;     // PRIMO valore AUTO_INCREMENT generato dallo statement: LAST_INSERT_ID() di MySQL
                                    // (prima l'ultimo: con INSERT … VALUES (…),(…) gli id calcolati dalle app erano sbagliati)
    if (ai >= 0) {
        MemIndex* ix = mi_get(ctx, db->name, ts, ai);
        if (!ix) { orows_free(&srows); return result_error_msg("Out of memory (AUTO_INCREMENT index)"); }
        auto_next = ix->has_max ? ix->max_int : 0;
        if (ts->auto_increment > 0 && auto_next < (int64_t)ts->auto_increment - 1) auto_next = (int64_t)ts->auto_increment - 1;
    }

    Tuple** tuples = sv_calloc((size_t)(nrows ? nrows : 1), sizeof(Tuple*));
    if (!tuples) { orows_free(&srows); return result_error_msg("Out of memory"); }
    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.x = ctx;
    ec.outer = ctx->trig_eval;
    const char* fail = NULL;
    char ai_buf[32];

    for (int r = 0; r < nrows && !fail; r++) {
        if (r && !(r & 4095) && g_yield_hook && !ctx->trig_depth) g_yield_hook();   // (righe nuove: niente scritto ancora)
        static _Thread_local char fail_buf[200];
        memset(given, 0, ncap);
        memset(direct, 0, ncap);
        for (int i = 0; i < nc; i++) text[i] = NULL;
        for (int k = 0; k < ncols; k++) {
            EvalVal v;
            if (!from_select && is_default_expr(n->insert_stmt.values[r * ncols + k])) continue;   // DEFAULT: come omessa
            if (from_select) ev_from_oval(&v, &orow(&srows, r)[k]);
            else eval_expr(n->insert_stmt.values[r * ncols + k], &ec, &v);
            if (ec.err[0]) { fail = ec.err; break; }
            int ci = map[k];
            given[ci] = true;
            if (v.null) { text[ci] = NULL; continue; }
            DataType ty = ts->columns[ci].type;
            if (v.is_int && (ty == SV_TYPE_BIGINT || (ty == SV_TYPE_INT && v.inum >= INT32_MIN && v.inum <= INT32_MAX))) {
                if (v.inum < 0 && ty == SV_TYPE_BIGINT && (ts->columns[ci].flags & COLF_UNSIGNED) && !sql_mode_strict()) {   // (P4.5)
                    executor_warning(1264, "Out of range value for column '%.64s' at row %d", ts->columns[ci].name, executor_warning_row(r + 1));
                    v.inum = 0;
                }
                if (v.inum < 0 && ty == SV_TYPE_BIGINT && (ts->columns[ci].flags & COLF_UNSIGNED)) {   // i bit negativi sono
                    snprintf(fail_buf, sizeof(fail_buf), "Value %lld is out of range for column '%.64s' (UNSIGNED)",   // valori oltre 2^63
                             (long long)v.inum, ts->columns[ci].name);
                    fail = fail_buf;
                    break;
                }
                memset(&dv[ci], 0, sizeof(Value));
                if (ty == SV_TYPE_INT) dv[ci].int_val = (int32_t)v.inum; else dv[ci].bigint_val = v.inum;
                direct[ci] = true;
                text[ci] = "";                    // (non NULL)
                continue;
            }
            if (v.is_num && ty == SV_TYPE_FLOAT) {
                memset(&dv[ci], 0, sizeof(Value));
                dv[ci].float_val = v.num;
                direct[ci] = true;
                text[ci] = "";
                continue;
            }
            // il testo del buffer di v va copiato (v cambia alla prossima colonna); quello lungo sta già
            // nella memoria del letterale, della riga letta o dell'arena e resta valido per lo statement
            const char* sv = ev_s(&v);
            if (sv == v.buf) { memcpy(vals[ci], sv, strlen(sv) + 1); text[ci] = vals[ci]; }
            else text[ci] = sv;
        }
        if (fail) break;
        for (int i = 0; i < nc; i++) {
            Column* c = &ts->columns[i];
            if (c->flags & COLF_GENERATED) {                            // calcolata dopo
                if (given[i] && text[i]) {
                    snprintf(msg, sizeof(msg), "The value specified for generated column '%.64s' in table '%.64s' is not allowed", c->name, ts->name);
                    fail = msg;
                    break;
                }
                text[i] = NULL; direct[i] = false;
                continue;
            }
            if (!given[i] && (c->default_val[0] || c->has_default) && strcasecmp(c->default_val, "NULL") != 0) {
                if (default_is_now(c->default_val)) { col_now_text(c->default_val, c->type, now_buf[i], sizeof(now_buf[0])); text[i] = now_buf[i]; }
                else text[i] = c->default_val;
            }
            if (!given[i] && direct[i]) direct[i] = false;
            if (i == ai && direct[i]) {
                int64_t x = c->type == SV_TYPE_INT ? dv[i].int_val : dv[i].bigint_val;
                if (x > auto_next) auto_next = x;
            } else if (i == ai) {
                if (!text[i]) {                                   // valore generato (anche per un NULL esplicito)
                    if (auto_next == INT64_MAX) { fail = "AUTO_INCREMENT value out of range"; break; }
                    snprintf(ai_buf, sizeof(ai_buf), "%lld", (long long)++auto_next);
                    if (!last_generated) last_generated = auto_next;
                    text[i] = ai_buf;
                } else {
                    char* end = NULL;
                    long long x = strtoll(text[i], &end, 10);
                    if (end != text[i] && x > auto_next) auto_next = x;
                }
            }
            if (!text[i]) {
                if (!c->nullable || c->primary_key) {
                    snprintf(msg, sizeof(msg), c->primary_key ? "Primary key '%.64s' cannot be NULL" : "Column '%.64s' cannot be NULL", c->name);
                    fail = msg;
                    break;
                }
                continue;
            }
            if (!direct[i] && check_value(c, text[i], msg, sizeof(msg))) {
                int wcode = 0;
                char* fixed = sql_mode_strict() ? NULL : coerce_value(c, text[i], &wcode);   // senza strict: il valore di MySQL (P4.5)
                if (!fixed) { fail = msg; break; }
                warn_coerced(c, text[i], executor_warning_row(r + 1), wcode);          // MySQL: un avviso per valore corretto
                if (S->ncoerced < nc) coerced[S->ncoerced++] = fixed; else { free(fixed); fail = msg; break; }
                text[i] = fixed;
            }
        }
        if (fail) break;
        tuples[r] = tuple_create(nc);
        if (!tuples[r]) { fail = "Out of memory"; break; }
        for (int i = 0; i < nc; i++) {
            if (direct[i]) tuples[r]->values[i] = dv[i];
            else column_set_from_text(&tuples[r]->values[i], &ts->columns[i], text[i]);
        }
        for (int i = 0; i < S->ncoerced; i++) { free(coerced[i]); coerced[i] = NULL; }   // (column_set_from_text copia)
        S->ncoerced = 0;
        if (has_generated(ts)) { fail = gen_compute(ctx, ts, tuples[r], msg, sizeof(msg)); if (fail) break; }
    }
    // trigger BEFORE (possono cambiare NEW o rifiutare la riga), poi i vincoli: CHECK,
    // PRIMARY KEY / UNIQUE (anche fra le righe dello statement), FOREIGN KEY
    if (!fail) fail = fire_triggers(ctx, db, ts, "INSERT", true, false, NULL, NULL, NULL, 0, msg, sizeof(msg));
    for (int r = 0; r < nrows && !fail; r++)
        fail = fire_triggers(ctx, db, ts, "INSERT", true, true, NULL, tuples[r], NULL, 0, msg, sizeof(msg));
    for (int r = 0; r < nrows && !fail; r++) definer_force(ctx, ts, tuples[r]);
    for (int r = 0; r < nrows && !fail; r++)                      // un trigger può aver tolto un valore obbligatorio
        for (int c = 0; c < nc && !fail; c++)
            if (tuples[r]->values[c].is_null && (!ts->columns[c].nullable || ts->columns[c].primary_key)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' cannot be NULL", ts->columns[c].name);
                fail = msg;
            }
    if (!fail) fail = validate_inserts(ctx, db, ts, tuples, nrows, msg, sizeof(msg));
    if (fail) {
        for (int r = 0; r < nrows; r++) if (tuples[r]) tuple_free(tuples[r]);
        free(tuples);
        QueryResult* er = result_error_msg(fail);
        orows_free(&srows);
        return er;
    }
    orows_free(&srows);

    // scrittura
    HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
    int done = 0;
    if (hf) {
        for (int r = 0; r < nrows; r++) {
            RID rid;
            uint8_t* ser = NULL;
            size_t serl = 0;
            if (r && !(r & 63) && g_yield_hook && !ctx->trig_depth) g_yield_hook();      // (fra una riga e l'altra)
            if (heap_insert_keep(hf, tuples[r], ts, &rid, &ser, &serl) != SV_OK) break;
            wal_log_ser(ctx, LOG_INSERT, rid, tuples[r], NULL, ts, ser, serl);   // (la stessa serializzazione)
            mi_on_insert(db->name, ts, tuples[r], rid);
            ts->num_rows++;
            done++;
        }
        ts->num_pages = hf->num_pages;
        free(hf);
    }
    for (int r = 0; r < done; r++) cap_add(ctx, ts, tuples[r]);   // RETURNING
    const char* tfail = NULL;
    for (int r = 0; r < done && !tfail; r++)                      // trigger AFTER
        tfail = fire_triggers(ctx, db, ts, "INSERT", false, true, NULL, tuples[r], NULL, 0, msg, sizeof(msg));
    if (!tfail && done == nrows) tfail = fire_triggers(ctx, db, ts, "INSERT", false, false, NULL, NULL, NULL, 0, msg, sizeof(msg));
    for (int r = 0; r < nrows; r++) tuple_free(tuples[r]);
    free(tuples);
    if (tfail) return result_error_msg(msg);
    if (done < nrows) {
        mi_invalidate_table(db->name, ts->name);
        snprintf(msg, sizeof(msg), "Failed to insert row %d of %d (the previous rows were inserted)", done + 1, nrows);
        return result_error_msg(msg);
    }
    QueryResult* ok = result_ok_msg(done);
    if (ok && last_generated > 0) ok->last_insert_id = (long long)last_generated;
    if (last_generated > 0) g_last_insert_id = last_generated;
    return ok;
}

// righe della tabella che soddisfano la WHERE (con l'indice quando possibile: anche per
// "colonna indicizzata = espressione senza colonne della tabella", es. NEW.id in un trigger)
static const char* select_matches(ExecCtx* ctx, Database* db, Source* s, ASTExpr* where, EvalCtx* ec,
                                  int** out_idx, int* out_n) {
    ExprVec conj = {0};
    collect_conj(where, &conj);
    for (int i = 0; i < conj.n && !s->loaded; i++) {
        ASTExpr* w = conj.v[i];
        if (w->type != EXPR_BINARY || w->op != OP_EQ) continue;
        for (int side = 0; side < 2 && !s->loaded; side++) {
            ASTExpr* col = side ? w->right : w->left;
            ASTExpr* key = side ? w->left : w->right;
            if (col->type != EXPR_COLUMN || col->bound <= 0 || col->outer) continue;
            int ci = BOUND_COL(col->bound);
            uint64_t m = 0; bool o = false, op = false;
            expr_refs(key, &m, &o, &op);
            if (m || op || !col_is_indexed(s->ts, ci) || key->type == EXPR_INT || key->type == EXPR_STRING) continue;
            EvalVal kv;
            eval_expr(key, ec, &kv);
            char kt[KEY_BUF];
            if (!probe_text_ci(&kv, s->ts->columns[ci].type, kt, sizeof(kt), col_is_ci(s->ts, ci)) && !kv.null) continue;
            MemIndex* ix = mi_get(ctx, db->name, s->ts, ci);
            if (!ix) continue;
            s->loaded = true;
            HeapFile* hf = heap_open(ctx->bp, s->ts->root_page_id, s->ts->num_pages);
            if (!hf) { free(conj.v); return "Failed to read the table"; }
            int cap = 0;
            const RidList* l = kv.null ? NULL : mi_lookup(ix, kt);
            for (int r = 0; l && r < l->n; r++) {
                Tuple* t = heap_get(hf, l->r[r], s->ts);
                if (t && !source_push(s, t, l->r[r], &cap)) { tuple_free(t); free(hf); free(conj.v); return "Out of memory"; }
            }
            free(hf);
        }
    }
    free(conj.v);
    if (!source_load(ctx, db->name, s, where, NULL, 0)) return sv_scan_cancelled() ? "Query cancelled" : "Failed to read the table";
    {   // righe mancanti per una pagina danneggiata: niente UPDATE / DELETE a metà
        static _Thread_local char dm[200];
        if (heap_damage(dm, sizeof(dm))) return dm;
    }
    int* idx = sv_malloc(sizeof(int) * (size_t)(s->n ? s->n : 1));
    if (!idx) return "Out of memory";
    int n = 0;
    Tuple* cur[1];
    ec->src = s;
    ec->nsrc = 1;
    ec->cur = cur;
    for (int i = 0; i < s->n; i++) {
        if (i && !(i & 255) && g_yield_hook && !ctx->trig_depth) g_yield_hook();
        cur[0] = s->rows[i];
        if (eval_cond(where, ec)) idx[n++] = i;
    }
    ec->cur = NULL;
    if (ec->err[0]) { free(idx); return ec->err; }
    *out_idx = idx;
    *out_n = n;
    return NULL;
}

// set_ci: spazio per num_sets indici di colonna (lo dà exec_update: la lista SET non ha più un tetto fisso)
static QueryResult* exec_update_cols(ExecCtx* ctx, ASTNode* n, int* set_ci) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->update_stmt.table_name);
    if (!ts) {
        if (catalog_get_view(ctx->catalog, db->name, n->update_stmt.table_name)) return result_error_msg("Cannot UPDATE a view");
        return result_error_msg("Table not found");
    }
    char msg[300];
    for (int k = 0; k < n->update_stmt.num_sets; k++) {
        const char* sc = n->update_stmt.set_cols[k];
        if (!executor_cols_ok(ctx, db->name, ts, AUTH_UPDATE, &sc, 1, msg, sizeof(msg))) return result_error_msg(msg);
    }
    if (!n->update_stmt.num_sets && !executor_priv_ok(ctx, db->name, ts->name, AUTH_UPDATE, msg, sizeof(msg))) return result_error_msg(msg);
    for (int k = 0; k < n->update_stmt.num_sets; k++) {
        set_ci[k] = catalog_get_col_index(ts, n->update_stmt.set_cols[k]);
        if (set_ci[k] < 0) return unknown_column_error(n->update_stmt.set_cols[k], "SET");
        const ASTExpr* sx = n->update_stmt.set_exprs[k];
        bool to_default = is_default_expr(sx) || (sx->type == EXPR_COLUMN && !sx->table_name[0] && !strcasecmp(sx->col_name, "DEFAULT"));
        if ((ts->columns[set_ci[k]].flags & COLF_GENERATED) && !to_default) {
            snprintf(msg, sizeof(msg), "The value specified for generated column '%.64s' in table '%.64s' is not allowed", ts->columns[set_ci[k]].name, ts->name);
            return result_error_msg(msg);
        }
    }
    Source s;
    memset(&s, 0, sizeof(s));
    sv_strlcpy(s.name, sizeof(s.name), ts->name);
    sv_strlcpy(s.table, sizeof(s.table), ts->name);
    s.ts = ts;
    BindCtx b;
    memset(&b, 0, sizeof(b));
    b.src = &s; b.nsrc = 1; b.mode = BIND_ROW; b.x = ctx; b.outer = ctx->trig_bind;
    b.clause = "SET";
    for (int k = 0; k < n->update_stmt.num_sets; k++) bind_expr(n->update_stmt.set_exprs[k], &b);
    b.clause = "WHERE";
    bind_expr(n->update_stmt.where, &b);
    if (b.err[0]) return result_error_msg(b.err);

    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.x = ctx;
    ec.outer = ctx->trig_eval;
    int* idx = NULL;
    int nm = 0;
    const char* fail = select_matches(ctx, db, &s, n->update_stmt.where, &ec, &idx, &nm);
    if (fail) { sv_strlcpy(msg, sizeof(msg), fail); source_free(&s); return result_error_msg(msg); }

    // nuove righe: tutte le espressioni usano i valori precedenti della riga
    Tuple** nt = sv_calloc((size_t)(nm ? nm : 1), sizeof(Tuple*));
    if (!nt) { free(idx); source_free(&s); return result_error_msg("Out of memory"); }
    Tuple* cur[1];
    ec.src = &s; ec.nsrc = 1; ec.cur = cur;
    for (int i = 0; i < nm && !fail; i++) {
        if (i && !(i & 255) && g_yield_hook && !ctx->trig_depth) g_yield_hook();   // (righe nuove: niente scritto ancora)
        Tuple* old = s.rows[idx[i]];
        cur[0] = old;
        nt[i] = tuple_clone(old, ts);
        if (!nt[i]) { fail = "Out of memory"; break; }
        for (int k = 0; k < n->update_stmt.num_sets; k++) {
            int ci = set_ci[k];
            Column* c = &ts->columns[ci];
            EvalVal v;
            const char* text;
            char dnow[40];
            if (is_default_expr(n->update_stmt.set_exprs[k])) {             // SET col = DEFAULT
                if (c->flags & COLF_GENERATED) continue;                       // la ricalcola gen_compute
                if ((!c->default_val[0] && !c->has_default) || !strcasecmp(c->default_val, "NULL")) text = NULL;
                else if (default_is_now(c->default_val)) { col_now_text(c->default_val, c->type, dnow, sizeof(dnow)); text = dnow; }
                else text = c->default_val;
            } else {
                eval_expr(n->update_stmt.set_exprs[k], &ec, &v);
                if (ec.err[0]) { fail = ec.err; break; }
                text = ev_store_text(&v);
            }
            if (!text && (!c->nullable || c->primary_key)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' cannot be NULL", c->name);
                fail = msg;
                break;
            }
            char* fixed = NULL;
            int wcode = 0;
            if (text && check_value(c, text, msg, sizeof(msg))) {
                if (sql_mode_strict() || !(fixed = coerce_value(c, text, &wcode))) { fail = msg; break; }   // senza strict (P4.5)
                if (wcode) warn_coerced(c, text, i + 1, wcode);
                text = fixed;
            }
            column_set_from_text(&nt[i]->values[ci], c, text);
            free(fixed);
        }
        if (!fail && has_generated(ts)) fail = gen_compute(ctx, ts, nt[i], msg, sizeof(msg));
    }
    ec.cur = NULL;

    // trigger BEFORE, modifiche (con le azioni a cascata delle chiavi esterne), controllo dei
    // vincoli, scrittura, trigger AFTER
    int affected = 0;
    if (!fail) fail = fire_triggers(ctx, db, ts, "UPDATE", true, false, NULL, NULL, set_ci, n->update_stmt.num_sets, msg, sizeof(msg));
    for (int i = 0; i < nm && !fail; i++)
        fail = fire_triggers(ctx, db, ts, "UPDATE", true, true, s.rows[idx[i]], nt[i], set_ci, n->update_stmt.num_sets, msg, sizeof(msg));
    for (int i = 0; i < nm && !fail; i++) definer_force(ctx, ts, nt[i]);
    if (!fail) {
        ChangeSet cs;
        memset(&cs, 0, sizeof(cs));
        cs.x = ctx;
        cs.db = db;
        for (int i = 0; i < nm && !fail; i++) {
            if (i && !(i & 255) && g_yield_hook && !ctx->trig_depth) g_yield_hook();
            if (cs_add(&cs, ts, s.rids[idx[i]], s.rows[idx[i]], nt[i], false, true) < 0) fail = "Out of memory";
            else nt[i] = NULL;                                   // ora appartiene all'insieme delle modifiche
        }
        if (!fail) fail = cs_cascade(&cs, msg, sizeof(msg));
        if (!fail) fail = fire_cascaded(ctx, db, &cs, true, msg, sizeof(msg));
        if (!fail) fail = cs_validate(&cs, msg, sizeof(msg));
        if (!fail && heap_damage(msg, sizeof(msg))) fail = msg;
        if (!fail) affected = cs_apply(&cs, msg, sizeof(msg), &fail);
        for (int i = 0; i < cs.n && !fail; i++)
            if (cs.v[i].direct)
                fail = fire_triggers(ctx, db, ts, "UPDATE", false, true, cs.v[i].old, cs.v[i].nt, set_ci, n->update_stmt.num_sets, msg, sizeof(msg));
        if (!fail) fail = fire_cascaded(ctx, db, &cs, false, msg, sizeof(msg));
        if (!fail) fail = fire_triggers(ctx, db, ts, "UPDATE", false, false, NULL, NULL, set_ci, n->update_stmt.num_sets, msg, sizeof(msg));
        for (int i = 0; i < cs.n && !fail; i++) if (cs.v[i].direct && cs.v[i].ts == ts) cap_add(ctx, ts, cs.v[i].nt);   // RETURNING
        cs_free(&cs);
    }
    for (int i = 0; i < nm; i++) if (nt[i]) tuple_free(nt[i]);
    free(nt);
    free(idx);
    source_free(&s);
    if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    return result_ok_msg(affected);
}

QueryResult* exec_update(ExecCtx* ctx, ASTNode* n) {
    int* set_ci = sv_malloc(sizeof(int) * ((size_t)n->update_stmt.num_sets + 1));
    if (!set_ci) return result_error_msg("Out of memory");
    QueryResult* r = exec_update_cols(ctx, n, set_ci);
    free(set_ci);
    return r;
}

QueryResult* exec_delete(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->delete_stmt.table_name);
    if (!ts) {
        if (catalog_get_view(ctx->catalog, db->name, n->delete_stmt.table_name)) return result_error_msg("Cannot DELETE from a view");
        return result_error_msg("Table not found");
    }
    {
        char pm[300];
        if (!executor_priv_ok(ctx, db->name, ts->name, AUTH_DELETE, pm, sizeof(pm))) return result_error_msg(pm);
    }
    Source s;
    memset(&s, 0, sizeof(s));
    sv_strlcpy(s.name, sizeof(s.name), ts->name);
    sv_strlcpy(s.table, sizeof(s.table), ts->name);
    s.ts = ts;
    BindCtx b;
    memset(&b, 0, sizeof(b));
    b.src = &s; b.nsrc = 1; b.mode = BIND_ROW; b.clause = "WHERE"; b.x = ctx; b.outer = ctx->trig_bind;
    bind_expr(n->delete_stmt.where, &b);
    if (b.err[0]) return result_error_msg(b.err);

    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.x = ctx;
    ec.outer = ctx->trig_eval;
    int* idx = NULL;
    int nm = 0;
    char msg[300];
    const char* fail = select_matches(ctx, db, &s, n->delete_stmt.where, &ec, &idx, &nm);
    if (fail) { sv_strlcpy(msg, sizeof(msg), fail); source_free(&s); return result_error_msg(msg); }

    int affected = 0;
    ChangeSet cs;
    memset(&cs, 0, sizeof(cs));
    cs.x = ctx;
    cs.db = db;
    if (!fail) fail = fire_triggers(ctx, db, ts, "DELETE", true, false, NULL, NULL, NULL, 0, msg, sizeof(msg));
    for (int i = 0; i < nm && !fail; i++)
        fail = fire_triggers(ctx, db, ts, "DELETE", true, true, s.rows[idx[i]], NULL, NULL, 0, msg, sizeof(msg));
    for (int i = 0; i < nm && !fail; i++)
        if (cs_add(&cs, ts, s.rids[idx[i]], s.rows[idx[i]], NULL, false, true) < 0) fail = "Out of memory";
    if (!fail) fail = cs_cascade(&cs, msg, sizeof(msg));
    if (!fail) fail = fire_cascaded(ctx, db, &cs, true, msg, sizeof(msg));
    if (!fail) fail = cs_validate(&cs, msg, sizeof(msg));
    if (!fail) affected = cs_apply(&cs, msg, sizeof(msg), &fail);
    for (int i = 0; i < cs.n && !fail; i++)
        if (cs.v[i].direct) fail = fire_triggers(ctx, db, ts, "DELETE", false, true, cs.v[i].old, NULL, NULL, 0, msg, sizeof(msg));
    if (!fail) fail = fire_cascaded(ctx, db, &cs, false, msg, sizeof(msg));
    if (!fail) fail = fire_triggers(ctx, db, ts, "DELETE", false, false, NULL, NULL, NULL, 0, msg, sizeof(msg));
    for (int i = 0; i < cs.n && !fail; i++) if (cs.v[i].direct && cs.v[i].ts == ts) cap_add(ctx, ts, cs.v[i].old);   // RETURNING
    cs_free(&cs);
    free(idx);
    source_free(&s);
    if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    return result_ok_msg(affected);
}


// ── UPDATE / DELETE con più tabelle, alias, ORDER BY / LIMIT (MySQL) ──
// 1. per ogni tabella bersaglio una SELECT sulla stessa FROM / WHERE / ORDER BY / LIMIT raccoglie la
//    chiave (primaria, o tutte le colonne) delle righe da toccare e, per UPDATE, i nuovi valori;
// 2. poi le righe vengono cancellate / aggiornate per chiave con statement semplici (vincoli, trigger,
//    chiavi esterne come sempre). Tutte le SELECT vengono prima di ogni modifica, come in MySQL.

void sql_lit(TextBuf* tb, const char* v) {
    if (!v) { tb_put(tb, "NULL", 4); return; }
    tb_put(tb, "'", 1);
    for (const char* p = v; *p; p++) { if (*p == '\'' || *p == '\\') tb_put(tb, p, 1); tb_put(tb, p, 1); }
    tb_put(tb, "'", 1);
}

void sql_ident(TextBuf* tb, const char* name) {
    tb_put(tb, "`", 1);
    for (const char* p = name; *p; p++) { if (*p == '`') tb_put(tb, "`", 1); tb_put(tb, p, 1); }
    tb_put(tb, "`", 1);
}

static bool is_from_keyword(const char* w) {
    static const char* const K[] = { "ON", "USING", "JOIN", "INNER", "LEFT", "RIGHT", "CROSS", "NATURAL", "STRAIGHT_JOIN",
                                     "OUTER", "WHERE", "FULL", "SET", "ORDER", "LIMIT", "GROUP" };
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) if (!strcasecmp(w, K[i])) return true;
    return false;
}

// coppie alias -> tabella della clausola FROM (testo); un nome senza alias è alias di sé stesso
static int from_aliases(const char* from, char out[][2][SV_MAX_NAME_LEN], int max) {
    TokenList* tk = lexer_tokenize(from);
    if (!tk) return 0;
    int n = 0, depth = 0;
    bool expect_table = true;
    for (int i = 0; i < tk->count && n < max; i++) {
        Token* t = &tk->tokens[i];
        if (t->type == TOK_EOF) break;
        if (t->type == TOK_LPAREN) { depth++; continue; }
        if (t->type == TOK_RPAREN) { depth--; continue; }
        if (depth > 0) continue;
        if (t->type == TOK_COMMA || t->type == TOK_JOIN) { expect_table = true; continue; }
        if (!expect_table || t->type != TOK_IDENTIFIER || is_from_keyword(t->text)) continue;
        expect_table = false;
        int j = i;
        if (j + 2 < tk->count && tk->tokens[j + 1].type == TOK_DOT && tk->tokens[j + 2].type == TOK_IDENTIFIER) j += 2;   // db.tabella
        sv_strlcpy(out[n][1], SV_MAX_NAME_LEN, tk->tokens[j].text);
        sv_strlcpy(out[n][0], SV_MAX_NAME_LEN, tk->tokens[j].text);
        int k = j + 1;
        if (k < tk->count && tk->tokens[k].type == TOK_AS) k++;
        if (k < tk->count && tk->tokens[k].type == TOK_IDENTIFIER && !is_from_keyword(tk->tokens[k].text)) {
            sv_strlcpy(out[n][0], SV_MAX_NAME_LEN, tk->tokens[k].text);
            j = k;
        }
        n++;
        i = j;
    }
    lexer_free(tk);
    return n;
}

static QueryResult* run_sql_select(ExecCtx* ctx, const char* sql) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r;
    if (!pr || !pr->success || pr->count != 1) r = result_error_msg(pr && pr->error[0] ? pr->error : "Out of memory");
    else r = run_select_ex(ctx, pr->statements[0], 0, false, false);
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return r;
}

QueryResult* exec_update(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_delete(ExecCtx* ctx, ASTNode* n);

static QueryResult* run_sql_dml(ExecCtx* ctx, const char* sql) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r;
    if (!pr || !pr->success || pr->count != 1) r = result_error_msg(pr && pr->error[0] ? pr->error : "Out of memory");
    else r = pr->statements[0]->type == NODE_DELETE ? exec_delete(ctx, pr->statements[0]) : exec_update(ctx, pr->statements[0]);
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return r;
}

typedef struct {
    char         alias[SV_MAX_NAME_LEN];
    char         table[SV_MAX_NAME_LEN];
    int          idcols[SV_MAX_COLUMNS];   // colonne che identificano la riga
    int          nid;
    int*         sets;                     // UPDATE: indici in n->update_stmt (colonne di questa tabella); num_sets posti
    int          nsets;
    QueryResult* rows;
} DmlTarget;

// setbuf: 8 * num_sets interi, una fetta per tabella bersaglio (exec_dml_multi)
// al: SV_MAX_DML_TABLES alias del FROM; tg: SV_MAX_DML_TABLES bersagli; setbuf: SV_MAX_DML_TABLES × num_sets
static QueryResult* exec_dml_multi_impl(ExecCtx* ctx, ASTNode* n, int* setbuf, char (*al)[2][SV_MAX_NAME_LEN], DmlTarget* tg) {
    bool del = n->type == NODE_DELETE;
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    const char* from = del ? n->delete_stmt.multi_from : n->update_stmt.multi_from;
    const char* where = del ? n->delete_stmt.multi_where : n->update_stmt.multi_where;
    const char* ol = del ? n->delete_stmt.order_limit : n->update_stmt.order_limit;
    // (P3.12: erano 16 alias: un bersaglio oltre la 16ª tabella del FROM risultava "Unknown table")
    int nal = from_aliases(from, al, SV_MAX_DML_TABLES);
    if (nal == 0) return result_error_msg("No table in the FROM clause");
    if (ol && nal > 1) return result_error_msg("ORDER BY / LIMIT cannot be used with more than one table (as in MySQL)");
    int ntg = 0;
    char msg[400];
    // tabelle bersaglio
    if (del) {
        // (P3.12: oltre l'8ª tabella le altre erano ignorate senza errore: le loro righe restavano; ora 61)
        if (n->delete_stmt.num_targets > SV_MAX_DML_TABLES) {
            snprintf(msg, sizeof(msg), "Too many tables in DELETE (max %d)", SV_MAX_DML_TABLES);
            return result_error_msg(msg);
        }
        for (int i = 0; i < n->delete_stmt.num_targets; i++) {
            memset(&tg[ntg], 0, sizeof(tg[ntg]));
            sv_strlcpy(tg[ntg].alias, sizeof(tg[ntg].alias), n->delete_stmt.targets[i]);
            ntg++;
        }
    } else {
        for (int k = 0; k < n->update_stmt.num_sets; k++) {
            const char* q = n->update_stmt.set_tables[k][0] ? n->update_stmt.set_tables[k] : al[0][0];
            if (!q[0] || nal == 1) q = al[0][0];
            int f = -1;
            for (int i = 0; i < ntg; i++) if (!strcasecmp(tg[i].alias, q)) f = i;
            if (f < 0) {
                if (ntg >= SV_MAX_DML_TABLES) {
                    snprintf(msg, sizeof(msg), "Too many tables in UPDATE (max %d)", SV_MAX_DML_TABLES);
                    return result_error_msg(msg);
                }
                memset(&tg[ntg], 0, sizeof(tg[ntg]));
                sv_strlcpy(tg[ntg].alias, sizeof(tg[ntg].alias), q);
                tg[ntg].sets = setbuf + (size_t)ntg * (size_t)n->update_stmt.num_sets;
                f = ntg++;
            }
            tg[f].sets[tg[f].nsets++] = k;
        }
    }
    for (int i = 0; i < ntg; i++) {
        int a = -1;
        for (int k = 0; k < nal; k++) if (!strcasecmp(al[k][0], tg[i].alias)) a = k;
        if (a < 0) for (int k = 0; k < nal; k++) if (!strcasecmp(al[k][1], tg[i].alias)) a = k;
        if (a < 0) { snprintf(msg, sizeof(msg), "Unknown table '%.64s' in %s", tg[i].alias, del ? "DELETE" : "UPDATE"); return result_error_msg(msg); }
        sv_strlcpy(tg[i].alias, sizeof(tg[i].alias), al[a][0]);
        sv_strlcpy(tg[i].table, sizeof(tg[i].table), al[a][1]);
        TableSchema* ts = catalog_get_table(ctx->catalog, db->name, tg[i].table);
        if (!ts) { snprintf(msg, sizeof(msg), "Table '%.64s' not found", tg[i].table); return result_error_msg(msg); }
        if (!executor_priv_ok(ctx, db->name, ts->name, del ? AUTH_DELETE : AUTH_UPDATE, msg, sizeof(msg))) return result_error_msg(msg);
        for (int k = 0; k < ts->num_constraints && !tg[i].nid; k++)
            if (ts->constraints[k].kind == CONS_PRIMARY)
                for (int j = 0; j < ts->constraints[k].ncols; j++) tg[i].idcols[tg[i].nid++] = ts->constraints[k].cols[j];
        if (!tg[i].nid) for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) tg[i].idcols[tg[i].nid++] = c;
        if (!tg[i].nid) for (int c = 0; c < ts->num_columns; c++) tg[i].idcols[tg[i].nid++] = c;
        for (int s = 0; s < tg[i].nsets; s++)
            if (catalog_get_col_index(ts, n->update_stmt.set_cols[tg[i].sets[s]]) < 0)
                return unknown_column_error(n->update_stmt.set_cols[tg[i].sets[s]], "UPDATE");
    }
    // 1. le righe da toccare (tutte prima di cambiare qualcosa)
    QueryResult* fail = NULL;
    for (int i = 0; i < ntg && !fail; i++) {
        TableSchema* ts = catalog_get_table(ctx->catalog, db->name, tg[i].table);
        TextBuf q = {0};
        tb_put(&q, "SELECT ", 7);
        for (int k = 0; k < tg[i].nid; k++) {
            if (k) tb_put(&q, ", ", 2);
            sql_ident(&q, tg[i].alias);
            tb_put(&q, ".", 1);
            sql_ident(&q, ts->columns[tg[i].idcols[k]].name);
        }
        for (int s = 0; s < tg[i].nsets; s++) {
            const char* t = n->update_stmt.set_texts[tg[i].sets[s]];
            tb_put(&q, ", (", 3);
            tb_put(&q, t ? t : "NULL", strlen(t ? t : "NULL"));
            tb_put(&q, ")", 1);
        }
        tb_put(&q, " FROM ", 6);
        tb_put(&q, from, strlen(from));
        if (where) { tb_put(&q, " WHERE ", 7); tb_put(&q, where, strlen(where)); }
        if (ol) { tb_put(&q, " ", 1); tb_put(&q, ol, strlen(ol)); }
        tb_put(&q, "", 1);
        if (q.oom) { free(q.p); fail = result_error_msg("Out of memory"); break; }
        tg[i].rows = run_sql_select(ctx, q.p);
        free(q.p);
        if (!tg[i].rows || !tg[i].rows->success) { fail = tg[i].rows; tg[i].rows = NULL; }
    }
    // 2. le modifiche, per chiave
    long long affected = 0;
    for (int i = 0; i < ntg && !fail; i++) {
        TableSchema* ts = catalog_get_table(ctx->catalog, db->name, tg[i].table);
        QueryResult* r = tg[i].rows;
        StrMap seen = {0};
        bool single = tg[i].nid == 1;
        TextBuf batch = {0};
        int inb = 0;
        for (int row = 0; row <= r->num_rows && !fail; row++) {
            bool flush = row == r->num_rows || (del && single && inb >= 500);
            if (flush && inb) {                                    // DELETE ... WHERE id IN (...)
                tb_put(&batch, ")", 1);
                tb_put(&batch, "", 1);
                QueryResult* d = batch.oom ? result_error_msg("Out of memory") : run_sql_dml(ctx, batch.p);
                free(batch.p);
                memset(&batch, 0, sizeof(batch));
                inb = 0;
                if (!d || !d->success) { fail = d ? d : result_error_msg("Out of memory"); break; }
                affected += d->rows_affected;
                db_result_free(d);
            }
            if (row == r->num_rows) break;
            const Row* rw = &r->rows[row];
            // una riga legata a più righe delle altre tabelle si tocca una volta sola
            TextBuf key = {0};
            for (int k = 0; k < tg[i].nid; k++) {
                const Cell* cl = &rw->cells[k];
                tb_put(&key, cl->is_null ? "\x01" : cl->value, strlen(cl->is_null ? "\x01" : cl->value));
                tb_put(&key, "\x02", 1);
            }
            tb_put(&key, "", 1);
            char kb[KEY_BUF];
            key_text(kb, sizeof(kb), key.p ? key.p : "");
            free(key.p);
            SMSlot* sl = sm_slot(&seen, kb, true);
            if (!sl) { fail = result_error_msg("Out of memory"); break; }
            if (sl->val >= 0) continue;
            sl->val = 1;
            if (del && single) {
                if (!inb) { tb_put(&batch, "DELETE FROM ", 12); sql_ident(&batch, ts->name); tb_put(&batch, " WHERE ", 7); sql_ident(&batch, ts->columns[tg[i].idcols[0]].name); tb_put(&batch, " IN (", 5); }
                else tb_put(&batch, ", ", 2);
                sql_lit(&batch, rw->cells[0].is_null ? NULL : rw->cells[0].value);
                inb++;
                continue;
            }
            TextBuf st = {0};
            if (del) { tb_put(&st, "DELETE FROM ", 12); sql_ident(&st, ts->name); }
            else {
                tb_put(&st, "UPDATE ", 7);
                sql_ident(&st, ts->name);
                tb_put(&st, " SET ", 5);
                for (int s = 0; s < tg[i].nsets; s++) {
                    if (s) tb_put(&st, ", ", 2);
                    sql_ident(&st, n->update_stmt.set_cols[tg[i].sets[s]]);
                    tb_put(&st, " = ", 3);
                    const Cell* cl = &rw->cells[tg[i].nid + s];
                    sql_lit(&st, cl->is_null ? NULL : cl->value);
                }
            }
            tb_put(&st, " WHERE ", 7);
            for (int k = 0; k < tg[i].nid; k++) {
                if (k) tb_put(&st, " AND ", 5);
                sql_ident(&st, ts->columns[tg[i].idcols[k]].name);
                const Cell* cl = &rw->cells[k];
                if (cl->is_null) tb_put(&st, " IS NULL", 8);
                else { tb_put(&st, " = ", 3); sql_lit(&st, cl->value); }
            }
            tb_put(&st, "", 1);
            QueryResult* d = st.oom ? result_error_msg("Out of memory") : run_sql_dml(ctx, st.p);
            free(st.p);
            if (!d || !d->success) { fail = d ? d : result_error_msg("Out of memory"); break; }
            affected += d->rows_affected;
            db_result_free(d);
            ts = catalog_get_table(ctx->catalog, db->name, tg[i].table);
        }
        free(batch.p);
        sm_free(&seen);
    }
    for (int i = 0; i < ntg; i++) db_result_free(tg[i].rows);
    if (fail) return fail;
    snprintf(msg, sizeof(msg), "%lld", affected);
    return result_ok_msg((int)affected);
}

QueryResult* exec_dml_multi(ExecCtx* ctx, ASTNode* n) {
    size_t ns = n->type == NODE_DELETE ? 0 : (size_t)n->update_stmt.num_sets;
    int* setbuf = sv_calloc(SV_MAX_DML_TABLES * ns + 1, sizeof(int));
    char (*al)[2][SV_MAX_NAME_LEN] = sv_calloc(SV_MAX_DML_TABLES, sizeof(*al));
    DmlTarget* tg = sv_calloc(SV_MAX_DML_TABLES, sizeof(DmlTarget));   // ~4 KB l'uno: sullo stack erano 8 (33 KB)
    QueryResult* r = setbuf && al && tg ? exec_dml_multi_impl(ctx, n, setbuf, al, tg) : result_error_msg("Out of memory");
    free(setbuf);
    free(al);
    free(tg);
    return r;
}

// ── INSERT IGNORE / REPLACE / ON DUPLICATE KEY UPDATE (MySQL) ──
// Le righe vanno una alla volta come INSERT normali (trigger, vincoli, AUTO_INCREMENT come sempre);
// una riga respinta per una chiave duplicata viene saltata (IGNORE), sostituisce le righe in
// conflitto (REPLACE) o aggiorna la riga esistente (ON DUPLICATE KEY UPDATE, con VALUES(col)).

static ASTExpr* lit_expr(const char* text) {
    ASTExpr* e = sv_calloc(1, sizeof(ASTExpr));
    if (!e) return NULL;
    if (!text) { e->type = EXPR_NULL; return e; }
    e->type = EXPR_STRING;
    e->str_val = sv_strdup(text);
    if (!e->str_val) { free(e); return NULL; }
    return e;
}

// VALUES(col) e alias.col -> il valore proposto per col
static ASTExpr* dup_subst(ASTExpr* e, const TableSchema* ts, const char* alias) {
    if (!e) return NULL;
    if (e->type == EXPR_FUNC && !strcmp(e->func, "VALUES") && e->nargs == 1 && e->args[0]->type == EXPR_COLUMN) {
        int ci = catalog_get_col_index((TableSchema*)ts, e->args[0]->col_name);
        if (ci >= 0) { ASTExpr* l = lit_expr(ci < g_dup.ncols ? g_dup.text[ci] : NULL); ast_expr_free(e); return l; }
    }
    if (e->type == EXPR_COLUMN && alias[0] && !strcasecmp(e->table_name, alias)) {
        int ci = catalog_get_col_index((TableSchema*)ts, e->col_name);
        if (ci >= 0) { ASTExpr* l = lit_expr(ci < g_dup.ncols ? g_dup.text[ci] : NULL); ast_expr_free(e); return l; }
    }
    e->left = dup_subst(e->left, ts, alias);
    e->right = dup_subst(e->right, ts, alias);
    for (int i = 0; i < e->nargs; i++) e->args[i] = dup_subst(e->args[i], ts, alias);
    return e;
}

// WHERE chiave = valori della riga in conflitto
static ASTExpr* dup_where(const TableSchema* ts, char* err, size_t errn) {
    char sql[4096];
    size_t o = 0;
    for (int k = 0; k < g_dup.nkey && o < sizeof(sql) - 200; k++) {
        int ci = g_dup.keycols[k];
        const char* v = ci < g_dup.ncols ? g_dup.text[ci] : NULL;
        o += (size_t)snprintf(sql + o, sizeof(sql) - o, "%s`%s` = '", k ? " AND " : "", ts->columns[ci].name);
        for (const char* q = v ? v : ""; *q && o < sizeof(sql) - 8; q++) {
            if (*q == '\'' || *q == '\\') sql[o++] = *q;
            sql[o++] = *q;
        }
        o += (size_t)snprintf(sql + o, sizeof(sql) - o, "'");
    }
    TokenList* tk = lexer_tokenize(sql);
    ASTExpr* e = tk ? parser_parse_expr(tk, err, errn) : NULL;
    if (tk) lexer_free(tk);
    return e;
}

QueryResult* exec_insert_mysql(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->insert_stmt.table_name);
    if (!ts) return exec_insert(ctx, n);                         // il messaggio giusto lo dà exec_insert
    {   // REPLACE cancella le righe in conflitto, ON DUPLICATE KEY UPDATE le aggiorna
        char pm[300];
        if (!executor_cols_ok(ctx, db->name, ts, AUTH_INSERT, (const char* const*)n->insert_stmt.columns, n->insert_stmt.num_cols, pm, sizeof(pm)) ||
            (n->insert_stmt.mode == INS_REPLACE && !executor_priv_ok(ctx, db->name, ts->name, AUTH_DELETE, pm, sizeof(pm))))
            return result_error_msg(pm);
        for (int k = 0; k < n->insert_stmt.num_dup; k++) {
            const char* dc = n->insert_stmt.dup_cols[k];
            if (!executor_cols_ok(ctx, db->name, ts, AUTH_UPDATE, &dc, 1, pm, sizeof(pm))) return result_error_msg(pm);
        }
    }
    char tsname[SV_MAX_NAME_LEN];
    sv_strlcpy(tsname, sizeof(tsname), ts->name);
    // righe: i VALUES, o il risultato della SELECT trasformato in letterali
    ASTExpr** vals = n->insert_stmt.values;
    int nrows = n->insert_stmt.num_rows, nv = n->insert_stmt.num_values;
    ASTExpr** owned = NULL;
    if (n->insert_stmt.select) {
        QueryResult* sr = run_select_ex(ctx, n->insert_stmt.select, 0, false, false);
        if (!sr || !sr->success) return sr ? sr : result_error_msg("Out of memory");
        nrows = sr->num_rows;
        nv = sr->num_cols;
        owned = sv_calloc((size_t)(nrows * nv) + 1, sizeof(ASTExpr*));
        for (int r = 0; owned && r < nrows; r++)
            for (int c = 0; c < nv; c++) {
                const Cell* cell = &sr->rows[r].cells[c];
                owned[r * nv + c] = lit_expr(cell->is_null ? NULL : cell->value);
            }
        db_result_free(sr);
        if (!owned) return result_error_msg("Out of memory");
        vals = owned;
    }
    long long affected = 0;
    int64_t last_id = 0;
    QueryResult* fail = NULL;
    for (int i = 0; i < nrows && !fail; i++) {
        ASTNode one = *n;                                        // copia superficiale: niente da liberare
        one.insert_stmt.select = NULL;
        one.insert_stmt.values = vals + (size_t)i * (size_t)nv;
        one.insert_stmt.num_rows = 1;
        one.insert_stmt.num_values = nv;
        one.insert_stmt.mode = INS_NORMAL;
        one.insert_stmt.num_dup = 0;
        for (int attempt = 0; attempt < SV_MAX_CONSTRAINTS + 2 && !fail; attempt++) {
            dup_clear();
            QueryResult* r = exec_insert(ctx, &one);
            if (r && r->success) {
                affected += r->rows_affected;
                if (r->last_insert_id && !last_id) last_id = r->last_insert_id;   // il primo, come MySQL
                db_result_free(r);
                break;
            }
            if (!r || !g_dup.set || (n->insert_stmt.mode == INS_NORMAL && n->insert_stmt.num_dup == 0)) { fail = r ? r : result_error_msg("Out of memory"); break; }
            db_result_free(r);
            if (n->insert_stmt.mode == INS_IGNORE && n->insert_stmt.num_dup == 0) break;      // riga saltata
            char err[300] = "";
            ASTExpr* where = dup_where(ts, err, sizeof(err));
            if (!where) { fail = result_error_msg(err[0] ? err : "Out of memory"); break; }
            ASTNode op;
            memset(&op, 0, sizeof(op));
            if (n->insert_stmt.mode == INS_REPLACE) {            // via le righe in conflitto, poi di nuovo l'INSERT
                op.type = NODE_DELETE;
                sv_strlcpy(op.delete_stmt.table_name, sizeof(op.delete_stmt.table_name), tsname);
                op.delete_stmt.where = where;
                QueryResult* d = exec_delete(ctx, &op);
                ast_expr_free(where);
                if (!d || !d->success) { fail = d ? d : result_error_msg("Out of memory"); break; }
                affected += d->rows_affected;
                db_result_free(d);
                continue;
            }
            op.type = NODE_UPDATE;                               // ON DUPLICATE KEY UPDATE
            sv_strlcpy(op.update_stmt.table_name, sizeof(op.update_stmt.table_name), tsname);
            op.update_stmt.where = where;
            op.update_stmt.set_cols = n->insert_stmt.dup_cols;  // gli stessi nomi (non si liberano qui)
            op.update_stmt.set_exprs = sv_calloc((size_t)n->insert_stmt.num_dup + 1, sizeof(ASTExpr*));
            if (!op.update_stmt.set_exprs) { ast_expr_free(where); fail = result_error_msg("Out of memory"); break; }
            op.update_stmt.num_sets = n->insert_stmt.num_dup;
            for (int k = 0; k < n->insert_stmt.num_dup; k++)
                op.update_stmt.set_exprs[k] = dup_subst(ast_expr_clone(n->insert_stmt.dup_exprs[k]), ts, n->insert_stmt.row_alias);
            QueryResult* u = exec_update(ctx, &op);
            for (int k = 0; k < op.update_stmt.num_sets; k++) ast_expr_free(op.update_stmt.set_exprs[k]);
            free(op.update_stmt.set_exprs);
            ast_expr_free(where);
            if (!u || !u->success) { fail = u ? u : result_error_msg("Out of memory"); break; }
            affected += u->rows_affected > 0 ? 2 : 0;            // come MySQL: 2 = riga esistente aggiornata
            db_result_free(u);
            break;
        }
        ts = catalog_get_table(ctx->catalog, db->name, tsname);
        if (!ts) break;
    }
    dup_clear();
    if (owned) { for (int i = 0; i < nrows * nv; i++) ast_expr_free(owned[i]); free(owned); }
    if (fail) return fail;
    QueryResult* ok = result_ok_msg((int)affected);
    if (ok && last_id > 0) ok->last_insert_id = (long long)last_id;
    if (last_id > 0) g_last_insert_id = last_id;              // ogni riga l'aveva impostato al suo id
    return ok;
}

// ── P4.6: LOAD DATA [LOCAL] INFILE (CSV / TSV) ───────────────────
// Il file si legge a blocchi (mai intero in memoria); ogni riga passa dal normale INSERT, così valgono vincoli,
// trigger, AUTO_INCREMENT, colonne generate, REPLACE / IGNORE e gli avvisi di P4.5.
typedef struct {
    FILE*  f;
    char*  buf;
    size_t len, cap, start;
    bool   eof, err;
} LdReader;

static bool ld_fill(LdReader* rd) {
    if (rd->eof || rd->err) return false;
    if (rd->start) {
        memmove(rd->buf, rd->buf + rd->start, rd->len - rd->start);
        rd->len -= rd->start;
        rd->start = 0;
    }
    if (rd->len + 65536 > rd->cap) {
        size_t nc = rd->cap ? rd->cap : 65536;
        while (nc < rd->len + 65536) nc *= 2;
        char* nb = sv_realloc(rd->buf, nc);
        if (!nb) { rd->err = true; return false; }
        rd->buf = nb;
        rd->cap = nc;
    }
    size_t got = fread(rd->buf + rd->len, 1, 65536, rd->f);
    if (!got) {
        if (ferror(rd->f)) rd->err = true;
        rd->eof = true;
        return false;
    }
    rd->len += got;
    return true;
}

static bool ld_at(const char* p, size_t n, const char* t, size_t tl) {
    return tl && tl <= n && p[0] == t[0] && !memcmp(p, t, tl);
}

static const char* ld_hit(const char* p, size_t n, const char* t, size_t tl) {
    if (!p || !tl || tl > n) return NULL;
    for (size_t i = 0; i + tl <= n; i++)
        if (p[i] == t[0] && !memcmp(p + i, t, tl)) return p + i;
    return NULL;
}

// una riga senza il terminatore; *out punta nel buffer del lettore (valido fino alla riga successiva)
static bool ld_line(LdReader* rd, const char* term, size_t tl, const char** out, size_t* outn) {
    for (;;) {
        const char* base = rd->buf ? rd->buf + rd->start : NULL;
        size_t have = rd->len - rd->start;
        const char* hit = ld_hit(base, have, term, tl);
        if (hit) {
            *out = base;
            *outn = (size_t)(hit - base);
            rd->start = (size_t)(hit - rd->buf) + tl;
            return true;
        }
        if (rd->eof) {
            if (have) {
                *out = base;
                *outn = have;
                rd->start = rd->len;
                return true;
            }
            return false;
        }
        if (!ld_fill(rd) && rd->err) return false;
    }
}

// sequenza di escape di MySQL dentro un campo (\0 resta NUL nella forma interna del motore)
static size_t ld_escape(char* out, size_t o, char e) {
    switch (e) {
        case '0': out[o++] = SV_BIN_ESC; out[o++] = (char)0x80; break;
        case 'b': out[o++] = '\b'; break;
        case 'n': out[o++] = '\n'; break;
        case 'r': out[o++] = '\r'; break;
        case 't': out[o++] = '\t'; break;
        case 'Z': out[o++] = 0x1A; break;
        default:  out[o++] = e; break;                 // \\ \' \" \% e anche \N fuori dal campo intero
    }
    return o;
}

// divide una riga nei campi decodificandoli in "out"; fld[i] = NULL per \N; *extra = più campi di maxf
static int ld_split(const ASTNode* n, const char* line, size_t len, char* out, char** fld, int maxf, bool* extra) {
    const char* term = n->load_stmt.fields_term;
    size_t tl = strlen(term);
    char encl = n->load_stmt.fields_encl && n->load_stmt.fields_encl[0] ? n->load_stmt.fields_encl[0] : 0;
    char esc  = n->load_stmt.fields_esc && n->load_stmt.fields_esc[0] ? n->load_stmt.fields_esc[0] : 0;
    size_t p = 0, o = 0;
    int k = 0;
    *extra = false;
    if (!len) return 0;                                // riga vuota: saltata
    for (;;) {
        if (k >= maxf) { *extra = true; break; }
        size_t start = o;
        bool isnull = false;
        if (encl && p < len && line[p] == encl) {      // campo fra apici: gli apici doppi valgono uno solo
            p++;
            while (p < len) {
                char c = line[p];
                if (esc && c == esc && p + 1 < len) { p++; o = ld_escape(out, o, line[p++]); continue; }
                if (c == encl) {
                    if (p + 1 < len && line[p + 1] == encl) { out[o++] = c; p += 2; continue; }
                    p++;
                    break;
                }
                out[o++] = c;
                p++;
            }
            while (p < len && !ld_at(line + p, len - p, term, tl)) p++;   // (indulgenti: spazi dopo l'apice)
        } else if (esc && p + 1 < len && line[p] == esc && line[p + 1] == 'N' &&
                   (p + 2 >= len || ld_at(line + p + 2, len - p - 2, term, tl))) {
            isnull = true;                             // \N da solo = NULL (la stringa vuota non lo è)
            p += 2;
        } else {
            while (p < len && !ld_at(line + p, len - p, term, tl)) {
                char c = line[p];
                if (esc && c == esc && p + 1 < len) { p++; o = ld_escape(out, o, line[p++]); }
                else { out[o++] = c; p++; }
            }
        }
        out[o++] = '\0';
        fld[k++] = isnull ? NULL : out + start;
        if (p < len) { p += tl; continue; }
        break;
    }
    return k;
}

QueryResult* exec_load_data(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->load_stmt.table_name);
    if (!ts) {
        if (catalog_get_view(ctx->catalog, db->name, n->load_stmt.table_name))
            return result_error_msg("Cannot INSERT into a view");
        return result_error_msg("Table not found");
    }
    char msg[400];
    if (!executor_priv_ok(ctx, db->name, ts->name, AUTH_INSERT, msg, sizeof(msg))) return result_error_msg(msg);
    if (n->load_stmt.mode == INS_REPLACE && !executor_priv_ok(ctx, db->name, ts->name, AUTH_DELETE, msg, sizeof(msg)))
        return result_error_msg(msg);
    // FILE: leggere un file del server è un privilegio globale da amministratore, come in MySQL (senza utente si è root).
    // LOCAL sul protocollo MySQL ha il file del client (flag di sopra): niente privilegio; un LOCAL eseguito nel motore
    // legge un file del server e resta soggetto a FILE.
    bool need_file = !n->load_stmt.local || !g_client_local_infile;
    if (need_file && ctx->user && ctx->user[0] &&
        (auth_privs(ctx->user, "*", "*") & AUTH_ALL) != AUTH_ALL) {
        snprintf(msg, sizeof(msg), "Access denied for user '%.63s': LOAD DATA needs the FILE privilege (administrator)", ctx->user);
        return result_error_msg(msg);
    }

    int vis[SV_MAX_COLUMNS], nvis = 0;                   // senza elenco: le colonne visibili (non quelle degli indici funzionali)
    for (int c = 0; c < ts->num_columns && nvis < SV_MAX_COLUMNS; c++)
        if (!(ts->columns[c].flags & COLF_HIDDEN)) vis[nvis++] = c;
    int nfile = n->load_stmt.num_cols ? n->load_stmt.num_cols : nvis;
    int nset = n->load_stmt.num_sets;
    int ncols = nfile + nset;
    if (nfile <= 0) return result_error_msg("The table has no columns");
    // nomi delle colonne da caricare: quelle del file, poi quelle del SET
    const char** names = sv_malloc(sizeof(char*) * (size_t)ncols);
    char** colown = sv_calloc((size_t)ncols, sizeof(char*));
    if (!names || !colown) { free(names); free(colown); return result_error_msg("Out of memory"); }
    for (int k = 0; k < ncols; k++)
        names[k] = k < nfile ? (n->load_stmt.num_cols ? n->load_stmt.columns[k] : ts->columns[vis[k]].name)
                             : n->load_stmt.set_cols[k - nfile];
    for (int k = 0; k < ncols; k++) {
        int ci = catalog_get_col_index(ts, names[k]);
        if (ci < 0) {
            QueryResult* er = unknown_column_error(names[k], "LOAD DATA");
            for (int j = 0; j < k; j++) free(colown[j]);
            free(colown); free(names);
            return er;
        }
        for (int j = 0; j < k; j++)
            if (catalog_get_col_index(ts, names[j]) == ci) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is listed twice", ts->columns[ci].name);
                for (int q = 0; q < k; q++) free(colown[q]);
                free(colown); free(names);
                return result_error_msg(msg);
            }
        colown[k] = sv_strdup(names[k]);
        if (!colown[k]) {
            for (int j = 0; j < k; j++) free(colown[j]);
            free(colown); free(names);
            return result_error_msg("Out of memory");
        }
    }
    free(names);

    FILE* f = fopen(n->load_stmt.path, "rb");
    if (!f) {
        snprintf(msg, sizeof(msg), "File '%.300s' not found (Errcode: %d \"%.60s\")", n->load_stmt.path, errno, strerror(errno));
        for (int k = 0; k < ncols; k++) free(colown[k]);
        free(colown);
        return result_error_msg(msg);
    }
    LdReader rd;
    memset(&rd, 0, sizeof(rd));
    rd.f = f;
    const char* lterm = n->load_stmt.lines_term;
    size_t ltl = strlen(lterm);
    const char* lstart = n->load_stmt.lines_start;
    size_t lsl = strlen(lstart);

    ASTNode ins;                                       // INSERT sintetico: una riga per volta
    memset(&ins, 0, sizeof(ins));
    ins.type = NODE_INSERT;
    sv_strlcpy(ins.insert_stmt.table_name, sizeof(ins.insert_stmt.table_name), ts->name);
    // senza elenco né SET: INSERT posizionale (le stesse colonne visibili), niente ricerca dei nomi a ogni riga (MO1)
    bool positional = !n->load_stmt.num_cols && !nset;
    ins.insert_stmt.columns = positional ? NULL : colown;
    ins.insert_stmt.num_cols = positional ? 0 : ncols;
    ins.insert_stmt.num_values = ncols;
    ins.insert_stmt.num_rows = 1;
    ins.insert_stmt.mode = n->load_stmt.mode;
    ASTExpr** vals = sv_calloc((size_t)ncols, sizeof(ASTExpr*));
    ASTExpr* strs = sv_calloc((size_t)nfile, sizeof(ASTExpr));
    char** fld = sv_malloc(sizeof(char*) * (size_t)nfile);
    char* out = NULL;
    size_t outcap = 0;
    ins.insert_stmt.values = vals;
    if (!vals || !strs || !fld) {
        fclose(f);
        free(rd.buf);
        free(out);
        free(fld);
        free(strs);
        free(vals);
        for (int k = 0; k < ncols; k++) free(colown[k]);
        free(colown);
        return result_error_msg("Out of memory");
    }
    for (int k = 0; k < nfile; k++) strs[k].type = EXPR_STRING;
    ASTExpr nul;
    memset(&nul, 0, sizeof(nul));
    nul.type = EXPR_NULL;

    const char* fail = NULL;
    char failbuf[400];
    long long row = 0, affected = 0, last_id = 0;
    for (;;) {
        const char* line;
        size_t len;
        if (!ld_line(&rd, lterm, ltl, &line, &len)) break;
        row++;
        if (row <= n->load_stmt.ignore_lines) continue;
        if (ltl == 1 && lterm[0] == '\n' && len && line[len - 1] == '\r') len--;   // CRLF
        if (lsl) {
            if (len < lsl || memcmp(line, lstart, lsl)) continue;                  // STARTING BY: righe senza prefisso saltate
            line += lsl;
            len -= lsl;
        }
        if (!len) continue;
        if (len + nfile + 2 > outcap) {
            size_t nc = (len + nfile + 2) * 2;
            char* no = sv_realloc(out, nc);
            if (!no) { fail = "Out of memory"; break; }
            out = no;
            outcap = nc;
        }
        bool extra = false;
        int nf = ld_split(n, line, len, out, fld, nfile, &extra);
        if (nf == 0) continue;
        if (nf < nfile) {
            if (n->load_stmt.mode == INS_IGNORE) {
                executor_warning(1261, "Row %lld doesn't contain data for all columns", row);
                continue;
            }
            snprintf(failbuf, sizeof(failbuf), "Row %lld doesn't contain data for all columns", row);
            fail = failbuf;
            break;
        }
        if (extra) {
            if (n->load_stmt.mode == INS_IGNORE) executor_warning(1262, "Row %lld was truncated; it contained more data than there were input columns", row);
            else {
                snprintf(failbuf, sizeof(failbuf), "Row %lld was truncated; it contained more data than there were input columns", row);
                fail = failbuf;
                break;
            }
        }
        for (int k = 0; k < nfile; k++) {
            strs[k].str_val = fld[k];
            vals[k] = fld[k] ? &strs[k] : &nul;
        }
        for (int s = 0; s < nset; s++) vals[nfile + s] = n->load_stmt.set_exprs[s];
        executor_warning_row_base((int)row - 1);
        QueryResult* r = n->load_stmt.mode == INS_NORMAL ? exec_insert(ctx, &ins) : exec_insert_mysql(ctx, &ins);
        executor_warning_row_base(0);
        for (int k = 0; k < nfile; k++) strs[k].str_val = NULL;
        if (r && r->success) {
            affected += r->rows_affected;
            if (!last_id && r->last_insert_id > 0) last_id = r->last_insert_id;
            db_result_free(r);
        } else if (n->load_stmt.mode == INS_IGNORE) {
            const char* em = r ? r->error : "Out of memory";
            bool dup = strstr(em, "Duplicate") || strstr(em, "UNIQUE") || strstr(em, "PRIMARY");
            if (dup) executor_warning(1062, "%s", em);
            else executor_warning(1366, "%s at row %lld", em, row);
            db_result_free(r);
        } else {
            snprintf(failbuf, sizeof(failbuf), "Error at row %lld: %.300s", row, r ? r->error : "Out of memory");
            db_result_free(r);
            fail = failbuf;
            break;
        }
    }
    if (!fail && rd.err) fail = "Failed to read the input file";
    fclose(f);
    free(rd.buf);
    free(out);
    free(fld);
    free(strs);
    free(vals);
    for (int k = 0; k < ncols; k++) free(colown[k]);
    free(colown);
    if (fail) return result_error_msg(fail);
    QueryResult* ok = result_ok_msg((int)affected);
    if (ok && last_id > 0) {
        ok->last_insert_id = last_id;
        g_last_insert_id = last_id;                    // il PRIMO id generato, come MySQL
    }
    return ok;
}

// SELECT ... INTO v1, @v2: una riga al massimo; nessuna riga = condizione NOT FOUND (le variabili restano come sono)
QueryResult* exec_select_into(ExecCtx* ctx, ASTNode* n) {
    int ni = n->select_stmt.num_into;
    n->select_stmt.num_into = 0;
    QueryResult* r = run_select(ctx, n, 0, false);
    n->select_stmt.num_into = ni;
    if (!r || !r->success) return r;
    char msg[300];
    if (r->num_cols != ni) {
        db_result_free(r);
        return result_error_msg("The used SELECT statements have a different number of columns than INTO variables");
    }
    if (r->num_rows > 1) { db_result_free(r); return result_error_msg("Result consisted of more than one row"); }
    if (r->num_rows == 0) {
        db_result_free(r);
        ctx->rt_notfound = true;
        return result_ok_msg(0);
    }
    TrigScope* sc = ctx->routine;
    for (int k = 0; k < ni; k++) {
        const Cell* cell = &r->rows[0].cells[k];
        EvalVal v;
        if (cell->is_null) ev_null(&v);
        else {
            v.null = false; v.ci = false; v.is_num = v.is_int = false; v.is_dec = false; v.is_unsigned = false;
            v.str = cell->value ? cell->value : "";
            double d;
            const char* ct = r->col_types ? r->col_types[k] : NULL;   // colonne numeriche: valori numerici (per @x)
            if (ct && (strstr(ct, "INT") || strstr(ct, "FLOAT") || strstr(ct, "DOUBLE") || strstr(ct, "DECIMAL")) && text_is_number(v.str, &d)) {
                if (strchr(v.str, '.') || strchr(v.str, 'e') || strchr(v.str, 'E')) ev_num(&v, d);
                else ev_int(&v, strtoll(cell->value, NULL, 10));
            }
        }
        const char* name = n->select_stmt.into[k];
        if (name[0] == '@') { uservar_set(name + 1, &v); continue; }
        if (!sc || !rt_set_var(sc, name, &v)) {
            snprintf(msg, sizeof(msg), "Undeclared variable: %.64s", name);
            db_result_free(r);
            return result_error_msg(msg);
        }
    }
    db_result_free(r);
    return result_ok_msg(1);
}


