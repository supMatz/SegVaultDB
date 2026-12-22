/*
SCOPO: manutenzione: VACUUM (pagine di overflow e catene liberate), CHECK / ANALYZE / OPTIMIZE / REPAIR TABLE.
       Diviso da db_api.c (CR-M6); tipi e funzioni comuni in db_int.h.
*/
#include <stdatomic.h>
#include "db_int.h"
#include "sv_strbuf.h"

// ── VACUUM: pagine di overflow non più usate -> riusabili ───────

static void free_list_path(char* out, size_t n) { snprintf(out, n, "%s" SV_PATH_SEP "segvault.free", g_db.data_dir); }

void free_list_save(void) {
    int n = bp_free_count(g_db.bp);
    uint32_t* ids = sv_malloc(sizeof(uint32_t) * (size_t)(n ? n : 1));
    if (!ids) return;
    n = bp_free_list(g_db.bp, ids, n);
    char p[600];
    free_list_path(p, sizeof(p));
    FILE* f = sv_fopen_private(p, "w");
    if (f) { for (int i = 0; i < n; i++) fprintf(f, "%u\n", ids[i]); fclose(f); }
    free(ids);
}

void free_list_load(void) {
    char p[600];
    free_list_path(p, sizeof(p));
    FILE* f = fopen(p, "r" SV_FE);
    if (!f) return;
    unsigned id;
    while (fscanf(f, "%u", &id) == 1) if (id) bp_add_free(g_db.bp, id);   // validi solo se su disco sono FREE
    fclose(f);
}

bool do_checkpoint(void);
bool do_vacuum(int* freed);
void free_heap(uint32_t root, uint64_t lsn);

// VACUUM FULL (P1.5): ogni tabella riscritta in pagine compatte (prima le pagine libere più basse, due giri: il
// secondo riempie i buchi lasciati dal primo), le pagine vecchie liberate, le libere in fondo al file tolte. Ritorna
// in *freed le pagine tolte dal file. Ogni tabella è un passo a sé: catalogo salvato con la radice nuova, poi le
// pagine vecchie libere (un arresto a metà lascia tabelle già compattate e altre com'erano)
bool do_vacuum_full(int* freed) {
    int f0 = 0;
    executor_trees_drop_all(engine_state_default()->catalog);           // le righe cambiano posto: gli alberi su disco non valgono più
    if (!do_vacuum(&f0)) return false;
    for (int pass = 0; pass < 2; pass++) {
        bp_free_lowest_first(g_db.bp);
        for (int d = 0; d < engine_state_default()->catalog->num_databases; d++) {
            Database* db = &engine_state_default()->catalog->databases[d];
            int prev = engine_state_default()->catalog->current_db;
            engine_state_default()->catalog->current_db = d;
            for (int t = 0; t < db->num_tables; t++) {
                TableSchema* ts = db->tables[t];
                uint32_t old_root = ts->root_page_id, root = 0, pages = 0;
                if (!old_root) continue;
                const char* fail = executor_rebuild_table(&g_db.exec_ctx, ts, &root, &pages);
                if (fail) { engine_state_default()->catalog->current_db = prev; fprintf(stderr, "[SegVault] VACUUM FULL: %s (table %s)\n", fail, ts->name); return false; }
                ts->root_page_id = root;
                ts->num_pages = pages;
                if (bp_flush_all(g_db.bp) != SV_OK || cat_save() != SV_OK) {
                    engine_state_default()->catalog->current_db = prev;
                    return false;
                }
                executor_invalidate_table(g_db.bp, db->name, ts->name, old_root);
                free_heap(old_root, (uint64_t)wal_size(g_db.wal));
                bp_free_lowest_first(g_db.bp);
            }
            engine_state_default()->catalog->current_db = prev;
        }
    }
    // gli alberi su disco tenuti in vita dagli indici in memoria che li usavano come base (invalidati qui sopra con le
    // tabelle) si liberano ora: altrimenti le loro pagine restavano in fondo al file e il file non si accorciava
    trees_free_garbage();
    bp_free_lowest_first(g_db.bp);
    if (bp_flush_all(g_db.bp) != SV_OK) return false;
    int cut = bp_truncate_free_tail(g_db.bp);
    if (cut < 0) return false;
    free_list_save();
    *freed = cut;
    return do_checkpoint();
}

static void mark_tree_page(void* ctx, uint32_t page) {
    TreeMarks* tm = ctx;
    if (page < tm->n) tm->bits[page / 8] |= (uint8_t)(1u << (page % 8));
}

bool do_vacuum(int* freed) {
    *freed = 0;
    if (!do_checkpoint()) return false;                 // log vuoto: nessun record nomina le pagine
    int64_t end = sv_lseek(g_db.db_fd, 0, SEEK_END);
    uint32_t npages = end > 0 ? (uint32_t)(end / SV_PAGE_SIZE) : 0;
    heap_damage_clear();
    uint8_t* used = sv_calloc((size_t)npages / 8 + 1, 1);
    uint8_t* heapu = sv_calloc((size_t)npages / 8 + 1, 1);       // pagine raggiungibili dalla catena di una tabella
    if (!used || !heapu) { free(used); free(heapu); return false; }
    heap_pages_bitmap = heapu;
    for (int d = 0; d < engine_state_default()->catalog->num_databases; d++) {
        Database* db = &engine_state_default()->catalog->databases[d];
        for (int t = 0; t < db->num_tables; t++) {
            HeapFile* hf = heap_open(g_db.bp, db->tables[t]->root_page_id, db->tables[t]->num_pages);
            if (hf) heap_mark_overflow(hf, used, npages);
            free(hf);
        }
    }
    heap_pages_bitmap = NULL;
    // pagine degli alberi su disco del catalogo (P1.6); quelle degli alberi abbandonati si liberano qui sotto
    uint8_t* treeu = sv_calloc((size_t)npages / 8 + 1, 1);
    if (!treeu) { free(used); free(heapu); return false; }
    TreeMarks tm = { treeu, npages };
    for (int d = 0; d < engine_state_default()->catalog->num_databases; d++)
        for (int t = 0; t < engine_state_default()->catalog->databases[d].num_tables; t++) {
            TableSchema* ts = engine_state_default()->catalog->databases[d].tables[t];
            for (int k = 0; k < ts->ntrees; k++) bpt_pages(g_db.bp, ts->tree_root[k], mark_tree_page, &tm);
        }
    {                                                    // basi degli indici pigri in memoria: ancora in uso
        uint32_t* lr = NULL;
        int nl = executor_lazy_roots(&lr);
        for (int i = 0; i < nl; i++) bpt_pages(g_db.bp, lr[i], mark_tree_page, &tm);
        free(lr);
    }
    { uint32_t* g = NULL; executor_trees_garbage(&g); free(g); }   // liberate qui (non due volte; quelle in uso restano)
    { uint32_t* g = NULL; executor_trees_garbage_pages(&g); free(g); }
    // una catena interrotta (pagina danneggiata) farebbe sembrare libere le pagine dopo: niente VACUUM
    if (heap_damage(NULL, 0)) {
        heap_damage_clear();
        free(used);
        free(heapu);
        free(treeu);
        fprintf(stderr, "[SegVault] VACUUM skipped: a table has a damaged page (run CHECK TABLE)\n");
        return false;
    }
    // l'elenco si ricostruisce da capo: tutte le pagine libere (anche quelle di VACUUM precedenti)
    g_db.bp->nfree = 0;
    for (uint32_t id = 1; id < npages; id++) {
        Page* p = bp_fetch(g_db.bp, id);
        if (!p) continue;
        bool overflow_unused = (p->flags & PAGE_FLAG_OVERFLOW) && !(used[id / 8] & (1u << (id % 8)));
        // pagina di heap che nessuna tabella raggiunge più (tabella eliminata o troncata): anche lei riusabile
        bool heap_unused = !(p->flags & (PAGE_FLAG_OVERFLOW | PAGE_FLAG_FREE)) && (p->flags & PAGE_FLAG_CHAINED) &&
                           !(heapu[id / 8] & (1u << (id % 8)));
        // pagina di un albero su disco che il catalogo non nomina più (abbandonato, o scritto da un checkpoint caduto)
        bool tree_unused = !(p->flags & (PAGE_FLAG_OVERFLOW | PAGE_FLAG_FREE | PAGE_FLAG_CHAINED)) && (p->flags & PAGE_FLAG_INDEX) &&
                           !(treeu[id / 8] & (1u << (id % 8)));
        overflow_unused = overflow_unused || heap_unused || tree_unused;
        bool was_free = (p->flags & PAGE_FLAG_FREE) != 0;
        if (heap_unused) {                              // radice abbandonata: né mappa né coda, la pagina tornerà radice di altri
            heap_cache_forget(g_db.bp, id);
            heap_tail_forget(g_db.bp, id);              // (heap_cache_forget ne registra una dalla mappa)
        }
        if (overflow_unused) {
            p->flags = PAGE_FLAG_FREE;                  // anche il "successivo" della catena azzerato
            p->next_page_id = 0;
            (*freed)++;
        }
        bp_unpin(g_db.bp, id, overflow_unused);
        if (overflow_unused || was_free) bp_add_free(g_db.bp, id);
    }
    free(used);
    free(heapu);
    free(treeu);
    atomic_store(&g_sv_abandoned_pages, 0);
    bp_flush_all(g_db.bp);
    sv_fsync(g_db.db_fd);
    free_list_save();
    return true;
}

// VACUUM automatico: con più di 4 MB abbandonati (catene di righe grandi sostituite, tabelle eliminate) e
// nessuna transazione aperta. Prima lo spazio restava perso fino a un VACUUM a mano
bool do_vacuum(int* freed);

static long long g_ckpt_bytes = SV_WAL_CHECKPOINT_BYTES;
void db_set_checkpoint_bytes(long long bytes) { g_ckpt_bytes = bytes > 0 ? bytes : SV_WAL_CHECKPOINT_BYTES; }

void maybe_checkpoint(void) {
    if (!g_db.initialized) return;
    if (g_open_tx == 0 && atomic_load(&g_sv_abandoned_pages) > SV_AUTO_VACUUM_PAGES) { int fr = 0; do_vacuum(&fr); return; }
    // anche con transazioni aperte; ma se i loro record da soli sono tanti, non a ogni statement: solo quando
    // il log è almeno il doppio di quanto era rimasto dopo l'ultimo checkpoint
    int64_t b = wal_bytes(g_db.wal);
    if (b > g_ckpt_bytes && b > 2 * g_ckpt_kept) {
        do_checkpoint();
        return;
    }
    // P1.15: indici in memoria oltre il limite (un import grande in una transazione, CREATE INDEX): checkpoint, che
    // li porta su disco, appena non ci sono transazioni aperte. Al più uno al secondo se non scendono (indici di più
    // colonne, che non hanno albero)
    static double last_try;
    if (g_open_tx == 0 && executor_index_bytes() > index_mem_limit()) {
        double now = get_time_ms();
        if (now - last_try >= 1000) { last_try = now; do_checkpoint(); }
    }
}

// P1.23: una corsia di scrittura (db_session_write) non fa manutenzione: se c'è da fare un VACUUM o un checkpoint
// rifiuta, e lo statement va per la via normale, che la fa dopo di sé. Gli indici in memoria non si misurano qui
// (le corsie li cambiano insieme): una corsia ogni LANE_MAINT_EVERY va comunque per la via normale
#define LANE_MAINT_EVERY 4096
bool checkpoint_due(void) {
    static atomic_uint lane_n;
    if ((atomic_fetch_add_explicit(&lane_n, 1, memory_order_relaxed) + 1) % LANE_MAINT_EVERY == 0) return true;
    if (g_open_tx == 0 && atomic_load(&g_sv_abandoned_pages) > SV_AUTO_VACUUM_PAGES) return true;
    int64_t b = wal_bytes(g_db.wal);
    return b > g_ckpt_bytes && b > 2 * g_ckpt_kept;
}

int64_t g_tx_start;      // transazione attiva: posizione del suo BEGIN nel log
bool g_tx_ddl;           // ... e se ha cambiato lo schema (o eseguito procedure)
bool g_chg_lost;         // una modifica non è stata registrata (memoria): ROLLBACK invalida tutto

// utente della sessione ("" = root, tutto permesso: la GUI). Lo imposta il server per ogni richiesta
char g_session_user[64];

const char* cur_db_name(void) {
    Database* d = catalog_current_db(engine_state_default()->catalog);
    return d ? d->name : "";
}

// Uno statement con trigger è atomico: se un trigger fallisce dopo che le righe sono state
// scritte, tutto lo statement viene annullato (transazione implicita, o savepoint se c'è
// già una transazione aperta). Senza trigger le modifiche sono già validate prima di scrivere.
QueryResult* exec_atomic(ASTNode* stmt) {
    Database* db = catalog_current_db(engine_state_default()->catalog);
    bool dml = stmt->type == NODE_INSERT || stmt->type == NODE_UPDATE || stmt->type == NODE_DELETE ||
               stmt->type == NODE_LOAD_DATA;
    // CALL: la procedura è atomica come uno statement (se un'istruzione fallisce si annulla tutto)
    // INSERT IGNORE / REPLACE / ON DUPLICATE KEY UPDATE: più passi (INSERT, DELETE, UPDATE) per uno statement
    bool mysql_insert = (stmt->type == NODE_INSERT && (stmt->insert_stmt.mode != INS_NORMAL || stmt->insert_stmt.num_dup > 0)) ||
                        stmt->type == NODE_LOAD_DATA ||        // P4.6: una riga alla volta, atomico come MySQL
                        (stmt->type == NODE_UPDATE && stmt->update_stmt.multi_from) ||
                        (stmt->type == NODE_DELETE && stmt->delete_stmt.multi_from) ||
                        (dml && stmt->returning) ||          // RETURNING si calcola dopo la scrittura: se fallisce, niente righe
                        stmt->type == NODE_MERGE;            // MERGE: più statement interni
    if (stmt->type != NODE_CALL && !mysql_insert && (!dml || !db || db->num_triggers == 0)) return executor_run(&g_db.exec_ctx, stmt);
    // g_call_wrap: una procedura con COMMIT / ROLLBACK / START TRANSACTION toglie a CALL la sua atomicità (routine_tx)
    int outer_wrap = g_call_wrap, outer_before = g_call_sp_before;
    if (!g_db.exec_ctx.tx_id) {
        if (!db_begin()) return executor_run(&g_db.exec_ctx, stmt);
        g_call_wrap = 1;
        QueryResult* r = executor_run(&g_db.exec_ctx, stmt);
        if (g_call_wrap) { if (r && r->success) db_commit(); else db_rollback(); }
        g_call_wrap = outer_wrap;
        return r;
    }
    int before = g_num_savepoints;
    bool sp = db_savepoint("__sv_statement");
    if (!sp) return result_error("Too many savepoints in this transaction (max 64): COMMIT or ROLLBACK first");
    g_call_wrap = 2; g_call_sp_before = before;
    QueryResult* r = executor_run(&g_db.exec_ctx, stmt);
    if (g_call_wrap) {
        if (!r || !r->success) db_rollback_to("__sv_statement");
        g_num_savepoints = before;              // il savepoint interno non resta visibile
    }
    g_call_wrap = outer_wrap; g_call_sp_before = outer_before;
    return r;
}

_Thread_local int g_call_wrap, g_call_sp_before;

// database di uno statement con nomi qualificati (shop.prodotto): indice, o -1 con un messaggio

int qual_db_index(const ASTNode* stmt, int cur, char* err, size_t errn) {
    if (!stmt->qual_db[0]) return cur;
    if (!strcasecmp(stmt->qual_db, "information_schema")) {
        if (stmt->type != NODE_SELECT && stmt->type != NODE_EXPLAIN) { snprintf(err, errn, "information_schema is read-only"); return -1; }
        return QUAL_INFOSCHEMA;
    }
    int q = -1;
    for (int i = 0; i < engine_state_default()->catalog->num_databases; i++)
        if (!strcasecmp(engine_state_default()->catalog->databases[i].name, stmt->qual_db)) q = i;
    if (q < 0 && catalog_sys_schema(stmt->qual_db) && stmt->type != NODE_SELECT && stmt->type != NODE_EXPLAIN) {
        snprintf(err, errn, "%s is read-only", catalog_sys_schema_name(catalog_sys_schema(stmt->qual_db)));   // mysql.user (P4.5)
        return -1;
    }
    if (q < 0) { snprintf(err, errn, "Unknown database '%s'", stmt->qual_db); return -1; }
    if (stmt->qual_mixed && cur != q) {
        snprintf(err, errn, "Tables of different databases in one statement are not supported yet: "
                 "qualify every table with '%s.' or run USE %s first", stmt->qual_db, stmt->qual_db);
        return -1;
    }
    return q;
}

QueryResult* exec_one_in(ASTNode* stmt);
void tx_end(bool committed);
void ev_ensure_thread(void);
_Thread_local UqPending g_uq;   // (per thread: mentre aspetta un lock altre sessioni preparano i loro)
uint64_t chg_seq_now(void);
bool uq_lock_deleted(uint64_t after);
bool db_rollback_impl(void);
_Thread_local char g_see_user[64];
bool see_db_of_session(const char* db) { return auth_can_see_db(g_see_user[0] ? g_see_user : g_session_user, db); }
bool db_backup_impl(const char* dir, char* err, size_t errn);
bool backup_target_ok(const char* dir, char* err, size_t errn);

// statement con shop.prodotto: gira nel database shop (solo per questo statement e questo thread)
static QueryResult* exec_one_db(ASTNode* stmt) {
    // USE information_schema (o mysql, sys, performance_schema): le letture senza prefisso vanno sulle tabelle virtuali
    // (le scritture trovano "nessun database" e falliscono)
    int sys = stmt->qual_db[0] || (stmt->type != NODE_SELECT && stmt->type != NODE_EXPLAIN) ? 0
              : catalog_sys_of_index(catalog_current_index(engine_state_default()->catalog));
    bool in_is = sys != 0;
    if (!stmt->qual_db[0] && !in_is) return exec_one_in(stmt);
    char err[300];
    Database* cur = catalog_current_db(engine_state_default()->catalog);
    int ci = cur ? (int)(cur - engine_state_default()->catalog->databases) : -1;
    int q = in_is ? QUAL_INFOSCHEMA : qual_db_index(stmt, ci, err, sizeof(err));
    if (q == QUAL_INFOSCHEMA) {                          // tutti la leggono; ognuno vede i suoi database
        executor_set_infoschema(sys ? sys : 1);
        executor_set_db_filter(g_session_user[0] ? see_db_of_session : NULL);
        char saved[64];
        sv_strlcpy(saved, sizeof(saved), g_session_user);
        sv_strlcpy(g_see_user, sizeof(g_see_user), saved);   // il filtro usa l'utente vero
        g_session_user[0] = '\0';                        // niente controllo dei permessi sulle tabelle virtuali
        QueryResult* r = exec_one_in(stmt);
        sv_strlcpy(g_session_user, sizeof(g_session_user), saved);
        g_see_user[0] = '\0';
        executor_set_infoschema(0);
        executor_set_db_filter(NULL);
        return r;
    }
    if (q < 0) return result_error(err);
    if (q == ci) return exec_one_in(stmt);
    int prev = catalog_get_thread_db();
    catalog_set_thread_db(q);
    QueryResult* r = exec_one_in(stmt);
    catalog_set_thread_db(prev);
    return r;
}

// binlog (P4.4) intorno allo statement di primo livello: senza transazione le righe che ha cambiato si scrivono come una
// transazione sua; in una transazione uno statement non riuscito toglie le sue righe (le altre restano fino a COMMIT /
// ROLLBACK, in tx_end). Le DDL si scrivono come QUERY col loro testo, senza le righe che hanno toccato dentro
static _Thread_local int g_exec_depth;
QueryResult* exec_one(ASTNode* stmt) {
    if (g_exec_depth || !bl_collecting()) {
        g_exec_depth++;
        QueryResult* r = exec_one_db(stmt);
        g_exec_depth--;
        return r;
    }
    static _Atomic uint64_t xid_next;
    size_t m = bl_tx_mark(g_bl_tx);
    g_exec_depth++;
    QueryResult* r = exec_one_db(stmt);
    g_exec_depth--;
    bool ok = r && r->success;
    bool ddl = ok && implicit_commit_stmt(stmt) && stmt->type != NODE_BEGIN && stmt->type != NODE_TABLE_MAINT;
    if (!ok || ddl) bl_tx_truncate(g_bl_tx, m);
    if (!g_db.exec_ctx.tx_id) {
        uint64_t xid = g_db.exec_ctx.stmt_tx ? g_db.exec_ctx.stmt_tx : atomic_fetch_add(&xid_next, 1) + 1;
        if (ok && !ddl) bl_tx_commit(g_bl_tx, xid);   // (la DDL ha già confermato con tx_end la transazione aperta)
        bl_tx_free(g_bl_tx);
        g_bl_tx = NULL;
    }
    if (ddl && stmt->src_text) {
        Database* d = catalog_current_db(engine_state_default()->catalog);
        const char* db = stmt->qual_db[0] ? stmt->qual_db : d ? d->name : "";
        bl_query(db, stmt->src_text, strlen(stmt->src_text));
    }
    return r;
}


// ── manutenzione delle tabelle (CHECK / ANALYZE / OPTIMIZE / REPAIR TABLE) ──
// Risultato come MySQL: Table | Op | Msg_type | Msg_text, una riga per messaggio.


static void maint_rowv(MaintOut* m, int n, const char* const* v) {
    if (!m->r) return;
    if (m->r->num_rows >= m->cap) {
        int nc = m->cap ? m->cap * 2 : 8;
        Row* nr = sv_realloc(m->r->rows, sizeof(Row) * (size_t)nc);
        if (!nr) return;
        m->r->rows = nr;
        m->cap = nc;
    }
    if (db_row_set(&m->r->rows[m->r->num_rows], n, v, NULL)) m->r->num_rows++;
}
static void maint_row(MaintOut* m, const char* table, const char* op, const char* type, const char* text) {
    const char* v[4] = { table, op, type, text };
    maint_rowv(m, 4, v);
}
// risultato vuoto con le colonne names (VARCHAR); NULL se la memoria è finita
static QueryResult* maint_result(const char* const* names, int n) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    r->success = true;
    r->num_cols = n;
    r->col_names = sv_calloc((size_t)n, sizeof(char*));
    r->col_types = sv_calloc((size_t)n, sizeof(char*));
    for (int i = 0; r->col_names && r->col_types && i < n; i++) { r->col_names[i] = sv_strdup(names[i]); r->col_types[i] = sv_strdup("VARCHAR"); }
    return r;
}

// una query interna con un solo numero come risultato (-1 = errore, messaggio in err)
// query interna (permessi già controllati): il risultato, NULL + err se fallisce
static QueryResult* maint_query(const char* sql, char* err, size_t en) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r = NULL;
    if (pr && pr->success && pr->count == 1) {
        g_db.exec_ctx.priv_off++;
        r = executor_run(&g_db.exec_ctx, pr->statements[0]);
        g_db.exec_ctx.priv_off--;
        if (r && !r->success) { snprintf(err, en, "%.250s", r->error); db_result_free(r); r = NULL; }
        else if (!r) snprintf(err, en, "out of memory");
    } else snprintf(err, en, "%.250s", pr ? pr->error : "out of memory");
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return r;
}

// ANALYZE: statistiche delle colonne per l'ottimizzatore (P1.13; vedi src/query/stats.h)
static bool analyze_columns(const char* db, const TableSchema* ts, long long rows, char* err, size_t en) {
    TableStats t;
    memset(&t, 0, sizeof(t));
    sv_strlcpy(t.db, sizeof(t.db), db ? db : "");
    sv_strlcpy(t.table, sizeof(t.table), ts->name);
    t.rows = (double)rows;
    t.ncols = ts->num_columns;
    t.cols = sv_calloc((size_t)(ts->num_columns ? ts->num_columns : 1), sizeof(ColStats));
    bool ok = true;
    for (int c = 0; ok && c < ts->num_columns; c++) {
        const Column* cd = &ts->columns[c];
        ColStats* cs = &t.cols[c];
        sv_strlcpy(cs->name, sizeof(cs->name), cd->name);
        if (cd->type == SV_TYPE_BLOB || cd->type == SV_TYPE_TEXT) {   // testi lunghi: solo i NULL
            char q[400];
            snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s` WHERE `%s` IS NULL", ts->name, cd->name);
            QueryResult* r = maint_query(q, err, en);
            if (!r) { ok = false; break; }
            double nulls = r->num_rows ? atof(r->rows[0].cells[0].value) : 0;
            db_result_free(r);
            cs->null_frac = rows > 0 ? nulls / (double)rows : 0;
            cs->ndv = rows > 0 ? (double)rows * (1 - cs->null_frac) : 0;
            continue;
        }
        char q[400];
        snprintf(q, sizeof(q), "SELECT COUNT(DISTINCT `%s`), COUNT(*) - COUNT(`%s`) FROM `%s`", cd->name, cd->name, ts->name);
        QueryResult* r = maint_query(q, err, en);
        if (!r) { ok = false; break; }
        if (r->num_rows) {
            cs->ndv = r->rows[0].cells[0].is_null ? 0 : atof(r->rows[0].cells[0].value);
            double nulls = r->rows[0].cells[1].is_null ? 0 : atof(r->rows[0].cells[1].value);
            cs->null_frac = rows > 0 ? nulls / (double)rows : 0;
        }
        db_result_free(r);
        bool num = cd->type == SV_TYPE_INT || cd->type == SV_TYPE_BIGINT || cd->type == SV_TYPE_FLOAT ||
                   cd->type == SV_TYPE_DECIMAL || cd->type == SV_TYPE_BOOL;
        if (!num || rows <= 0) continue;
        // istogramma equi-depth: i valori ordinati, presi alle posizioni k / STATS_BUCKETS
        snprintf(q, sizeof(q), "SELECT `%s` FROM `%s` WHERE `%s` IS NOT NULL ORDER BY `%s`", cd->name, ts->name, cd->name, cd->name);
        r = maint_query(q, err, en);
        if (!r) { ok = false; break; }
        if (r->num_rows > 0) {
            cs->numeric = true;
            for (int k = 0; k <= STATS_BUCKETS; k++) {
                long i = (long)((double)(r->num_rows - 1) * k / STATS_BUCKETS);
                cs->hist[k] = atof(r->rows[i].cells[0].value);
            }
            cs->min = cs->hist[0];
            cs->max = cs->hist[STATS_BUCKETS];
        }
        db_result_free(r);
    }
    if (ok) stats_put(&t);
    free(t.cols);
    return ok;
}

static long long maint_count(const char* sql, char* err, size_t en) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    long long v = -1;
    if (pr && pr->success && pr->count == 1) {
        g_db.exec_ctx.priv_off++;                         // query interna: i permessi li ha già controllati auth_check
        QueryResult* r = executor_run(&g_db.exec_ctx, pr->statements[0]);
        g_db.exec_ctx.priv_off--;
        if (r && r->success && r->num_rows > 0 && r->num_cols > 0 && !r->rows[0].cells[0].is_null) v = atoll(r->rows[0].cells[0].value);
        else if (r && r->success) v = 0;
        else snprintf(err, en, "%.250s", r ? r->error : "out of memory");
        db_result_free(r);
    } else snprintf(err, en, "%.250s", pr ? pr->error : "out of memory");
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return v;
}

// CHECK TABLE: si leggono tutte le righe e si controllano chiave primaria, NOT NULL, UNIQUE e chiavi esterne
static void maint_check(MaintOut* m, const char* db, TableSchema* ts) {
    char q[1200], err[300], msg[900];
    int errors = 0;
    snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s`", ts->name);
    long long rows = maint_count(q, err, sizeof(err));
    if (rows < 0) { snprintf(msg, sizeof(msg), "Rows cannot be read: %s", err); maint_row(m, ts->name, "check", "error", msg); return; }
    for (int c = 0; c < ts->num_columns; c++) {
        if (ts->columns[c].nullable && !ts->columns[c].primary_key) continue;
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s` WHERE `%s` IS NULL", ts->name, ts->columns[c].name);
        long long n = maint_count(q, err, sizeof(err));
        if (n > 0) { snprintf(msg, sizeof(msg), "%lld rows have NULL in NOT NULL column %s", n, ts->columns[c].name); maint_row(m, ts->name, "check", "error", msg); errors++; }
    }
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE && c->kind != CONS_FOREIGN) continue;
        char cols[600] = "", where[700] = "";
        size_t cl = 0, wl = 0;
        for (int j = 0; j < c->ncols; j++) {
            const char* cn = ts->columns[c->cols[j]].name;
            cl += (size_t)snprintf(cols + cl, sizeof(cols) - cl, "%s`%s`", j ? ", " : "", cn);
            wl += (size_t)snprintf(where + wl, sizeof(where) - wl, "%s`%s` IS NOT NULL", j ? " AND " : "", cn);
        }
        if (c->kind != CONS_FOREIGN) {
            snprintf(q, sizeof(q), "SELECT COUNT(*) FROM (SELECT %s FROM `%s` WHERE %s GROUP BY %s HAVING COUNT(*) > 1) AS d",
                     cols, ts->name, where, cols);
            long long n = maint_count(q, err, sizeof(err));
            if (n > 0) {
                snprintf(msg, sizeof(msg), "%lld duplicated values of the %s key (%s)", n, c->kind == CONS_PRIMARY ? "primary" : "unique", cols);
                maint_row(m, ts->name, "check", "error", msg);
                errors++;
            }
        } else {
            TableSchema* ps = catalog_get_table(engine_state_default()->catalog, db, c->ref_table);
            if (!ps) { snprintf(msg, sizeof(msg), "Foreign key %s: table %s does not exist", c->name, c->ref_table); maint_row(m, ts->name, "check", "error", msg); errors++; continue; }
            char on[900] = "";
            size_t ol = 0;
            for (int j = 0; j < c->ncols; j++) {
                const char* rn = c->ref_cols[j];
                if (!rn[0]) {                                  // la chiave primaria del genitore, j-esima colonna
                    int seen = 0;
                    for (int k2 = 0; k2 < ps->num_constraints && !rn[0]; k2++)
                        if (ps->constraints[k2].kind == CONS_PRIMARY && j < ps->constraints[k2].ncols) rn = ps->columns[ps->constraints[k2].cols[j]].name;
                    for (int k2 = 0; k2 < ps->num_columns && !rn[0]; k2++)
                        if (ps->columns[k2].primary_key && seen++ == j) rn = ps->columns[k2].name;
                }
                ol += (size_t)snprintf(on + ol, sizeof(on) - ol, "%sp.`%s` = c.`%s`", j ? " AND " : "", rn, ts->columns[c->cols[j]].name);
            }
            char cw[700] = "";
            size_t cwl = 0;
            for (int j = 0; j < c->ncols; j++)
                cwl += (size_t)snprintf(cw + cwl, sizeof(cw) - cwl, "%sc.`%s` IS NOT NULL", j ? " AND " : "", ts->columns[c->cols[j]].name);
            snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s` c WHERE %s AND NOT EXISTS (SELECT 1 FROM `%s` p WHERE %s)",
                     ts->name, cw, ps->name, on);
            long long n = maint_count(q, err, sizeof(err));
            if (n > 0) {
                snprintf(msg, sizeof(msg), "%lld rows reference a missing row of %s (foreign key %s)", n, ps->name, c->name[0] ? c->name : cols);
                maint_row(m, ts->name, "check", "error", msg);
                errors++;
            } else if (n < 0) { snprintf(msg, sizeof(msg), "Foreign key %s not checked: %s", c->name, err); maint_row(m, ts->name, "check", "warning", msg); }
        }
    }
    if (errors) snprintf(msg, sizeof(msg), "Inconsistent: %d problem%s found", errors, errors == 1 ? "" : "s");
    else snprintf(msg, sizeof(msg), "OK (%lld rows)", rows);
    maint_row(m, ts->name, "check", errors ? "error" : "status", msg);
}

// CHECKSUM TABLE t [, ...]: Table (db.t) | Checksum. Somma dei CRC32 delle righe, ognuna come testo dei valori in
// esadecimale ('N' per NULL): non dipende dall'ordine delle righe. Non è il numero di MySQL (calcolato sul formato
// interno di InnoDB), ma due tabelle con le stesse righe hanno lo stesso; NULL se la tabella non esiste
static QueryResult* maint_checksum(const ASTNode* stmt, const char* dbname) {
    static const char* const NAMES[2] = { "Table", "Checksum" };
    MaintOut m = { maint_result(NAMES, 2), 0 };
    if (!m.r) return result_error("Out of memory");
    for (int i = 0; i < stmt->maint.ntables; i++) {
        const char* tn = stmt->maint.tables[i];
        char full[2 * SV_MAX_NAME_LEN + 2], num[32], err[300];
        snprintf(full, sizeof(full), "%s.%s", dbname, tn);
        const char* v[2] = { full, NULL };
        TableSchema* ts = catalog_get_table(engine_state_default()->catalog, dbname, tn);
        if (ts) {
            SvStrBuf q = { 0 };
            svsb_puts(&q, "SELECT COALESCE(SUM(CRC32(CONCAT_WS(','");
            for (int c = 0; c < ts->num_columns; c++) svsb_printf(&q, ", IFNULL(HEX(`%s`), 'N')", ts->columns[c].name);
            svsb_printf(&q, "))), 0) FROM `%s`", ts->name);
            char* sql = svsb_take(&q);
            if (!sql) snprintf(err, sizeof(err), "Out of memory");
            long long sum = sql ? maint_count(sql, err, sizeof(err)) : -1;
            free(sql);
            if (sum < 0) { db_result_free(m.r); return result_error(err); }
            snprintf(num, sizeof(num), "%lld", sum);
            v[1] = num;
        }
        maint_rowv(&m, 2, v);
    }
    return m.r;
}

QueryResult* exec_table_maint(ASTNode* stmt) {
    Database* d = catalog_current_db(engine_state_default()->catalog);
    if (!d) return result_error("No database selected");
    char dbname[SV_MAX_NAME_LEN];
    sv_strlcpy(dbname, sizeof(dbname), d->name);
    const char* op = stmt->maint.op;
    char opl[12];
    sv_strlcpy(opl, sizeof(opl), op);
    for (char* c = opl; *c; c++) *c = (char)tolower((unsigned char)*c);
    bool optimize = !strcmp(op, "OPTIMIZE");
    if ((optimize) && g_open_tx > 0) return result_error("OPTIMIZE TABLE is not allowed while a transaction is open");
    if (!strcmp(op, "CHECKSUM")) return maint_checksum(stmt, dbname);
    static const char* const NAMES[4] = { "Table", "Op", "Msg_type", "Msg_text" };
    MaintOut m = { maint_result(NAMES, 4), 0 };
    if (!m.r) return result_error("Out of memory");
    bool vacuumed = false;
    for (int i = 0; i < stmt->maint.ntables; i++) {
        const char* tn = stmt->maint.tables[i];
        TableSchema* ts = catalog_get_table(engine_state_default()->catalog, dbname, tn);
        if (!ts) { maint_row(&m, tn, opl, "Error", "Table doesn't exist"); continue; }
        char msg[600], err[300], q[SV_MAX_NAME_LEN + 32];
        if (!strcmp(op, "CHECK")) { maint_check(&m, dbname, ts); continue; }
        // ANALYZE / REPAIR / OPTIMIZE: conteggio esatto delle righe (statistiche dell'ottimizzatore) e indici ricostruiti
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s`", ts->name);
        long long rows = maint_count(q, err, sizeof(err));
        if (rows < 0) { snprintf(msg, sizeof(msg), "%.180s", err); maint_row(&m, tn, opl, "error", msg); continue; }
        ts = catalog_get_table(engine_state_default()->catalog, dbname, tn);
        if (ts) ts->num_rows = (uint64_t)rows;
        // REPAIR: indici in memoria ricostruiti al primo uso. OPTIMIZE no: il VACUUM libera solo pagine che nessuna
        // tabella raggiunge, le righe restano dove sono (prima la prima lettura dopo rifaceva l'indice, 60 ms su 500 k)
        if (!strcmp(op, "REPAIR")) executor_invalidate_indexes();
        else if (!optimize && ts && !analyze_columns(dbname, ts, rows, err, sizeof(err))) {
            snprintf(msg, sizeof(msg), "column statistics: %.170s", err);
            maint_row(&m, tn, opl, "error", msg);
            continue;
        }
        if (optimize && !vacuumed) {
            int freed = 0;
            vacuumed = do_vacuum(&freed);
            snprintf(msg, sizeof(msg), vacuumed ? "OK (%lld rows; %d unused pages reclaimed)" : "VACUUM failed", rows, freed);
            maint_row(&m, tn, opl, vacuumed ? "status" : "error", msg);
            continue;
        }
        snprintf(msg, sizeof(msg), "OK (%lld rows)", rows);
        maint_row(&m, tn, opl, "status", msg);
    }
    cat_save();                             // statistiche aggiornate
    if (!strcmp(op, "ANALYZE")) {
        char sp[1100];
        snprintf(sp, sizeof(sp), "%s" SV_PATH_SEP "segvault.stats", g_db.data_dir);
        stats_save(sp);
    }
    return m.r;
}

// istruzioni dentro una procedura: con i permessi dell'utente che la chiama
bool proc_auth(const ASTNode* st, char* err, size_t errn) {
    return auth_check(g_session_user, st, cur_db_name(), err, errn);
}

// Modifica dello schema resa durevole (P1.11): gli oggetti del catalogo cambiati vanno nel log come un record
// LOG_CATALOG (le pagine che usano, già nel log come LOG_LINK / righe, il recupero le ricrea). Prima: tutte le
// pagine sporche su disco + il catalogo intero riscritto, due fsync a ogni CREATE TABLE. L'fsync del log segue
// synchronous come le scritture in autocommit: FULL subito, NORMAL al più entro SYNC_NORMAL_MS (il record è già nel
// file: un processo che cade non lo perde), OFF mai. 1 = nel log, 2 = catalogo salvato intero (log assente o
// memoria esaurita per il record), 0 = errore
int ddl_durable(void) {
    if (io_failed()) return 0;
    size_t n = 0;
    uint8_t* rec = g_db.wal ? catalog_delta(engine_state_default()->catalog, &n) : NULL;
    if (!rec && n == 0 && g_db.wal) return 1;                    // niente di cambiato nel catalogo
    if (rec) {
        int64_t now_us = db_now_us();      // (P4.4) istante della modifica, per il ripristino a un istante
        bool ok = wal_write(g_db.wal, LOG_CATALOG, 0, 0, (SVRID){0, 0}, rec, (uint32_t)n, NULL, 0) == SV_OK &&
                  wal_write(g_db.wal, LOG_TIME, 0, 0, (SVRID){0, 0}, (const uint8_t*)&now_us, 8, NULL, 0) == SV_OK;
        free(rec);
        if (ok) {
            double now = get_time_ms();
            if (g_sync_mode == 2 || (g_sync_mode == 1 && now - g_last_sync >= SYNC_NORMAL_MS)) {
                ok = wal_flush(g_db.wal) == SV_OK;
                if (ok) g_last_sync = now;
            } else ok = wal_write_buffer(g_db.wal) == SV_OK;
        }
        if (ok) return 1;
        if (io_failed() || g_db.wal->failed) return 0;
    }
    bool ok = bp_flush_all(g_db.bp) == SV_OK && cat_save() == SV_OK;
    if (ok) catalog_mark_logged(engine_state_default()->catalog);
    return ok ? 2 : 0;
}

_Thread_local DbRowSink* g_row_sink;        // db_execute_stream in corso su questo thread

// statement che in MySQL chiudono con un commit la transazione aperta (le tabelle TEMPORARY no)
bool implicit_commit_stmt(const ASTNode* s) {
    switch (s->type) {
        case NODE_CREATE_TABLE: return !s->create_table.temporary;
        case NODE_DROP_TABLE:   return !s->drop_table.temporary;
        case NODE_CREATE_DB: case NODE_DROP_DB: case NODE_CREATE_INDEX: case NODE_DROP_INDEX: case NODE_CREATE_VIEW:
        case NODE_DROP_VIEW: case NODE_ALTER_TABLE: case NODE_TRUNCATE: case NODE_CREATE_TRIGGER: case NODE_DROP_TRIGGER:
        case NODE_CREATE_PROCEDURE: case NODE_DROP_PROCEDURE: case NODE_SEQUENCE: case NODE_BEGIN: case NODE_EVENT:
            return true;
        case NODE_TABLE_MAINT: return strcmp(s->maint.op, "CHECKSUM") != 0;   // CHECKSUM legge e basta
        default:
            return false;
    }
}

// SELECT GET_LOCK('nome', secondi) da sola: nome e attesa (secondi < 0 = senza limite, come MySQL)
bool get_lock_stmt(const ASTNode* st, char* name, size_t nn, double* secs) {
    if (st->type != NODE_SELECT || st->select_stmt.num_cols != 1 || st->select_stmt.table_name[0] || st->select_stmt.num_joins) return false;
    const ASTExpr* e = st->select_stmt.columns[0];
    if (!e || e->type != EXPR_FUNC || strcmp(e->func, "GET_LOCK") || e->nargs != 2) return false;
    const ASTExpr *a = e->args[0], *b = e->args[1];
    if (!a || !b || a->type != EXPR_STRING || !a->str_val) return false;
    if (b->type == EXPR_INT) *secs = (double)b->int_val;
    else if (b->type == EXPR_FLOAT) *secs = b->float_val;
    else if (b->type == EXPR_UNARY && b->op == OP_NEG && b->left && b->left->type == EXPR_INT) *secs = -(double)b->left->int_val;
    else return false;
    sv_strlcpy(name, nn, a->str_val);
    return true;
}

// lock con nome della sessione per l'executor (AUD-8); i valori come quelli di MySQL, -1 = NULL
long long named_lock_hook(int op, const char* name) {
    const void* owner = lock_owner();
    switch (op) {
        case 0: return lk_named_get(owner, name);
        case 1: return lk_named_release(owner, name);
        case 2: return lk_named_holder(name) ? 0 : 1;
        case 3: { const void* h = lk_named_holder(name); return h ? (long long)(((uintptr_t)h >> 4) & 0x7fffffff) : -1; }
        case 4: return lk_named_release_all(owner);
        default: return -1;
    }
}

// esegue uno statement già analizzato (transazioni e CHECKPOINT gestiti qui)

