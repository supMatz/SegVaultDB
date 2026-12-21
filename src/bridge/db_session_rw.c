/*
SCOPO: vie di lettura e scrittura delle sessioni: letture col lock del motore in lettura (P2.5, P1.17) e corsie di
       scrittura per gli UPDATE in autocommit (P1.23). Diviso da db_api.c (CR-M6, P3.17); stato comune in db_int.h.
*/
#include "db_int.h"

// solo letture (per il registro di controllo): ogni istruzione è una SELECT senza INTO, SHOW o DESCRIBE,
// senza @variabili (assegnazioni), sequenze o funzioni dell'utente (possono scrivere). Deciso dal parser,
// non dalla prima parola: "SELECT f()" con f che scrive e "SELECT … INTO @v" non sono letture
bool db_statement_is_read(const char* sql) {
    if (!g_db.initialized || !sql) return false;
    TokenList* tokens = lexer_tokenize(sql);
    ParseResult* parsed = tokens ? parser_parse(tokens) : NULL;
    bool ok = parsed && parsed->success && parsed->count >= 1;
    for (int i = 0; ok && i < parsed->count; i++) {
        const ASTNode* n = parsed->statements[i];
        if (n->type == NODE_SELECT) ok = n->select_stmt.num_into == 0;
        else ok = n->type == NODE_SHOW || n->type == NODE_DESCRIBE;
    }
    bool called = ok, locked = called && db_rd_lock();
    for (int i = 0; ok && tokens && i < tokens->count; i++) {
        const Token* t = &tokens->tokens[i];
        if (t->type != TOK_IDENTIFIER || !t->text) continue;
        if (t->text[0] == '@') { ok = false; break; }
        if (!strcasecmp(t->text, "NEXTVAL") || !strcasecmp(t->text, "SETVAL") || !strcasecmp(t->text, "NEXT")) { ok = false; break; }
        if (!strcasecmp(t->text, "GET_LOCK") || !strcasecmp(t->text, "RELEASE_LOCK") || !strcasecmp(t->text, "RELEASE_ALL_LOCKS")) { ok = false; break; }   // lock con nome: della sessione
        if (i + 1 < tokens->count && tokens->tokens[i + 1].type == TOK_LPAREN)
            for (int di = 0; ok && di < engine_state_default()->catalog->num_databases; di++) {
                const Database* d = &engine_state_default()->catalog->databases[di];
                for (int ri = 0; ri < d->num_routines && ok; ri++)
                    if (d->routines[ri].is_function && !strcasecmp(d->routines[ri].name, t->text)) ok = false;
            }
    }
    if (called) db_rd_unlock(locked);
    if (parsed) parse_result_free(parsed);
    if (tokens) lexer_free(tokens);
    return ok;
}

// Una SELECT con il lock del motore in lettura, accanto ad altre letture (P2.5 per l'API HTTP, P1.17 per il
// protocollo MySQL). Il database: dbname se c'è, altrimenti sess_db (indice nel catalogo, P1.17: quello della
// sessione MySQL; READ_DB_DEFAULT = quello della sessione predefinita). sink: righe a blocchi (P1.14).
// *refused = la via normale (col lock esclusivo) deve rifare tutto: non è una lettura semplice, una tabella è
// in scrittura in una transazione aperta, o questo thread ha già il lock esclusivo.
// il nucleo, col lock in lettura già preso, su uno statement già analizzato (testo o prepared statement)
static QueryResult* readonly_run(TokenList* tokens, ParseResult* parsed, const char* dbname, int sess_db, const char* user,
                                 int timeout_ms, DbRowSink* sink, bool* refused, double t0, DbSession* sess) {
    QueryResult* r = NULL;
    // database della richiesta, altrimenti quello della sessione (predefinita: non di una sessione attiva)
    int idx = sess_db != READ_DB_DEFAULT ? (sess ? session_db_index(sess) : sess_db) : g_active ? session_db_index(&g_default_session) : engine_state_default()->catalog->current_db;
    if (dbname && dbname[0]) {
        idx = -1;
        for (int i = 0; i < engine_state_default()->catalog->num_databases; i++) if (!strcasecmp(engine_state_default()->catalog->databases[i].name, dbname)) idx = i;
        int sys = catalog_sys_schema(dbname);                // information_schema sempre, mysql/sys solo senza un database vero
        if (sys && (sys == 1 || idx < 0)) idx = CATALOG_DB_SYS(sys);
    }
    // solo una SELECT, in un database esistente, con un utente che esiste; il resto va per la via normale
    bool ok = parsed && parsed->success && parsed->count == 1 && parsed->statements[0]->type == NODE_SELECT &&
              parsed->statements[0]->select_stmt.num_into == 0 && !parsed->statements[0]->discard &&
              parsed->statements[0]->nqual_dbs <= 1 &&
              (!dbname || !dbname[0] || idx >= 0 || catalog_sys_of_index(idx)) && (!user || !user[0] || auth_user_exists(user));
    // @variabili (stato della sessione) e funzioni dell'utente (possono scrivere): via normale
    for (int i = 0; ok && tokens && i < tokens->count; i++) {
        const Token* t = &tokens->tokens[i];
        if (t->type != TOK_IDENTIFIER || !t->text) continue;
        if (t->text[0] == '@') { ok = false; break; }
        if (!strcasecmp(t->text, "NEXTVAL") || !strcasecmp(t->text, "SETVAL") || !strcasecmp(t->text, "NEXT")) { ok = false; break; }   // sequenze
        if (!strcasecmp(t->text, "GET_LOCK") || !strcasecmp(t->text, "RELEASE_LOCK") || !strcasecmp(t->text, "RELEASE_ALL_LOCKS")) { ok = false; break; }   // lock con nome: della sessione
        if (idx >= 0 && i + 1 < tokens->count && tokens->tokens[i + 1].type == TOK_LPAREN) {
            const Database* d = &engine_state_default()->catalog->databases[idx];
            for (int ri = 0; ri < d->num_routines && ok; ri++)
                if (d->routines[ri].is_function && !strcasecmp(d->routines[ri].name, t->text)) ok = false;
        }
    }
    char err[300];
    int infos = 0;                                           // schema di sistema delle tabelle virtuali (1 information_schema)
    if (ok && !parsed->statements[0]->qual_db[0] &&
        (parsed->statements[0]->type == NODE_SELECT || parsed->statements[0]->type == NODE_EXPLAIN)) infos = catalog_sys_of_index(idx);   // USE information_schema
    if (ok && parsed->statements[0]->qual_db[0]) {           // shop.prodotto: il database dello statement
        int q = qual_db_index(parsed->statements[0], idx, err, sizeof(err));
        if (q == QUAL_INFOSCHEMA) infos = 1;
        else if (q < 0) ok = false;                          // l'errore lo dà la via normale
        else idx = q;
    }
    // P1.17: lettura dentro una transazione della sessione (non attiva: la usa solo il thread della sua connessione).
    // READ COMMITTED: vista dell'inizio dello statement; REPEATABLE READ: quella della transazione (presa alla prima
    // lettura); in tutte e due le modifiche della transazione si vedono come sono. SERIALIZABLE, letture con lock,
    // information_schema, una transazione di prima di un riavvio: via normale
    int txiso = -1;
    if (ok && sess && sess->tx_id) {
        txiso = sess->iso_next_p1 > 0 ? sess->iso_next_p1 - 1 : sess->iso_p1 ? sess->iso_p1 - 1 : 1;
        if (txiso >= 3 || infos || sess->gen != g_engine_gen || locking_read(tokens) || !stmt_safe(parsed->statements[0], tokens)) {
            ok = false;
            *refused = true;
        }
    }
    // le tabelle lette non devono essere in scrittura in una transazione aperta (niente letture sporche): altrimenti
    // la via normale (che legge la versione confermata o aspetta). Basta controllare, senza prendere lock S: col
    // motore in lettura nessuna scrittura gira e nessun titolare nuovo compare (si aggiungono solo col motore in
    // esclusiva). Prima lk_try + lk_release_all a ogni lettura: il mutex dei lock metteva in fila i lettori
    // (16 lettori: 1,2 milioni di letture al secondo invece di 2,5)
    LockSet* rls = NULL;
    if (ok) {
        rls = sv_malloc(sizeof(LockSet));
        if (rls) stmt_locks(parsed->statements[0], tokens, rls, idx);   // nomi non qualificati: il database della richiesta
        if (!rls) { ok = false; *refused = true; }
        // P1.17: tabelle in scrittura in transazioni aperte: la versione confermata dalle loro modifiche registrate,
        // qui col motore in lettura (modifiche e titolari non cambiano finché lo si tiene). Prima la via normale: in
        // esclusiva, che aspettava la fine delle letture in corso e fermava quelle nuove. Uno statement in autocommit
        // (nessuna transazione, nessuna modifica registrata) si aspetta come prima
        for (int i = 0; ok && i < rls->n; i++) {
            const LkReq* q = &rls->r[i];
            if (!lk_conflicts(q, 1)) continue;
            // P7: tenuta dall'ALTER TABLE che la sta copiando (X sulla tabella e sui suoi metadati: l'unico titolare):
            // la lettura semplice in autocommit vede la tabella com'era, intatta fino allo scambio. Non cede (l'ALTER
            // tiene g_stmt_rw): lo scambio arriva dopo la sua fine
            if (txiso < 0 && q->db >= 0 && !locking_read(tokens) &&
                executor_alter_copying(engine_state_default()->catalog->databases[q->db].name, q->table + (q->table[0] == '\x1d')))
                continue;
            const void* hs[16];
            int nh = q->mode == LK_S && q->db >= 0 && !locking_read(tokens) ? lk_holders(q->db, q->table, NULL, LK_S, hs, 16) : 0;
            bool snap_ok = nh > 0 && nh <= 16;
            for (int h = 0; snap_ok && h < nh; h++) if (!owner_tx(hs[h])) snap_ok = false;   // statement senza transazione
            if (txiso >= 0) {                                // (dentro una transazione: la vista, con le versioni private)
                if (!snap_ok) { ok = false; *refused = true; }
                continue;
            }
            if (!snap_ok && nh > 0) g_ro_wait_stmt = true;    // (tenuta da uno statement senza transazione: vedi readonly_exec)
            if (snap_ok && g_nsnaps >= SNAP_MAX) snap_ok = false;
            if (snap_ok) snap_ok = sinc_snapshot(nh == 1 ? owner_tx(hs[0]) : 0, 0, q->db, q->table, &g_snaps[g_nsnaps]);   // (incrementale)
            if (snap_ok) g_nsnaps++;
            else { ok = false; *refused = true; }
        }
        if (ok && g_nsnaps) heap_snapshot_set(g_snaps, g_nsnaps);
        else if (g_nsnaps) snapshot_clear();
    }
    // una lettura lunga può cedere il motore agli scrittori fra le pagine delle scansioni della query principale
    // (reader_yield). Niente costa finché non cede: vista, g_stmt_rw e risolutore si prendono alla prima cessione
    bool ry = ok && !infos;
    if (ry) {
        memset(&g_ry, 0, sizeof(g_ry));
        g_ry.on = true;
        g_ry.poison = atomic_load(&g_ry_poison);
        if (txiso >= 0) {                                    // lettura dentro una transazione: vista da subito
            g_ry.view = true;
            g_ry.own = sess->tx_id;
            g_ry.losses = g_chg_losses;
            g_ry.S = g_chg_seq;
            if (txiso == 2) {                                // REPEATABLE READ: la vista della transazione (rr_install)
                if (sess->rr_on && (sess->rr_epoch != atomic_load(&g_unsafe_epoch) || sess->rr_losses != g_chg_losses)) {
                    rv_unregister(sess->rr_S);
                    sess->rr_on = false;
                }
                if (!sess->rr_on && rv_register(g_chg_seq)) {
                    sess->rr_on = true;
                    sess->rr_S = g_chg_seq;
                    sess->rr_epoch = atomic_load(&g_unsafe_epoch);
                    sess->rr_losses = g_chg_losses;
                }
                if (sess->rr_on) { g_ry.S = sess->rr_S; g_ry.sess_reg = true; }
                else { memset(&g_ry, 0, sizeof(g_ry)); ok = ry = false; *refused = true; }   // (troppe viste: via normale)
            }
            if (g_ry.view) heap_set_snapshot_resolver(rv_resolve);
        }
        if (ry) heap_set_page_hook(reader_yield);
    }
    if (ok) {
        const char* dn = idx >= 0 ? engine_state_default()->catalog->databases[idx].name : "";
        if (infos) {
            executor_set_infoschema(infos);
            sv_strlcpy(g_see_user, sizeof(g_see_user), user ? user : "");
            executor_set_db_filter(user && user[0] ? see_db_of_session : NULL);
        }
        if (!infos && user && user[0] && !auth_check(user, parsed->statements[0], dn, err, sizeof(err))) r = result_error(err);
        else if (user && user[0] && !auth_count_stmt(user, false, err, sizeof(err))) r = result_error(err);   // (P4.29)
        else {
            catalog_set_thread_db(idx);
            sv_scan_set_deadline(timeout_ms > 0 ? t0 + timeout_ms : 0);
            ExecCtx ctx = g_db.exec_ctx;              // copia: nessuna transazione, niente stato condiviso
            ctx.tx_id = 0;
            ctx.user = user && user[0] ? user : NULL;  // permessi di chi legge (non della sessione attiva)
            ctx.priv_off = 0;
            ctx.auth_hook = NULL;
            ctx.tx_hook = NULL; ctx.dyn_hook = NULL;
            ExecRowSink es;                           // righe a blocchi verso chi le ha chieste (P1.14)
            if (sink) { es.ud = sink->ud; es.begin = sink->begin; es.rows = sink->rows; executor_set_stream_sink(&es); }
            r = executor_run(&ctx, parsed->statements[0]);
            if (sink) executor_set_stream_sink(NULL);
            bool late = timeout_ms > 0 && get_time_ms() > t0 + timeout_ms && (!r || !r->success);
            sv_scan_set_deadline(0);
            catalog_set_thread_db(-2);
            executor_set_infoschema(0);
            executor_set_db_filter(NULL);
            g_see_user[0] = '\0';
            if (late || !r) {
                if (r) db_result_free(r);
                r = result_error(late ? "Query cancelled: time limit reached" : "Out of memory");
            }
        }
        if (r) r->exec_time_ms = get_time_ms() - t0;
    } else *refused = true;
    if (ry && g_ry.failed && r && r->success) {          // (l'errore di solito lo dà già la scansione fermata)
        db_result_free(r);
        r = result_error(RY_FAIL_MSG);
    }
    if (ry) ry_end();                                    // (prima di snapshot_clear: libera le versioni private)
    if (g_nsnaps) snapshot_clear();
    free(rls);
    return r;
}

static QueryResult* readonly_exec(const char* sql, const char* dbname, int sess_db, const char* user, int timeout_ms,
                                  DbRowSink* sink, bool* refused, DbSession* sess) {
    *refused = false;
    if (!g_db.initialized || !sql) { *refused = true; return NULL; }
    double t0 = get_time_ms();
    // un thread che ha già il lock (esclusivo o in lettura) non lo riprende: la via normale
    if (g_lock_depth || g_rd_depth) { *refused = true; return NULL; }
    TokenList* tokens = lexer_tokenize(sql);
    ParseResult* parsed = tokens ? parser_parse(tokens) : NULL;
    QueryResult* r = NULL;
    // P3.15: una tabella letta è tenuta da uno statement senza transazione (di solito un INSERT in autocommit che aspetta
    // l'fsync del suo COMMIT fuori dal motore): si aspetta fuori dal motore che i lock cambino e si riprova la lettura
    // parallela, fino a 200 ms. Prima si passava subito alla via normale: motore in esclusiva e lock S sulla tabella, che
    // fermava gli INSERT seguenti; con 8 INSERT e 12 SELECT sulla stessa tabella, 374 INSERT in 10 s invece di 35 000
    for (double until = t0 + 200;;) {
        unsigned long long seq = lk_seq();
        g_ro_wait_stmt = false;
        db_rd_lock();
        r = readonly_run(tokens, parsed, dbname, sess_db, user, timeout_ms, sink, refused, t0, sess);
        db_rd_unlock(true);
        bool again = *refused && g_ro_wait_stmt && !r && get_time_ms() < until && (timeout_ms <= 0 || get_time_ms() < t0 + timeout_ms);
        g_ro_wait_stmt = false;
        if (!again) break;
        *refused = false;
        lk_wait_change(seq, 5);
    }
    if (parsed) parse_result_free(parsed);
    if (tokens) lexer_free(tokens);
    return r;
}

QueryResult* db_execute_readonly(const char* sql, const char* dbname, const char* user, int timeout_ms, bool* refused) {
    return readonly_exec(sql, dbname, READ_DB_DEFAULT, user, timeout_ms, NULL, refused, NULL);
}

// P1.17: una SELECT di una sessione (protocollo MySQL) senza entrare nel motore in esclusiva, accanto alle
// letture delle altre connessioni. Solo fuori da una transazione (una transazione aperta legge le sue modifiche
// e, in REPEATABLE READ, tiene i suoi lock: via normale). LAST_INSERT_ID() / FOUND_ROWS() / ROW_COUNT() sono
// quelli della sessione, e FOUND_ROWS() dopo la SELECT cambia come nella via normale. La sessione non deve essere
// attiva (db_session_enter): la usa solo il thread della sua connessione.
QueryResult* db_session_read(DbSession* s, const char* sql, const char* user, int timeout_ms, DbRowSink* sink, bool* refused) {
    if (!s) {
        *refused = true;
        return NULL;
    }
    ExecSessionState saved;
    executor_session_state(&saved);
    executor_set_session_state(&s->ex);
    QueryResult* r = readonly_exec(sql, NULL, s->cur_db, user, timeout_ms, sink, refused, s);
    if (!*refused) executor_session_state(&s->ex);
    executor_set_session_state(&saved);
    return r;
}

// P1.23: corsia di scrittura. Un UPDATE di una riga in autocommit di una sessione non attiva gira accanto agli UPDATE
// delle altre connessioni su altre tabelle, senza il motore in esclusiva:
//  - dagli scrittori esclusivi (DDL, transazioni, manutenzione) lo separa g_writer_mx, preso in lettura;
//  - dalle letture parallele la fase D (phase_d_try: nessuna lettura in corso; le nuove aspettano l'uscita);
//  - dagli statement della via normale e dai lettori il lock IX della tabella (lk_try, senza attesa); dalle altre
//    corsie sulla stessa tabella una striscia di mutex, solo durante lo statement.
// Tutto si prova senza aspettare: qualunque condizione manchi (tabella con chiavi esterne, alberi su disco, colonne
// generate, trigger, log binario, archivio del log, transazioni aperte, manutenzione dovuta, una riga che non sta
// nel suo posto: g_lane_bail) e lo statement va per la via normale, prima di aver scritto qualcosa. Le voci del log
// hanno tx 0 come quelle di un autocommit; l'fsync (synchronous FULL / NORMAL) è quello di gruppo, fuori da tutto
// tranne il lock della tabella: chi legge non vede la riga prima che sia su disco
// Corsie che stanno eseguendo lo statement: le loro voci arrivano tra poco nel buffer del log. Prima della write()
// una corsia aspetta un attimo (al più LANE_DELAY_SPINS pause della CPU, come commit_delay di PostgreSQL) che le altre
// finiscano, così una sola write() porta le voci di tutte: su btrfs le write() sullo stesso file vanno in fila e
// sono il costo che limita le corsie. L'attesa finisce appena nessuna corsia è più in esecuzione; i risultati sono
// piatti tra 500 e 20000 pause. Conta solo chi tiene la striscia: contando anche chi aspetta in fila (P1.25), sulla
// stessa tabella c'era sempre qualcuno e ogni corsia aspettava tutte le pause (writers_4 da 1,2x a 2,1x writers_1)
static _Atomic int g_lanes_busy;
#ifndef LANE_DELAY_SPINS
#define LANE_DELAY_SPINS 2000
#endif
// Stessa tabella: le corsie prendono IX (in conflitto con S e X, non con IX), quindi due corsie sulla stessa tabella
// non si escludono dal lock e i lettori aspettano comunque l'fsync. L'esecuzione di due corsie sulla stessa tabella
// va in fila su una striscia di mutex (per tabella), tenuta solo durante lo statement: l'fsync di gruppo di una
// corsia si sovrappone allo statement della successiva. Prima X fino a fsync fatto: la seconda corsia ripiegava sulla
// via esclusiva, che aspettava tenendo tutto (writers_4 da 1,6x a 0,95x SQLite)
#define LANE_STRIPES 64
static SvMutex g_lane_mx[LANE_STRIPES];
void lane_mx_init(void) { for (int i = 0; i < LANE_STRIPES; i++) sv_mx_init(&g_lane_mx[i]); }
static SvMutex* lane_stripe(int db, const char* lower_table) {
    uint32_t h = 2166136261u ^ (uint32_t)(db + 1);
    for (const char* p = lower_table; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    return &g_lane_mx[h % LANE_STRIPES];
}
static bool lane_table_ok(const Catalog* c, const Database* d, const TableSchema* ts) {
    if (!ts || ts->ntrees) return false;                 // alberi su disco: trees_on_write li adotta (motore in esclusiva)
    for (int i = 0; i < ts->num_columns; i++) if (ts->columns[i].flags & (COLF_GENERATED | COLF_ON_UPDATE_NOW)) return false;
    for (int i = 0; i < ts->num_indexes; i++) if (ts->indexes[i].fulltext) return false;
    for (int i = 0; i < ts->num_constraints; i++) if (ts->constraints[i].kind == CONS_FOREIGN) return false;
    (void)c;
    for (int t = 0; t < d->num_tables; t++) {             // chiavi esterne verso questa tabella (ON UPDATE CASCADE, controlli)
        const TableSchema* o = d->tables[t];
        for (int i = 0; o && o != ts && i < o->num_constraints; i++)
            if (o->constraints[i].kind == CONS_FOREIGN && !strcasecmp(o->constraints[i].ref_table, ts->name)) return false;
    }
    return true;
}

QueryResult* db_session_write(DbSession* s, const char* sql, const char* user, bool* refused) {
    *refused = true;
    if (!s || !sql || !g_db.initialized || g_lock_depth || g_rd_depth || s->tx_id) return NULL;
    double t0 = get_time_ms();
    TokenList* tokens = lexer_tokenize(sql);
    ParseResult* parsed = tokens ? parser_parse(tokens) : NULL;
    ASTNode* st = parsed && parsed->success && parsed->count == 1 ? parsed->statements[0] : NULL;
    bool ok = st && st->type == NODE_UPDATE && !st->update_stmt.multi_from && !st->update_stmt.order_limit && !st->nret &&
              st->nqual_dbs <= 1 && st->update_stmt.table_name[0];
    for (int i = 0; ok && i < tokens->count; i++) {      // sottoquery (altre tabelle lette), @variabili, sequenze, lock con nome
        const Token* t = &tokens->tokens[i];
        if (t->type == TOK_SELECT) ok = false;
        else if (t->type == TOK_IDENTIFIER && t->text &&
                 (t->text[0] == '@' || !strcasecmp(t->text, "NEXTVAL") || !strcasecmp(t->text, "SETVAL") || !strcasecmp(t->text, "NEXT") ||
                  !strcasecmp(t->text, "GET_LOCK") || !strcasecmp(t->text, "RELEASE_LOCK") || !strcasecmp(t->text, "RELEASE_ALL_LOCKS"))) ok = false;
    }
    if (!ok || (user && user[0] && !auth_user_exists(user))) goto out;
    // si aspetta lo scrittore esclusivo invece di rinunciare (rinunciare manda lo statement alla via normale, che prende
    // g_writer_mx in esclusiva e fa rinunciare le altre corsie: a cascata tutte). Qui il thread non tiene niente
    sv_rw_rd(&g_writer_mx);
    if (!phase_d_try()) { sv_rw_rdunlock(&g_writer_mx); goto out; }
    QueryResult* r = NULL;
    bool locked = false;
    Catalog* cat = engine_state_default()->catalog;
    int idx = s != g_active && s->gen == g_engine_gen ? session_db_index(s) : -1;
    char err[300];
    if (idx >= 0 && st->qual_db[0]) idx = qual_db_index(st, idx, err, sizeof(err));
    const Database* d = idx >= 0 ? &cat->databases[idx] : NULL;
    ok = d && !catalog_get_view(cat, d->name, st->update_stmt.table_name) &&
         lane_table_ok(cat, d, catalog_get_table(cat, d->name, st->update_stmt.table_name)) && stmt_safe(st, tokens) &&
         g_open_tx == 0 && atomic_load(&g_ry_live) == 0 && g_npf == 0 && !bl_collecting() && !wal_archive_dir() && !io_failed() &&
         g_sync_mode >= 0 && !checkpoint_due() && (!user || !user[0] || auth_check(user, st, d->name, err, sizeof(err)));
    if (ok && user && user[0] && auth_stmt_limited(user)) ok = false;   // MAX_QUERIES / MAX_UPDATES (P4.29): li conta la via normale
    for (int i = 0; ok && i + 1 < tokens->count; i++)    // funzioni dell'utente (possono scrivere altrove)
        if (tokens->tokens[i].type == TOK_IDENTIFIER && tokens->tokens[i].text && tokens->tokens[i + 1].type == TOK_LPAREN)
            for (int ri = 0; ri < d->num_routines && ok; ri++)
                if (d->routines[ri].is_function && !strcasecmp(d->routines[ri].name, tokens->tokens[i].text)) ok = false;
    LkReq req[3];
    if (ok) {
        const char* tn = st->update_stmt.table_name;
        size_t l = strlen(tn);
        if (l >= sizeof(req[0].table) - 1) l = sizeof(req[0].table) - 2;
        req[0].db = idx;
        for (size_t i = 0; i < l; i++) req[0].table[i] = (char)tolower((unsigned char)tn[i]);
        req[0].table[l] = '\0';
        req[0].mode = LK_IX;
        req[1] = (LkReq){ .db = -1, .table = "*", .mode = LK_IS };
        req[2].db = idx;                                  // i metadati della tabella (come stmt_locks: ls_add_mdl)
        snprintf(req[2].table, sizeof(req[2].table), "\x1d%.192s", req[0].table);
        req[2].mode = LK_IS;
        ok = locked = lk_try(s, req, 3);
    }
    ExecSessionState saved;
    if (ok) {
        executor_session_state(&saved);
        executor_set_session_state(&s->ex);
        catalog_set_thread_db(idx);
        ExecCtx ctx = g_db.exec_ctx;                      // copia: nessuna transazione, niente stato condiviso
        ctx.tx_id = 0;
        ctx.stmt_tx = 0;
        ctx.user = user && user[0] ? user : NULL;
        ctx.priv_off = 0;
        ctx.auth_hook = NULL;
        ctx.tx_hook = NULL; ctx.dyn_hook = NULL;
        g_lane = true;
        g_lane_bail = false;
        SvMutex* smx = lane_stripe(idx, req[0].table);
        sv_mx_lock(smx);
        atomic_fetch_add_explicit(&g_lanes_busy, 1, memory_order_relaxed);   // (dopo la striscia: P1.25)
        r = executor_run(&ctx, st);
        atomic_fetch_sub_explicit(&g_lanes_busy, 1, memory_order_release);
        sv_mx_unlock(smx);
        g_lane = false;
        catalog_set_thread_db(-2);
        if (g_lane_bail) {                                // niente scritto: la via normale
            if (r) db_result_free(r);
            r = NULL;
            executor_set_session_state(&saved);
            ok = false;
        }
    }
    if (!ok) {
        if (locked) lk_release(s, req, 3);
        phase_d_exit();
        sv_rw_rdunlock(&g_writer_mx);
        goto out;
    }
    // le voci nel file con la tabella ancora presa, poi fuori dalla corsia l'fsync di gruppo
    int64_t fpos = -1;
    bool wrote = r && r->success && g_sync_mode >= 1;
    for (int i = 0; wrote && i < LANE_DELAY_SPINS && atomic_load_explicit(&g_lanes_busy, memory_order_acquire); i++) sv_cpu_relax();
    if (wrote && wal_write_buffer_at(g_db.wal, &fpos) != SV_OK) wrote = false, fpos = -1;
    phase_d_exit();
    sv_rw_rdunlock(&g_writer_mx);
    double now = get_time_ms();
    if (fpos >= 0 && (g_sync_mode == 2 || now - g_last_sync >= SYNC_NORMAL_MS)) {
        uint64_t ep = gc_note_written(fpos);
        if (gc_wait(fpos, ep, gc_fsync_fd)) {
            wal_note_synced(g_db.wal, fpos);
            g_last_sync = now;
        } else {
            g_db.wal->failed = true;
            wrote = false;
        }
    }
    if (!r) r = result_error("Out of memory");
    else if (r->success && (io_failed() || (g_sync_mode >= 1 && !wrote))) {
        db_result_free(r);
        r = result_error(io_failed() ? io_failed_msg() : "I/O error writing the log");
    }
    lk_release(s, req, 3);
    r->exec_time_ms = get_time_ms() - t0;
    executor_session_state(&s->ex);
    executor_set_session_state(&saved);
    *refused = false;
    if (parsed) parse_result_free(parsed);
    if (tokens) lexer_free(tokens);
    return r;
out:
    if (parsed) parse_result_free(parsed);
    if (tokens) lexer_free(tokens);
    return NULL;
}

// P1.17: un prepared statement (COM_STMT_EXECUTE) come db_session_read, riusando l'albero già analizzato coi
// valori dei '?' (P2.2): l'albero è della connessione, che lo usa da un solo thread. Albero da rifare (lo schema è
// cambiato), statement non adatto, un '?' rianalizzato dal testo: *refused, e la via normale (db_prepared_exec)
QueryResult* db_session_read_prepared(DbSession* s, DbPrepared* p, const char* const* lits, int n, const char* user,
                                      int timeout_ms, DbRowSink* sink, bool* refused) {
    *refused = true;
    if (!s || !p || p->broken || !g_db.initialized || g_lock_depth || g_rd_depth) return NULL;
    double t0 = get_time_ms();
    db_rd_lock();
    QueryResult* r = NULL;
    // schema cambiato: si rianalizza qui (il parser non tocca lo stato condiviso), come db_prepared_exec
    if (p->gen != g_schema_gen || p->engine_gen != g_engine_gen) { if (!prep_parse(p)) p->broken = true; }
    bool fresh = !p->broken && p->parsed && n == p->nparams;
    for (int i = 0; fresh && i < p->nnodes; i++) {
        int k = p->nodes[i]->param;
        if (k < 1 || k > n || !prep_bind(p->nodes[i], lits[k - 1])) fresh = false;
    }
    if (fresh) {
        ExecSessionState saved;
        executor_session_state(&saved);
        executor_set_session_state(&s->ex);
        *refused = false;
        r = readonly_run(p->tokens, p->parsed, NULL, s->cur_db, user, timeout_ms, sink, refused, t0, s);
        if (r && !r->success && strstr(r->error, "placeholders work only in prepared statements")) {   // via normale
            db_result_free(r);
            r = NULL;
            *refused = true;
        }
        if (!*refused) {
            executor_session_state(&s->ex);
            __atomic_add_fetch(&g_prep_runs, 1, __ATOMIC_RELAXED);
        }
        executor_set_session_state(&saved);
    }
    db_rd_unlock(true);
    return r;
}
