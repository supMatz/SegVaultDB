/*
SCOPO: risultati in streaming (P1.14). Una SELECT di primo livello senza raggruppamenti, DISTINCT, finestre, LIMIT né
       correlazioni si esegue a blocchi di STREAM_BATCH righe lette dalla sorgente 0: ogni blocco passa per la stessa
       pipeline di select.c e va al sink del client, poi le sue righe si liberano. Con ORDER BY le righe passano per
       l'ordinamento esterno di select_sort.c. Con JOIN (INNER / LEFT / RIGHT / FULL / CROSS) le altre sorgenti si
       leggono una volta sola e le loro tabelle hash restano fra un blocco e l'altro (p->jstream); le righe a destra
       mai unite (RIGHT / FULL) escono dopo l'ultimo blocco, nello stesso ordine del join tutto insieme.
       La memoria resta quella di un blocco della sorgente 0 più le sorgenti a destra.
*/
#include "exec_int.h"
#include "select_sort.h"

#define STREAM_BATCH 2048

static _Thread_local ExecRowSink* g_stream_sink;
void executor_set_stream_sink(ExecRowSink* sink) { g_stream_sink = sink; }

// ordered: ORDER BY senza LIMIT, con l'ordinamento esterno di select_sort.c (le chiavi escono in coda alle righe).
// Join: tutte le sorgenti nella catena dei JOIN (niente FROM a, b), nessuna laterale né filtro correlato
static bool plan_streamable(const SelectPlan* p, bool ordered) {
    const ASTNode* n = p->n;
    if (p->nsrc < 1 || p->nsrc != n->select_stmt.num_joins + 1 || p->src[0].is_view) return false;
    for (int s = 0; s < p->nsrc; s++)
        if (p->src[s].lateral || p->pre_dyn[s].n) return false;
    return !p->grouped && !p->compound && !p->next_arm && !p->correlated && (n->select_stmt.num_order > 0) == ordered &&
           !n->select_stmt.distinct && !p->nwins && !n->select_stmt.has_limit && !n->select_stmt.calc_found;
}

// un blocco di righe al sink (first: prima manda le colonne)
static bool stream_block(ExecCtx* ctx, SelectPlan* p, ASTNode* n, ExecRowSink* sink, ORows* rows, bool* first,
                         long long* total, char* err, size_t errsz) {
    QueryResult* r = rows_result_ex(ctx, p, n, 0, rows, true);
    orows_free(rows);
    if (!r) { snprintf(err, errsz, "Out of memory"); return false; }
    bool go = (!*first || sink->begin(sink->ud, r)) && sink->rows(sink->ud, r);
    *first = false;
    *total += r->num_rows;
    db_result_free(r);
    if (!go) snprintf(err, errsz, "The result could not be sent");
    return go;
}

static QueryResult* stream_select(ExecCtx* ctx, SelectPlan* p, ASTNode* n, ExecRowSink* sink, bool ordered) {
    p->batch = STREAM_BATCH;
    long long total = 0;
    bool first = true;
    char err[300] = "";
    XSort* xs = NULL;
    if (ordered) {
        p->sort_keys_out = true;
        xs = xsort_new(p->nout, n->select_stmt.num_order, n->select_stmt.order_desc, n->select_stmt.order_nulls);
        if (!xs) snprintf(err, sizeof(err), "Out of memory");
    }
    while (!err[0]) {
        ORows rows = {0};
        if (!query_exec(p, ctx->trig_eval, 0, &rows)) {
            sv_strlcpy(err, sizeof(err), p->err[0] ? p->err : "Query failed");
            orows_free(&rows);
            break;
        }
        if (xs) {
            bool ok = xsort_add(xs, &rows);
            orows_free(&rows);
            if (!ok) { sv_strlcpy(err, sizeof(err), xsort_error(xs)); break; }
        } else if (!stream_block(ctx, p, n, sink, &rows, &first, &total, err, sizeof(err))) break;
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
        p->stream_next = true;                      // le sorgenti 1.. (join) restano lette
    }
    if (xs && !err[0]) {                            // righe ordinate, a blocchi
        if (!xsort_finish(xs)) sv_strlcpy(err, sizeof(err), xsort_error(xs));
        while (!err[0]) {
            ORows rows = {0};
            int got = xsort_next(xs, &rows, STREAM_BATCH);
            if (got < 0) { sv_strlcpy(err, sizeof(err), xsort_error(xs)); orows_free(&rows); break; }
            if (got == 0 && !first) { orows_free(&rows); break; }
            if (!stream_block(ctx, p, n, sink, &rows, &first, &total, err, sizeof(err)) || got < STREAM_BATCH) break;
            if (sv_scan_cancelled()) snprintf(err, sizeof(err), "Query cancelled");
        }
    }
    xsort_free(xs);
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
    return res;
}

// al client a blocchi se c'è un sink (solo la query di primo livello) e il piano lo permette. NULL = no: esecuzione normale
QueryResult* stream_select_try(ExecCtx* ctx, SelectPlan* p, ASTNode* n, int depth) {
    ExecRowSink* sink = depth == 0 ? g_stream_sink : NULL;
    g_stream_sink = NULL;                           // (una volta sola: le subquery non lo vedono)
    if (!sink) return NULL;
    if (plan_streamable(p, false)) return stream_select(ctx, p, n, sink, false);
    if (plan_streamable(p, true)) return stream_select(ctx, p, n, sink, true);
    return NULL;
}
