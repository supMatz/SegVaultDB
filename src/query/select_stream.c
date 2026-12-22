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
// P10: GROUP BY su un join (aggregati calcolati nel pozzo del join): i gruppi crescono blocco dopo blocco ed escono tutti
// dall'ultimo, dove valgono HAVING, ORDER BY e LIMIT come senza blocchi. SELECT DISTINCT su un join: le firme delle
// righe già uscite restano fra i blocchi (p->jdist), ogni blocco manda solo le righe nuove
// shortcut: funzioni finestra su un join tutte insieme (una partizione vuole tutte le righe); il join in una tabella
// derivata va a blocchi. Rivedere se servono finestre su join più grandi della memoria (materializzare a blocchi)
static bool plan_streamable(SelectPlan* p, bool ordered) {
    const ASTNode* n = p->n;
    if (p->nsrc < 1 || p->nsrc != n->select_stmt.num_joins + 1 || p->src[0].is_view) return false;
    for (int s = 0; s < p->nsrc; s++)
        if (p->src[s].lateral || p->pre_dyn[s].n) return false;
    if (p->grouped)
        return !ordered && n->select_stmt.num_joins > 0 && !p->row_having && !p->compound && !p->next_arm && !p->correlated &&
               !n->select_stmt.distinct && !p->nwins && !n->select_stmt.calc_found && join_gaggs_ok(p);
    return !p->grouped && !p->compound && !p->next_arm && !p->correlated && (n->select_stmt.num_order > 0) == ordered &&
           (!n->select_stmt.distinct || (n->select_stmt.num_joins > 0 && join_distinct_ok(p))) && !p->nwins && !n->select_stmt.has_limit && !n->select_stmt.calc_found;
}

// righe lette di una sorgente liberate: alla prossima esecuzione si rilegge
static void src_drop(Source* S) {
    for (int i = 0; !S->arena_rows && i < S->n; i++) tuple_free(S->rows[i]);
    arena_free(&S->arena);
    free(S->rows);
    free(S->rids);
    S->rows = NULL;
    S->rids = NULL;
    S->n = 0;
    S->arena_rows = false;
    S->loaded = false;
}

// P6: join di due tabelle a passate. La tabella a destra più grande del limite di memoria degli indici (metà della cache,
// almeno 64 MB) si divide per hash della chiave del join: ogni passata rilegge le due tabelle e tiene solo le righe di
// una partizione, così in memoria c'è una partizione invece di tutta la tabella. Le righe a destra mai unite
// (RIGHT / FULL) escono alla fine della loro passata. Altro ordine, stesse righe
size_t index_mem_limit(void);                   // src/bridge/db_api.c
static size_t g_join_budget;
static _Thread_local int g_join_passes;
void executor_set_join_budget(size_t bytes) { g_join_budget = bytes; }
int executor_join_passes(void) { return g_join_passes; }
static void stream_parts(SelectPlan* p) {
    p->jparts = 1;
    p->jpass = 0;
    g_join_passes = 1;
    if (p->probe_col[0] >= 0 || p->range_col[0] >= 0) return;
    // con tre o più tabelle si divide la più grande fra quelle unite per chiave alla sorgente 0; le altre si leggono
    // intere a ogni passata, quindi niente RIGHT / FULL su di loro (le righe mai unite uscirebbero a ogni passata)
    int js = -1, kc, os, oc;
    for (int s = 1; s < p->nsrc; s++) {
        if (p->src[s].is_view || p->probe_col[s] >= 0 || p->range_col[s] >= 0 ||
            !find_hash_cond(&p->jcond[s], s, p->src, &kc, &os, &oc) || os != 0) continue;
        if (js < 0 || p->src[s].ts->num_pages > p->src[js].ts->num_pages) js = s;
    }
    if (js < 0) return;
    for (int s = 1; s < p->nsrc; s++) {
        int jt = plan_join_type(p, s);
        if (s != js && (jt == JOIN_RIGHT || jt == JOIN_FULL)) return;
    }
    find_hash_cond(&p->jcond[js], js, p->src, &kc, &os, &oc);
    size_t budget = g_join_budget ? g_join_budget : index_mem_limit();
    uint64_t parts = ((uint64_t)p->src[js].ts->num_pages * SV_PAGE_SIZE + budget - 1) / budget;
    if (parts < 2) return;
    p->jparts = g_join_passes = parts > 64 ? 64 : (int)parts;
    p->jsrc = js;
    p->jkc[0] = oc;
    p->jkc[1] = kc;
}

// prepara il blocco successivo della sorgente 0 (false = era l'ultimo): le righe di questo non servono più,
// le sorgenti 1.. (join) restano lette. Dopo l'ultimo blocco di una passata (P6) si riparte da capo con la successiva
static bool stream_advance(SelectPlan* p) {
    Source* S = &p->src[0];
    if (!S->bmore) {
        if (p->jpass + 1 >= p->jparts) return false;
        p->jpass++;
        src_drop(&p->src[p->jsrc]);
        join_stream_free(p);
        src_drop(S);
        p->loaded = false;
        p->stream_next = false;
        return true;
    }
    src_drop(S);
    p->loaded = false;
    p->stream_next = true;
    return true;
}

// righe di un blocco in coda a out (il primo blocco diventa out)
static bool rows_move(ORows* out, ORows* blk) {
    if (!out->v) { orows_free(out); *out = *blk; memset(blk, 0, sizeof(*blk)); return true; }
    bool ok = true;
    for (int i = 0; ok && i < blk->nrows; i++) ok = rows_append(out, blk, i);
    orows_free(blk);
    return ok;
}

// tutte le righe di p (tabelle derivate, viste, WITH): a blocchi della sorgente 0 quando il piano lo permette, così un
// JOIN grande non passa per tutte le combinazioni insieme e la memoria resta quella delle righe che escono. Con ORDER BY
// i blocchi passano per l'ordinamento esterno. Stesse righe, nello stesso ordine, di query_exec
bool query_exec_all(SelectPlan* p, EvalCtx* outer, ORows* out) {
    bool ordered = plan_streamable(p, true);
    if (outer || (!ordered && !plan_streamable(p, false))) return query_exec(p, outer, 0, out);
    p->batch = STREAM_BATCH;
    stream_parts(p);
    XSort* xs = NULL;
    const ASTNode* n = p->n;
    if (ordered) {
        p->sort_keys_out = true;
        xs = xsort_new(p->nout, n->select_stmt.num_order, n->select_stmt.order_desc, n->select_stmt.order_nulls);
        if (!xs) { p->jparts = 0; snprintf(p->err, sizeof(p->err), "Out of memory"); return false; }
    }
    bool ok = true;
    while (ok) {
        ORows blk = {0};
        ok = query_exec(p, NULL, 0, &blk);
        if (ok && xs) {
            ok = xsort_add(xs, &blk);
            if (!ok) sv_strlcpy(p->err, sizeof(p->err), xsort_error(xs));
            orows_free(&blk);
        } else if (ok) {
            ok = rows_move(out, &blk);
            if (!ok) snprintf(p->err, sizeof(p->err), "Out of memory");
        } else orows_free(&blk);
        if (!ok || !stream_advance(p)) break;
    }
    if (ok && xs) {
        ok = xsort_finish(xs);
        while (ok) {
            ORows blk = {0};
            int got = xsort_next(xs, &blk, STREAM_BATCH);
            if (got < 0) { orows_free(&blk); ok = false; break; }
            if (!rows_move(out, &blk)) { snprintf(p->err, sizeof(p->err), "Out of memory"); ok = false; break; }
            if (got < STREAM_BATCH) break;
        }
        if (!ok && !p->err[0]) sv_strlcpy(p->err, sizeof(p->err), xsort_error(xs));
    }
    if (out->ncols == 0) out->ncols = p->nout;
    xsort_free(xs);
    join_agg_free(p);
    sm_free(&p->jdist);
    p->jparts = 0;                                  // (il piano può rieseguirsi senza streaming)
    return ok;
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
    stream_parts(p);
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
        if (!stream_advance(p)) break;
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
