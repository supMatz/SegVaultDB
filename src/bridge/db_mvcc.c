/*
SCOPO: isolamento e MVCC: livelli, versioni confermate (anche incrementali), viste di lettura vive, pagine con modifiche aperte, cessione delle letture lunghe, REPEATABLE READ.
       Diviso da db_api.c (CR-M6); tipi e funzioni comuni in db_int.h.
*/
#include "db_int.h"

// ── livello di isolamento (P1.19) ───────────────────────────────
// 0 READ UNCOMMITTED e 1 READ COMMITTED: una SELECT semplice in una transazione lascia i lock S a fine statement
// e, davanti a una tabella in scrittura altrui, legge la versione confermata (READ UNCOMMITTED ha quindi le
// garanzie di READ COMMITTED). 2 REPEATABLE READ (come InnoDB): le SELECT semplici della transazione leggono la vista
// presa alla prima di loro (lettura coerente, MVCC: nessun lock tenuto, chi scrive non aspetta), più le modifiche della
// transazione stessa; UPDATE / DELETE / FOR UPDATE / FOR SHARE leggono l'ultima versione sotto lock. 3 SERIALIZABLE:
// i lock S restano fino a COMMIT e non si legge la versione confermata (si aspetta chi scrive): isolamento
// serializzabile a livello di tabella (meno concorrenza: due transazioni che leggono e poi scrivono la stessa tabella
// possono finire in un deadlock).
const char* const ISO_NAMES[] = { "READ-UNCOMMITTED", "READ-COMMITTED", "REPEATABLE-READ", "SERIALIZABLE" };
// Predefinito REPEATABLE READ come MySQL / MariaDB (deciso il 2026-12-05): le applicazioni scritte per MySQL
// (leggi-e-riscrivi in transazione, report su più tabelle) hanno la stessa garanzia senza un SET. È la fotografia
// MVCC di P1.19: chi scrive non aspetta chi legge, e una transazione vede sempre il suo inizio.
int  g_iso = 2;                  // della sessione attiva
int  g_iso_next = -1;            // solo la prossima transazione (-1 = nessuno)
bool g_iso_next_fresh;           // appena impostato: lo statement SET stesso non lo consuma
int  g_iso_global = 2;           // delle sessioni nuove (SET GLOBAL)
static int  cur_iso(void) { return g_iso_next >= 0 ? g_iso_next : g_iso; }
// in una transazione SERIALIZABLE le letture tengono i lock fino a COMMIT (REPEATABLE READ: vista coerente, rr_install)
bool reads_hold_locks(void) { return g_db.exec_ctx.tx_id && cur_iso() >= 3; }

// RESTORE [DATABASE] FROM 'dir' [UNTIL 'istante'] (P4.4, solo amministratori: auth_check). Il motore si chiude e
// riapre sui dati del backup: la sessione resta di chi l'ha chiesto (la chiusura azzera l'utente) e sul suo database,
// se c'è ancora
static QueryResult* exec_restore(const ASTNode* stmt) {
    char err[600] = "", user[sizeof(g_session_user)], see[sizeof(g_see_user)], db[SV_MAX_NAME_LEN];
    if (!backup_target_ok(stmt->backup.path, err, sizeof(err))) return result_error(err);
    sv_strlcpy(user, sizeof(user), g_session_user);
    sv_strlcpy(see, sizeof(see), g_see_user);
    sv_strlcpy(db, sizeof(db), cur_db_name());
    UNSAFE_BUMP();
    bool ok = stmt->backup.until[0] ? db_restore_at_impl(stmt->backup.path, stmt->backup.until, err, sizeof(err))
                                    : db_restore_impl(stmt->backup.path, err, sizeof(err));
    if (g_db.initialized) {
        sv_strlcpy(g_session_user, sizeof(g_session_user), user);
        sv_strlcpy(g_see_user, sizeof(g_see_user), see);
        Catalog* c = engine_state_default()->catalog;
        c->current_db = -1;
        if (db[0]) catalog_use_db(c, db);
    }
    return ok ? result_ok(0) : result_error(err[0] ? err : "Restore failed");
}

bool is_tx_control(const ASTNode* st) {
    return st->type == NODE_BEGIN || st->type == NODE_COMMIT || st->type == NODE_ROLLBACK || st->type == NODE_SAVEPOINT ||
           st->type == NODE_ROLLBACK_TO;
}

// BEGIN, COMMIT, ROLLBACK [TO], SAVEPOINT [AND CHAIN]: al primo livello e dalle procedure (routine_tx)
static QueryResult* tx_control(const ASTNode* stmt) {
    QueryResult* result;
    if (stmt->type == NODE_BEGIN)
        result = db_begin() ? result_ok(0) : result_error("Failed to begin transaction");
    else if (stmt->type == NODE_COMMIT)       // senza transazione aperta è un OK, come in MySQL (i dump finiscono spesso con COMMIT)
        result = !g_db.exec_ctx.tx_id || db_commit() ? result_ok(0) : result_error(g_tx_err[0] ? g_tx_err : "Failed to commit");
    else if (stmt->type == NODE_ROLLBACK && stmt->rollback_to.name[0] == 0)
        result = !g_db.exec_ctx.tx_id || db_rollback() ? result_ok(0) : result_error(g_tx_err[0] ? g_tx_err : "Failed to rollback");
    else if (stmt->type == NODE_SAVEPOINT)
        result = db_savepoint(stmt->savepoint.name) ? result_ok(0) : result_error("Failed to set savepoint");
    else
        result = db_rollback_to(stmt->rollback_to.name) ? result_ok(0) : result_error(io_failed() ? io_failed_msg() : "Failed to rollback to savepoint");
    if ((stmt->type == NODE_COMMIT || stmt->type == NODE_ROLLBACK) && stmt->tx_chain && result && result->success &&
        !db_begin()) {                                    // AND CHAIN: la transazione successiva parte subito
        db_result_free(result);
        result = result_error("Failed to begin the chained transaction");
    }
    return result;
}

// P4.28: START TRANSACTION / COMMIT / ROLLBACK / SAVEPOINT dentro una procedura. CALL è atomica (exec_atomic: una
// transazione sua o un savepoint in quella aperta); la prima istruzione di transazione la fa finire come in MySQL:
// quanto fatto prima resta (commit della transazione di CALL; START TRANSACTION fa anche il commit implicito di quella
// dell'utente) e da lì le istruzioni vanno da sole, senza l'annullamento di CALL alla fine
QueryResult* routine_tx(const ASTNode* stmt) {
    if (g_call_wrap == 1 && g_db.exec_ctx.tx_id && !db_commit()) return result_error(g_tx_err[0] ? g_tx_err : "Failed to commit");
    if (g_call_wrap == 2) g_num_savepoints = g_call_sp_before;     // il savepoint di CALL non c'è più per l'utente
    g_call_wrap = 0;
    if (stmt->type == NODE_BEGIN && g_db.exec_ctx.tx_id && !db_commit())
        return result_error(g_tx_err[0] ? g_tx_err : "Failed to commit");
    return tx_control(stmt);
}

QueryResult* exec_one_in(ASTNode* stmt) {
    QueryResult* result = NULL;
    int64_t log0 = g_db.wal && wal_archive_dir() ? wal_size(g_db.wal) : -1;   // (P4.4) vedi sotto
    // dopo un errore di I/O: nessuno statement (nemmeno le letture, che vedrebbero pagine non salvate);
    // ROLLBACK libera comunque la transazione in memoria
    if (io_failed()) {
        if ((stmt->type == NODE_ROLLBACK || stmt->type == NODE_COMMIT) && g_db.exec_ctx.tx_id) { sv_strlcpy(g_tx_err, sizeof(g_tx_err), io_failed_msg()); tx_end(false); }
        return result_error(io_failed_msg());
    }
    g_db.exec_ctx.auth_hook = g_session_user[0] ? proc_auth : NULL;
    g_db.exec_ctx.tx_hook = routine_tx;
    g_db.exec_ctx.dyn_hook = routine_dyn;
    // P4.1: un evento gira coi permessi di chi lo crea (DEFINER = ... del testo ignorato: darlo a un altro utente
    // sarebbe un modo di prendersi i suoi permessi)
    if (stmt->type == NODE_EVENT && stmt->event.op == 0) sv_strlcpy(stmt->event.definer, sizeof(stmt->event.definer), g_session_user);
    // permessi sulle tabelle, controllati dall'executor dove le apre (con information_schema
    // g_session_user è vuoto: l'utente vero è in g_see_user)
    g_db.exec_ctx.user = g_session_user[0] ? g_session_user : g_see_user[0] ? g_see_user : NULL;
    g_db.exec_ctx.priv_off = 0;
    if (g_session_user[0]) {         // permessi dell'utente della sessione
        char err[300];
        if (!auth_check(g_session_user, stmt, cur_db_name(), err, sizeof(err))) return result_error(err);
        // shop.prodotto JOIN uni.esame: gli stessi permessi su ogni database nominato
        for (int i = 0; i < stmt->nqual_dbs; i++)
            if (!auth_check(g_session_user, stmt, stmt->qual_dbs[i], err, sizeof(err))) return result_error(err);
        // MAX_QUERIES / MAX_UPDATES_PER_HOUR (P4.29): una volta per statement di primo livello
        if (g_lock_depth == TOP_DEPTH && !auth_count_stmt(g_session_user, stmt->type != NODE_SELECT && stmt->type != NODE_SHOW &&
                                                          stmt->type != NODE_DESCRIBE && stmt->type != NODE_EXPLAIN, err, sizeof(err)))
            return result_error(err);
    }
    // SELECT GET_LOCK('nome', secondi): l'attesa qui, fuori dal motore come per i lock delle tabelle (AUD-8); la SELECT
    // restituisce poi il risultato deciso (1 preso, 0 scaduto). Dentro una query più grande GET_LOCK non aspetta
    {
        char lname[80];
        double secs;
        if (g_lock_depth == TOP_DEPTH && get_lock_stmt(stmt, lname, sizeof(lname), &secs) && secs != 0) {
            double deadline = get_time_ms() + (secs < 0 ? 365.0 * 86400e3 : secs * 1000.0);
            int r;
            for (;;) {
                unsigned long long seq = lk_seq();      // prima del tentativo: un rilascio dopo non si perde
                r = lk_named_get(lock_owner(), lname);
                if (r != 0 || get_time_ms() >= deadline) break;
                if (sv_thread_cancelled()) return result_error("Query execution was interrupted");
                wait_outside_engine(seq, deadline);
            }
            executor_named_lock_preset(r);
        }
    }
    // DDL o BEGIN dentro una transazione: prima il commit implicito, come MySQL. Prima il DDL restava ma il ROLLBACK
    // successivo annullava le righe scritte prima di esso (e BEGIN dava errore)
    if (g_db.exec_ctx.tx_id && implicit_commit_stmt(stmt) && !db_commit())
        return result_error(g_tx_err[0] ? g_tx_err : "Failed to commit");
    if (stmt->type == NODE_SET) {                 // variabili di sessione di MySQL: accettate
        // prima le assegnazioni (SET @OLD_FOREIGN_KEY_CHECKS = @@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS = 0
        // dei dump: @OLD deve avere il valore di prima), poi il flag
        result = stmt->set_n > 0 ? executor_set_session_vars(&g_db.exec_ctx, stmt) : result_ok(0);   // SET @x = ...
        if (stmt->set_cache_mb != -1 && result && result->success) {          // SET GLOBAL cache_size = MB
            const char* why = NULL;
            if (stmt->set_cache_mb < 1 || stmt->set_cache_mb > 65536) why = "cache_size is a number of megabytes (1 to 65536)";
            else if (g_session_user[0] && !auth_is_admin(g_session_user)) why = "Access denied: only administrators can change cache_size";
            else if (g_open_tx > 0) why = "cache_size cannot change while a transaction is open";
            else if (!bp_resize(g_db.bp, cache_frames(stmt->set_cache_mb))) why = "cannot resize the page cache now";
            else { g_cache_mb = stmt->set_cache_mb; executor_invalidate_indexes(); }
            if (why) { db_result_free(result); result = result_error(why); }
        }
        if (stmt->set_sync == -2 && result && result->success) {
            db_result_free(result);
            result = result_error("synchronous must be OFF, NORMAL or FULL");
        } else if (stmt->set_sync >= 0 && result && result->success) {
            if (g_session_user[0] && !auth_is_admin(g_session_user)) {   // vale per tutti: solo un amministratore
                db_result_free(result);
                result = result_error("Access denied: only administrators can change synchronous");
            } else g_sync_mode = stmt->set_sync;
        }
        if (stmt->set_fk_checks >= 0 && result && result->success) executor_set_fk_checks(stmt->set_fk_checks != 0);
        if (stmt->set_evsched != -1 && result && result->success) {           // P4.1: SET GLOBAL event_scheduler
            const char* why = stmt->set_evsched == -2 ? "event_scheduler must be ON or OFF"
                            : g_session_user[0] && !auth_is_admin(g_session_user) ? "Access denied: only administrators can change event_scheduler" : NULL;
            if (why) { db_result_free(result); result = result_error(why); }
            else executor_set_event_scheduler(stmt->set_evsched == 1);
        }
        if (stmt->set_walarch_mb != -1 && result && result->success) {        // P4.4: prima del limite, poi ON lo usa
            char why[200] = "";
            if (g_session_user[0] && !auth_is_admin(g_session_user))
                snprintf(why, sizeof(why), "Access denied: only administrators can change wal_archive_max_mb");
            else if (!db_wal_archive_set_mb(stmt->set_walarch_mb == -2 ? 0 : stmt->set_walarch_mb, why, sizeof(why)) && !why[0])
                snprintf(why, sizeof(why), "cannot change wal_archive_max_mb");
            if (why[0]) { db_result_free(result); result = result_error(why); }
        }
        if (stmt->set_walarch != -1 && result && result->success) {           // P4.4: SET GLOBAL wal_archive
            char why[200] = "";
            if (stmt->set_walarch == -2) snprintf(why, sizeof(why), "wal_archive must be ON or OFF");
            else if (g_session_user[0] && !auth_is_admin(g_session_user))
                snprintf(why, sizeof(why), "Access denied: only administrators can change wal_archive");
            else if (!db_wal_archive_set(stmt->set_walarch == 1, why, sizeof(why)) && !why[0])
                snprintf(why, sizeof(why), "cannot change wal_archive");
            if (why[0]) { db_result_free(result); result = result_error(why); }
        }
        if (stmt->set_logbin != -1 && result && result->success) {            // P4.4 fase 3: SET GLOBAL log_bin
            char why[200] = "";
            if (stmt->set_logbin == -2) snprintf(why, sizeof(why), "log_bin must be ON or OFF");
            else if (g_session_user[0] && !auth_is_admin(g_session_user))
                snprintf(why, sizeof(why), "Access denied: only administrators can change log_bin");
            else if (!db_log_bin_set(stmt->set_logbin == 1, why, sizeof(why)) && !why[0])
                snprintf(why, sizeof(why), "cannot change log_bin");
            if (why[0]) { db_result_free(result); result = result_error(why); }
        }
        if (stmt->set_iso != -1 && result && result->success) {                // livello di isolamento (P1.19)
            char why[160] = "";
            if (stmt->set_iso == -2)
                snprintf(why, sizeof(why), "Variable 'transaction_isolation' can't be set to the value of '%s'", stmt->set_iso_bad);
            else if (stmt->set_iso_scope == 0 && g_db.exec_ctx.tx_id)
                snprintf(why, sizeof(why), "Transaction characteristics can't be changed while a transaction is in progress");
            else if (stmt->set_iso_scope == 2 && g_session_user[0] && !auth_is_admin(g_session_user))
                snprintf(why, sizeof(why), "Access denied: only administrators can change the global transaction isolation level");
            else if (stmt->set_iso_scope == 0) { g_iso_next = stmt->set_iso; g_iso_next_fresh = true; }
            else if (stmt->set_iso_scope == 1) g_iso = stmt->set_iso;
            else g_iso_global = stmt->set_iso;               // come MySQL: non cambia la sessione corrente
            if (why[0]) { db_result_free(result); result = result_error(why); }
        }
    } else if (is_tx_control(stmt)) {
        result = tx_control(stmt);
    } else if (stmt->type == NODE_TABLE_MAINT) {
        result = exec_table_maint(stmt);
    } else if (stmt->type == NODE_BACKUP) {
        char err[600];
        result = backup_target_ok(stmt->backup.path, err, sizeof(err)) && db_backup_impl(stmt->backup.path, err, sizeof(err))
                 ? result_ok(0) : result_error(err);
    } else if (stmt->type == NODE_RESTORE) {
        result = exec_restore(stmt);
        log0 = -1;                                   // il log di prima non c'è più (e, se non è ripartito, il motore)
    } else if (stmt->type == NODE_PURGE_LOGS) {
        result = exec_purge_logs(stmt);
    } else if (stmt->type == NODE_VACUUM) {
        int freed = 0;
        bool full = stmt->delete_stmt.num_targets == 1;
        result = g_open_tx > 0 ? result_error("VACUUM is not allowed while a transaction is open")
               : (full ? do_vacuum_full(&freed) : do_vacuum(&freed)) ? result_ok(freed) : result_error("VACUUM failed");
    } else if (stmt->type == NODE_CHECKPOINT) {
        trees_write();                                    // indici su disco (P1.6)
        result = do_checkpoint() ? result_ok(0) : result_error("Checkpoint failed");   // anche con transazioni aperte (P1.1)
    } else if (stmt->type == NODE_SELECT) {
        // sola lettura: interrompibile a metà
        atomic_store(&g_read_running, 1);
        if (atomic_load(&g_cancel_requested)) atomic_store(&g_sv_scan_cancel, 1);
        ExecRowSink es;                                   // righe a blocchi verso chi le ha chieste (P1.14)
        if (g_row_sink) { es.ud = g_row_sink->ud; es.begin = g_row_sink->begin; es.rows = g_row_sink->rows; executor_set_stream_sink(&es); }
        result = atomic_load(&g_sv_scan_cancel) ? NULL : executor_run(&g_db.exec_ctx, stmt);
        executor_set_stream_sink(NULL);
        atomic_store(&g_read_running, 0);
        if (atomic_load(&g_sv_scan_cancel) || sv_scan_cancelled()) {   // risultato parziale: scartato
            if (result) db_result_free(result);
            const char* why = sv_scan_abort_why();          // fermata per un errore certo (regex): quello, non "cancelled"
            result = result_error(why ? why : "Query cancelled");
            atomic_store(&g_sv_scan_cancel, 0);
        }
    } else {
        // interrompibile anche una scrittura (--timeout, KILL QUERY): si ferma nella fase di lettura, prima di
        // scrivere (la scansione annullata fa fallire lo statement)
        atomic_store(&g_read_running, 1);
        if (atomic_load(&g_cancel_requested)) atomic_store(&g_sv_scan_cancel, 1);
        uint64_t uq_after = chg_seq_now();
        result = exec_atomic(stmt);
        atomic_store(&g_read_running, 0);
        if (g_uq.on && stmt->type == NODE_DELETE && result && result->success && g_db.exec_ctx.tx_id && !uq_lock_deleted(uq_after)) {
            db_result_free(result);                       // (non succede: vedi uq_lock_deleted)
            db_rollback_impl();
            result = result_error("Deadlock found when trying to get lock; try restarting transaction");
        }
        g_uq.on = false;
    }
    if (stmt->discard && result && result->success) { db_result_free(result); result = result_ok(0); }   // DO expr
    // DDL (o procedure, che possono contenerne) dentro una transazione: il suo ROLLBACK invalida tutta la cache
    if (g_db.exec_ctx.tx_id && stmt->type != NODE_SELECT && stmt->type != NODE_INSERT && stmt->type != NODE_UPDATE &&
        stmt->type != NODE_DELETE && stmt->type != NODE_MERGE && stmt->type != NODE_SET && stmt->type != NODE_SHOW &&
        stmt->type != NODE_DESCRIBE && stmt->type != NODE_EXPLAIN && stmt->type != NODE_SAVEPOINT &&
        stmt->type != NODE_ROLLBACK_TO && stmt->type != NODE_BEGIN && stmt->type != NODE_USE &&
        stmt->type != NODE_LOAD_DATA) g_tx_ddl = true;
    // (P4.4) i record di uno statement in autocommit non hanno un COMMIT: l'istante alla fine dice al ripristino
    // a un istante fin dove arriva lo statement (solo con l'archivio del log acceso)
    if (log0 >= 0 && !g_db.exec_ctx.tx_id && g_db.wal && !io_failed() && wal_size(g_db.wal) != log0) {
        int64_t now_us = db_now_us();
        wal_write(g_db.wal, LOG_TIME, 0, 0, (SVRID){0, 0}, (const uint8_t*)&now_us, 8, NULL, 0);
    }
    // scrittura in autocommit: su disco secondo synchronous. ROLLBACK no (tx_id è già 0): i suoi CLR e l'ABORT non
    // servono dopo un crash (vedi db_rollback_impl), una write per ROLLBACK in meno
    if (result && result->success && !g_db.exec_ctx.tx_id && g_db.wal && g_db.wal->unsynced && !io_failed() &&
        stmt->type != NODE_ROLLBACK && stmt->type != NODE_SELECT && stmt->type != NODE_SHOW && stmt->type != NODE_DESCRIBE && stmt->type != NODE_EXPLAIN) {
        double now = get_time_ms();
        if (g_sync_mode == 2) {                       // FULL: fsync di gruppo fuori dal motore (P1.20)
            if (log_durable(NULL)) g_last_sync = now;
        } else if (g_sync_mode == 1 && now - g_last_sync >= SYNC_NORMAL_MS) {
            if (wal_flush(g_db.wal) == SV_OK) g_last_sync = now;
        } else if (g_sync_mode >= 1) wal_write_buffer(g_db.wal);
    }
    if (io_failed() && result && result->success) {   // lo statement ha incontrato l'errore: non è salvato
        db_result_free(result);
        result = result_error(io_failed_msg());
    }

    // SHOW DATABASES: un utente vede solo i database in cui ha qualche permesso
    if (result && result->success && g_session_user[0] && stmt->type == NODE_SHOW &&
        !strcmp(stmt->select_stmt.table_name, "DATABASES") && db_result_own_rows(result)) {
        int k = 0;
        for (int i = 0; i < result->num_rows; i++) {
            const Cell* c = &result->rows[i].cells[0];
            // come MySQL: information_schema e performance_schema li vede chiunque, mysql e sys solo chi ha permessi
            if (!c->is_null && (!strcmp(c->value, "information_schema") || !strcmp(c->value, "performance_schema") ||
                                auth_can_see_db(g_session_user, c->value))) result->rows[k++] = result->rows[i];
            else free(result->rows[i].cells);
        }
        result->num_rows = k;
    }

    // le modifiche allo schema vanno subito su disco: dopo un arresto anomalo le tabelle
    // create non devono sparire (il catalogo è piccolo, salvarlo costa poco)
    if (result && result->success) {
        switch (stmt->type) {
            case NODE_CREATE_DB: case NODE_CREATE_TABLE: case NODE_CREATE_INDEX: case NODE_CREATE_VIEW:
            case NODE_DROP_DB: case NODE_DROP_TABLE: case NODE_DROP_VIEW: case NODE_DROP_INDEX:
            case NODE_ALTER_TABLE: case NODE_TRUNCATE: case NODE_CREATE_TRIGGER: case NODE_DROP_TRIGGER:
            case NODE_CREATE_PROCEDURE: case NODE_DROP_PROCEDURE: case NODE_EVENT:
                pf_ddl_saved(ddl_durable());
                if (stmt->type == NODE_EVENT) { ev_ensure_thread(); bg_wake(); }
                break;
            default: break;
        }
    }
    return result;
}







// ── letture della versione confermata (MVCC) ────────────────────
// Ogni modifica di una transazione aperta resta qui (riga di prima, posizione) finché la transazione
// finisce. Una SELECT che troverebbe una tabella in scrittura altrui non aspetta: legge la versione
// confermata (heap_snapshot), ricostruita da queste voci. Le scritture restano serializzate dai lock.

ChgTable* g_ctab;
int       g_nctab;
static int g_capctab;
int       g_ctab_last = -1;

// id della tabella; create: aggiunto se manca. -1 = non c'è (o memoria esaurita)
int ctab_id(const char* db, const char* table, bool create) {
    if (g_ctab_last >= 0 && g_ctab_last < g_nctab && name_eq(g_ctab[g_ctab_last].table, table) && name_eq(g_ctab[g_ctab_last].db, db))
        return g_ctab_last;
    for (int i = 0; i < g_nctab; i++)
        if (!strcasecmp(g_ctab[i].table, table) && !strcasecmp(g_ctab[i].db, db)) return create ? (g_ctab_last = i) : i;   // (cercare
                                                                                     // solo non scrive: lo fanno le letture in parallelo)
    if (!create || g_nctab >= 65535) return -1;
    if (g_nctab == g_capctab) {
        int nc = g_capctab ? g_capctab * 2 : 16;
        ChgTable* nv = sv_realloc(g_ctab, sizeof(ChgTable) * (size_t)nc);
        if (!nv) return -1;
        g_ctab = nv;
        g_capctab = nc;
    }
    sv_strlcpy(g_ctab[g_nctab].db, sizeof(g_ctab[0].db), db);
    sv_strlcpy(g_ctab[g_nctab].table, sizeof(g_ctab[0].table), table);
    return g_ctab_last = g_nctab++;
}


TxChange* g_chg;
int       g_nchg;
static int g_capchg;
int       g_nended;                       // voci di transazioni finite ancora nell'elenco (g_ry_live)
unsigned  g_chg_losses;                   // modifiche non registrate (memoria): le letture sospese falliscono
uint64_t  g_chg_seq;
uint64_t chg_seq_now(void) { return g_chg_seq; }
uint64_t g_tx_begin_seq;                  // g_chg_seq al BEGIN della transazione corrente
// transazione corrente per il diario degli indici (solo transazioni vere: uno statement senza transazione non si annulla
// col diario, e un diario per ogni riga di ogni statement in autocommit costava ~5 % sulle scritture brevi)
uint64_t tx_now(void) { return g_db.exec_ctx.tx_id; }

static void pg_note(const TxChange* c);
static void chg_gc(void);
// ── viste di lettura vive (P1.17, lettura multipla) ──
// Una lettura che ha ceduto il motore legge la versione del suo inizio S (= g_chg_seq quando ha ceduto la prima volta:
// prima nessuno scrittore è entrato). Le servono le modifiche finite dopo S: si conservano le voci finite con
// end_seq > S della vista più vecchia (orizzonte), le altre si liberano. Prima si conservavano tutte finché c'era
// una lettura sospesa qualunque: con letture continue non si liberavano mai
SvRwLock g_rv_lock = SV_RWLOCK_INIT;
static uint64_t g_rv_s[RV_MAX];
int      g_rv_n;
static int      g_gc_next = 1024;                 // voci finite oltre le quali si pulisce anche con viste vive
bool rv_register(uint64_t S) {
    sv_rw_wr(&g_rv_lock);
    bool ok = g_rv_n < RV_MAX;
    if (ok) { g_rv_s[g_rv_n++] = S; atomic_fetch_add(&g_ry_live, 1); }
    sv_rw_wrunlock(&g_rv_lock);
    return ok;
}
void rv_unregister(uint64_t S) {
    sv_rw_wr(&g_rv_lock);
    for (int i = 0; i < g_rv_n; i++)
        if (g_rv_s[i] == S) { g_rv_s[i] = g_rv_s[--g_rv_n]; atomic_fetch_sub(&g_ry_live, 1); break; }
    sv_rw_wrunlock(&g_rv_lock);
}
static uint64_t rv_horizon(void) {
    uint64_t h = UINT64_MAX;
    sv_rw_rd(&g_rv_lock);
    for (int i = 0; i < g_rv_n; i++) if (g_rv_s[i] < h) h = g_rv_s[i];
    sv_rw_rdunlock(&g_rv_lock);
    return h;
}
bool chg_hook(uint64_t tx, const char* db, const char* table, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol) {
    if (CHG_GC_DUE()) chg_gc();
    if (g_nchg == g_capchg) {
        int nc = g_capchg ? g_capchg * 2 : 256;
        // blocco nuovo + copia invece di realloc: il ramo "memoria esaurita" usa ancora il vecchio (GCC 13 vedeva un
        // uso dopo realloc dove non c'è)
        TxChange* nv = sv_try_malloc(sizeof(TxChange) * (size_t)nc);
        if (!nv) { if (g_nchg) g_chg[g_nchg - 1].type = 0; g_chg_lost = true; g_chg_losses++; return false; }   // la transazione non si potrà leggere confermata
        if (g_nchg) memcpy(nv, g_chg, sizeof(TxChange) * (size_t)g_nchg);
        free(g_chg);
        g_chg = nv;
        g_capchg = nc;
    }
    TxChange* c = &g_chg[g_nchg];
    memset(c, 0, sizeof(*c));
    c->tx = tx;
    c->seq = ++g_chg_seq;
    int tid = ctab_id(db, table, true);
    c->tid = (uint16_t)(tid < 0 ? 0 : tid);
    c->type = tid < 0 ? 0 : type;
    if (tid < 0) { g_chg_lost = true; g_chg_losses++; }
    c->rid = rid;
    c->nrid = nrid;
    bool took = false;
    if (old && ol) { c->old = old; c->ol = (uint32_t)ol; took = true; }   // (presa in carico: niente copia)
    g_nchg++;
    pg_note(c);
    return took;
}

static PgUse*  g_pg;
static size_t  g_pgcap, g_pgn;
static size_t pg_hash(uint32_t pid, size_t cap) { return (size_t)((pid * 0x9E3779B1u) >> 7) & (cap - 1); }
static bool pg_add(uint32_t pid, uint64_t tx);
static bool pg_grow(void) {
    size_t nc = g_pgcap ? g_pgcap * 2 : 64;
    PgUse* old = g_pg;
    size_t oc = g_pgcap;
    PgUse* nv = sv_try_malloc(sizeof(PgUse) * nc);
    if (!nv) return false;
    memset(nv, 0, sizeof(PgUse) * nc);
    g_pg = nv;
    g_pgcap = nc;
    g_pgn = 0;
    for (size_t i = 0; i < oc; i++)
        if (old[i].n) {
            size_t h = pg_hash(old[i].pid, g_pgcap);
            while (g_pg[h].n) h = (h + 1) & (g_pgcap - 1);
            g_pg[h] = old[i];
            g_pgn++;
        }
    free(old);
    return true;
}
static bool pg_add(uint32_t pid, uint64_t tx) {
    if (!tx || !pid) return true;
    if ((g_pgn + 1) * 2 > g_pgcap && !pg_grow()) return false;
    size_t h = pg_hash(pid, g_pgcap);
    for (; g_pg[h].n; h = (h + 1) & (g_pgcap - 1))
        if (g_pg[h].pid == pid && g_pg[h].tx == tx) { g_pg[h].n++; return true; }
    g_pg[h] = (PgUse){ pid, 1, tx };
    g_pgn++;
    return true;
}
static bool g_pg_lost;                 // una pagina non registrata (memoria): ogni pagina conta come occupata
bool page_guard(uint32_t pid) {
    if (g_pg_lost) return g_nchg > g_nended;
    if (!g_pgn) return false;
    uint64_t me = g_db.exec_ctx.tx_id ? g_db.exec_ctx.tx_id : g_db.exec_ctx.stmt_tx;   // (lo statement in corso è "noi")
    for (size_t h = pg_hash(pid, g_pgcap); g_pg[h].n; h = (h + 1) & (g_pgcap - 1))
        if (g_pg[h].pid == pid && g_pg[h].tx != me) return true;
    return false;
}
static void pg_note(const TxChange* c) {
    // uno statement senza transazione non ha bisogno di pagine protette: nessun'altra transazione scrive mentre gira
    // (uno scrittore alla volta) e non si annulla riga per riga
    if (c->tx >= STMT_TX_BASE) return;
    bool ok = pg_add(c->rid.page_id, c->tx);
    if (c->type == LOG_UPDATE_MOVE) ok = pg_add(c->nrid.page_id, c->tx) && ok;
    if (!ok) g_pg_lost = true;
}
static void pg_rebuild(void) {
    // cresciuta con una transazione grande: via, altrimenti ogni fine di transazione la azzererebbe tutta
    if (g_nchg == 0 && g_pgcap > 64) { free(g_pg); g_pg = NULL; g_pgcap = 0; }
    else if (g_pgn) memset(g_pg, 0, sizeof(PgUse) * g_pgcap);
    g_pgn = 0;
    g_pg_lost = false;
    for (int i = 0; i < g_nchg; i++) if (!g_chg[i].ended) pg_note(&g_chg[i]);
}

// via le voci della transazione tx dopo il numero after (0 = tutte): COMMIT, ROLLBACK, ROLLBACK TO
// voce sintetica (solo con letture che possono cedere in corso): l'annullamento della voce con seq = tx (ROLLBACK,
// ROLLBACK TO: pagine rimesse esattamente com'erano, CLR). Già finita: la leggono solo le versioni private (passo B)
static bool chg_append_undo(const TxChange* srcp) {
    const TxChange sc = *srcp, *src = &sc;               // (srcp è dentro g_chg, che qui si può riallocare)
    if (g_nchg == g_capchg) {
        int nc = g_capchg ? g_capchg * 2 : 256;
        TxChange* nv = sv_try_malloc(sizeof(TxChange) * (size_t)nc);
        if (!nv) return false;
        if (g_nchg) memcpy(nv, g_chg, sizeof(TxChange) * (size_t)g_nchg);
        free(g_chg);
        g_chg = nv;
        g_capchg = nc;
    }
    TxChange* c = &g_chg[g_nchg++];
    memset(c, 0, sizeof(*c));
    c->tx = src->seq;
    c->seq = ++g_chg_seq;
    c->tid = src->tid;
    c->type = CHG_UNDO;
    c->ended = 1;
    c->end_seq = c->seq;
    c->rid = src->rid;
    c->nrid = src->nrid;
    g_nended++;
    return true;
}
static void sinc_drop_tx(uint64_t tx);
// undone: le modifiche sono state annullate sulle pagine (ROLLBACK / ROLLBACK TO), non confermate
void chg_drop(uint64_t tx, uint64_t after, bool undone) {
    if (tx >= STMT_TX_BASE && !undone && !atomic_load(&g_ry_live)) {
        // fine di uno statement senza transazione (il caso di ogni scrittura in autocommit): le sue voci sono le ultime
        // (nessun altro scrittore nel frattempo), niente diario degli indici né pagine protette da rifare
        sinc_drop_tx(tx);
        int n = g_nchg;
        while (n > 0 && g_chg[n - 1].tx == tx && !g_chg[n - 1].ended) free(g_chg[--n].old);
        bool tail = true;
        for (int i = 0; i < n && tail; i++) if (g_chg[i].tx == tx && !g_chg[i].ended) tail = false;
        if (tail) {
            g_nchg = n;
            if (g_nchg == g_nended && g_nended) chg_gc();
            if (g_nchg == 0) { g_nctab = 0; g_ctab_last = -1; }
            if (g_nchg == 0 && g_capchg > 4096) { free(g_chg); g_chg = NULL; g_capchg = 0; }
            return;
        }
        g_nchg = n;                                      // (non dovrebbe succedere: la via generale qui sotto)
    }
    executor_index_journal_drop(tx, after);              // (diario degli indici: stessa vita delle modifiche)
    sinc_drop_tx(tx);                                    // (versioni confermate incrementali che le usano)
    if (CHG_GC_DUE()) chg_gc();
    // letture che possono cedere il motore in corso: le voci restano (finite) per la versione del loro inizio
    bool keep = atomic_load(&g_ry_live) > 0;
    uint64_t endq = keep ? ++g_chg_seq : 0;              // l'istante della fine (dopo ogni inizio di vista già preso)
    int k = 0, last = -1, first = -1;
    for (int i = 0; i < g_nchg; i++) {
        if (g_chg[i].tx == tx && g_chg[i].seq > after && !g_chg[i].ended && g_chg[i].type != CHG_UNDO) {
            if (keep) { g_chg[i].ended = 1; g_chg[i].end_seq = endq; g_nended++; if (first < 0) first = k; last = k; }
            else { free(g_chg[i].old); continue; }
        }
        g_chg[k++] = g_chg[i];
    }
    g_nchg = k;
    // annullate con letture sospese: una voce di annullamento per ognuna, dall'ultima (come i CLR)
    for (int i = last; undone && keep && first >= 0 && i >= first; i--)
        if (g_chg[i].tx == tx && g_chg[i].ended && g_chg[i].seq > after && g_chg[i].type != CHG_UNDO && !chg_append_undo(&g_chg[i])) {
            g_chg_losses++;
            break;
        }
    if (g_nchg == 0 && !atomic_load(&g_ry_live)) { g_nctab = 0; g_ctab_last = -1; }   // nessuna modifica in sospeso: id da capo
    // dopo una transazione grande (un import da 5 milioni di righe: 384 MB di voci) l'elenco torna alla memoria
    if (g_nchg == 0 && g_capchg > 4096) {
        bool big = g_capchg > (1 << 20);
        free(g_chg); g_chg = NULL; g_capchg = 0;
#if defined(__GLIBC__)
        if (big) malloc_trim(0);              // (glibc terrebbe le pagine liberate)
#else
        (void)big;
#endif
    }
    pg_rebuild();
}
// via le voci delle transazioni finite che nessuna vista di lettura viva può più chiedere: finite prima dell'inizio
// della più vecchia (in esclusiva: nessuna vista nuova si registra intanto). Senza viste vive, tutte
static void chg_gc(void) {
    if (!g_nended) return;
    uint64_t h = atomic_load(&g_ry_live) > 0 ? rv_horizon() : UINT64_MAX;
    int k = 0, kept = 0;
    for (int i = 0; i < g_nchg; i++) {
        if (g_chg[i].ended && g_chg[i].end_seq <= h) { free(g_chg[i].old); continue; }
        if (g_chg[i].ended) kept++;
        g_chg[k++] = g_chg[i];
    }
    g_nchg = k;
    g_nended = kept;
    g_gc_next = kept * 2 > 1024 ? kept * 2 : 1024;
    if (g_nchg == 0 && !atomic_load(&g_ry_live)) { g_nctab = 0; g_ctab_last = -1; }
}


static int snaprow_cmp(const void* a, const void* b) {
    const SnapRow* x = a; const SnapRow* y = b;
    if (x->rid.page_id != y->rid.page_id) return x->rid.page_id < y->rid.page_id ? -1 : 1;
    return x->rid.slot_id < y->rid.slot_id ? -1 : x->rid.slot_id > y->rid.slot_id;
}

static size_t rid_hash(RID r, size_t cap) {
    uint64_t k = ((uint64_t)r.page_id << 16 | r.slot_id) * 0x9E3779B97F4A7C15ULL;
    return (size_t)(k >> 20) & (cap - 1);
}
static bool ridmap_grow(RidMap* mp, const SnapRow* m, int n) {
    size_t nc = mp->cap ? mp->cap * 2 : 256;
    while (nc < (size_t)n * 2 + 2) nc *= 2;
    int* nh = sv_malloc(sizeof(int) * nc);
    if (!nh) return false;
    for (size_t i = 0; i < nc; i++) nh[i] = -1;
    for (int k = 0; k < n; k++) {
        if (m[k].dead) continue;
        size_t p = rid_hash(m[k].rid, nc);
        while (nh[p] >= 0) p = (p + 1) & (nc - 1);
        nh[p] = k;
    }
    free(mp->h);
    mp->h = nh;
    mp->cap = nc;
    return true;
}
// voce viva con quel RID, o -1; slot: dove inserirla (se manca)
static int ridmap_find(const RidMap* mp, const SnapRow* m, RID r, size_t* slot) {
    size_t p = rid_hash(r, mp->cap);
    while (mp->h[p] >= 0) {
        const SnapRow* e = &m[mp->h[p]];
        if (!e->dead && e->rid.page_id == r.page_id && e->rid.slot_id == r.slot_id) { *slot = p; return mp->h[p]; }
        p = (p + 1) & (mp->cap - 1);
    }
    *slot = p;
    return -1;
}

static SnapInc* g_sinc;
static SvRwLock g_sinc_lock = SV_RWLOCK_INIT;

static void sinc_free(SnapInc* si) {
    if (!si) return;
    free(si->pos); free(si->map); free(si->org); free(si->del); free(si->pgk); free(si->pgh); free(si->jr);
    for (int k = 0; k < si->nkeys; k++) { free(si->keys[k].h); free(si->keys[k].next); free(si->keys[k].head); }
    free(si);
}
// fine di una transazione (o di uno statement): via le sue strutture e quelle "di tutte le transazioni" (tx 0).
// Col motore in esclusiva: nessun lettore le sta usando
static void sinc_drop_tx(uint64_t tx) {
    if (!g_sinc) return;                                   // (col motore in esclusiva: nessun lettore la cambia ora)
    sv_rw_wr(&g_sinc_lock);
    for (SnapInc** pp = &g_sinc; *pp; ) {
        SnapInc* si = *pp;
        if (si->tx == tx || si->tx == 0) { *pp = si->next; sinc_free(si); }
        else pp = &si->next;
    }
    sv_rw_wrunlock(&g_sinc_lock);
}
void sinc_drop_all(void) {
    sv_rw_wr(&g_sinc_lock);
    while (g_sinc) { SnapInc* n = g_sinc->next; sinc_free(g_sinc); g_sinc = n; }
    sv_rw_wrunlock(&g_sinc_lock);
}
static int sinc_find_pos(const SnapInc* si, RID r, size_t* slot) {
    if (!si->mcap) { *slot = 0; return -1; }
    size_t p = rid_hash(r, si->mcap);
    while (si->map[p] >= 0) {
        const SpPos* e = &si->pos[si->map[p]];
        if (e->rid.page_id == r.page_id && e->rid.slot_id == r.slot_id) { *slot = p; return si->map[p]; }
        p = (p + 1) & (si->mcap - 1);
    }
    *slot = p;
    return -1;
}
static bool sinc_map_grow(SnapInc* si) {
    size_t nc = si->mcap ? si->mcap * 2 : 1024;
    int* nm = sv_try_malloc(sizeof(int) * nc);
    if (!nm) return false;
    for (size_t i = 0; i < nc; i++) nm[i] = -1;
    for (size_t i = 0; i < si->mcap; i++) {
        int k = si->map[i];
        if (k < 0) continue;
        size_t p = rid_hash(si->pos[k].rid, nc);
        while (nm[p] >= 0) p = (p + 1) & (nc - 1);
        nm[p] = k;
    }
    free(si->map);
    si->map = nm;
    si->mcap = nc;
    return true;
}
// rimette la mappa senza la posizione at (morta): indirizzamento aperto, si reinseriscono le seguenti del gruppo
static void sinc_map_remove(SnapInc* si, size_t slot) {
    si->map[slot] = -1;
    size_t p = (slot + 1) & (si->mcap - 1);
    while (si->map[p] >= 0) {
        int k = si->map[p];
        si->map[p] = -1;
        size_t q = rid_hash(si->pos[k].rid, si->mcap);
        while (si->map[q] >= 0) q = (q + 1) & (si->mcap - 1);
        si->map[q] = k;
        p = (p + 1) & (si->mcap - 1);
    }
}
static int sinc_new_pos(SnapInc* si, RID r, int origin, bool fresh) {
    if ((size_t)(si->npos + 1) * 2 > si->mcap && !sinc_map_grow(si)) return -1;
    if (si->npos == si->cappos) {
        int nc = si->cappos ? si->cappos * 2 : 256;
        SpPos* np = sv_try_realloc(si->pos, sizeof(SpPos) * (size_t)nc);
        if (!np) return -1;
        si->pos = np;
        si->cappos = nc;
    }
    size_t slot;
    int at = sinc_find_pos(si, r, &slot);
    if (at >= 0) { si->pos[at].dead = true; sinc_map_remove(si, slot); sinc_find_pos(si, r, &slot); }
    int k = si->npos++;
    si->pos[k] = (SpPos){ r, origin, fresh, false };
    si->map[slot] = k;
    if (origin >= 0) si->org[origin].pos = k;
    return k;
}
static size_t pg_slot_of(const SnapInc* si, uint32_t page) {
    size_t h = (size_t)((page * 0x9E3779B1u) >> 5) & (si->pgcap - 1);
    while (si->pgh[h] >= 0 && si->pgk[h] != page) h = (h + 1) & (si->pgcap - 1);
    return h;
}
static bool sinc_pg_grow(SnapInc* si) {
    size_t nc = si->pgcap ? si->pgcap * 2 : 256, oc = si->pgcap;
    uint32_t* nk = sv_try_malloc(sizeof(uint32_t) * nc);
    int* nh = sv_try_malloc(sizeof(int) * nc);
    if (!nk || !nh) { free(nk); free(nh); return false; }
    uint32_t* ok = si->pgk;
    int* oh = si->pgh;
    for (size_t i = 0; i < nc; i++) nh[i] = -1;
    si->pgk = nk; si->pgh = nh; si->pgcap = nc;
    for (size_t i = 0; i < oc; i++) if (oh[i] >= 0) { size_t h = pg_slot_of(si, ok[i]); nk[h] = ok[i]; nh[h] = oh[i]; }
    free(ok); free(oh);
    return true;
}
static int sinc_new_org(SnapInc* si, const uint8_t* old, uint32_t ol, RID orig) {
    if (!old) return -1;                                   // (riga di prima non registrata: niente versione confermata)
    if (si->norg == si->caporg) {
        int nc = si->caporg ? si->caporg * 2 : 256;
        SpOrg* no = sv_try_realloc(si->org, sizeof(SpOrg) * (size_t)nc);
        if (!no) return -1;
        si->org = no;
        si->caporg = nc;
    }
    if ((size_t)(si->npg + 1) * 2 > si->pgcap && !sinc_pg_grow(si)) return -1;
    size_t h = pg_slot_of(si, orig.page_id);
    if (si->pgh[h] < 0) { si->pgk[h] = orig.page_id; si->npg++; }
    si->org[si->norg] = (SpOrg){ old, ol, -1, false, orig, si->pgh[h], false, false };
    si->pgh[h] = si->norg;
    return si->norg++;
}
// righe confermate cambiate con origine nella pagina (HeapSnapshot.page_orgs)
static int sinc_page_orgs_cb(const void* inc, uint32_t page, HeapOrg* out, int max) {
    const SnapInc* si = inc;
    if (!si->pgcap) return 0;
    size_t h = pg_slot_of(si, page);
    int n = 0;
    for (int o = si->pgh[h]; o >= 0; o = si->org[o].pgnext) {
        const SpOrg* g = &si->org[o];
        if (!g->old || g->hidden) continue;
        if (n < max) out[n] = (HeapOrg){ g->orig.slot_id, g->ol, g->old, g->keep_cur };
        n++;
    }
    return n;
}
// una posizione morta torna viva al suo posto (annullamento di un DELETE / di uno spostamento: stesso slot, CLR)
static int sinc_revive(SnapInc* si, int k) {
    if ((size_t)(si->npos + 1) * 2 > si->mcap && !sinc_map_grow(si)) return -1;
    size_t slot;
    int at = sinc_find_pos(si, si->pos[k].rid, &slot);
    if (at == k) return k;
    if (at >= 0) { si->pos[at].dead = true; sinc_map_remove(si, slot); sinc_find_pos(si, si->pos[k].rid, &slot); }
    si->pos[k].dead = false;
    si->map[slot] = k;
    if (si->pos[k].origin >= 0) { si->org[si->pos[k].origin].pos = k; si->org[si->pos[k].origin].deleted = false; }
    return k;
}
static void sinc_kill(SnapInc* si, int k) {
    if (k < 0 || si->pos[k].dead) return;
    size_t slot;
    if (sinc_find_pos(si, si->pos[k].rid, &slot) == k) sinc_map_remove(si, slot);
    si->pos[k].dead = true;
}
// annullamento (CHG_UNDO) della modifica con seq = c->tx: si disfa quello che il diario dice che ha fatto. Le pagine
// tornano esattamente come prima (CLR: stessi slot) e nessun altro ha toccato quelle righe nel frattempo (lock delle
// righe, pagine protette): le modifiche successive della stessa transazione sono già state disfatte (ordine inverso)
static void sinc_undo(SnapInc* si, const TxChange* c) {
    int lo = 0, hi = si->njr;
    while (lo < hi) { int m = (lo + hi) / 2; if (si->jr[m].seq < c->tx) lo = m + 1; else hi = m; }
    if (lo >= si->njr || si->jr[lo].seq != c->tx) { si->bad = true; return; }   // (mai applicata: non dovrebbe)
    const SpJ* e = &si->jr[lo];
    if (e->own) {                                          // modifica di chi legge annullata: com'era prima di lei
        if (e->created >= 0) si->org[e->created].keep_cur = false;
        if (e->org2 >= 0) si->org[e->org2].hidden = false;
        if (e->killed2 >= 0 && sinc_revive(si, e->killed2) < 0) si->bad = true;
        if (e->orgn >= 0) si->org[e->orgn].hidden = false;
        if (e->killed >= 0 && sinc_revive(si, e->killed) < 0) si->bad = true;
        return;
    }
    switch (e->type) {
    case LOG_INSERT:
        sinc_kill(si, e->created);
        break;
    case LOG_UPDATE:                                       // la riga è di nuovo l'origine, al suo posto: com'è
        break;
    case LOG_DELETE:
    case LOG_UPDATE_MOVE:
        if (e->type == LOG_UPDATE_MOVE) sinc_kill(si, e->created);
        if (e->killed >= 0) { if (sinc_revive(si, e->killed) < 0) si->bad = true; }
        else if (e->orgn >= 0) {                           // riga confermata tornata al suo posto: posizione con l'origine
            si->org[e->orgn].deleted = false;
            if (sinc_new_pos(si, si->org[e->orgn].orig, e->orgn, false) < 0) si->bad = true;
        }
        break;
    default: si->bad = true;
    }
}
// origine con posto d'origine r (al più una: le origini sono le righe della versione, una per posto). Le scansioni la
// mettono in quello slot, cancellata o spostata altrove, saltando quello che ora c'è: una riga propria lì va letta
static int sinc_org_at(const SnapInc* si, RID r) {
    if (!si->pgcap) return -1;
    size_t h = pg_slot_of(si, r.page_id);
    for (int o = si->pgh[h]; o >= 0; o = si->org[o].pgnext)
        if (si->org[o].orig.slot_id == r.slot_id && si->org[o].old && !si->org[o].hidden) return o;
    return -1;
}
// una modifica di chi legge (REPEATABLE READ, P1.19): quello che ha fatto si vede com'è ora. Le sue righe sono sotto
// lock (nessun altro le cambia finché la transazione è aperta): la posizione che le dava una versione vecchia sparisce,
// e così l'origine che la rappresentava; una riga sua nello slot di una riga della versione cancellata da altri si
// legge insieme a quella. Nel diario (own) per l'annullamento (ROLLBACK TO)
static void sinc_own(SnapInc* si, const TxChange* c) {
    SpJ j = { c->seq, -1, -1, -1, -1, -1, c->type, true };
    size_t slot;
    int at = sinc_find_pos(si, c->rid, &slot);
    if (at >= 0) {
        j.killed = at;
        int o = si->pos[at].origin;
        sinc_kill(si, at);
        if (o >= 0 && !si->org[o].hidden && c->type != LOG_INSERT) { si->org[o].hidden = true; j.orgn = o; }
    }
    RID dst = c->type == LOG_UPDATE_MOVE ? c->nrid : c->rid;
    if (c->type == LOG_UPDATE_MOVE && (at = sinc_find_pos(si, c->nrid, &slot)) >= 0) {
        j.killed2 = at;
        int o = si->pos[at].origin;
        sinc_kill(si, at);
        if (o >= 0 && !si->org[o].hidden) { si->org[o].hidden = true; j.org2 = o; }
    }
    if (c->type == LOG_INSERT || c->type == LOG_UPDATE_MOVE) {
        int o = sinc_org_at(si, dst);
        if (o >= 0 && !si->org[o].keep_cur) { si->org[o].keep_cur = true; j.created = o; }
    }
    if (si->njr == si->capjr) {
        int nc = si->capjr ? si->capjr * 2 : 256;
        SpJ* nj = sv_try_realloc(si->jr, sizeof(SpJ) * (size_t)nc);
        if (!nj) { si->bad = true; return; }
        si->jr = nj;
        si->capjr = nc;
    }
    si->jr[si->njr++] = j;
}
// una modifica registrata (stessa logica di snapshot_build, una alla volta)
static void sinc_apply(SnapInc* si, const TxChange* c) {
    if (!c->type) { si->bad = true; return; }             // modifica non registrata (memoria): niente versione confermata
    if (c->type == CHG_UNDO) { if (si->priv) sinc_undo(si, c); return; }
    size_t slot;
    int at = sinc_find_pos(si, c->rid, &slot);
    int killed = -1, created = -1, orgn = -1;
    switch (c->type) {
    case LOG_INSERT:
        if ((created = sinc_new_pos(si, c->rid, -1, true)) < 0) si->bad = true;
        killed = at;
        break;
    case LOG_UPDATE:
        if (at < 0) {                                      // prima modifica: la versione confermata è la vecchia
            int o = sinc_new_org(si, c->old, c->ol, c->rid);
            if (o < 0 || (created = sinc_new_pos(si, c->rid, o, false)) < 0) si->bad = true;
            orgn = o;
        }
        break;
    case LOG_UPDATE_MOVE: {
        int o = -1;
        bool fresh = false;
        if (at >= 0) { o = si->pos[at].origin; fresh = si->pos[at].fresh; si->pos[at].dead = true; sinc_map_remove(si, slot); killed = at; }
        else if ((o = sinc_new_org(si, c->old, c->ol, c->rid)) < 0) { si->bad = true; break; }
        else orgn = o;
        if ((created = sinc_new_pos(si, c->nrid, o, fresh)) < 0) si->bad = true;
        break;
    }
    case LOG_DELETE: {
        int o = -1;
        bool fresh = false;
        if (at >= 0) { o = si->pos[at].origin; fresh = si->pos[at].fresh; si->pos[at].dead = true; sinc_map_remove(si, slot); killed = at; }
        else if ((o = sinc_new_org(si, c->old, c->ol, c->rid)) < 0) { si->bad = true; break; }
        else orgn = o;
        if (!fresh && o >= 0 && si->org[o].old) {          // riga confermata cancellata (le scansioni: al suo posto)
            si->org[o].deleted = true;
            si->org[o].pos = -1;
            if (si->ndel == si->capdel) {
                int nc = si->capdel ? si->capdel * 2 : 64;
                int* nd = sv_try_realloc(si->del, sizeof(int) * (size_t)nc);
                if (!nd) { si->bad = true; break; }
                si->del = nd;
                si->capdel = nc;
            }
            si->del[si->ndel++] = o;
        }
        break;
    }
    default: si->bad = true;
    }
    if (si->priv && !si->bad) {                            // diario (versione privata: gli annullamenti lo leggono)
        if (si->njr == si->capjr) {
            int nc = si->capjr ? si->capjr * 2 : 256;
            SpJ* nj = sv_try_realloc(si->jr, sizeof(SpJ) * (size_t)nc);
            if (!nj) { si->bad = true; return; }
            si->jr = nj;
            si->capjr = nc;
        }
        si->jr[si->njr++] = (SpJ){ c->seq, killed, created, orgn, -1, -1, c->type, false };
    }
}
// le modifiche arrivate dopo l'ultima volta (g_chg è in ordine di seq: la prima nuova con una ricerca binaria)
// all (passo B, versione privata di una lettura dopo una cessione): tutte le modifiche arrivate, di chiunque e anche di
// transazioni già finite: sono tutte dopo l'inizio della lettura. Altrimenti le transazioni aperte (tranne except)
static void sinc_advance_mode(SnapInc* si, bool all) {
    int lo = 0, hi = g_nchg;
    while (lo < hi) { int m = (lo + hi) / 2; if (g_chg[m].seq <= si->seq_done) lo = m + 1; else hi = m; }
    for (int i = lo; i < g_nchg && !si->bad; i++) {
        const TxChange* c = &g_chg[i];
        if (c->tid != (uint16_t)si->tid) continue;
        if (!all && (c->ended || (si->tx ? c->tx != si->tx : (!c->tx || c->tx == si->except)))) continue;
        sinc_apply(si, c);
    }
    si->seq_done = g_chg_seq;
}
static void sinc_advance(SnapInc* si) { sinc_advance_mode(si, false); }
static int sinc_find_cb(const void* inc, RID r, const uint8_t** data, size_t* len) {
    const SnapInc* si = inc;
    size_t slot;
    int at = sinc_find_pos(si, r, &slot);
    if (at < 0) return 0;
    const SpPos* e = &si->pos[at];
    if (e->fresh || e->origin < 0) return -1;
    *data = si->org[e->origin].old;
    *len = si->org[e->origin].ol;
    return 1;
}
static const uint8_t* sinc_extra_cb(const void* inc, int k, size_t* len) {
    const SnapInc* si = inc;
    const SpOrg* o = &si->org[si->del[k]];
    *len = o->ol;
    return o->old;
}
static uint64_t sinc_key_hash(const char* k) {
    uint64_t h = 1469598103934665603ULL;
    for (; *k; k++) { h ^= (unsigned char)*k; h *= 1099511628211ULL; }
    return h | 1;
}
// righe cambiate la cui versione confermata ha chiave key nella colonna col: la mappa della colonna si estende con le
// origini nuove (una origine non cambia mai chiave: l'immagine vecchia è fissa)
static int sinc_key_rows_cb(const void* inc, const TableSchema* ts, int col, const char* key,
                            void (*cb)(void* ctx, RID rid, const uint8_t* data, size_t len), void* ctx) {
    SnapInc* si = (SnapInc*)inc;
    char kb[KEY_BUF_DB];
    if (!si->norg) return 0;                                   // (solo righe nuove: nessuna versione confermata cambiata)
    sv_rw_rd(&si->klock);
    SpKeys* km = NULL;
    for (int k = 0; k < si->nkeys; k++) if (si->keys[k].col == col) km = &si->keys[k];
    bool stale = !km || km->done < si->norg;
    sv_rw_rdunlock(&si->klock);
    if (stale) {
        sv_rw_wr(&si->klock);
        km = NULL;
        for (int k = 0; k < si->nkeys; k++) if (si->keys[k].col == col) km = &si->keys[k];
        if (!km && si->nkeys < 8) { km = &si->keys[si->nkeys++]; memset(km, 0, sizeof(*km)); km->col = col; }
        if (km) {
            if (!km->hcap || (size_t)si->norg * 2 > km->hcap) {   // tabella più grande: si ricostruisce tutta
                size_t nc = km->hcap ? km->hcap : 256;
                while ((size_t)si->norg * 2 > nc) nc *= 2;
                int* nh = sv_try_malloc(sizeof(int) * nc);
                uint64_t* hv = sv_try_realloc(km->h, sizeof(uint64_t) * (size_t)(si->caporg ? si->caporg : 1));
                int* nx = hv ? sv_try_realloc(km->next, sizeof(int) * (size_t)(si->caporg ? si->caporg : 1)) : NULL;
                if (hv) km->h = hv;
                if (nx) km->next = nx;
                if (!nh || !hv || !nx) { free(nh); km = NULL; }
                else {
                    for (size_t i = 0; i < nc; i++) nh[i] = -1;
                    for (int o = 0; o < km->done; o++) {
                        if (!km->h[o]) continue;
                        size_t b = (size_t)km->h[o] & (nc - 1);
                        km->next[o] = nh[b];
                        nh[b] = o;
                    }
                    free(km->head);
                    km->head = nh;
                    km->hcap = nc;
                }
            } else {
                uint64_t* hv = sv_try_realloc(km->h, sizeof(uint64_t) * (size_t)(si->caporg ? si->caporg : 1));
                int* nx = hv ? sv_try_realloc(km->next, sizeof(int) * (size_t)(si->caporg ? si->caporg : 1)) : NULL;
                if (hv) km->h = hv;
                if (nx) km->next = nx;
                if (!hv || !nx) km = NULL;
            }
            for (int o = km ? km->done : 0; km && o < si->norg; o++) {
                const SpOrg* g = &si->org[o];
                km->h[o] = g->old && executor_row_key(ts, g->old, g->ol, col, kb, sizeof(kb)) ? sinc_key_hash(kb) : 0;
                if (!km->h[o]) continue;
                size_t b = (size_t)km->h[o] & (km->hcap - 1);
                km->next[o] = km->head[b];
                km->head[b] = o;
            }
            if (km) km->done = si->norg;
        }
        sv_rw_wrunlock(&si->klock);
        if (!km) return -1;                                    // (memoria: chi chiama legge come prima)
    }
    sv_rw_rd(&si->klock);
    uint64_t h = sinc_key_hash(key);
    int n = 0;
    for (int o = km->head[(size_t)h & (km->hcap - 1)]; o >= 0; o = km->next[o]) {
        if (km->h[o] != h) continue;
        const SpOrg* g = &si->org[o];
        if (g->hidden) continue;                               // (cambiata da chi legge: la sua versione è nell'indice)
        if (!executor_row_key(ts, g->old, g->ol, col, kb, sizeof(kb)) || strcmp(kb, key)) continue;   // (collisione)
        RID r = g->deleted || g->pos < 0 ? (RID){ 0xFFFFFFFFu, 0 } : si->pos[g->pos].rid;
        cb(ctx, r, g->old, g->ol);
        n++;
    }
    sv_rw_rdunlock(&si->klock);
    return n;
}
// struttura incrementale per la lettura: trovata o creata, poi avanzata. Col motore in lettura (le modifiche non
// cambiano mentre la si tiene); più lettori della stessa finestra la avanzano una volta sola
bool sinc_snapshot(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out) {
    if (dbi < 0 || dbi >= engine_state_default()->catalog->num_databases) return false;
    Database* d = &engine_state_default()->catalog->databases[dbi];
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, d->name, table);
    int tid = ctab_id(d->name, table, false);
    if (!ts) return false;
    memset(out, 0, sizeof(*out));
    out->root = ts->root_page_id;
    sv_rw_wr(&g_sinc_lock);
    SnapInc* si = g_sinc;
    while (si && !(si->tx == tx && si->except == except && si->dbi == dbi && si->tid == tid)) si = si->next;
    if (!si && (si = sv_try_calloc(1, sizeof(SnapInc)))) {
        si->tx = tx; si->except = except; si->dbi = dbi; si->tid = tid; si->root = ts->root_page_id;
        sv_rw_init(&si->klock);
        si->next = g_sinc;
        g_sinc = si;
    }
    if (si && tid >= 0 && si->seq_done != g_chg_seq) sinc_advance(si);
    bool ok = si && !si->bad;
    sv_rw_wrunlock(&g_sinc_lock);
    if (!ok) return false;
    out->inc = si;
    out->find = sinc_find_cb;
    out->extra_at = sinc_extra_cb;
    out->key_rows = sinc_key_rows_cb;
    out->page_orgs = sinc_page_orgs_cb;          // scansioni: righe confermate cambiate al loro posto (passo B)
    out->nextra = 0;
    return true;
}

_Thread_local HeapSnapshot g_snaps[SNAP_MAX];   // per thread: anche le letture in parallelo (readonly_run) ne costruiscono
_Thread_local int g_nsnaps;

void snapshot_clear(void) {
    heap_snapshot_set(NULL, 0);
    for (int i = 0; i < g_nsnaps; i++) {
        free(g_snaps[i].hide); free(g_snaps[i].repl_rid); free(g_snaps[i].repl); free(g_snaps[i].repl_len);
        free(g_snaps[i].extra); free(g_snaps[i].extra_len);
    }
    memset(g_snaps, 0, sizeof(g_snaps));
    g_nsnaps = 0;
}

// ── P1.17: una lettura lunga cede il motore agli scrittori (lettura multipla) ──────────────────────────────────────
// Una SELECT della via parallela, fra una pagina e l'altra di una scansione della query principale (non delle
// subquery, che girano dentro una riga), se uno scrittore aspetta: lascia il motore, lo riprende, e continua leggendo
// la versione del suo inizio S. Vale per tutte le tabelle che legge, anche in join, subquery, viste, UNION, CTE: dopo
// la prima cessione ogni tabella ha una versione privata (SnapInc privata), costruita quando la si legge
// (rv_resolve) dalle modifiche aperte in S e da tutte quelle arrivate dopo, di chiunque, anche finite (end_seq: le voci
// finite dopo S restano finché la vista è viva, chg_gc). Le scansioni la leggono per posizione (righe confermate
// cambiate al loro posto d'origine): le pagine già lette restano lette, e nessuna riga spostata o cancellata dopo si
// perde o si ripete. Le sorgenti di una query si caricano una dopo l'altra (i join usano tabelle hash sulle righe
// caricate), quindi fra due pagine della scansione principale nessun'altra lettura è a metà (heap_scan_allow_yield:
// una sola scansione così aperta). Lo schema non cambia: gli statement non sicuri aspettano la fine delle letture
// sospese (g_stmt_rw, preso in lettura alla prima cessione)
_Thread_local ReaderYield g_ry;

static bool rv_table_of(uint32_t root, int* dbi, TableSchema** ts) {
    Catalog* c = engine_state_default()->catalog;
    for (int d = 0; c && d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++)
            if (c->databases[d].tables[t]->root_page_id == root) { *dbi = d; *ts = c->databases[d].tables[t]; return true; }
    return false;
}
// versione della tabella all'istante S: le modifiche aperte in S (finite dopo, o non ancora) e tutte quelle dopo S
static SnapInc* rv_build(int dbi, TableSchema* ts) {
    SnapInc* si = sv_try_calloc(1, sizeof(SnapInc));
    if (!si) return NULL;
    si->dbi = dbi;
    si->ts = ts;
    si->tid = ctab_id(engine_state_default()->catalog->databases[dbi].name, ts->name, false);
    si->root = ts->root_page_id;
    si->losses = g_ry.losses;
    si->priv = true;
    sv_rw_init(&si->klock);
    uint64_t S = g_ry.S;
    for (int i = 0; si->tid >= 0 && i < g_nchg && !si->bad; i++) {
        const TxChange* c = &g_chg[i];
        if (c->tid != (uint16_t)si->tid) continue;
        if (c->seq <= S && (c->type == CHG_UNDO || !c->tx || (c->ended && c->end_seq <= S))) continue;   // già in S
        if (g_ry.own && c->tx == g_ry.own && c->type != CHG_UNDO) sinc_own(si, c);   // (sue, anche annullate dopo: com'è ora)
        else sinc_apply(si, c);
    }
    si->seq_done = g_chg_seq;
    if (si->bad) { sinc_free(si); return NULL; }
    return si;
}
static void rv_set(int k, SnapInc* si) {
    free(g_snaps[k].hide); free(g_snaps[k].repl_rid); free(g_snaps[k].repl); free(g_snaps[k].repl_len);
    free(g_snaps[k].extra); free(g_snaps[k].extra_len);
    memset(&g_snaps[k], 0, sizeof(g_snaps[k]));
    g_snaps[k].root = si->root;
    g_snaps[k].inc = si;
    g_snaps[k].find = sinc_find_cb;
    g_snaps[k].extra_at = sinc_extra_cb;
    g_snaps[k].key_rows = sinc_key_rows_cb;
    g_snaps[k].page_orgs = sinc_page_orgs_cb;
}
static bool rv_priv(int k) { return g_snaps[k].inc && ((const SnapInc*)g_snaps[k].inc)->priv; }
// la versione privata di una tabella letta dopo una cessione (heap_set_snapshot_resolver)
const HeapSnapshot* rv_resolve(uint32_t root) {
    if (!g_ry.view) return NULL;
    for (int i = 0; i < g_ry.nnoroot; i++) if (g_ry.noroot[i] == root) return NULL;
    int dbi = -1;
    TableSchema* ts = NULL;
    if (!rv_table_of(root, &dbi, &ts)) {
        if (g_ry.nnoroot < 32) g_ry.noroot[g_ry.nnoroot++] = root;
        return NULL;
    }
    SnapInc* si = g_nsnaps < SNAP_MAX ? rv_build(dbi, ts) : NULL;
    if (!si) {                                           // (memoria, troppe tabelle): mai righe di un'altra versione
        g_ry.on = false;
        g_ry.failed = true;
        sv_scan_abort(RY_FAIL_MSG);
        return NULL;
    }
    // nessuna riga diversa dalla vista (nessuno l'ha toccata dopo S, nessuna modifica aperta in S, solo righe nuove
    // proprie): la tabella si legge com'è, con gli indici (una versione attiva li esclude). Vale fino alla prossima
    // cessione, che svuota questo elenco (gli scrittori possono cambiarla)
    if (!si->npos && !si->norg && !si->ndel) {
        sinc_free(si);
        if (g_ry.nnoroot < 32) g_ry.noroot[g_ry.nnoroot++] = root;
        return NULL;
    }
    int k = g_nsnaps++;
    rv_set(k, si);
    heap_snapshot_set(g_snaps, g_nsnaps);
    return &g_snaps[k];
}
// prima cessione: la vista S si registra (le modifiche che finiranno restano; già fatto per REPEATABLE READ), le
// versioni confermate condivise diventano private (quelle condivise si liberano a fine transazione dello scrittore),
// il risolutore si attiva. Una vista già attiva (lettura dentro una transazione) ha già S: col motore in lettura dal
// suo inizio nessuno ha scritto
static bool ry_skip(int why) { atomic_fetch_add_explicit(&g_reader_skips[why], 1, memory_order_relaxed); return false; }
static bool ry_first(bool registered) {
    if (atomic_load(&g_stmt_waiting) || !sv_rw_tryrd(&g_stmt_rw)) return ry_skip(0);   // uno statement non sicuro aspetta
    g_ry.stmt_rd = true;
    if (!g_ry.view) { g_ry.S = g_chg_seq; g_ry.losses = g_chg_losses; }
    if (!registered && !g_ry.reg) {
        if (!rv_register(g_ry.S)) { g_ry.on = false; return ry_skip(1); }
        g_ry.reg = true;
    }
    g_ry.yielded = true;
    g_ry.view = true;
    for (int k = 0; k < g_nsnaps; k++) {
        if (rv_priv(k)) continue;
        int dbi = -1;
        TableSchema* ts = NULL;
        SnapInc* si = rv_table_of(g_snaps[k].root, &dbi, &ts) ? rv_build(dbi, ts) : NULL;
        if (!si) { g_ry.on = false; return ry_skip(2); }   // (si legge senza cedere; la vista resta registrata fino alla fine)
        rv_set(k, si);
    }
    heap_snapshot_set(g_snaps, g_nsnaps);
    heap_set_snapshot_resolver(rv_resolve);
    return true;
}
// dopo la ripresa: ogni versione privata avanza con le modifiche arrivate intanto
static bool ry_advance_all(void) {
    if (g_chg_losses != g_ry.losses || atomic_load(&g_ry_poison) != g_ry.poison) return false;
    for (int k = 0; k < g_nsnaps; k++) {
        if (!rv_priv(k)) return false;
        SnapInc* si = (SnapInc*)g_snaps[k].inc;
        if (si->tid < 0) si->tid = ctab_id(engine_state_default()->catalog->databases[si->dbi].name, si->ts->name, false);
        if (si->tid >= 0) sinc_advance_mode(si, true);
        si->seq_done = g_chg_seq;
        if (si->bad) return false;
    }
    return true;
}
void reader_yield(HeapScan* scan) {
    if (!g_ry.on || !atomic_load_explicit(&g_wr_waiting, memory_order_relaxed)) return;
    // fra due righe (scan NULL) almeno mezzo millisecondo di lavoro prima di ricedere: con scrittori continui cedere a ogni
    // riga farebbe durare la lettura molte volte tanto
    static _Thread_local double t_back;
    if (!scan && sv_get_time_ms() - t_back < 0.5) return;
    if (!g_ry.yielded && !ry_first(g_ry.sess_reg)) return;
    sv_rw_rdunlock(&g_db_rw);
    atomic_fetch_add(&g_rd_waiting, 1);                  // (lo scrittore entra prima: il lock dà la precedenza a loro)
    sv_rw_rd(&g_db_rw);
    atomic_fetch_sub(&g_rd_waiting, 1);
    atomic_fetch_add_explicit(&g_reader_yields, 1, memory_order_relaxed);
    t_back = sv_get_time_ms();
    g_ry.nnoroot = 0;                                    // (tabelle uguali alla vista: gli scrittori le hanno forse cambiate)
    bool adv = ry_advance_all();
    if (scan) scan->snap = adv ? heap_snapshot_of(scan->hf->root_page_id) : NULL;   // (NULL: la tabella è uguale alla vista)
    if (!adv || g_ry.failed) {
        g_ry.on = false;
        g_ry.failed = true;
        sv_scan_abort(RY_FAIL_MSG);
    }
}
// fine dello statement (col motore ancora in lettura)
void ry_end(void) {
    heap_set_page_hook(NULL);
    heap_set_snapshot_resolver(NULL);
    for (int k = 0; k < g_nsnaps; k++) if (rv_priv(k)) { sinc_free((SnapInc*)g_snaps[k].inc); g_snaps[k].inc = NULL; }
    if (g_ry.reg) rv_unregister(g_ry.S);
    if (g_ry.stmt_rd) sv_rw_rdunlock(&g_stmt_rw);
    memset(&g_ry, 0, sizeof(g_ry));
}

// ── REPEATABLE READ come MVCC (P1.19) ──────────────────────────────────────────────────────────────────────────────
// La prima SELECT semplice di una transazione REPEATABLE READ prende la vista S (registrata: le modifiche che
// finiscono dopo restano finché la transazione è aperta); ogni SELECT semplice dopo legge ogni tabella com'era in S,
// con le modifiche della transazione stessa come sono (sinc_own). Versioni private costruite per statement dalle voci
// (rv_resolve con own); nessun lock S tenuto fino a COMMIT. Uno statement non sicuro passato intanto (g_unsafe_epoch:
// DDL, VACUUM, ...) o modifiche non registrate rinnovano la vista (come InnoDB, una DDL non è dentro le viste)
RrView g_rr;   // della sessione attiva (session_save / load)
bool stmt_safe(const ASTNode* st, const TokenList* tokens);
void rr_end(void) {
    if (g_rr.on) rv_unregister(g_rr.S);
    memset(&g_rr, 0, sizeof(g_rr));
}
// la SELECT semplice st della transazione va letta nella vista? (niente funzioni dell'utente: possono scrivere)
bool rr_wanted(bool plain, const ASTNode* st, const TokenList* tokens) {
    return plain && g_db.exec_ctx.tx_id && cur_iso() == 2 && st && st->type == NODE_SELECT && stmt_safe(st, tokens);
}
bool rr_install(void) {
    if (g_rr.on && (g_rr.epoch != atomic_load(&g_unsafe_epoch) || g_rr.losses != g_chg_losses)) rr_end();
    if (!g_rr.on) {
        if (!rv_register(g_chg_seq)) return false;       // (troppe viste: la lettura vede l'ultima versione)
        g_rr.on = true;
        g_rr.S = g_chg_seq;
        g_rr.epoch = atomic_load(&g_unsafe_epoch);
        g_rr.losses = g_chg_losses;
    }
    snapshot_clear();
    memset(&g_ry, 0, sizeof(g_ry));
    g_ry.view = true;                                    // (vista attiva per il risolutore; nessuna cessione qui)
    g_ry.S = g_rr.S;
    g_ry.losses = g_chg_losses;
    g_ry.own = g_db.exec_ctx.tx_id;
    heap_set_snapshot_resolver(rv_resolve);
    return true;
}
void rr_uninstall(void) {
    heap_set_snapshot_resolver(NULL);
    for (int k = 0; k < g_nsnaps; k++) if (rv_priv(k)) { sinc_free((SnapInc*)g_snaps[k].inc); g_snaps[k].inc = NULL; }
    snapshot_clear();
    memset(&g_ry, 0, sizeof(g_ry));
}

// versione confermata della tabella (db, table) rispetto alla transazione tx
// tx != 0: le modifiche di quella transazione; tx == 0 (P1.18, più transazioni scrivono righe diverse della
// tabella): quelle di tutte le transazioni aperte tranne except (chi legge vede le sue)
bool snapshot_build(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out) {
    if (dbi < 0 || dbi >= engine_state_default()->catalog->num_databases || g_nsnaps >= SNAP_MAX) return false;
    Database* d = &engine_state_default()->catalog->databases[dbi];
    TableSchema* ts = catalog_get_table(engine_state_default()->catalog, d->name, table);
    if (!ts) return false;
    memset(out, 0, sizeof(*out));
    out->root = ts->root_page_id;
    int cap = 0, n = 0, ecap = 0;
    SnapRow* m = NULL;              // posizione attuale -> origine (riga confermata o nuova); dead = sostituita
    RidMap mp = { NULL, 0 };
    int tid = ctab_id(d->name, table, false);
    bool fail = false;
    for (int i = 0; tid >= 0 && i < g_nchg && !fail; i++) {
        const TxChange* c = &g_chg[i];
        if (c->ended || c->tid != (uint16_t)tid || (tx ? c->tx != tx : (!c->tx || c->tx == except))) continue;
        if (!c->type) { fail = true; break; }
        if (n + 2 > cap) {
            cap = cap ? cap * 2 : 64;
            SnapRow* nm = sv_realloc(m, sizeof(SnapRow) * (size_t)cap);
            if (!nm) { fail = true; break; }
            m = nm;
        }
        if ((size_t)(n + 2) * 2 > mp.cap && !ridmap_grow(&mp, m, n)) { fail = true; break; }
        size_t slot;
        RID key = c->rid;
        int at = ridmap_find(&mp, m, key, &slot);
        SnapRow origin = { key, c->old, c->ol, false, false };
        if (at >= 0) origin = m[at];
        switch (c->type) {
        case LOG_INSERT:
            if (at >= 0) m[at] = (SnapRow){ key, NULL, 0, true, false };
            else { m[n] = (SnapRow){ key, NULL, 0, true, false }; mp.h[slot] = n++; }
            break;
        case LOG_UPDATE:
            if (at < 0) { m[n] = origin; mp.h[slot] = n++; }        // prima modifica: la versione confermata è la vecchia
            break;
        case LOG_UPDATE_MOVE: {
            if (at >= 0) m[at].dead = true;                        // la vecchia posizione non c'è più
            origin.rid = c->nrid;
            origin.dead = false;
            size_t s2;
            int at2 = ridmap_find(&mp, m, origin.rid, &s2);
            if (at2 >= 0) m[at2] = origin;
            else { m[n] = origin; mp.h[s2] = n++; }
            break;
        }
        case LOG_DELETE:
            if (at >= 0) m[at].dead = true;
            if (!origin.fresh && origin.old) {                     // riga confermata cancellata: torna in fondo
                if (out->nextra + 1 > ecap) {
                    ecap = ecap ? ecap * 2 : 16;
                    uint8_t** ne = sv_realloc(out->extra, sizeof(uint8_t*) * (size_t)ecap);
                    size_t* nl = sv_realloc(out->extra_len, sizeof(size_t) * (size_t)ecap);
                    if (ne) out->extra = ne;
                    if (nl) out->extra_len = nl;
                    if (!ne || !nl) { fail = true; break; }
                }
                out->extra[out->nextra] = (uint8_t*)origin.old;
                out->extra_len[out->nextra++] = origin.ol;
            }
            break;
        }
    }
    free(mp.h);
    if (fail) { free(m); return false; }
    {   // via le voci sostituite
        int k = 0;
        for (int i = 0; i < n; i++) if (!m[i].dead) m[k++] = m[i];
        n = k;
    }
    if (n) qsort(m, (size_t)n, sizeof(SnapRow), snaprow_cmp);
    out->hide = sv_malloc(sizeof(RID) * (size_t)(n + 1));
    out->repl_rid = sv_malloc(sizeof(RID) * (size_t)(n + 1));
    out->repl = sv_malloc(sizeof(uint8_t*) * (size_t)(n + 1));
    out->repl_len = sv_malloc(sizeof(size_t) * (size_t)(n + 1));
    if (!out->hide || !out->repl_rid || !out->repl || !out->repl_len) { free(m); return false; }
    for (int k = 0; k < n; k++) {
        if (m[k].fresh) out->hide[out->nhide++] = m[k].rid;
        else if (m[k].old) {
            out->repl_rid[out->nrepl] = m[k].rid;
            out->repl[out->nrepl] = (uint8_t*)m[k].old;
            out->repl_len[out->nrepl++] = m[k].ol;
        }
    }
    free(m);
    return true;
}

// SELECT ... FOR UPDATE / FOR SHARE / LOCK IN SHARE MODE: aspetta come in MySQL (niente versione confermata)
// FOR SHARE / LOCK IN SHARE MODE (letture con lock condiviso); il resto delle letture con lock è FOR UPDATE
bool share_read(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")) return true;
        if (tl->tokens[i + 1].type == TOK_IN && t->text && !strcasecmp(t->text, "LOCK")) return true;
    }
    return false;
}

bool skip_locked_tokens(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++)
        if (tl->tokens[i].text && name_eq(tl->tokens[i].text, "SKIP") && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "LOCKED"))
            return true;
    return false;
}

bool locking_read(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && (tl->tokens[i + 1].type == TOK_UPDATE ||
                                   (tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")))) return true;
        if (tl->tokens[i + 1].type == TOK_IN && t->text && !strcasecmp(t->text, "LOCK")) return true;
    }
    return false;
}


