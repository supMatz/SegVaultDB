/* 
SCOPO: Implementazione del bridge GUI <-> DB engine.
       Mantiene lo stato globale del DB (catalog, buffer pool,
       WAL, transaction manager) e li espone alla GUI
       tramite l'API definita in db_api.h.
*/
#include "db_int.h"

SvRwLock g_db_rw;
// P1.17 fase 2: chi prende il motore in esclusiva (scrittori, via normale) prima prende g_writer_mx e lo tiene anche
// quando cede il motore ai lettori nei punti sicuri di uno statement (engine_yield): durante la cessione entrano
// solo le letture in parallelo, mai un altro scrittore (le sessioni sono scambiate in globali)
SvRwLock g_writer_mx;
atomic_int g_rd_waiting;           // lettori fermi davanti al lock del motore
static atomic_ullong g_writer_yields;     // cessioni fatte (diagnostica, test)
_Thread_local int g_lock_depth;
// db_session_enter_hold: il motore resta preso fino a db_session_leave_release (una query di scrittura del server in
// un ingresso solo, invece di uno per chiamata dell'API: ognuno aspettava la fine delle letture in corso). Gli
// statement dentro girano a profondità 2 ma contano come primo livello: attese dei lock e fsync di gruppo escono
_Thread_local int g_hold;
// P1.17 fase 2, passo B: una lettura lunga (scansione di una tabella, via parallela) cede il motore agli scrittori fra
// una pagina e l'altra e poi riprende leggendo la versione del suo inizio. Durante la cessione tiene g_stmt_rw in
// lettura: gli statement che cambiano altro che righe registrate (DDL, VACUUM, CALL, ...: tutto ciò che non è
// dichiarato sicuro) lo prendono in esclusiva prima di cominciare, cioè aspettano la fine di quelle letture. Le
// righe (INSERT / UPDATE / DELETE / COMMIT / ROLLBACK) no: ogni loro modifica è registrata (g_chg), e le modifiche
// finite si conservano finché c'è una lettura che può cedere (g_ry_live)
SvRwLock g_stmt_rw;
atomic_int g_ry_live;              // letture in corso che possono cedere
atomic_int g_wr_waiting;           // scrittori fermi sul lock del motore (le letture lunghe cedono)
static _Thread_local bool g_ro_wait_stmt;   // lettura parallela rifiutata per uno statement senza transazione (readonly_exec)
atomic_ullong g_reader_yields;     // cessioni delle letture (diagnostica, test)
atomic_uint g_ry_poison;           // uno statement non sicuro è passato senza aspettarle: falliscono
atomic_int g_stmt_waiting;         // uno statement non sicuro aspetta g_stmt_rw: nessuna lettura nuova lo prende
_Thread_local bool g_holds_stmt;   // questo thread ha g_stmt_rw in esclusiva (fino all'uscita dal motore)
_Thread_local int g_lock_safe;     // > 0: chi prende il motore fa solo cose sicure (o le controlla dopo)
// statement non sicuri (DDL, VACUUM, ...) eseguiti mentre c'erano viste di lettura vive: una vista REPEATABLE READ
// (che non tiene g_stmt_rw fra uno statement e l'altro) si rinnova invece di leggere strutture cambiate sotto di lei.
// Contati dopo l'esecuzione (uno statement fermato da un lock non ha cambiato niente)
atomic_uint g_unsafe_epoch;
void wr_acquire_db(void) {
    atomic_fetch_add(&g_wr_waiting, 1);
    sv_rw_wr(&g_db_rw);
    atomic_fetch_sub(&g_wr_waiting, 1);
}
bool chg_hook(uint64_t tx, const char* db, const char* table, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol);
static void on_chain_abandoned(uint32_t first, uint32_t total);
bool page_guard(uint32_t pid);
static void on_table_dropped(uint32_t root);
static void pf_stmt_end(void);
static void pf_process(void);
void pf_ddl_saved(int how);
static void on_trees_dropped(void);
long long named_lock_hook(int op, const char* name);
const void* lock_owner(void);
void wait_outside_engine(unsigned long long seq, double deadline);
bool log_durable(uint64_t* epoch_out);
uint64_t chg_seq_now(void);
uint64_t tx_now(void);
int cat_save(void);
static void tails_from_catalog(void);
static void engine_yield(void);
// P4.4: ogni riga scritta dall'executor (anche trigger e cascate) va nel buffer binlog della sessione attiva
BlTx* g_bl_tx;
static void bl_row_hook(const char* db, const TableSchema* ts, uint8_t type, const Tuple* newt, const Tuple* oldt) {
    if (bl_enabled()) bl_row(&g_bl_tx, db, ts, type, newt, oldt);
}
static SvMutex g_phase_mx;
static SvCond  g_phase_cv;
static void db_mutex_init(void) {
    sv_rw_init(&g_db_rw);
    sv_rw_init(&g_writer_mx);
    sv_rw_init(&g_stmt_rw);
    sv_mx_init(&g_phase_mx);
    sv_cond_init(&g_phase_cv);
    lk_init();
    executor_set_change_hook(chg_hook);
    executor_set_row_hook(bl_row_hook);
    heap_set_abandon_hook(on_chain_abandoned);     // spazio liberato subito (P1.5)
    heap_set_page_guard(page_guard);               // P1.18: niente spazio nelle pagine con modifiche aperte altrui
    executor_set_drop_hook(on_table_dropped);
    executor_set_tree_hook(on_trees_dropped);
    executor_set_named_lock_hook(named_lock_hook);
    executor_set_tx_source(chg_seq_now, tx_now);
    executor_set_yield_hook(engine_yield);
}
void db_lock(void) {
    if (g_lock_depth == 0) {
        sv_rw_wr(&g_writer_mx);
        if (!g_lock_safe) {                             // (non sicuro: dopo le letture sospese)
            atomic_fetch_add(&g_stmt_waiting, 1);
            sv_rw_wr(&g_stmt_rw);
            atomic_fetch_sub(&g_stmt_waiting, 1);
            g_holds_stmt = true;
        }
        wr_acquire_db();
        g_lock_depth = 1;
        return;
    }
    g_lock_depth++;
    if (!g_lock_safe && !g_holds_stmt) stmt_gate();     // dentro un ingresso sicuro (sessione tenuta): ora si aspetta
}
void db_unlock(void) {
    if (--g_lock_depth == 0) {
        sv_rw_wrunlock(&g_db_rw);
        if (g_holds_stmt) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
        sv_rw_wrunlock(&g_writer_mx);
    }
}
// ingresso di chi fa solo cose sicure per le letture sospese, o le controlla statement per statement (db_execute_impl)
// le chiamate dell'API (la sessione predefinita: l'editor della GUI) aspettano che esca la sessione attiva di un altro
// thread: una sessione entrata senza tenere il motore (l'endpoint SQL via HTTP: db_session_enter, più istruzioni,
// db_session_leave) lascia il motore libero fra un'istruzione e l'altra, e prima una query della GUI girava lì con lo
// stato della richiesta (il suo database, il suo utente, la sua transazione). Le funzioni delle sessioni usano DB_LOCK_RAW
void db_lock_api(void);
// lock del motore in lettura su questo thread (letture in parallelo). Il lock dà la precedenza agli scrittori e
// non è rientrante: un thread che lo ha già non lo riprende (con uno scrittore in coda resterebbe fermo per
// sempre: le colonne del risultato MySQL chiedono i flag delle colonne mentre la lettura è in corso)
static _Thread_local int g_rd_depth;
static void phase_r_enter(void);
static void phase_r_exit(void);
static bool db_rd_lock(void) {
    if (g_lock_depth || g_rd_depth++) return false;      // già dentro (esclusivo o in lettura)
    atomic_fetch_add(&g_rd_waiting, 1);
    sv_rw_rd(&g_db_rw);
    atomic_fetch_sub(&g_rd_waiting, 1);
    phase_r_enter();
    return true;
}
static void db_rd_unlock(bool taken) {
    if (g_lock_depth) return;
    if (--g_rd_depth == 0 && taken) { phase_r_exit(); sv_rw_rdunlock(&g_db_rw); }
}

// P1.23: lock di fase fra le letture e le corsie di scrittura (db_session_write). Le corsie tengono g_writer_mx in
// lettura (nessuno scrittore esclusivo entra) e scrivono insieme, ognuna sulla sua tabella; le letture tengono g_db_rw
// in lettura. I due gruppi non si mescolano: una lettura non deve vedere una pagina a metà di una modifica in loco.
// Una sola parola: R letture dentro, W letture in attesa, D corsie dentro (21 bit ciascuno). Una lettura entra se
// non ci sono corsie (altrimenti aspetta: le corsie sono brevi, uno statement su una riga); una corsia entra solo se
// non ci sono letture né dentro né in attesa, quindi un flusso di scritture non affama le letture
#define PH_R  ((uint64_t)1)
#define PH_W  ((uint64_t)1 << 21)
#define PH_D  ((uint64_t)1 << 42)
#define PH_MASK ((uint64_t)0x1FFFFF)
#define PH_NR(v) ((v) & PH_MASK)
#define PH_NW(v) (((v) >> 21) & PH_MASK)
#define PH_ND(v) (((v) >> 42) & PH_MASK)
static _Atomic uint64_t g_phase;
static void phase_r_enter(void) {
    uint64_t v = atomic_load(&g_phase);
    while (!PH_ND(v))
        if (atomic_compare_exchange_weak(&g_phase, &v, v + PH_R)) return;
    sv_mx_lock(&g_phase_mx);
    v = atomic_fetch_add(&g_phase, PH_W) + PH_W;
    for (;;) {
        if (PH_ND(v)) { sv_cond_wait(&g_phase_cv, &g_phase_mx); v = atomic_load(&g_phase); continue; }
        if (atomic_compare_exchange_weak(&g_phase, &v, v + PH_R - PH_W)) break;
    }
    sv_mx_unlock(&g_phase_mx);
}
static void phase_r_exit(void) { atomic_fetch_sub(&g_phase, PH_R); }
static bool phase_d_try(void) {
    uint64_t v = atomic_load(&g_phase);
    while (!PH_NR(v) && !PH_NW(v))
        if (atomic_compare_exchange_weak(&g_phase, &v, v + PH_D)) return true;
    return false;
}
// l'ultima corsia che esce sveglia le letture in attesa: il mutex fra il controllo di D e l'attesa (lettura) e fra
// il calo di D e la sveglia (corsia) impedisce che una sveglia vada persa
static void phase_d_exit(void) {
    uint64_t v = atomic_fetch_sub(&g_phase, PH_D) - PH_D;
    if (!PH_ND(v) && PH_NW(v)) {
        sv_mx_lock(&g_phase_mx);
        sv_cond_broadcast(&g_phase_cv);
        sv_mx_unlock(&g_phase_mx);
    }
}

// P1.17 fase 2, passo A: uno statement di scrittura lungo cede il motore alle letture in attesa nei punti sicuri
// (fra una riga e l'altra delle sue modifiche, nelle sue scansioni: nessun altro lock interno tenuto, strutture
// coerenti). Le letture vedono la versione confermata (le modifiche della sua transazione sono già registrate) e
// finiscono prima che lo scrittore riprenda (deve riavere il motore in esclusiva). g_writer_mx resta suo: nessun altro
// scrittore entra. Prima un UPDATE di un milione di righe fermava ogni lettura per tutta la sua durata
static _Thread_local int g_yield_ok;      // > 0: statement DML al primo livello (db_execute_impl)
static void engine_yield(void) {
    if (g_yield_ok <= 0 || g_lock_depth != TOP_DEPTH || !atomic_load_explicit(&g_rd_waiting, memory_order_relaxed)) return;
    sv_rw_wrunlock(&g_db_rw);
    double t0 = sv_get_time_ms();
    while (atomic_load(&g_rd_waiting) > 0 && sv_get_time_ms() - t0 < 2.0) {   // (che entrino)
#ifdef _WIN32
        sv_sleep_ms(0);
#else
        sched_yield();
#endif
    }
    wr_acquire_db();
    atomic_fetch_add_explicit(&g_writer_yields, 1, memory_order_relaxed);
}
unsigned long long db_writer_yields(void) { return atomic_load(&g_writer_yields); }
unsigned long long db_reader_yields(void) { return atomic_load(&g_reader_yields); }

// lo statement di questo thread non è sicuro per le letture sospese: le aspetta, fuori dal motore (g_writer_mx resta
// preso: nessun altro scrittore entra; le letture vedono lo stato di prima, niente è ancora cambiato). Solo al primo
// livello; più in profondità (non dovrebbe succedere: gli statement non sicuri passano tutti da qui prima) le
// letture sospese falliscono invece di leggere strutture cambiate
void stmt_gate(void) {
    if (g_holds_stmt || !g_lock_depth) return;
    if (sv_rw_trywr(&g_stmt_rw)) { g_holds_stmt = true; return; }
    if (g_lock_depth != TOP_DEPTH) { atomic_fetch_add(&g_ry_poison, 1); return; }
    sv_rw_wrunlock(&g_db_rw);
    atomic_fetch_add(&g_stmt_waiting, 1);
    sv_rw_wr(&g_stmt_rw);
    atomic_fetch_sub(&g_stmt_waiting, 1);
    g_holds_stmt = true;
    wr_acquire_db();
}

char g_init_error[400];
const char* db_init_error(void) { return g_init_error; }

// ── Forward declarations ─────────────────────────────────────────
QueryResult* result_error(const char* msg);
void free_list_load(void);
int g_open_tx;                     // transazioni aperte, di tutte le sessioni (con il lock del motore)
QueryResult* result_ok(int rows_affected);

// ── Stato globale del DB engine ──────────────────────────────────

DbEngine g_db = {0};

// salvataggio del catalogo con l'ultima pagina nota di ogni tabella (P1.15: heap_tail_of; 0 = ignota)
int cat_save(void) {
    Catalog* c = engine_state_default()->catalog;
    for (int d = 0; c && g_db.bp && d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++) {
            TableSchema* ts = c->databases[d].tables[t];
            uint32_t tail = ts->root_page_id ? heap_tail_of(g_db.bp, ts->root_page_id) : 0;
            ts->tail_page = tail;
            ts->tail_root = tail ? ts->root_page_id : 0;
        }
    return catalog_save(c, g_db.cat_path);
}

// dopo il caricamento: le code salvate (solo quelle della radice attuale della tabella) come suggerimenti
static void tails_from_catalog(void) {
    heap_tail_reset();
    Catalog* c = engine_state_default()->catalog;
    for (int d = 0; c && d < c->num_databases; d++)
        for (int t = 0; t < c->databases[d].num_tables; t++) {
            const TableSchema* ts = c->databases[d].tables[t];
            if (ts->tail_page && ts->root_page_id && ts->tail_root == ts->root_page_id)
                heap_tail_hint(g_db.bp, ts->root_page_id, ts->tail_page);
        }
}


// ── Helpers ──────────────────────────────────────────────────────

static QueryResult* make_result(void) {
    return SV_ALLOC(QueryResult);
}

double get_time_ms(void) { return sv_get_time_ms(); }

// ── API principale ───────────────────────────────────────────────

// regola del WAL + doppia scrittura: prima di scrivere pagine modificate nel file dei dati, le loro immagini nel
// log e il log su disco (un fsync per gruppo). Una scrittura interrotta a metà di una pagina (CRC sbagliato al
// riavvio) si ripara dall'immagine
static bool wal_before_page_write(void* w, Page* const* pages, int n) {
    for (int i = 0; i < n; i++) if (wal_log_page_image((WAL*)w, pages[i]) != SV_OK) return false;
    return wal_flush((WAL*)w) == SV_OK;
}
static void wal_on_link(void* w, uint32_t prev, uint32_t page) {
    int64_t lsn;
    if (wal_write_at((WAL*)w, LOG_LINK, 0, page, (SVRID){ page, 0 }, (const uint8_t*)&prev, 4, NULL, 0, &lsn) != SV_OK) return;
    bp_note_lsn(g_db.bp, page, lsn);
    if (prev) bp_note_lsn(g_db.bp, prev, lsn);
}

// ── errore di I/O: il motore si ferma ───────────────────────────
// Dopo una scrittura o un fsync non riuscito sul log o sul file dei dati non c'è più modo di sapere
// che cosa è su disco: ogni statement viene rifiutato con lo stesso messaggio finché non si riavvia
// (il recupero all'avvio rimette il database nell'ultimo stato confermato).
static char g_io_msg[300];

// ── durabilità delle conferme (SET synchronous = OFF | NORMAL | FULL) ──
//  FULL:   ogni scrittura confermata (anche in autocommit) è su disco prima della risposta.
//  NORMAL: COMMIT esplicito su disco subito; le scritture in autocommit al più entro SYNC_NORMAL_MS (al
//          prossimo statement o a db_sync_tick): un'interruzione di corrente può perdere quegli ultimi ms.
//  OFF:    nessun fsync del log (solo checkpoint e arresto): sopravvive al crash del processo, non alla corrente.
int    g_sync_mode = 1;
_Atomic double g_last_sync;   // atomico: la corsia di scrittura (P1.23) lo legge e scrive fuori dal motore

static const char* const SYNC_NAMES[] = { "OFF", "NORMAL", "FULL" };

// ── cache delle pagine: 1/8 della RAM, fra 4 MB e 512 MB (prima: 4 MB fissi, ogni lavoro più grande
// rileggeva continuamente il disco). --cache-size / SET GLOBAL cache_size = MB ──
long g_cache_mb;                     // 0 = automatica
#ifdef _WIN32
__declspec(dllimport) int __stdcall GlobalMemoryStatusEx(SvMemStatus*);
#endif
static long auto_cache_mb_now(void);
// la RAM non cambia mentre il processo gira: calcolata una volta (prima due sysconf a ogni statement, da
// maybe_checkpoint -> index_mem_limit)
static long auto_cache_mb(void) {
    static atomic_long cached;
    long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!v) { v = auto_cache_mb_now(); atomic_store_explicit(&cached, v, memory_order_relaxed); }
    return v;
}
static long auto_cache_mb_now(void) {
    unsigned long long ram = 0;
#ifdef _WIN32
    SvMemStatus ms;
    memset(&ms, 0, sizeof(ms));
    ms.len = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) ram = ms.total;
#else
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && psz > 0) ram = (unsigned long long)pages * (unsigned long long)psz;
#endif
    long mb = ram ? (long)(ram / 8 / (1024 * 1024)) : 4;
    return mb < 4 ? 4 : mb > 512 ? 512 : mb;
}
int cache_frames(long mb) { long f = mb * 1024 * 1024 / SV_PAGE_SIZE; return f < 16 ? 16 : f > (1 << 20) ? (1 << 20) : (int)f; }
static uint64_t g_engine_gen;
static uint64_t g_wal_seq_open;     // record del log all'apertura (db_shutdown: niente da salvare se uguale)       // aumenta a ogni db_init: le transazioni di prima sono finite

bool io_failed(void) {
    return g_db.initialized && ((g_db.wal && g_db.wal->failed) || (g_db.bp && g_db.bp->io_error));
}

const char* io_failed_msg(void) {
    if (!g_io_msg[0])
        snprintf(g_io_msg, sizeof(g_io_msg), "SegVault stopped writing after an I/O error on the %s (disk full or failing?): "
                 "fix the disk and restart; the last committed state is recovered at startup",
                 g_db.wal && g_db.wal->failed ? "transaction log" : "data file");
    return g_io_msg;
}

bool db_init_impl(const char* data_directory) {
    if (g_db.initialized) return true;

    strncpy(g_db.data_dir, data_directory, sizeof(g_db.data_dir)-1);
    snprintf(g_db.db_path,  sizeof(g_db.db_path),  "%s" SV_PATH_SEP "segvault.db",  data_directory);
    snprintf(g_db.cat_path, sizeof(g_db.cat_path), "%s" SV_PATH_SEP "segvault.cat", data_directory);
    snprintf(g_db.log_path, sizeof(g_db.log_path), "%s" SV_PATH_SEP "segvault.wal", data_directory);

    // Apri il file del database e bloccalo: un'altra istanza sulla stessa cartella lo corromperebbe
    g_db.db_fd = sv_open(g_db.db_path, SV_O_RDWR | SV_O_CREAT, 0600);
#ifndef _WIN32
    if (g_db.db_fd >= 0) fchmod(g_db.db_fd, 0600);       // anche un file creato da una versione precedente (0644)
#else
    // la cartella dei dati e i file già presenti: solo l'utente corrente (e SYSTEM); i file nuovi ereditano
    sv_win_private(data_directory, 1);
    {
        char up[1100];
        snprintf(up, sizeof(up), "%s" SV_PATH_SEP "users.dat", data_directory);
        const char* files[] = { g_db.db_path, g_db.cat_path, g_db.log_path, up };
        for (int i = 0; i < 4; i++) if (_access(files[i], 0) == 0) sv_win_private(files[i], 0);
    }
#endif
    if (g_db.db_fd < 0) {
        snprintf(g_init_error, sizeof(g_init_error), "cannot open %.200s", g_db.db_path);
        return false;
    }
    if (db_lock_file(g_db.db_fd) != 0) {
        snprintf(g_init_error, sizeof(g_init_error),
                 "the data directory is already in use by another SegVault instance");
        sv_close(g_db.db_fd);
        return false;
    }

    // formato del file dei dati: un file della 1.3 (formato 1) diventa formato 2 (LSN e CRC in ogni pagina);
    // una conversione interrotta riprende dalla copia segvault.db.v1
    {
        char merr[300] = "";
        int lf = sv_open(g_db.log_path, SV_O_RDONLY, 0);
        bool log_present = lf >= 0 && sv_lseek(lf, 0, SEEK_END) > 0;
        if (lf >= 0) sv_close(lf);
        if (page_migrate(g_db.db_fd, g_db.db_path, log_present, merr, sizeof(merr)) != SV_OK) {
            snprintf(g_init_error, sizeof(g_init_error), "cannot upgrade the data file: %.300s", merr[0] ? merr : "I/O error");
            sv_close(g_db.db_fd);
            return false;
        }
    }

    // recovery dopo un arresto anomalo (con il lock già preso); se non riesce il motore non parte:
    // il log resta com'è e nessuna scrittura nuova può peggiorare le cose
    {
        char rerr[400] = "";
        db_wal_archive_load(data_directory);              // P4.4: anche il log recuperato va nell'archivio
        if (wal_recovery(g_db.log_path, g_db.db_path, g_db.cat_path, rerr, sizeof(rerr)) != SV_OK) {
            snprintf(g_init_error, sizeof(g_init_error), "crash recovery failed: %.300s", rerr[0] ? rerr : "I/O error");
            sv_close(g_db.db_fd);
            return false;
        }
        // il log nuovo riparte oltre ogni LSN già scritto nelle pagine (intestazione del file, fine del log recuperato)
        uint64_t hl = 1;
        page_header_read(g_db.db_fd, &hl);
        int64_t start = (int64_t)hl > wal_recovery_end_lsn() ? (int64_t)hl : wal_recovery_end_lsn();
        wal_set_initial_lsn(start > 0 ? start : 1);
    }

    // Inizializza i componenti
    engine_state_default()->catalog = catalog_load(g_db.cat_path);
    catalog_mark_logged(engine_state_default()->catalog);                   // il prossimo DDL registra solo ciò che cambia
    executor_trees_count(engine_state_default()->catalog);
    {                                                     // sequenze (CREATE SEQUENCE)
        char sp[600];
        snprintf(sp, sizeof(sp), "%s" SV_PATH_SEP "sequences.txt", data_directory);
        executor_set_seq_file(sp);
    }
    g_db.bp      = bp_create(cache_frames(g_cache_mb > 0 ? g_cache_mb : auto_cache_mb()), g_db.db_fd);
    engine_state_default()->txm     = txm_create();
    g_db.wal     = wal_create(g_db.log_path);

    if (!engine_state_default()->catalog || !g_db.bp || !engine_state_default()->txm || !g_db.wal) {
        sv_strlcpy(g_init_error, sizeof(g_init_error), !engine_state_default()->catalog ? (catalog_load_error()[0] ? catalog_load_error() : "cannot load the catalog")
                 : !g_db.wal ? "cannot open the transaction log" : "out of memory");
        if (g_db.bp) { bp_destroy(g_db.bp); g_db.bp = NULL; }
        if (g_db.wal) { wal_destroy(g_db.wal); g_db.wal = NULL; }
        free(engine_state_default()->txm); engine_state_default()->txm = NULL;
        catalog_free(engine_state_default()->catalog); engine_state_default()->catalog = NULL;
        sv_close(g_db.db_fd);
        return false;
    }
    tails_from_catalog();
    g_db.bp->before_write = wal_before_page_write;    // prima di scrivere una pagina, il log
    g_db.bp->before_write_ctx = g_db.wal;
    g_db.bp->on_link = wal_on_link;
    g_db.bp->on_link_ctx = g_db.wal;
    g_io_msg[0] = '\0';

    g_db.exec_ctx.catalog = engine_state_default()->catalog;
    g_db.exec_ctx.bp      = g_db.bp;
    g_db.exec_ctx.wal     = g_db.wal;
    g_db.exec_ctx.tx_id   = 0;
    g_engine_gen++;
    gc_init(g_db.wal->fd, g_db.wal->fsize);            // group commit (P1.20): il log aperto è già su disco
    g_wal_seq_open = g_db.wal->sequence;              // chiusura a vuoto se non cambia
    {                                           // statistiche dell'ottimizzatore (ANALYZE): danneggiate = nessuna
        char sp[1100];
        snprintf(sp, sizeof(sp), "%s" SV_PATH_SEP "segvault.stats", data_directory);
        stats_load(sp);
    }

    g_db.initialized = true;
    if (!auth_init(data_directory)) {          // utenti illeggibili: mai "nessun utente" (= tutti root)
        sv_strlcpy(g_init_error, sizeof(g_init_error), auth_init_error());
        g_db.initialized = false;
        bp_destroy(g_db.bp); g_db.bp = NULL;
        wal_destroy(g_db.wal); g_db.wal = NULL;
        txm_destroy(engine_state_default()->txm); engine_state_default()->txm = NULL;
        catalog_free(engine_state_default()->catalog); engine_state_default()->catalog = NULL;
        sv_close(g_db.db_fd);
        return false;
    }
    free_list_load();
    if (!bl_open(data_directory)) fprintf(stderr, "[SegVault] cannot open the binary log in %s\n", data_directory);
    return true;
}

// ── annullamento ─────────────────────────────────────────────────

atomic_int g_cancel_requested = 0;
atomic_int g_read_running = 0;   // uno statement è in esecuzione: si può interrompere

void db_request_cancel(void) {
    atomic_store(&g_cancel_requested, 1);
    if (atomic_load(&g_read_running)) atomic_store(&g_sv_scan_cancel, 1);
}

void db_clear_cancel(void) {
    atomic_store(&g_cancel_requested, 0);
    atomic_store(&g_sv_scan_cancel, 0);
}

bool db_cancel_requested(void) { return atomic_load(&g_cancel_requested) != 0; }

// ── checkpoint ───────────────────────────────────────────────────
// Senza transazioni aperte tutte le modifiche sono definitive: scritte le pagine e il
// catalogo su disco (fsync), il log non serve più per il recovery e viene svuotato.
// Automatico quando il log supera SV_WAL_CHECKPOINT_BYTES, oppure con CHECKPOINT.

int64_t g_ckpt_kept;      // byte rimasti nel log dopo l'ultimo checkpoint (record delle transazioni aperte)

// ── indici su disco (P1.6) ──
// una scrittura ha azzerato gli alberi di una tabella: il catalogo cambiato va nel log prima della riga (lo stesso
// log, in ordine: il recupero rifà prima l'azzeramento). Senza memoria per il record: catalogo salvato intero
static void on_trees_dropped(void) {
    if (!g_db.wal || io_failed()) return;
    size_t n = 0;
    uint8_t* rec = catalog_delta(engine_state_default()->catalog, &n);
    if (rec) {
        wal_write(g_db.wal, LOG_CATALOG, 0, 0, (SVRID){0, 0}, rec, (uint32_t)n, NULL, 0);
        int64_t now_us = db_now_us();      // (P4.4) istante della modifica, per il ripristino a un istante
        wal_write(g_db.wal, LOG_TIME, 0, 0, (SVRID){0, 0}, (const uint8_t*)&now_us, 8, NULL, 0);
        free(rec);
    } else if (n == 1 && cat_save() == SV_OK) catalog_mark_logged(engine_state_default()->catalog);
}

static void free_tree_page(void* ctx, uint32_t page) { bp_free_page_now(g_db.bp, page, *(const uint64_t*)ctx); }

// pagine degli alberi abbandonati: libere, da chiamare dopo un salvataggio del catalogo che non li nomina più
void trees_free_garbage(void) {
    uint32_t* roots = NULL;
    int n = executor_trees_garbage(&roots);
    uint64_t lsn = (uint64_t)wal_size(g_db.wal);
    for (int i = 0; i < n; i++) bpt_pages(g_db.bp, roots[i], free_tree_page, &lsn);
    free(roots);
    uint32_t* pages = NULL;                              // (P1.15) pagine lasciate dagli alberi aggiornati sul posto
    n = executor_trees_garbage_pages(&pages);
    for (int i = 0; i < n; i++) bp_free_page_now(g_db.bp, pages[i], lsn);
    free(pages);
}

// alberi degli indici in memoria (CHECKPOINT, chiusura): solo senza transazioni aperte
// all: alla chiusura anche gli alberi delle colonne indicizzate senza indice in memoria (il prossimo avvio non le
// ricostruisce leggendo tutta la tabella); al CHECKPOINT solo quelli degli indici già in memoria
static void trees_write_ex(bool all) {
    if (g_open_tx == 0 && !io_failed() && g_db.wal) executor_trees_write(&g_db.exec_ctx, (uint64_t)wal_size(g_db.wal), all);
}
void trees_write(void) { trees_write_ex(false); }

// Checkpoint: pagine e catalogo su disco, poi il log si accorcia. Senza transazioni aperte si svuota; con
// transazioni aperte (P1.1) resta solo ciò che serve per annullarle (i loro record), così una transazione
// dimenticata aperta non fa più crescere il log all'infinito né blocca il checkpoint
static long long g_index_mem;             // memoria massima degli indici in memoria (0 = metà della cache, almeno 64 MB)
void db_set_index_memory(long long bytes) { g_index_mem = bytes > 0 ? bytes : 0; }
size_t index_mem_limit(void) {
    if (g_index_mem > 0) return (size_t)g_index_mem;
    size_t over = (size_t)(g_cache_mb > 0 ? g_cache_mb : auto_cache_mb()) << 19;
    return over < ((size_t)64 << 20) ? (size_t)64 << 20 : over;
}
bool do_checkpoint(void) {
    if (!g_db.initialized || io_failed()) return false;
    // P1.15: indici in memoria oltre metà della cache delle pagine (almeno 64 MB): i più grandi vanno su disco come
    // alberi e in memoria restano solo le modifiche. Senza transazioni aperte (devono descrivere le righe confermate)
    if (g_open_tx == 0 && g_db.wal) {
        if (executor_trees_shrink(&g_db.exec_ctx, (uint64_t)wal_size(g_db.wal), index_mem_limit()) > 0) {
#if defined(__GLIBC__)
            malloc_trim(0);               // la memoria liberata torna al sistema (glibc la terrebbe)
#endif
        }
    }
    if (wal_flush(g_db.wal) != SV_OK || bp_flush_all(g_db.bp) != SV_OK) return false;
    if (cat_save() != SV_OK) return false;
    catalog_mark_logged(engine_state_default()->catalog);
    trees_free_garbage();                 // il catalogo salvato non nomina più gli alberi abbandonati
    bp_checkpoint_done(g_db.bp);          // prima di accorciare il log: da qui le pagine vecchie vogliono l'immagine
    uint64_t act[SV_MAX_TRANSACTIONS];
    int n = 0;
    for (int i = 0; i < engine_state_default()->txm->num_transactions; i++)
        if (engine_state_default()->txm->transactions[i].active) act[n++] = engine_state_default()->txm->transactions[i].tx_id;
    gc_hold();                            // group commit: nessun fsync in corso mentre il file del log cambia
    bool ok = wal_checkpoint_keep(g_db.wal, act, n) == SV_OK;
    gc_release(g_db.wal->fd, g_db.wal->fsize);
    if (ok) g_ckpt_kept = wal_bytes(g_db.wal);
    if (ok) page_header_write(g_db.db_fd, (uint64_t)wal_size(g_db.wal));   // da dove ripartirebbe un log nuovo
    return ok;
}

// ── group commit (P1.20) ──
// Il log su disco fino a quanto scritto finora. Col motore in esclusiva a profondità 1: le voci nel file, poi
// fuori dal motore (e dal turno del server) l'fsync di gruppo, uno per tutti i COMMIT scritti nel frattempo
// (locks.c: gc_wait); intanto le altre sessioni lavorano. I lock della transazione restano fino al ritorno: chi
// legge non vede dati confermati prima che siano su disco. Annidati (profondità > 1): l'fsync qui, come prima.
static int gc_fsync_fd(int fd) { return fd >= 0 ? sv_fsync(fd) : -1; }
static void gc_wait_fn(void* a) {
    GcArg* g = a;
    if (g_wait_leave) g_wait_leave(g_wait_ud);
    g->ok = gc_wait(g->target, g->epoch, gc_fsync_fd);
    if (g_wait_enter) g_wait_enter(g_wait_ud);
}
bool log_durable(uint64_t* epoch_out) {
    if (wal_write_buffer(g_db.wal) != SV_OK) return false;
    int64_t target = g_db.wal->fsize;
    if (g_lock_depth != TOP_DEPTH) {
        bool ok = wal_flush(g_db.wal) == SV_OK;
        if (ok) gc_note_synced(g_db.wal->fsize);
        if (epoch_out) *epoch_out = gc_note_written(0);
        return ok;
    }
    GcArg g = { target, gc_note_written(target), false };
    if (epoch_out) *epoch_out = g.epoch;
    engine_step_out(gc_wait_fn, &g);
    if (!g.ok) { g_db.wal->failed = true; return false; }
    if (g_db.wal->fsize == target && g_db.wal->blen == 0) {   // niente scritto da altri nel frattempo
        g_db.wal->unsynced = false;
        g_db.wal->synced_lsn = wal_size(g_db.wal);
    }
    return true;
}

static int acquire_locks(const LockSet* ls, bool allow_snapshot) {
    if (!ls->n) return 0;
    double t0 = get_time_ms();
    for (;;) {
        const void* owner = lock_owner();
        unsigned long long seq = lk_seq();              // prima del tentativo: un rilascio dopo non si perde
        int r = lk_acquire(owner, ls->r, ls->n);
        if (r == LK_GRANTED) return 0;
        if (r == LK_DEADLOCK) return 1;
        if (allow_snapshot && try_snapshot(ls)) return 3;     // SELECT: la versione confermata, subito
        if (ls->nowait) { lk_cancel_wait(owner); return 5; }  // NOWAIT: niente attesa (prima veniva ignorato)
        if (sv_thread_cancelled()) { lk_cancel_wait(owner); return 4; }   // KILL QUERY / Annulla della GUI
        if (get_time_ms() - t0 > g_lock_wait_ms || g_lock_depth != TOP_DEPTH) { lk_cancel_wait(owner); return 2; }
        wait_outside_engine(seq, t0 + g_lock_wait_ms);
    }
}

bool db_rollback_impl(void);

// errore di lock per lo statement; un deadlock annulla la transazione (come MySQL)
static QueryResult* lock_error(int why) {
    if (why == 1) {
        if (g_db.exec_ctx.tx_id) db_rollback_impl();
        return result_error("Deadlock found when trying to get lock; try restarting transaction");
    }
    if (why == 4) return result_error("Query cancelled while waiting for a lock held by another session");
    if (why == 5) return result_error("Statement aborted because lock(s) could not be acquired immediately and NOWAIT is set.");
    return result_error("Lock wait timeout exceeded; try restarting transaction (a table is in use by another session's open transaction)");
}

// a fine statement, senza transazione aperta, i lock si liberano subito
static void stmt_tail(bool write_log);
static void release_if_autocommit(void) {
    if (!g_db.exec_ctx.tx_id) lk_release_all(lock_owner());
    // SET TRANSACTION ISOLATION LEVEL x vale per una transazione: finita quella (o uno statement in autocommit), basta
    if (g_iso_next_fresh) g_iso_next_fresh = false;
    else if (!g_db.exec_ctx.tx_id) g_iso_next = -1;
}

// SELECT semplice (non FOR UPDATE / FOR SHARE) in una transazione: i lock S che ha preso non restano
// fino a COMMIT. Così due sessioni che leggono e poi scrivono la stessa tabella non finiscono in un
// deadlock di conversione S -> X; la lettura vede l'ultima versione confermata (READ COMMITTED)
static void release_plain_read(const LockSet* ls, const uint8_t* prior) {
    if (ls && prior && g_db.exec_ctx.tx_id) lk_release_reads(lock_owner(), ls->r, ls->n, prior);
}

static QueryResult* db_execute_impl(const char* sql);

// '?' fuori da stringhe, identificatori `...` e commenti
static const char* next_placeholder(const char* p) {
    for (; *p; p++) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            char q = *p;
            for (p++; *p && *p != q; p++) if (*p == '\\' && q != '`' && p[1]) p++;
            if (!*p) return NULL;
            continue;
        }
        if (*p == '-' && p[1] == '-') { while (*p && *p != '\n') p++; if (!*p) return NULL; continue; }
        if (*p == '#') { while (*p && *p != '\n') p++; if (!*p) return NULL; continue; }
        if (*p == '/' && p[1] == '*') { const char* e = strstr(p + 2, "*/"); if (!e) return NULL; p = e + 1; continue; }
        if (*p == '?') return p;
    }
    return NULL;
}

// PREPARE nome FROM 'sql' | @var; EXECUTE nome [USING @a, ...]; {DEALLOCATE | DROP} PREPARE nome.
// NULL se lo statement non è uno di questi
static QueryResult* prepared_statement(const TokenList* tk) {
    const Token* t = tk->tokens;
    int n = tk->count;
    #define TW(i, w) ((i) < n && t[i].text && t[i].type != TOK_STRING && !strcasecmp(t[i].text, w))
    if (TW(0, "PREPARE") && n >= 4 && t[1].type == TOK_IDENTIFIER && TW(2, "FROM")) {
        char* text = NULL;
        if (t[3].type == TOK_STRING) text = sv_strdup(t[3].text);
        else if (t[3].type == TOK_IDENTIFIER && t[3].text[0] == '@') {
            text = executor_uservar_literal(t[3].text + 1);
            if (text && text[0] == '\'') {                        // il testo della variabile, senza apici
                TokenList* lt = lexer_tokenize(text);
                char* raw = lt && lt->count > 0 && lt->tokens[0].type == TOK_STRING ? sv_strdup(lt->tokens[0].text) : NULL;
                if (lt) lexer_free(lt);
                free(text);
                text = raw;
            } else { free(text); text = NULL; }
        }
        if (!text) return result_error("PREPARE needs FROM 'statement' or FROM @variable with the statement text");
        bool ok = executor_prepare_store(t[1].text, text);
        free(text);
        return ok ? result_ok(0) : result_error("Out of memory");
    }
    if ((TW(0, "DEALLOCATE") || (t[0].type == TOK_DROP)) && TW(1, "PREPARE") && n >= 3) {
        if (!executor_prepare_drop(t[2].text)) {
            char m[200]; snprintf(m, sizeof(m), "Unknown prepared statement handler (%.64s) given to DEALLOCATE PREPARE", t[2].text);
            return result_error(m);
        }
        return result_ok(0);
    }
    if (TW(0, "EXECUTE") && n >= 2 && t[1].type == TOK_IDENTIFIER) {
        const char* sql = executor_prepare_get(t[1].text);
        if (!sql) { char m[200]; snprintf(m, sizeof(m), "Unknown prepared statement handler (%.64s) given to EXECUTE", t[1].text); return result_error(m); }
        // (P3.12: erano 64 variabili in un array fisso; ora quanti i ? di un prepared statement, 65 535)
        char** args = NULL;
        int na = 0, cap = 0;
        #define EXEC_ARGS_FREE() do { for (int k_ = 0; k_ < na; k_++) free(args[k_]); free(args); } while (0)
        if (TW(2, "USING")) {
            for (int i = 3; i < n && t[i].type != TOK_EOF && t[i].type != TOK_SEMICOLON; i++) {
                if (t[i].type == TOK_COMMA) continue;
                if (na == 65535) { EXEC_ARGS_FREE(); return result_error("EXECUTE ... USING takes at most 65535 variables"); }
                if (t[i].type != TOK_IDENTIFIER || t[i].text[0] != '@') { EXEC_ARGS_FREE(); return result_error("EXECUTE ... USING takes @variables"); }
                if (na == cap) {
                    int nc = cap ? cap * 2 : 16;
                    // blocco nuovo + copia invece di realloc: GCC 13 vede un "uso dopo realloc" nel ramo dell'errore,
                    // dove il blocco vecchio è ancora valido (come in chg_hook)
                    char** g = sv_try_malloc(sizeof(char*) * (size_t)nc);
                    if (!g) { EXEC_ARGS_FREE(); return result_error("Out of memory"); }
                    if (na) memcpy(g, args, sizeof(char*) * (size_t)na);
                    free(args);
                    args = g;
                    cap = nc;
                }
                args[na++] = executor_uservar_literal(t[i].text + 1);
            }
        }
        int need = 0;
        for (const char* p = next_placeholder(sql); p; p = next_placeholder(p + 1)) need++;
        if (need != na) {
            EXEC_ARGS_FREE();
            return result_error("Incorrect arguments to EXECUTE: the number of ? and of USING variables differ");
        }
        size_t len = strlen(sql) + 1;
        for (int k = 0; k < na; k++) len += args[k] ? strlen(args[k]) : 4;
        char* full = sv_malloc(len);
        if (!full) { EXEC_ARGS_FREE(); return result_error("Out of memory"); }
        size_t o = 0;
        const char* from = sql;
        int k = 0;
        for (const char* p = next_placeholder(sql); p; p = next_placeholder(p + 1)) {
            memcpy(full + o, from, (size_t)(p - from)); o += (size_t)(p - from);
            const char* v = args[k] ? args[k] : "NULL";
            memcpy(full + o, v, strlen(v)); o += strlen(v);
            from = p + 1;
            k++;
        }
        strcpy(full + o, from);
        EXEC_ARGS_FREE();
        #undef EXEC_ARGS_FREE
        QueryResult* r = db_execute_impl(full);
        free(full);
        return r;
    }
    #undef TW
    return NULL;
}

// ── generazione dello schema (P2.2) ─────────────────────────────
// Cambia dopo ogni statement che non è una lettura o una modifica di righe (DDL, USE, CALL, ROLLBACK, ...):
// gli alberi dei prepared statement analizzati prima si rifanno (l'executor vi lascia risoluzioni che
// dipendono dallo schema, come le colonne di USING). Prudente: più invalidazioni del necessario, mai meno.
static uint64_t g_schema_gen = 1;
uint64_t db_schema_generation(void) { return g_schema_gen; }   // (information_schema: cache delle colonne delle viste)
static void schema_maybe_changed(const ASTNode* st) {
    if (!st || (st->type != NODE_SELECT && st->type != NODE_INSERT && st->type != NODE_UPDATE && st->type != NODE_DELETE &&
                st->type != NODE_LOAD_DATA))
        g_schema_gen++;
}

// passo B: lo statement cambia solo righe registrate (o niente), quindi non deve aspettare le letture sospese a metà?
// Righe sì; DDL, VACUUM, CALL, MERGE, ... no; statement che chiamano funzioni dell'utente o scrivono tabelle con
// trigger no (i loro corpi possono fare altro); ROLLBACK no se la transazione ha fatto DDL (la annullerebbe)
bool stmt_safe(const ASTNode* st, const TokenList* tokens) {
    if (!st) return false;
    switch (st->type) {
    case NODE_USE: case NODE_SHOW: case NODE_DESCRIBE: case NODE_EXPLAIN: case NODE_BEGIN: case NODE_COMMIT:
    case NODE_SAVEPOINT: case NODE_SET:
        return true;
    case NODE_ROLLBACK: case NODE_ROLLBACK_TO:
        return !g_tx_ddl && !g_chg_lost;
    case NODE_SELECT: case NODE_INSERT: case NODE_UPDATE: case NODE_DELETE:
        break;
    default:
        return false;
    }
    for (int i = 0; tokens && i < tokens->count; i++) {
        const Token* t = &tokens->tokens[i];
        if (t->type != TOK_IDENTIFIER || !t->text) continue;
        bool call = i + 1 < tokens->count && tokens->tokens[i + 1].type == TOK_LPAREN;
        for (int di = 0; di < engine_state_default()->catalog->num_databases; di++) {
            const Database* d = &engine_state_default()->catalog->databases[di];
            for (int k = 0; call && k < d->num_routines; k++) if (!strcasecmp(d->routines[k].name, t->text)) return false;
            if (st->type == NODE_SELECT) continue;
            for (int k = 0; k < d->num_triggers; k++) if (!strcasecmp(d->triggers[k].table_name, t->text)) return false;
        }
    }
    return true;
}

// CREATE / DROP / ALTER / RENAME USER, GRANT, REVOKE, SET PASSWORD, FLUSH: forse di auth.c (che le esegue prima del
// parser), quindi controllate dal primo token
static bool maybe_account_stmt(const TokenList* tokens) {
    const Token* t = &tokens->tokens[0];
    if (t->type == TOK_CREATE) return true;
    if (!t->text) return false;
    static const char* const w[] = { "DROP", "ALTER", "RENAME", "GRANT", "REVOKE", "FLUSH" };
    for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++) if (!strcasecmp(t->text, w[i])) return true;
    return !strcasecmp(t->text, "SET") && tokens->count > 1 && tokens->tokens[1].text && !strcasecmp(tokens->tokens[1].text, "PASSWORD");
}

// uno statement al primo livello o dentro un prepared statement: senza transazione le sue modifiche si registrano sotto
// un id di statement (chi legge durante una cessione, o una lettura sospesa, ne vede la versione confermata; tolte
// alla fine: lo statement è confermato). DML al primo livello: può cedere il motore alle letture (engine_yield)
QueryResult* exec_tracked(ASTNode* st) {
    int ty = (int)st->type;
    bool rows = ty == NODE_INSERT || ty == NODE_UPDATE || ty == NODE_DELETE || ty == NODE_SELECT || ty == NODE_LOAD_DATA;
    int yt = rows && g_lock_depth == TOP_DEPTH;
    static uint64_t stmt_tx_next = STMT_TX_BASE;
    bool stx = rows && !g_db.exec_ctx.tx_id && !g_db.exec_ctx.stmt_tx;
    uint64_t seq0 = g_chg_seq;
    if (stx) { g_stmt_tx = ++stmt_tx_next; g_db.exec_ctx.stmt_tx = g_stmt_tx; }
    g_yield_ok += yt;
    QueryResult* r = exec_one(st);
    g_yield_ok -= yt;
    if (stx) {
        if (g_chg_seq != seq0) chg_drop(g_stmt_tx, 0, false);
        g_stmt_tx = 0;
        g_db.exec_ctx.stmt_tx = 0;
    }
    return r;
}

static QueryResult* db_execute_parsed(const char* sql, TokenList* tokens, ParseResult* parsed, double t_start);
static QueryResult* db_execute_impl(const char* sql) {
    if (!g_db.initialized) return result_error("DB non inizializzato");
    if (!sql || !sql[0])   return result_error("Query vuota");
    double t_start = get_time_ms();
    return db_execute_parsed(sql, lexer_tokenize(sql), NULL, t_start);
}

// P1.23: lexer e parser non toccano il motore (nessuno stato globale, niente che dipenda dalla sessione): per uno
// statement DML si fanno prima di prendere il lock esclusivo, così gli scrittori in coda analizzano mentre un altro
// esegue. Gli altri statement (PREPARE, utenti, DDL, ...) restano come prima. NULL = da fare sotto il lock
static bool parse_outside(const char* sql, TokenList** tk, ParseResult** pr) {
    *tk = NULL;
    *pr = NULL;
    if (!sql || !sql[0]) return false;
    const char* p = sql;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    static const char* const kw[] = { "INSERT", "UPDATE", "DELETE", "SELECT", "REPLACE" };
    bool dml = false;
    for (size_t i = 0; i < sizeof(kw) / sizeof(kw[0]) && !dml; i++) {
        size_t l = strlen(kw[i]);
        dml = !strncasecmp(p, kw[i], l) && (p[l] == ' ' || p[l] == '\t' || p[l] == '\n' || p[l] == '\r');
    }
    if (!dml) return false;
    *tk = lexer_tokenize(sql);
    if (!*tk) return false;
    *pr = parser_parse(*tk);
    if (!*pr) { lexer_free(*tk); *tk = NULL; return false; }
    return true;
}

static QueryResult* db_execute_parsed(const char* sql, TokenList* tokens, ParseResult* parsed, double t_start) {
    if (!g_db.initialized) {
        if (parsed) parse_result_free(parsed);
        if (tokens) lexer_free(tokens);
        return result_error("DB non inizializzato");
    }
    // Pipeline: tokenize → parse → execute
    QueryResult* prep = tokens ? prepared_statement(tokens) : NULL;
    if (prep) { if (parsed) parse_result_free(parsed); lexer_free(tokens); prep->exec_time_ms = get_time_ms() - t_start; return prep; }
    void* admin = NULL;               // CREATE USER, GRANT, SHOW GRANTS, ...: gestiti da auth.c
    if (tokens && tokens->count && maybe_account_stmt(tokens)) stmt_gate();   // (prudente: prima di auth.c)
    if (tokens && auth_statement(tokens, g_session_user, cur_db_name(), &admin)) {
        if (parsed) parse_result_free(parsed);
        lexer_free(tokens);
        QueryResult* r = admin ? (QueryResult*)admin : result_error("Out of memory");
        r->exec_time_ms = get_time_ms() - t_start;
        return r;
    }
    if (!parsed) parsed = parser_parse(tokens);

    if (!parsed->success) {
        QueryResult* r = result_error(parsed->error);
        parse_result_free(parsed);
        lexer_free(tokens);
        return r;
    }

    // Esegui il primo statement (multi-statement gestito da db_execute_multi), con i suoi lock
    QueryResult* result;
    if (parsed->count > 0) {
        LockSet* ls = sv_malloc(sizeof(LockSet));
        if (!ls) result = result_error("Out of memory");
        else {
            // passo B: uno statement non sicuro aspetta le letture sospese. Senza letture che possono cedere si prende il
            // cancello e basta (un trylock libero: niente da classificare)
            bool live0 = atomic_load(&g_ry_live) > 0;          // viste vive prima dello statement (UNSAFE_BUMP)
            if (!live0 || !stmt_safe(parsed->statements[0], tokens)) stmt_gate();
            stmt_locks(parsed->statements[0], tokens, ls, engine_state_default()->catalog->current_db);
            bool snap = stmt_lock_kind(parsed->statements[0]) == 1 && !locking_read(tokens) && !reads_hold_locks();
            uint8_t prior[MAX_STMT_LOCKS];
            if (snap) lk_modes(lock_owner(), ls->r, ls->n, prior);
            int why = acquire_locks(ls, snap);
            bool rr = (why == 0 || why == 3) && rr_wanted(snap, parsed->statements[0], tokens) && rr_install();
            result = why == 1 || why == 2 || why == 4 || why == 5 ? lock_error(why)
                   : ls->skip ? skip_locked_rows(parsed->statements[0], ls) : exec_tracked(parsed->statements[0]);
            if (rr) rr_uninstall();
            if (live0 && g_holds_stmt && (why == 0 || why == 3)) UNSAFE_BUMP();   // (non sicuro, eseguito: le viste si rinnovano)
            if (why == 3) snapshot_clear();
            if (snap) release_plain_read(ls, prior);
            release_if_autocommit();
            free(ls);
        }
        schema_maybe_changed(parsed->statements[0]);
    } else result = result_ok(0);
    if (result) result->exec_time_ms = get_time_ms() - t_start;

    // ROLLBACK: i record della transazione annullata e le compensazioni non devono sopravvivere a un crash (dopo un
    // crash la transazione è annullata comunque, e una pagina non va su disco prima dei suoi record)
    bool rolled_back = parsed && parsed->count == 1 && parsed->statements[0] && parsed->statements[0]->type == NODE_ROLLBACK;
    parse_result_free(parsed);
    lexer_free(tokens);
    // a fine statement il log è nel file (sopravvive a un crash del processo). Dentro una transazione aperta no: i
    // suoi record non servono dopo un crash (non è confermata) e la regola del WAL vale già prima di scrivere le
    // pagine (wal_before_page_write); COMMIT lo scrive (una write per statement in meno)
    stmt_tail(!g_db.exec_ctx.tx_id && !rolled_back);
    return result;
}

static QueryResult** db_execute_multi_impl(const char* sql, int* out_count) {
    *out_count = 0;
    if (!g_db.initialized) return NULL;

    double t_start = get_time_ms();

    TokenList*   tokens = lexer_tokenize(sql);
    QueryResult* prep = tokens ? prepared_statement(tokens) : NULL;    // PREPARE / EXECUTE / DEALLOCATE (uno solo)
    if (prep) {
        lexer_free(tokens);
        QueryResult** one = SV_ALLOC_N(QueryResult*, 1);
        if (!one) { db_result_free(prep); return NULL; }
        one[0] = prep;
        *out_count = 1;
        return one;
    }
    ParseResult* parsed = parser_parse(tokens);

    if (!parsed->success || parsed->count == 0) {
        parse_result_free(parsed);
        lexer_free(tokens);
        return NULL;
    }

    QueryResult** results = SV_ALLOC_N(QueryResult*, parsed->count);
    LockSet* ls = sv_malloc(sizeof(LockSet));
    for (int i = 0; i < parsed->count; i++) {
        // un RESTORE non riuscito ha lasciato il motore fermo: gli statement dopo non girano
        if (!g_db.initialized) { results[i] = result_error("Database not initialized"); continue; }
        // i lock di ogni statement dal testo intero (sovrastima: più tabelle, mai meno)
        int why = 0;
        bool plain = false;
        uint8_t prior[MAX_STMT_LOCKS];
        if (ls) {
            stmt_locks(parsed->statements[i], tokens, ls, engine_state_default()->catalog->current_db);
            plain = stmt_lock_kind(parsed->statements[i]) == 1 && !locking_read(tokens) && !reads_hold_locks();
            if (plain) lk_modes(lock_owner(), ls->r, ls->n, prior);
            why = acquire_locks(ls, plain);
        }
        bool rr = ls && (why == 0 || why == 3) && rr_wanted(plain, parsed->statements[i], tokens) && rr_install();
        results[i] = !ls ? result_error("Out of memory") : why == 1 || why == 2 || why == 4 || why == 5 ? lock_error(why)
                   : ls->skip ? skip_locked_rows(parsed->statements[i], ls) : exec_one(parsed->statements[i]);
        if (rr) rr_uninstall();
        if (why == 3) snapshot_clear();
        if (plain) release_plain_read(ls, prior);
        release_if_autocommit();
        schema_maybe_changed(parsed->statements[i]);
        if (results[i])
            results[i]->exec_time_ms = get_time_ms() - t_start;
    }
    free(ls);
    *out_count = parsed->count;
    stmt_tail(!g_db.exec_ctx.tx_id);   // (vedi db_execute_impl)

    parse_result_free(parsed);
    lexer_free(tokens);
    return results;
}

bool db_result_own_rows(QueryResult* r) {
    if (!r || !r->block_cells) return true;
    for (int i = 0; i < r->num_rows; i++) {
        Row* row = &r->rows[i];
        size_t head = sizeof(Cell) * (size_t)(row->num_cells ? row->num_cells : 1), tl = 0;
        for (int c = 0; c < row->num_cells; c++) tl += strlen(row->cells[c].value) + 1;
        char* block = malloc(head + tl);
        if (!block) {                                         // (le righe già copiate restano valide: ricominciare)
            for (int k = 0; k < i; k++) free(r->rows[k].cells);
            return false;
        }
        Cell* nc = (Cell*)block;
        size_t o = head;
        for (int c = 0; c < row->num_cells; c++) {
            nc[c] = row->cells[c];
            size_t l = strlen(row->cells[c].value) + 1;
            memcpy(block + o, row->cells[c].value, l);
            nc[c].value = block + o;
            o += l;
        }
        row->cells = nc;
    }
    free(r->block_cells);
    free(r->block_text);
    r->block_cells = NULL;
    r->block_text = NULL;
    return true;
}

void db_result_free(QueryResult* r) {
    if (!r) return;
    for (int i = 0; i < r->num_cols; i++) {
        free(r->col_names[i]);
        if (r->col_types) free(r->col_types[i]);
    }
    free(r->col_names);
    free(r->col_types);
    for (int i = 0; r->col_tables && i < r->num_cols; i++) { free(r->col_tables[i]); free(r->col_columns[i]); }
    free(r->col_tables);
    free(r->col_qualified);
    free(r->col_columns);
    free(r->sql);
    if (r->block_cells) { free(r->block_cells); free(r->block_text); }
    else for (int i = 0; i < r->num_rows; i++) free(r->rows[i].cells);
    free(r->rows);
    free(r);
}

void db_result_free_multi(QueryResult** results, int count) {
    for (int i = 0; i < count; i++) db_result_free(results[i]);
    free(results);
}

// ── Transazioni ──────────────────────────────────────────────────

static bool db_begin_impl(void) {
    if (!g_db.initialized) return false;
    if (g_db.exec_ctx.tx_id) return false;          // transazione già aperta
    Transaction* tx = txm_begin(engine_state_default()->txm);
    if (!tx) return false;
    g_db.exec_ctx.tx_id = tx->tx_id;
    g_num_savepoints = 0;
    g_open_tx++;
    g_tx_start = wal_size(g_db.wal);              // il primo record della transazione (BEGIN) è qui
    g_tx_begin_seq = g_chg_seq;                   // le modifiche della transazione hanno sequenze più alte
    g_tx_ddl = false;
    wal_write(g_db.wal, LOG_BEGIN, tx->tx_id, 0,
              (SVRID){0,0}, NULL, 0, NULL, 0);
    return true;
}

const void* lock_owner(void);

// dopo l'annullamento delle modifiche di tx (quelle dopo la sequenza after): via dalla cache solo le pagine
// riscritte e, delle tabelle toccate, gli indici in memoria e la mappa dello spazio libero. Con DDL nella
// transazione o modifiche non registrate si invalida tutto, come prima
// righe di ogni tabella dopo l'annullamento (P1.13: num_rows esatto, non più gonfiato da un ROLLBACK di
// INSERT o calato da uno di DELETE): ogni modifica annullata conta al contrario
static void rows_after_undo(uint64_t tx, uint64_t after) {
    for (int i = 0; i < g_nchg; i++) {
        const TxChange* c = &g_chg[i];
        if (c->ended || c->tx != tx || c->seq <= after || c->tid >= g_nctab) continue;
        if (c->type != LOG_INSERT && c->type != LOG_DELETE) continue;
        TableSchema* ts = catalog_get_table(engine_state_default()->catalog, g_ctab[c->tid].db, g_ctab[c->tid].table);
        if (!ts) continue;
        if (c->type == LOG_INSERT) { if (ts->num_rows > 0) ts->num_rows--; }
        else ts->num_rows++;
    }
}

// dopo un annullamento sulle pagine della cache (P1.1): le pagine sono già giuste in memoria, si buttano solo le
// strutture derivate (indici in memoria, mappa dello spazio libero) delle tabelle toccate; con DDL nella transazione,
// modifiche non registrate o un annullamento fallito, quelle di tutte le tabelle
static void invalidate_after_cache_undo(uint64_t tx, uint64_t after, bool undo_ok) {
    if (undo_ok && !g_tx_ddl && !g_chg_lost) rows_after_undo(tx, after);
    if (!undo_ok || g_tx_ddl || g_chg_lost) { executor_invalidate_indexes(); return; }
    uint8_t* seen = sv_calloc((size_t)g_nctab + 1, 1);
    if (!seen) { executor_invalidate_indexes(); return; }
    for (int i = 0; i < g_nchg; i++) {
        const TxChange* c = &g_chg[i];
        if (c->ended || c->tx != tx || c->seq <= after || c->tid >= g_nctab || seen[c->tid]) continue;
        seen[c->tid] = 1;
        const ChgTable* ct = &g_ctab[c->tid];
        TableSchema* ts = catalog_get_table(engine_state_default()->catalog, ct->db, ct->table);
        // dal diario, senza rileggere; ROLLBACK intero (after = 0): dal BEGIN, così un indice costruito prima della
        // transazione non viene scartato
        if (ts) executor_index_undo(g_db.bp, ct->db, ct->table, ts->root_page_id, tx, after ? after : g_tx_begin_seq);
        else { executor_invalidate_indexes(); break; }
    }
    free(seen);
}

static PendFree* g_pf;
static int g_npf, g_cappf;
static unsigned long long g_pf_pages;          // pagine liberate così (SHOW STATUS)

static void pf_add(uint64_t tx, uint32_t first, uint32_t total, uint8_t heap) {
    if (!first) return;
    if (g_npf == g_cappf) {
        int nc = g_cappf ? g_cappf * 2 : 64;
        PendFree* nv = sv_try_realloc(g_pf, sizeof(PendFree) * (size_t)nc);
        if (!nv) { atomic_fetch_add(&g_sv_abandoned_pages, (int)(total / SV_PAGE_SIZE + 1)); return; }   // VACUUM poi
        g_pf = nv;
        g_cappf = nc;
    }
    g_pf[g_npf++] = (PendFree){ tx, -1, first, total, heap };
}

static void on_chain_abandoned(uint32_t first, uint32_t total) { pf_add(g_db.exec_ctx.tx_id, first, total, 0); }
static void on_table_dropped(uint32_t root) { pf_add(0, root, 0, 1); }

static void pf_tx_end(uint64_t tx) {
    int64_t at = wal_size(g_db.wal);
    for (int i = 0; i < g_npf; i++) if (tx && g_pf[i].tx == tx) { g_pf[i].tx = 0; g_pf[i].ready = at; }
}

static void pf_stmt_end(void) {                // statement in autocommit concluso: le sue catene, dal suo ultimo record
    int64_t at = wal_size(g_db.wal);
    for (int i = 0; i < g_npf; i++) if (!g_pf[i].tx && g_pf[i].ready < 0 && !g_pf[i].heap) g_pf[i].ready = at;
}

// DROP TABLE registrato (ddl_durable): le sue pagine si liberano quando il record è su disco (how = 1: dalla fine
// del log; pf_process fa l'fsync subito se una tabella aspetta), o subito con il catalogo salvato intero (how = 2)
void pf_ddl_saved(int how) {
    if (!how) return;
    int64_t at = how == 2 ? 0 : wal_size(g_db.wal);
    for (int i = 0; i < g_npf; i++) if (g_pf[i].heap && g_pf[i].ready < 0) g_pf[i].ready = at;
}

static void free_chain(uint32_t first, uint32_t total, uint64_t lsn) {
    uint32_t guard = total / (SV_PAGE_SIZE - SV_PAGE_HEADER_SIZE - 2) + 2;
    for (uint32_t pid = first; pid && guard--; ) {
        Page* p = bp_fetch(g_db.bp, pid);
        if (!p) break;
        bool ov = (p->flags & PAGE_FLAG_OVERFLOW) != 0;
        uint32_t nx = page_next(p);
        bp_unpin(g_db.bp, pid, false);
        if (!ov || bp_free_page_now(g_db.bp, pid, lsn) != SV_OK) break;
        g_pf_pages++;
        pid = nx;
    }
}

void free_heap(uint32_t root, uint64_t lsn) {
    heap_tail_forget(g_db.bp, root);                     // la catena sparisce: nessuna coda o mappa ne resta
    heap_cache_forget(g_db.bp, root);
    heap_tail_forget(g_db.bp, root);                     // (heap_cache_forget ne registra una dalla mappa)
    uint32_t* ids = NULL;
    int n = 0, cap = 0;
    for (uint32_t pid = root, guard = 0; pid && guard < (1u << 24); guard++) {
        Page* p = bp_fetch(g_db.bp, pid);
        if (!p) break;
        if (p->flags & (PAGE_FLAG_FREE | PAGE_FLAG_OVERFLOW)) { bp_unpin(g_db.bp, pid, false); break; }
        for (uint16_t s = 0; s < p->num_slots; s++) {          // le righe grandi: anche le loro catene
            uint16_t l = 0;
            const void* d = page_get_slot(p, s, &l);
            uint32_t t = 0, f = 0;
            if (d && ov_is_stub(d, l, &t, &f)) {
                bp_unpin(g_db.bp, pid, false);
                free_chain(f, t, lsn);
                p = bp_fetch(g_db.bp, pid);
                if (!p) break;
            }
        }
        if (!p) break;
        uint32_t nx = page_next(p);
        bp_unpin(g_db.bp, pid, false);
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            uint32_t* nv = sv_try_realloc(ids, sizeof(uint32_t) * (size_t)nc);
            if (!nv) break;
            ids = nv;
            cap = nc;
        }
        ids[n++] = pid;
        pid = nx;
    }
    for (int i = 0; i < n; i++) if (bp_free_page_now(g_db.bp, ids[i], lsn) == SV_OK) g_pf_pages++;
    free(ids);
}

// libera ciò che è pronto: la modifica che l'ha abbandonato è nel log su disco. Se aspettano almeno 64 KB (righe
// grandi sostituite) e il log non è ancora su disco (synchronous = NORMAL: fsync di gruppo), si fa l'fsync subito:
// così lo statement successivo riusa quelle pagine invece di allungare il file
static void pf_process(void) {
    if (!g_npf || io_failed()) return;
    if (g_sync_mode >= 1 && g_db.wal->synced_lsn < wal_size(g_db.wal)) {
        uint64_t waiting = 0;
        for (int i = 0; i < g_npf; i++)
            if (!g_pf[i].tx && g_pf[i].ready >= 0 && g_pf[i].ready > g_db.wal->synced_lsn)
                waiting += g_pf[i].heap ? PF_SYNC_PAGES : g_pf[i].total / (SV_PAGE_SIZE - SV_PAGE_HEADER_SIZE - 2) + 1;
        if (waiting >= PF_SYNC_PAGES && wal_flush(g_db.wal) == SV_OK) g_last_sync = get_time_ms();
    }
    int64_t synced = g_db.wal->synced_lsn;
    uint64_t lsn = (uint64_t)wal_size(g_db.wal);
    int k = 0;
    for (int i = 0; i < g_npf; i++) {
        PendFree* e = &g_pf[i];
        if (e->tx || e->ready < 0 || e->ready > synced) { g_pf[k++] = *e; continue; }
        if (e->heap) free_heap(e->first, lsn);
        else free_chain(e->first, e->total, lsn);
    }
    g_npf = k;
}

// a fine statement: il log nel file (write_log), le liberazioni di pagine, il checkpoint. Niente se lo statement ha
// lasciato il motore fermo (RESTORE non riuscito: log e buffer pool non ci sono più)
static void stmt_tail(bool write_log) {
    if (!g_db.initialized) return;
    if (write_log) wal_write_buffer(g_db.wal);
    pf_stmt_end();
    pf_process();
    maybe_checkpoint();
}

// chiusura del motore: le liberazioni ancora in sospeso (transazioni di altre sessioni, log non su disco) sono
// pagine di questo file; al riavvio, o con un altro file (RESTORE), liberarle ne corromperebbe altre. Restano
// pagine perse, che VACUUM recupera
static void pf_reset(void) {
    for (int i = 0; i < g_npf; i++)
        atomic_fetch_add(&g_sv_abandoned_pages, g_pf[i].heap ? 1 : (int)(g_pf[i].total / SV_PAGE_SIZE + 1));
    g_npf = 0;
}

// fine della transazione in memoria (dopo COMMIT, ROLLBACK, o un errore che li ha interrotti)
void tx_end(bool committed) {
    rr_end();                              // (prima di chg_drop: senza altre viste le voci si liberano subito)
    pf_tx_end(g_db.exec_ctx.tx_id);
    if (committed) txm_commit(engine_state_default()->txm, g_db.exec_ctx.tx_id);
    else txm_abort(engine_state_default()->txm, g_db.exec_ctx.tx_id);
    if (committed) bl_tx_commit(g_bl_tx, g_db.exec_ctx.tx_id);   // dopo il COMMIT durevole: la replica non vede mai righe annullate
    bl_tx_free(g_bl_tx);
    g_bl_tx = NULL;
    chg_drop(g_db.exec_ctx.tx_id, 0, !committed);
    g_db.exec_ctx.tx_id = 0;
    g_num_savepoints = 0;
    if (g_open_tx > 0) g_open_tx--;
    if (g_open_tx == 0) g_chg_lost = false;
    lk_release_all(lock_owner());          // fine della transazione: i lock delle tabelle si liberano
}

char g_tx_err[400];               // perché l'ultimo COMMIT / ROLLBACK non è riuscito

static bool db_commit_impl(void) {
    if (!g_db.initialized || !g_db.exec_ctx.tx_id) return false;
    g_tx_err[0] = '\0';
    if (io_failed()) {                     // nessuna garanzia: il recupero all'avvio la annullerà
        sv_strlcpy(g_tx_err, sizeof(g_tx_err), io_failed_msg());
        tx_end(false);
        return false;
    }
    int64_t now_us = db_now_us();          // (P4.4) istante del COMMIT: il ripristino a un istante si ferma qui
    if (g_sync_mode == 0) {                // synchronous = OFF: il COMMIT resta nel log, senza fsync
        bool w = wal_write(g_db.wal, LOG_COMMIT, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, (const uint8_t*)&now_us, 8, NULL, 0) == SV_OK &&
                 wal_write_buffer(g_db.wal) == SV_OK;
        if (!w) { snprintf(g_tx_err, sizeof(g_tx_err), "COMMIT failed, the transaction was not saved: %.300s", io_failed_msg()); g_chg_losses++; tx_end(false); return false; }
        tx_end(true);
        return true;
    }
    // il record COMMIT deve essere su disco prima di rispondere OK. Se la scrittura o l'fsync falliscono
    // il log torna alla lunghezza di prima, così il COMMIT non può arrivare su disco più tardi: la
    // transazione non c'è (il recupero all'avvio la annulla) e la risposta lo dice
    // P1.20: l'fsync è di gruppo e fuori dal motore (log_durable); se il file del log è stato riscritto nel
    // frattempo (checkpoint) la posizione di prima non vale più e non si accorcia niente
    int64_t before = -1;
    uint64_t ep0 = gc_note_written(0), ep1 = ep0;
    bool ok = wal_write_buffer(g_db.wal) == SV_OK;
    if (ok) before = sv_lseek(g_db.wal->fd, 0, SEEK_END);
    ok = ok && wal_write(g_db.wal, LOG_COMMIT, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, (const uint8_t*)&now_us, 8, NULL, 0) == SV_OK &&
         log_durable(&ep1);
    if (!ok) {
        g_db.wal->failed = true;
        g_db.wal->blen = 0;
        bool same_file = ep0 == ep1 && gc_note_written(0) == ep0;
        if (same_file && before >= 0 && before < g_db.wal->fsize && sv_ftruncate(g_db.wal->fd, before) == 0) g_db.wal->fsize = before;
        snprintf(g_tx_err, sizeof(g_tx_err), "COMMIT failed, the transaction was not saved: %.300s", io_failed_msg());
        g_chg_losses++;                                  // (pagine non annullate: le letture sospese falliscono)
        tx_end(false);
        return false;
    }
    tx_end(true);
    return true;
}

// ROLLBACK: l'annullamento va su disco (CLR nel log, pagine, fsync) prima del record ABORT, che dice
// al recupero "annullamento completo": un arresto a metà lascia una transazione che il recupero finisce
bool db_rollback_impl(void) {
    if (!g_db.initialized || !g_db.exec_ctx.tx_id) return false;
    if (g_tx_ddl || g_chg_lost) { stmt_gate(); UNSAFE_BUMP(); }   // annulla una DDL / modifiche non registrate: dopo le letture sospese
    g_tx_err[0] = '\0';
    // il log si legge dal BEGIN della transazione, non dall'inizio (O(transazione), non O(log))
    // (P1.1) sulle pagine della cache: CLR nel buffer del log, nessun flush, nessun fsync. L'ABORT non deve essere
    // durevole: se il processo cade prima, il recupero trova la transazione senza COMMIT, rifà i CLR e finisce
    uint32_t* pages = NULL;
    int npages = 0;
    bool undone = !io_failed() &&
                  wal_undo_tx_cache(g_db.wal, g_db.bp, g_db.exec_ctx.tx_id, g_tx_start, &pages, &npages) == SV_OK;
    bool ok = undone &&
              wal_write(g_db.wal, LOG_ABORT, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, NULL, 0, NULL, 0) == SV_OK;
    if (!ok && !io_failed()) g_db.wal->failed = true;     // (annullamento non riuscito: stato non più certo)
    if (!ok) snprintf(g_tx_err, sizeof(g_tx_err), "ROLLBACK failed: %.300s", io_failed_msg());
    if (!undone) g_chg_losses++;                          // (pagine non più certe: le letture sospese falliscono)
    invalidate_after_cache_undo(g_db.exec_ctx.tx_id, 0, undone);
    if (undone) heap_meta_refresh(g_db.bp, pages, npages);
    free(pages);
    tx_end(false);
    return ok;
}

// Simple savepoint tracking: store name and file offset
static SavepointRec g_savepoints[64];
int g_num_savepoints = 0;   // (dichiarato prima di exec_atomic)

static bool db_savepoint_impl(const char* name) {
    if (!g_db.initialized) return false;
    if (!g_db.exec_ctx.tx_id) return false;
    // stesso nome: sostituisce il precedente (come MySQL), così un SAVEPOINT ripetuto non riempie l'elenco
    for (int i = 0; i < g_num_savepoints; i++) {
        if (strcmp(g_savepoints[i].name, name) == 0) {
            memmove(&g_savepoints[i], &g_savepoints[i + 1], sizeof(g_savepoints[0]) * (size_t)(g_num_savepoints - i - 1));
            g_num_savepoints--;
            break;
        }
    }
    // elenco pieno: errore, mai un savepoint "riuscito" ma non registrato (exec_atomic ci conta
    // per annullare uno statement con trigger fallito)
    if (g_num_savepoints >= 64) return false;
    // Write LOG_SAVEPOINT to WAL
    // nel buffer, senza fsync (niente deve essere su disco prima del COMMIT); la posizione è la fine
    // del record: file + buffer
    if (io_failed() || wal_write(g_db.wal, LOG_SAVEPOINT, g_db.exec_ctx.tx_id, 0,
                                 (SVRID){0,0}, (const uint8_t*)name, (uint32_t)strlen(name) + 1, NULL, 0) != SV_OK) return false;

    // Record offset
    sv_strlcpy(g_savepoints[g_num_savepoints].name, sizeof(g_savepoints[g_num_savepoints].name), name);
    g_savepoints[g_num_savepoints].offset = wal_size(g_db.wal);
    g_savepoints[g_num_savepoints].chg_seq = g_chg_seq;
    g_savepoints[g_num_savepoints].bl_mark = bl_tx_mark(g_bl_tx);
    g_num_savepoints++;
    return true;
}

static bool db_rollback_to_impl(const char* name) {
    if (!g_db.initialized || !g_db.exec_ctx.tx_id) return false;
    if (g_tx_ddl || g_chg_lost) { stmt_gate(); UNSAFE_BUMP(); }
    int sp_idx = -1;
    for (int i = g_num_savepoints - 1; i >= 0; i--) {
        if (strcmp(g_savepoints[i].name, name) == 0) { sp_idx = i; break; }
    }
    if (sp_idx < 0) return false;

    if (io_failed()) return false;
    int64_t sp_off = g_savepoints[sp_idx].offset;
    // annulla le voci della transazione scritte dopo il savepoint (stesso undo del ROLLBACK, con i CLR);
    // il log non si accorcia (dopo il savepoint ci sono anche le voci delle altre transazioni): una
    // voce ROLLBACK_TO dice a ROLLBACK e al recupero che quelle voci sono già state annullate
    int64_t sp64 = (int64_t)sp_off;
    uint32_t* pages = NULL;
    int npages = 0;
    bool undone = wal_undo_tx_cache(g_db.wal, g_db.bp, g_db.exec_ctx.tx_id, sp_off, &pages, &npages) == SV_OK;
    bool ok = undone &&
              wal_write(g_db.wal, LOG_ROLLBACK_TO, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, (const uint8_t*)&sp64, 8, NULL, 0) == SV_OK;
    if (!undone) g_chg_losses++;
    invalidate_after_cache_undo(g_db.exec_ctx.tx_id, g_savepoints[sp_idx].chg_seq, undone);
    if (undone) heap_meta_refresh(g_db.bp, pages, npages);
    free(pages);
    if (!ok) {
        if (!io_failed()) g_db.wal->failed = true;
        return false;
    }
    chg_drop(g_db.exec_ctx.tx_id, g_savepoints[sp_idx].chg_seq, true);
    bl_tx_truncate(g_bl_tx, g_savepoints[sp_idx].bl_mark);
    g_num_savepoints = sp_idx + 1;      // il savepoint resta (come in SQL): ci si può tornare ancora
    return true;
}

// ── Sidebar API ──────────────────────────────────────────────────

static NameList* db_list_databases_impl(void) {
    if (!g_db.initialized || !engine_state_default()->catalog) return NULL;
    Catalog* c  = engine_state_default()->catalog;
    NameList*  nl = SV_ALLOC(NameList);
    nl->count     = c->num_databases;
    nl->names     = SV_ALLOC_N(char*, nl->count);
    nl->extras    = NULL;
    for (int i = 0; i < nl->count; i++) {
        nl->names[i] = sv_strdup(c->databases[i].name);
    }
    return nl;
}

static NameList* db_list_tables_impl(const char* db_name) {
    if (!g_db.initialized) return NULL;
    Database* db = catalog_get_db(engine_state_default()->catalog, db_name);
    if (!db) return NULL;
    NameList* nl = SV_ALLOC(NameList);
    nl->count    = db->num_tables;
    nl->names    = SV_ALLOC_N(char*, nl->count);
    nl->extras   = NULL;
    for (int i = 0; i < nl->count; i++)
        nl->names[i] = sv_strdup(db->tables[i]->name);
    return nl;
}

static NameList* db_list_views_impl(const char* db_name) {
    if (!g_db.initialized) return NULL;
    Database* db = catalog_get_db(engine_state_default()->catalog, db_name);
    if (!db) return NULL;
    NameList* nl = SV_ALLOC(NameList);
    nl->count    = db->num_views;
    nl->names    = SV_ALLOC_N(char*, nl->count);
    nl->extras   = NULL;
    for (int i = 0; i < nl->count; i++)
        nl->names[i] = sv_strdup(db->views[i].name);
    return nl;
}

static NameList* db_list_functions_impl(const char* db_name) {
    if (!g_db.initialized) return NULL;
    Database* db = catalog_get_db(engine_state_default()->catalog, db_name);
    if (!db) return NULL;
    NameList* nl = SV_ALLOC(NameList);
    nl->names    = SV_ALLOC_N(char*, db->num_routines);
    nl->count    = 0;
    nl->extras   = NULL;
    for (int i = 0; i < db->num_routines; i++)
        if (db->routines[i].is_function)
            nl->names[nl->count++] = sv_strdup(db->routines[i].name);
    return nl;
}

static NameList* db_list_triggers_impl(const char* db_name, const char* table) {
    if (!g_db.initialized) return NULL;
    Database* db = catalog_get_db(engine_state_default()->catalog, db_name);
    if (!db) return NULL;
    NameList* nl = SV_ALLOC(NameList);
    nl->names    = SV_ALLOC_N(char*, db->num_triggers);
    nl->count    = 0;
    nl->extras   = NULL;
    for (int i = 0; i < db->num_triggers; i++) {
        if (!table || strcmp(db->triggers[i].table_name, table) == 0)
            nl->names[nl->count++] = sv_strdup(db->triggers[i].name);
    }
    return nl;
}

static ColumnInfo* db_list_columns_impl(const char* db_name, const char* table,
                              int* out_count) {
    *out_count = 0;
    TableSchema* t = catalog_get_table(engine_state_default()->catalog, db_name, table);
    if (!t) return NULL;
    ColumnInfo* cols = SV_ALLOC_N(ColumnInfo, t->num_columns);
    for (int i = 0; i < t->num_columns; i++) {
        sv_strlcpy(cols[i].name, sizeof(cols[i].name), t->columns[i].name);
        if ((t->columns[i].type == SV_TYPE_VARCHAR || t->columns[i].type == SV_TYPE_CHAR) && t->columns[i].size > 0)
            snprintf(cols[i].type, sizeof(cols[i].type), "%s(%d)", datatype_name(t->columns[i].type), t->columns[i].size);
        else
            sv_strlcpy(cols[i].type, sizeof(cols[i].type), datatype_name(t->columns[i].type));
        cols[i].nullable       = t->columns[i].nullable;
        cols[i].primary_key    = t->columns[i].primary_key;
        cols[i].auto_increment = t->columns[i].auto_increment;
        snprintf(cols[i].default_val, sizeof(cols[i].default_val), "%.127s", t->columns[i].default_val);
        cols[i].unique = t->columns[i].unique;
        for (int k = 0; k < t->num_constraints; k++) {
            const Constraint* c = &t->constraints[k];
            if (c->kind == CONS_UNIQUE && c->ncols == 1 && c->cols[0] == i) {
                cols[i].unique = true;
                snprintf(cols[i].unique_name, sizeof(cols[i].unique_name), "%s", c->name);
            }
        }
        for (int k = 0; k < t->num_indexes; k++)
            if (!strcasecmp(t->indexes[k].col_name, t->columns[i].name)) {
                cols[i].indexed = true;
                snprintf(cols[i].index_name, sizeof(cols[i].index_name), "%s", t->indexes[k].name);
            }
    }
    *out_count = t->num_columns;
    return cols;
}

void db_columns_free(ColumnInfo* cols, int count) {
    (void)count; free(cols);
}

void db_namelist_free(NameList* nl) {
    if (!nl) return;
    for (int i = 0; i < nl->count; i++) free(nl->names[i]);
    free(nl->names);
    free(nl->extras);
    free(nl);
}

static const char* db_current_database_impl(void) {
    if (!g_db.initialized) return NULL;
    Database* db = catalog_current_db(engine_state_default()->catalog);
    return db ? db->name : NULL;
}

static SessionInfo* db_session_info_impl(void) {
    SessionInfo* s = SV_ALLOC(SessionInfo);
    const char* db = db_current_database();
    if (s && db) {
        size_t n = strlen(db);
        if (n >= sizeof(s->current_db)) n = sizeof(s->current_db) - 1;
        memcpy(s->current_db, db, n);
        s->current_db[n] = '\0';
    }
    s->tx_id          = g_db.exec_ctx.tx_id;
    s->in_transaction = (s->tx_id != 0);
    s->auto_commit    = engine_state_default()->txm ? engine_state_default()->txm->autocommit : true;
    strncpy(s->server_version, SV_VERSION_STR, 31);
    return s;
}

void db_session_free(SessionInfo* s) { free(s); }

// CREATE TABLE che ricrea la struttura della tabella (dump, "Copy as SQL")
static char* db_get_create_statement_impl(const char* db_name, const char* table) {
    return executor_create_statement(engine_state_default()->catalog, db_name, table, true);
}

static char* db_get_create_statement_nofk_impl(const char* db_name, const char* table) {
    return executor_create_statement(engine_state_default()->catalog, db_name, table, false);
}

static char* db_get_foreign_keys_impl(const char* db_name, const char* table) {
    return executor_fk_statements(engine_state_default()->catalog, db_name, table);
}

void db_free_string(char* s) { free(s); }

void db_shutdown_impl(void) {
    if (!g_db.initialized) return;
    auth_shutdown();
    stats_clear();
    g_session_user[0] = '\0';
    // una transazione lasciata aperta viene annullata (le sue pagine sono già nel buffer)
    if (g_db.exec_ctx.tx_id) db_rollback();
    // Checkpoint finale (log eliminato) solo se tutto è confermato e su disco. Con transazioni ancora
    // aperte in altre sessioni (un thread fermo a metà di una scrittura) le loro pagine possono
    // arrivare sul file: il log resta, e il prossimo avvio le annulla con il recupero. Dopo un errore
    // di I/O non si scrive più niente (le pagine senza il loro log violerebbero la regola del WAL).
    bool clean = false;
    // chiusura a vuoto (nessun record nel log dall'apertura, nessuna pagina da scrivere): il file è già quello
    // dell'ultima chiusura pulita, niente catalogo da riscrivere né fsync (prima ~4 ms di fsync a ogni chiusura
    // anche senza modifiche: 95 aperture al secondo contro le 700 di SQLite)
    bool idle = !io_failed() && g_db.wal && g_db.wal->sequence == g_wal_seq_open && g_open_tx == 0 && !bp_has_dirty(g_db.bp);
    if (idle) {
        executor_seq_flush();                            // (NEXTVAL non scrive nel log)
        clean = true;
    } else if (!io_failed()) {
        executor_seq_flush();                            // sequenze col valore esatto (non la riserva)
        trees_write_ex(true);                            // indici su disco per il prossimo avvio (P1.6)
        bool flushed = wal_flush(g_db.wal) == SV_OK;
        if (flushed) pf_process();                       // le liberazioni pronte: il log ora è tutto su disco
        flushed = flushed && bp_flush_all(g_db.bp) == SV_OK;
        bool cat = cat_save() == SV_OK;
        if (flushed && cat) trees_free_garbage();
        if (flushed) free_list_save();
        clean = flushed && cat && g_open_tx == 0;
        if (!clean) fprintf(stderr, "[SegVault] %s: the transaction log is kept, the next start recovers from it\n",
                            g_open_tx > 0 ? "transactions still open at shutdown" : "the data could not be written to disk");
    }
    g_db.bp->before_write = NULL;          // il log sta per essere chiuso
    g_db.bp->on_link = NULL;
    if (io_failed()) g_db.bp->io_error = true;   // bp_destroy non scrive più pagine
    if (!io_failed()) wal_write_buffer(g_db.wal);
    else g_db.wal->blen = 0;
    // senza log (eliminato qui sotto) il prossimo avvio riparte dall'LSN scritto nell'intestazione del file
    if (clean && !idle && (page_header_write(g_db.db_fd, (uint64_t)wal_size(g_db.wal)) != SV_OK || sv_fsync(g_db.db_fd) != 0)) clean = false;
    wal_destroy(g_db.wal);
    // checkpoint: tutte le modifiche sono su disco, il log non serve più.
    // Al prossimo avvio il recovery lavora solo dopo un arresto anomalo.
    if (clean) { wal_archive_file(g_db.log_path); remove(g_db.log_path); }   // (P4.4: prima nell'archivio)
    // le transazioni delle altre sessioni finiscono qui (il recupero al prossimo avvio le annulla):
    // niente contatori, modifiche in sospeso o lock che sopravvivono al riavvio
    g_open_tx = 0;
    bl_tx_free(g_bl_tx);                        // (righe di transazioni non confermate: annullate dal recupero)
    g_bl_tx = NULL;
    bl_close();
    pf_reset();
    sinc_drop_all();
    for (int i = 0; i < g_nchg; i++) free(g_chg[i].old);
    g_nchg = 0;
    g_nended = 0;
    g_nctab = 0;
    g_ctab_last = -1;
    sv_rw_wr(&g_rv_lock);                       // (viste di lettura: nessuna sopravvive al riavvio)
    g_rv_n = 0;
    atomic_store(&g_ry_live, 0);
    sv_rw_wrunlock(&g_rv_lock);
    memset(&g_rr, 0, sizeof(g_rr));
    lk_reset();
    bp_destroy(g_db.bp);
    txm_destroy(engine_state_default()->txm);
    catalog_free(engine_state_default()->catalog);
    executor_invalidate_indexes();
    heap_tail_reset();      // (i suggerimenti sono di questo buffer pool: il prossimo avvio li rilegge dal catalogo)
    sv_close(g_db.db_fd);   // rilascia anche il lock del file
    g_db.initialized = false;
}

// ── Helper per l'executor ────────────────────────────────────────

QueryResult* result_error(const char* msg) {
    QueryResult* r = make_result();
    r->success = false;
    strncpy(r->error, msg, sizeof(r->error) - 1);
    return r;
}

QueryResult* result_ok(int rows_affected) {
    QueryResult* r = make_result();
    r->success      = true;
    r->rows_affected = rows_affected;
    return r;
}

// ── API pubblica: ogni chiamata tiene il mutex del motore ───────

QueryResult* db_execute_stream(const char* sql, DbRowSink* sink) {
    g_row_sink = sink;
    QueryResult* r = db_execute(sql);
    g_row_sink = NULL;
    return r;
}

QueryResult* db_execute(const char* sql) {
    double t_start = get_time_ms();
    TokenList* tk;
    ParseResult* pr;
    bool pre = g_lock_depth == 0 && parse_outside(sql, &tk, &pr);
    DB_LOCK_SAFE();
    QueryResult* r = pre ? db_execute_parsed(sql, tk, pr, t_start) : db_execute_impl(sql);
    db_unlock();
    return r;
}

int db_last_warning_count(void) {
    return executor_last_warning_count();             // per thread: nessun lock
}
void db_client_local_infile(bool on) {
    executor_client_local_infile(on);
}
void db_warning_clear(void) {
    executor_warnings_clear();
    executor_warnings_finish();
}
void db_warning_set(int code, const char* message) {
    executor_warnings_clear();
    executor_warning(code, "%s", message ? message : "");
    executor_warnings_finish();
}


static void prep_clear(DbPrepared* p) {
    free(p->nodes);
    p->nodes = NULL;
    p->nnodes = 0;
    if (p->parsed) parse_result_free(p->parsed);
    if (p->tokens) lexer_free(p->tokens);
    p->parsed = NULL;
    p->tokens = NULL;
}

static unsigned long long g_prep_runs, g_prep_parses;   // esecuzioni dall'albero, analisi (sotto il lock)

void db_prepared_counts(unsigned long long* runs, unsigned long long* parses) {
    DB_LOCK_SAFE();
    *runs = __atomic_load_n(&g_prep_runs, __ATOMIC_RELAXED);
    *parses = __atomic_load_n(&g_prep_parses, __ATOMIC_RELAXED);
    db_unlock();
}

static bool prep_parse(DbPrepared* p) {
    prep_clear(p);
    __atomic_add_fetch(&g_prep_parses, 1, __ATOMIC_RELAXED);   // (anche col lock in lettura, P1.17)
    p->tokens = lexer_tokenize(p->sql);
    if (!p->tokens) return false;
    int need = 0;
    for (int i = 0; i < p->tokens->count; i++) if (p->tokens->tokens[i].type == TOK_PARAM) need++;
    const Token* t0 = p->tokens->count ? &p->tokens->tokens[0] : NULL;
    bool dml = t0 && (t0->type == TOK_SELECT || t0->type == TOK_INSERT || t0->type == TOK_UPDATE || t0->type == TOK_DELETE ||
                      t0->type == TOK_LPAREN);
    if (!dml) return false;                         // PREPARE / EXECUTE / utenti / DDL / WITH ...: col testo
    parser_params_begin();
    p->parsed = parser_parse(p->tokens);
    p->nnodes = parser_params_end(&p->nodes);
    if (!p->parsed || !p->parsed->success || p->parsed->count != 1) return false;
    StmtType ty = p->parsed->statements[0]->type;
    if (ty != NODE_SELECT && ty != NODE_INSERT && ty != NODE_UPDATE && ty != NODE_DELETE) return false;
    // ogni '?' deve essere diventato almeno un nodo (uno finito in un pezzo di testo dello statement no)
    for (int k = 1; k <= need; k++) {
        bool seen = false;
        for (int i = 0; i < p->nnodes && !seen; i++) seen = p->nodes[i]->param == k;
        if (!seen) return false;
    }
    p->nparams = need;
    p->gen = g_schema_gen;
    p->engine_gen = g_engine_gen;
    return true;
}

DbPrepared* db_prepared_new(const char* sql) {
    if (!sql) return NULL;
    DbPrepared* p = sv_calloc(1, sizeof(DbPrepared));
    p->sql = sv_strdup(sql);
    DB_LOCK_SAFE();
    bool ok = g_db.initialized && prep_parse(p);
    db_unlock();
    if (!ok) { db_prepared_free(p); return NULL; }
    return p;
}

void db_prepared_free(DbPrepared* p) {
    if (!p) return;
    DB_LOCK_SAFE();
    prep_clear(p);
    db_unlock();
    free(p->sql);
    free(p);
}

int db_prepared_params(const DbPrepared* p) { return p ? p->nparams : -1; }

// un valore nel formato di un letterale SQL ("12", "-3.5", "'testo'", "NULL") nel nodo del suo '?'
static bool prep_bind(ASTExpr* e, const char* lit) {
    if (e->type == EXPR_STRING) free(e->str_val);
    e->str_val = NULL;
    e->type = EXPR_NULL;
    e->col_name[0] = '\0';                               // (testo esatto di un decimale: solo se serve, qui sotto)
    if (!lit || !strcmp(lit, "NULL")) return true;
    const char* q = lit;
    bool neg = *q == '-';
    if (neg) q++;
    if (isdigit((unsigned char)*q)) {                     // numero: come parse_primary (oltre 64 bit: decimale)
        char* end;
        errno = 0;
        long long v = strtoll(q, &end, 10);
        if (*end == '\0' && errno != ERANGE) { e->type = EXPR_INT; e->int_val = neg ? -v : v; return true; }
        double d = strtod(q, &end);
        if (*end == '\0') {
            e->type = EXPR_FLOAT;
            e->float_val = neg ? -d : d;
            // senza esponente è un DECIMAL esatto, come lo stesso numero scritto nel testo (AUD-4: prima un double,
            // 12345678901234567.8912 diventava 1.23456789012346e+16 in una colonna DECIMAL)
            if (!strpbrk(q, "eE") && strlen(lit) < sizeof(e->col_name)) sv_strlcpy(e->col_name, sizeof(e->col_name), lit);
            return true;
        }
        return false;
    }
    if (*lit != '\'') return false;
    TokenList* tl = lexer_tokenize(lit);                  // stringa: gli escape come nel testo
    bool ok = tl && tl->count >= 1 && tl->tokens[0].type == TOK_STRING && (tl->count == 1 || tl->tokens[1].type == TOK_EOF);
    if (ok) { e->type = EXPR_STRING; e->str_val = sv_strdup(tl->tokens[0].text); }
    if (tl) lexer_free(tl);
    return ok;
}

QueryResult* db_prepared_exec_stream(DbPrepared* p, const char* const* lits, int n, DbRowSink* sink) {
    g_row_sink = sink;
    QueryResult* r = db_prepared_exec(p, lits, n);
    g_row_sink = NULL;
    return r;
}

QueryResult* db_prepared_exec(DbPrepared* p, const char* const* lits, int n) {
    if (!p || p->broken) return NULL;
    DB_LOCK_SAFE();                               // (lo statement si controlla sotto: passo B)
    if (!g_db.initialized || ((p->gen != g_schema_gen || p->engine_gen != g_engine_gen) && !prep_parse(p))) {
        p->broken = true;
        db_unlock();
        return NULL;
    }
    if (n != p->nparams) { db_unlock(); return NULL; }
    for (int i = 0; i < p->nnodes; i++) {
        int k = p->nodes[i]->param;
        if (k < 1 || k > n || !prep_bind(p->nodes[i], lits[k - 1])) { db_unlock(); return NULL; }
    }
    double t_start = get_time_ms();
    ASTNode* st = p->parsed->statements[0];
    QueryResult* result;
    LockSet* ls = sv_malloc(sizeof(LockSet));
    bool live0 = atomic_load(&g_ry_live) > 0;
    if (!live0 || !stmt_safe(st, p->tokens)) stmt_gate();
    if (!ls) result = result_error("Out of memory");
    else {
        stmt_locks(st, p->tokens, ls, engine_state_default()->catalog->current_db);
        bool plain = stmt_lock_kind(st) == 1 && !locking_read(p->tokens) && !reads_hold_locks();
        uint8_t prior[MAX_STMT_LOCKS];
        if (plain) lk_modes(lock_owner(), ls->r, ls->n, prior);
        int why = acquire_locks(ls, plain);
        bool rr = (why == 0 || why == 3) && rr_wanted(plain, st, p->tokens) && rr_install();
        result = why == 1 || why == 2 || why == 4 || why == 5 ? lock_error(why) : ls->skip ? skip_locked_rows(st, ls) : exec_tracked(st);
        if (rr) rr_uninstall();
        if (live0 && g_holds_stmt && (why == 0 || why == 3)) UNSAFE_BUMP();
        if (why == 3) snapshot_clear();
        if (plain) release_plain_read(ls, prior);
        release_if_autocommit();
        free(ls);
    }
    // un pezzo dello statement rianalizzato dal testo dall'executor ha trovato un '?': si torna al testo
    if (result && !result->success && strstr(result->error, "placeholders work only in prepared statements")) {
        db_result_free(result);
        result = NULL;
        p->broken = true;
    }
    if (result) { result->exec_time_ms = get_time_ms() - t_start; __atomic_add_fetch(&g_prep_runs, 1, __ATOMIC_RELAXED); }
    stmt_tail(true);
    db_unlock();
    return result;
}

QueryResult** db_execute_multi(const char* sql, int* out_count) {
    db_lock();
    UNSAFE_BUMP();                                       // (più statement, anche DDL: non si classificano)
    QueryResult** r = db_execute_multi_impl(sql, out_count);
    db_unlock();
    return r;
}

bool db_begin(void) {
    DB_LOCK_SAFE();
    bool r = db_begin_impl();
    db_unlock();
    return r;
}

bool db_commit(void) {
    DB_LOCK_SAFE();
    bool r = db_commit_impl();
    db_unlock();
    return r;
}

bool db_rollback(void) {
    DB_LOCK_SAFE();
    bool r = db_rollback_impl();
    g_schema_gen++;                               // un ROLLBACK può annullare una DDL
    db_unlock();
    return r;
}

bool db_savepoint(const char* name) {
    DB_LOCK_SAFE();
    bool r = db_savepoint_impl(name);
    db_unlock();
    return r;
}

bool db_rollback_to(const char* name) {
    DB_LOCK_SAFE();
    bool r = db_rollback_to_impl(name);
    db_unlock();
    return r;
}

NameList* db_list_databases(void) {
    DB_LOCK_SAFE();
    NameList* r = db_list_databases_impl();
    db_unlock();
    return r;
}

NameList* db_list_tables(const char* db_name) {
    DB_LOCK_SAFE();
    NameList* r = db_list_tables_impl(db_name);
    db_unlock();
    return r;
}

NameList* db_list_views(const char* db_name) {
    DB_LOCK_SAFE();
    NameList* r = db_list_views_impl(db_name);
    db_unlock();
    return r;
}

NameList* db_list_functions(const char* db_name) {
    DB_LOCK_SAFE();
    NameList* r = db_list_functions_impl(db_name);
    db_unlock();
    return r;
}

NameList* db_list_triggers(const char* db_name, const char* table) {
    DB_LOCK_SAFE();
    NameList* r = db_list_triggers_impl(db_name, table);
    db_unlock();
    return r;
}

ColumnInfo* db_list_columns(const char* db_name, const char* table, int* out_count) {
    DB_LOCK_SAFE();
    ColumnInfo* r = db_list_columns_impl(db_name, table, out_count);
    db_unlock();
    return r;
}

static const char* fk_action_name(int a) {
    switch (a) {
        case FK_RESTRICT: return "RESTRICT";
        case FK_CASCADE: return "CASCADE";
        case FK_SET_NULL: return "SET NULL";
        case FK_SET_DEFAULT: return "SET DEFAULT";
        default: return "NO ACTION";
    }
}

ForeignKeyInfo* db_list_foreign_keys(const char* db_name, int* out_count) {
    *out_count = 0;
    DB_LOCK_SAFE();
    Database* db = db_name ? catalog_get_db(engine_state_default()->catalog, db_name) : NULL;
    int n = 0;
    for (int t = 0; db && t < db->num_tables; t++)
        for (int k = 0; k < db->tables[t]->num_constraints; k++) n += db->tables[t]->constraints[k].kind == CONS_FOREIGN;
    ForeignKeyInfo* out = n ? sv_calloc((size_t)n, sizeof(ForeignKeyInfo)) : NULL;
    for (int t = 0; out && t < db->num_tables; t++) {
        const TableSchema* ts = db->tables[t];
        for (int k = 0; k < ts->num_constraints; k++) {
            const Constraint* c = &ts->constraints[k];
            if (c->kind != CONS_FOREIGN) continue;
            ForeignKeyInfo* f = &out[(*out_count)++];
            snprintf(f->name, sizeof(f->name), "%s", c->name);
            snprintf(f->table, sizeof(f->table), "%s", ts->name);
            snprintf(f->ref_table, sizeof(f->ref_table), "%s", c->ref_table);
            f->ncols = c->ncols > SV_MAX_KEY_COLS ? SV_MAX_KEY_COLS : c->ncols;
            for (int i = 0; i < f->ncols; i++) {
                if (c->cols[i] < ts->num_columns) snprintf(f->cols[i], SV_MAX_NAME_LEN, "%s", ts->columns[c->cols[i]].name);
                snprintf(f->ref_cols[i], SV_MAX_NAME_LEN, "%s", c->ref_cols[i]);
            }
            sv_strlcpy(f->on_delete, sizeof(f->on_delete), fk_action_name(c->on_delete));
            sv_strlcpy(f->on_update, sizeof(f->on_update), fk_action_name(c->on_update));
        }
    }
    db_unlock();
    return out;
}

void db_foreign_keys_free(ForeignKeyInfo* fks) { free(fks); }

bool db_table_info(const char* db_name, const char* table, TableInfo* out, int* num_indexes) {
    memset(out, 0, sizeof(*out));
    DB_LOCK_SAFE();
    TableSchema* t = catalog_get_table(engine_state_default()->catalog, db_name, table);
    if (t) {
        snprintf(out->name, sizeof(out->name), "%s", t->name);
        snprintf(out->engine, sizeof(out->engine), "SegVault");
        snprintf(out->comment, sizeof(out->comment), "%.255s", t->comment);
        out->num_rows = t->num_rows;
        out->size_bytes = (uint64_t)t->num_pages * SV_PAGE_SIZE;
        if (num_indexes) *num_indexes = t->num_indexes;
    }
    db_unlock();
    return t != NULL;
}

// ── sessioni ────────────────────────────────────────────────────



// g_default_session: stato salvato della sessione predefinita; g_active: sessione attiva (NULL = predefinita)

// proprietario dei lock delle tabelle: la sessione attiva (o quella predefinita)
const void* lock_owner(void) { return g_active ? (const void*)g_active : (const void*)&g_default_session; }

// P4.4: il database corrente di una sessione è un indice nel catalogo, che vale finché a quell'indice c'è ancora
// quel nome: dopo un DROP DATABASE di un'altra sessione o un RESTORE si ritrova per nome (-1 se non c'è più).
// Col motore preso (anche solo in lettura)
static int session_db_index(const DbSession* s) {
    const Catalog* c = engine_state_default()->catalog;
    int idx = s->cur_db;
    if (idx < 0 || !c) return idx;                      // nessuno, o information_schema
    if (idx < c->num_databases && (!s->cur_db_name[0] || !strcasecmp(c->databases[idx].name, s->cur_db_name))) return idx;
    if (!s->cur_db_name[0]) return -1;
    for (int i = 0; i < c->num_databases; i++) if (!strcasecmp(c->databases[i].name, s->cur_db_name)) return i;
    return -1;
}

static void sess_set_db(DbSession* s, int idx) {
    const Catalog* c = engine_state_default()->catalog;
    s->cur_db = idx;
    sv_strlcpy(s->cur_db_name, sizeof(s->cur_db_name), c && idx >= 0 && idx < c->num_databases ? c->databases[idx].name : "");
}

void session_save(DbSession* s) {
    sess_set_db(s, engine_state_default()->catalog ? engine_state_default()->catalog->current_db : -1);
    s->tx_id = g_db.exec_ctx.tx_id;
    s->gen = g_engine_gen;
    s->tx_start = g_tx_start;
    s->tx_begin_seq = g_tx_begin_seq;
    s->tx_ddl = g_tx_ddl;
    s->fk_off = !executor_fk_checks();
    s->uvars = executor_uservars();
    executor_session_state(&s->ex);
    s->iso_p1 = g_iso + 1;
    s->iso_next_p1 = g_iso_next + 1;
    s->nsp = g_num_savepoints;
    // solo i savepoint vivi: l'elenco intero sono ~5 KB copiati a ogni cambio di sessione
    memcpy(s->sp, g_savepoints, sizeof(s->sp[0]) * (size_t)g_num_savepoints);
    s->rr_on = g_rr.on; s->rr_S = g_rr.S; s->rr_epoch = g_rr.epoch; s->rr_losses = g_rr.losses;
    sv_strlcpy(s->user, sizeof(s->user), g_session_user);
    s->bl = g_bl_tx;
}

void session_load(const DbSession* s) {
    if (engine_state_default()->catalog) engine_state_default()->catalog->current_db = session_db_index(s);
    bool same = s->gen == g_engine_gen;      // una transazione di prima del riavvio è già stata annullata
    g_db.exec_ctx.tx_id = same ? s->tx_id : 0;
    g_tx_start = same ? s->tx_start : 0;
    g_tx_begin_seq = same ? s->tx_begin_seq : 0;
    g_tx_ddl = same && s->tx_ddl;
    executor_set_fk_checks(!s->fk_off);
    executor_set_uservars(s->uvars);
    executor_set_session_state(&s->ex);
    g_iso = s->iso_p1 ? s->iso_p1 - 1 : 1;
    g_iso_next = s->iso_next_p1 - 1;
    g_iso_next_fresh = false;
    g_num_savepoints = same ? s->nsp : 0;
    memcpy(g_savepoints, s->sp, sizeof(g_savepoints[0]) * (size_t)g_num_savepoints);
    g_rr.on = same && s->rr_on; g_rr.S = s->rr_S; g_rr.epoch = s->rr_epoch; g_rr.losses = s->rr_losses;
    sv_strlcpy(g_session_user, sizeof(g_session_user), s->user);
    g_bl_tx = same ? s->bl : NULL;
    if (!same && s->bl) { bl_tx_free(s->bl); ((DbSession*)s)->bl = NULL; }   // righe di una transazione già annullata
}

DbSession* db_session_new(void) {
    DbSession* s = sv_calloc(1, sizeof(DbSession));
    if (s) { s->cur_db = -1; s->ex.row_count = -1; s->iso_p1 = g_iso_global + 1; s->gen = g_engine_gen; }    // ROW_COUNT() come all'avvio: nessuno statement ancora
    return s;
}

DbSession* db_session_new_temp(void) {
    DbSession* s = sv_calloc(1, sizeof(DbSession));
    if (!s) return NULL;
    s->ex.row_count = -1;                        // come all'avvio: nessuno statement ancora
    s->iso_p1 = g_iso_global + 1;
    s->gen = g_engine_gen;                        // (una sessione nuova è di questo avvio: corsie e letture in parallelo)
    db_lock();
    sess_set_db(s, g_active ? session_db_index(&g_default_session) : (engine_state_default()->catalog ? engine_state_default()->catalog->current_db : -1));
    db_unlock();
    return s;
}

bool db_session_enter(DbSession* s) {
    DB_LOCK_RAW();
    // più sessioni possono avere una transazione aperta: le tabelle le proteggono i lock (locks.h)
    bool busy = g_active && g_active != s;
    if (!busy && s && !g_active) {
        session_save(&g_default_session);
        session_load(s);
        g_active = s;
    }
    if (!busy) g_thr_sess = s;
    db_unlock();
    return !busy;
}

bool db_session_enter_hold(DbSession* s) {
    if (g_lock_depth) return db_session_enter(s);   // (già dentro: come prima)
    DB_LOCK_RAW();
    bool busy = g_active && g_active != s;
    if (busy) { db_unlock(); return false; }
    if (s && !g_active) {
        session_save(&g_default_session);
        session_load(s);
        g_active = s;
    }
    g_thr_sess = s;
    g_hold = 1;
    return true;
}

void db_session_leave_release(DbSession* s) {
    if (!g_hold) { db_session_leave(s); return; }
    bool left = false;
    if (s && g_active == s) {
        session_save(s);
        session_load(&g_default_session);
        g_active = NULL;
        left = true;
    }
    if (g_thr_sess == s) g_thr_sess = NULL;
    g_hold = 0;
    db_unlock();
    if (left) lk_notify();
}

void db_session_leave(DbSession* s) {
    if (!s) return;
    DB_LOCK_RAW();
    bool left = false;
    if (g_active == s) {
        session_save(s);
        session_load(&g_default_session);
        g_active = NULL;
        left = true;
    }
    if (g_thr_sess == s) g_thr_sess = NULL;
    db_unlock();
    if (left) lk_notify();                       // chi aspetta di entrare (db_session_wait) riprova subito
}

unsigned long long db_session_seq(void) { return lk_sess_seq(); }
void db_session_wait(unsigned long long seq, int max_ms) { lk_wait_sess(seq, max_ms); }

void db_session_end(DbSession* s) {
    if (!s) return;
    // una sessione ancora attiva (chi l'ha usata non ha chiamato db_session_leave) esce prima: altrimenti g_active
    // resterebbe su memoria liberata, e chi rientra nel motore dopo un'attesa (lock, group commit) aspetterebbe per sempre
    DB_LOCK_RAW();
    bool was_active = g_active == s;
    db_unlock();
    if (was_active) db_session_leave(s);
    if (s->tx_id && db_session_enter(s)) {
        db_rollback();
        db_session_leave(s);
    }
    lk_release_all(s);                          // anche i lock di letture senza transazione
    lk_named_release_all(s);                    // e i lock con nome (GET_LOCK), come alla chiusura di una connessione
    DB_LOCK_RAW();
    if (s->rr_on && s->gen == g_engine_gen) rv_unregister(s->rr_S);   // (vista REPEATABLE READ rimasta: transazione non annullata)
    s->rr_on = false;
    if (g_active != s) executor_uservars_free(s->uvars);   // (se attiva, le libera session_save al prossimo cambio)
    else { executor_set_uservars(NULL); executor_uservars_free(s->uvars); }
    if (g_active != s) bl_tx_free(s->bl);
    else { bl_tx_free(g_bl_tx); g_bl_tx = NULL; }
    s->bl = NULL;
    db_unlock();
    free(s);
}

bool db_session_in_transaction(const DbSession* s) { return s && s->tx_id != 0; }

bool db_session_blocked(void) { return false; }   // le transazioni non si escludono più a vicenda

// ── letture in parallelo ────────────────────────────────────────

// flag della definizione di colonna del protocollo MySQL (NOT_NULL 1, PRI_KEY 2, UNIQUE_KEY 4, MULTIPLE_KEY 8,
// UNSIGNED 32, AUTO_INCREMENT 512) per una colonna di tabella; 0 se la tabella o la colonna non esistono (P2.8)
int db_column_int_width(const char* db, const char* table, const char* column, bool* display1) {
    if (display1) *display1 = false;
    if (!g_db.initialized || !db || !db[0] || !table || !table[0] || !column || !column[0]) return 0;
    bool locked = db_rd_lock();
    int w = 0;
    TableSchema* t = catalog_get_table(engine_state_default()->catalog, db, table);
    for (int i = 0; t && i < t->num_columns; i++) {
        const Column* c = &t->columns[i];
        if (strcasecmp(c->name, column) || c->type != SV_TYPE_INT) continue;
        static const char* const N[] = { "tinyint", "smallint", "mediumint" };
        for (int k = 0; k < 3 && !w; k++) {
            size_t l = strlen(N[k]);
            if (!strncasecmp(c->sqltype, N[k], l) && !isalnum((unsigned char)c->sqltype[l])) {
                w = k + 1;
                if (display1 && k == 0) { const char* p = c->sqltype + l; while (*p == ' ') p++; *display1 = !strncmp(p, "(1)", 3); }
            }
        }
        break;
    }
    db_rd_unlock(locked);
    return w;
}

unsigned db_column_flags(const char* db, const char* table, const char* column) {
    if (!g_db.initialized || !db || !db[0] || !table || !table[0] || !column || !column[0]) return 0;
    bool locked = db_rd_lock();
    unsigned fl = 0;
    TableSchema* t = catalog_get_table(engine_state_default()->catalog, db, table);
    int ci = -1;
    for (int i = 0; t && i < t->num_columns && ci < 0; i++) if (!strcasecmp(t->columns[i].name, column)) ci = i;
    if (ci >= 0) {
        const Column* c = &t->columns[ci];
        if (!c->nullable || c->primary_key) fl |= 1;
        if (c->primary_key) fl |= 2;
        if (c->unique) fl |= 4;
        if (c->flags & COLF_UNSIGNED) fl |= 32;
        if (c->auto_increment) fl |= 512;
        for (int k = 0; k < t->num_constraints; k++) {
            const Constraint* cs = &t->constraints[k];
            if (cs->kind != CONS_PRIMARY && cs->kind != CONS_UNIQUE) continue;
            for (int j = 0; j < cs->ncols; j++)
                if (cs->cols[j] == ci) {
                    if (cs->kind == CONS_PRIMARY) fl |= 2 | 1;
                    else if (cs->ncols == 1) fl |= 4;
                    else if (j == 0) fl |= 8;
                }
        }
        for (int k = 0; k < t->num_indexes; k++) {
            const Index* ix = &t->indexes[k];
            if (strcasecmp(ix->col_name, column)) continue;   // prima colonna dell'indice
            bool single = ix->ncols <= 1;
            if (ix->unique && single) fl |= 4;
            else if (!(fl & 2)) fl |= 8;
        }
        if (fl & 2) fl &= ~(unsigned)(4 | 8);                  // come MySQL: la chiave primaria vince
        else if (fl & 4) fl &= ~(unsigned)8;
    }
    db_rd_unlock(locked);
    return fl;
}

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
        idx = !strcasecmp(dbname, "information_schema") ? CATALOG_DB_INFOSCHEMA : -1;
        for (int i = 0; i < engine_state_default()->catalog->num_databases; i++) if (!strcasecmp(engine_state_default()->catalog->databases[i].name, dbname)) idx = i;
    }
    // solo una SELECT, in un database esistente, con un utente che esiste; il resto va per la via normale
    bool ok = parsed && parsed->success && parsed->count == 1 && parsed->statements[0]->type == NODE_SELECT &&
              parsed->statements[0]->select_stmt.num_into == 0 && parsed->statements[0]->nqual_dbs <= 1 &&
              (!dbname || !dbname[0] || idx >= 0 || idx == CATALOG_DB_INFOSCHEMA) && (!user || !user[0] || auth_user_exists(user));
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
    bool infos = false;
    if (ok && !parsed->statements[0]->qual_db[0] && idx == CATALOG_DB_INFOSCHEMA &&
        (parsed->statements[0]->type == NODE_SELECT || parsed->statements[0]->type == NODE_EXPLAIN)) infos = true;   // USE information_schema
    if (ok && parsed->statements[0]->qual_db[0]) {           // shop.prodotto: il database dello statement
        int q = qual_db_index(parsed->statements[0], idx, err, sizeof(err));
        if (q == QUAL_INFOSCHEMA) infos = true;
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
            executor_set_infoschema(true);
            sv_strlcpy(g_see_user, sizeof(g_see_user), user ? user : "");
            executor_set_db_filter(user && user[0] ? see_db_of_session : NULL);
        }
        if (!infos && user && user[0] && !auth_check(user, parsed->statements[0], dn, err, sizeof(err))) r = result_error(err);
        else {
            catalog_set_thread_db(idx);
            sv_scan_set_deadline(timeout_ms > 0 ? t0 + timeout_ms : 0);
            ExecCtx ctx = g_db.exec_ctx;              // copia: nessuna transazione, niente stato condiviso
            ctx.tx_id = 0;
            ctx.user = user && user[0] ? user : NULL;  // permessi di chi legge (non della sessione attiva)
            ctx.priv_off = 0;
            ctx.auth_hook = NULL;
            ExecRowSink es;                           // righe a blocchi verso chi le ha chieste (P1.14)
            if (sink) { es.ud = sink->ud; es.begin = sink->begin; es.rows = sink->rows; executor_set_stream_sink(&es); }
            r = executor_run(&ctx, parsed->statements[0]);
            if (sink) executor_set_stream_sink(NULL);
            bool late = timeout_ms > 0 && get_time_ms() > t0 + timeout_ms && (!r || !r->success);
            sv_scan_set_deadline(0);
            catalog_set_thread_db(-2);
            executor_set_infoschema(false);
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
//  - dalle altre corsie sulla stessa tabella il lock X della tabella (lk_try, senza attesa).
// Tutto si prova senza aspettare: qualunque condizione manchi (tabella con chiavi esterne, alberi su disco, colonne
// generate, trigger, log binario, archivio del log, transazioni aperte, manutenzione dovuta, una riga che non sta
// nel suo posto: g_lane_bail) e lo statement va per la via normale, prima di aver scritto qualcosa. Le voci del log
// hanno tx 0 come quelle di un autocommit; l'fsync (synchronous FULL / NORMAL) è quello di gruppo, fuori da tutto
// tranne il lock della tabella: chi legge non vede la riga prima che sia su disco
// Corsie che stanno eseguendo lo statement: le loro voci arrivano tra poco nel buffer del log. Prima della write()
// una corsia aspetta un attimo (al più LANE_DELAY_SPINS pause della CPU, come commit_delay di PostgreSQL) che le altre
// finiscano, così una sola write() porta le voci di tutte: su btrfs le write() sullo stesso file vanno in fila e
// sono il costo che limita le corsie. L'attesa finisce appena nessuna corsia è più in esecuzione; i risultati sono
// piatti tra 500 e 20000 pause
static _Atomic int g_lanes_busy;
#ifndef LANE_DELAY_SPINS
#define LANE_DELAY_SPINS 2000
#endif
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
         g_open_tx == 0 && atomic_load(&g_ry_live) == 0 && g_npf == 0 && !bl_enabled() && !wal_archive_dir() && !io_failed() &&
         g_sync_mode >= 0 && !checkpoint_due() && (!user || !user[0] || auth_check(user, st, d->name, err, sizeof(err)));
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
        req[0].mode = LK_X;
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
        g_lane = true;
        g_lane_bail = false;
        atomic_fetch_add_explicit(&g_lanes_busy, 1, memory_order_relaxed);
        r = executor_run(&ctx, st);
        atomic_fetch_sub_explicit(&g_lanes_busy, 1, memory_order_release);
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

// nome del database corrente di una sessione non attiva ("" = nessuno)
void db_session_db(const DbSession* s, char* out, size_t n) {
    if (n) out[0] = '\0';
    if (!s || !g_db.initialized || !n) return;
    bool lk = db_rd_lock();
    int idx = session_db_index(s);
    if (idx >= 0) sv_strlcpy(out, n, engine_state_default()->catalog->databases[idx].name);
    else if (idx == CATALOG_DB_INFOSCHEMA) sv_strlcpy(out, n, "information_schema");
    db_rd_unlock(lk);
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

// USE di una sessione che non è nel motore (login, COM_INIT_DB): basta il lock in lettura. false = errore in err
bool db_session_use(DbSession* s, const char* name, const char* user, char* err, size_t errn) {
    if (!s || !name || !g_db.initialized) { snprintf(err, errn, "Database not found"); return false; }
    bool lk = db_rd_lock();
    int idx = !strcasecmp(name, "information_schema") ? CATALOG_DB_INFOSCHEMA : -1;   // (P4.5)
    for (int i = 0; i < engine_state_default()->catalog->num_databases; i++) if (!strcasecmp(engine_state_default()->catalog->databases[i].name, name)) idx = i;
    bool ok = idx >= 0 || idx == CATALOG_DB_INFOSCHEMA;
    if (!ok) snprintf(err, errn, "Database not found");
    if (ok && user && user[0]) {
        ASTNode* u = sv_calloc(1, sizeof(ASTNode));          // lo stesso controllo dello statement USE
        if (!u) { ok = false; snprintf(err, errn, "Out of memory"); }
        else {
            u->type = NODE_USE;
            sv_strlcpy(u->use_stmt.db_name, sizeof(u->use_stmt.db_name), name);
            int ci = session_db_index(s);
            const char* cur = ci >= 0 ? engine_state_default()->catalog->databases[ci].name : "";
            ok = auth_user_exists(user) && auth_check(user, u, cur, err, errn);
            if (!ok && !err[0]) snprintf(err, errn, "The user no longer exists");
            free(u);
        }
    }
    if (ok) sess_set_db(s, idx);
    db_rd_unlock(lk);
    return ok;
}

bool db_engine_stats(DbEngineStats* out) {
    memset(out, 0, sizeof(*out));
    DB_LOCK_SAFE();
    bool ok = g_db.initialized && g_db.bp;
    if (ok) {
        BufferStats stv;
        bp_stats(g_db.bp, &stv);
        const BufferStats* st = &stv;
        out->page_size = SV_PAGE_SIZE;
        out->db_pages = (long long)(sv_lseek(g_db.bp->db_fd, 0, SEEK_END) / SV_PAGE_SIZE);
        out->pool_frames = g_db.bp->capacity;
        out->pool_used = g_db.bp->num_used;
        out->pool_requests = st->requests;
        out->pool_hits = st->hits;
        out->pool_misses = st->misses;
        out->pool_evictions = st->evictions;
        out->pages_written = st->dirty_writes;
        out->wal_bytes = g_db.wal ? (long long)wal_bytes(g_db.wal) : 0;
        out->wal_records = g_db.wal ? (unsigned long long)g_db.wal->sequence : 0;
        out->checkpoints = g_db.wal ? (unsigned long long)g_db.wal->checkpoints : 0;
        gc_stats(&out->log_group_fsyncs, &out->log_group_waits);
        out->databases = engine_state_default()->catalog ? engine_state_default()->catalog->num_databases : 0;
        for (int i = 0; engine_state_default()->catalog && i < engine_state_default()->catalog->num_databases; i++) out->tables += engine_state_default()->catalog->databases[i].num_tables;
        out->in_transaction = g_db.exec_ctx.tx_id != 0;
        for (int i = 0; engine_state_default()->txm && i < engine_state_default()->txm->num_transactions; i++) if (engine_state_default()->txm->transactions[i].active) out->open_transactions++;
    }
    lk_stats(&out->lock_waits, &out->deadlocks);
    db_unlock();
    return ok;
}

// (ingresso sicuro: cambia solo lo stato della sessione. Con db_lock ogni statement di scrittura del server, che lo
// chiama prima di eseguire, aspettava la fine di tutte le letture lunghe sospese e intanto nessuna lettura poteva
// cedere: con 12 letture da 17 ms, 124 trasferimenti in 10 s invece di 147 000, P3.15)
bool db_set_user(const char* name) {
    DB_LOCK_SAFE();
    bool ok = !name || !name[0] || auth_user_exists(name);
    if (ok) snprintf(g_session_user, sizeof(g_session_user), "%.63s", name ? name : "");
    db_unlock();
    return ok;
}

const char* db_session_user(void) {               // copia sotto il lock (g_session_user cambia con la sessione attiva)
    static _Thread_local char buf[sizeof(g_session_user)];
    DB_LOCK_SAFE();
    sv_strlcpy(buf, sizeof(buf), g_session_user);
    db_unlock();
    return buf;
}

// l'hash della password (PBKDF2, 100 000 giri) si calcola fuori dal lock del motore: un'ondata di login
// sbagliati non ferma più le query di tutti. Dopo una verifica riuscita, sotto il lock: si ricontrolla che sale
// e hash siano ancora quelli (password cambiata o utente eliminato nel frattempo), si ricorda SHA256(SHA256(pw))
// per caching_sha2_password e un hash di formato vecchio si rifà
bool db_login(const char* name, const char* password) {
    if (!name || !name[0] || !password) return false;
    char salt[33], hash[AUTH_HASH_MAX];
    DB_LOCK_SAFE();
    bool found = auth_user_secret(name, salt, hash);
    db_unlock();
    bool ok = found && auth_password_matches(salt, hash, password);
    if (ok) {
        DB_LOCK_SAFE();
        char s2[33], h2[AUTH_HASH_MAX];
        ok = auth_user_secret(name, s2, h2) && !strcmp(s2, salt) && !strcmp(h2, hash);
        if (ok) auth_password_verified(name, salt, hash, password);
        db_unlock();
    }
    memset(hash, 0, sizeof(hash));
    return ok;
}

int db_login_sha2(const char* user, const uint8_t nonce[20], const uint8_t* resp, size_t rlen) {
    DB_LOCK_SAFE();
    int r = user && user[0] ? auth_login_sha2(user, nonce, resp, rlen) : 0;
    db_unlock();
    return r;
}

bool db_user_has_native(const char* user) {
    DB_LOCK_SAFE();
    bool r = user && auth_has_native(user);
    db_unlock();
    return r;
}

unsigned long db_users_version(void) {
    DB_LOCK_SAFE();
    unsigned long v = auth_users_version();
    db_unlock();
    return v;
}

int db_login_native(const char* user, const uint8_t scramble[20], const uint8_t* resp, size_t rlen) {
    DB_LOCK_SAFE();
    int r = user && user[0] ? auth_login_native(user, scramble, resp, rlen) : 0;
    db_unlock();
    return r;
}

bool db_user_can_see(const char* user, const char* db, const char* table) {
    if (!user || !user[0]) return true;
    DB_LOCK_SAFE();
    bool r = table ? auth_privs(user, db, table) != 0 : auth_can_see_db(user, db);
    db_unlock();
    return r;
}

bool db_endpoint_runas(const char* db, const char* definer, char* user_out, size_t un, bool* may_public,
                       char* err, size_t errn) {
    user_out[0] = '\0';
    *may_public = true;
    db_lock();
    bool ok = true;
    if (auth_user_count() == 0) {}                     // nessun utente: tutti hanno tutti i permessi
    else if (definer && definer[0]) {                  // salvato da un utente: i suoi permessi
        if (!auth_user_exists(definer)) {
            snprintf(err, errn, "the user who saved this endpoint ('%.63s') no longer exists", definer);
            ok = false;
        } else {
            sv_strlcpy(user_out, un, definer);
            *may_public = auth_is_admin(definer);
        }
    } else if (definer) {}                             // "" = salvato da root (token, GUI)
    // senza autore registrato (tabella di prima della 1.3): tutti i permessi solo se nessun utente
    // che non sia amministratore può averla scritta
    else if (!auth_only_admins(db, AUTH_ENDPOINTS_TABLE, AUTH_INSERT | AUTH_UPDATE | AUTH_ALTER | AUTH_DROP)) {
        snprintf(err, errn, AUTH_ENDPOINTS_TABLE " in '%.63s' can be changed by users who are not administrators, and this "
                 "endpoint has no author: an administrator must run ALTER TABLE " AUTH_ENDPOINTS_TABLE
                 " ADD COLUMN definer VARCHAR(64) and save the endpoint again", db);
        ok = false;
    }
    db_unlock();
    return ok;
}

size_t db_value_bytes(const char* v, char* out) { return v ? sv_bin_decode(v, strlen(v), out) : 0; }

void db_set_cache_size(long mb) { g_cache_mb = mb > 0 ? mb : 0; }
long db_cache_size(void) { return g_db.bp ? (long)((long long)g_db.bp->capacity * SV_PAGE_SIZE / (1024 * 1024)) : g_cache_mb; }

bool db_set_synchronous(const char* mode) {
    for (int i = 0; i < 3; i++)
        if (mode && !strcasecmp(mode, SYNC_NAMES[i])) { db_lock(); g_sync_mode = i; db_unlock(); return true; }
    return false;
}

const char* db_synchronous(void) { return SYNC_NAMES[g_sync_mode]; }
const char* db_isolation(bool global) { return ISO_NAMES[global ? g_iso_global : g_iso]; }

void db_set_thread_cancel(atomic_int* flag) { sv_scan_set_cancel(flag); }

// colonne di una SELECT senza eseguirla (PREPARE del protocollo MySQL): niente righe lette, nessun lock,
// nessun effetto (NEXTVAL, funzioni dell'utente, FOR UPDATE). NULL se non è una SELECT sola
QueryResult* db_describe(const char* sql) {
    if (!g_db.initialized || !sql) return NULL;
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r = NULL;
    if (pr && !pr->success) r = result_error(pr->error);
    else if (pr && pr->count == 1 && pr->statements[0]->type == NODE_SELECT && pr->statements[0]->select_stmt.num_into == 0) {
        DB_LOCK_SAFE();
        char err[300];
        if (g_session_user[0] && !auth_check(g_session_user, pr->statements[0], cur_db_name(), err, sizeof(err))) r = result_error(err);
        else {
            g_db.exec_ctx.user = g_session_user[0] ? g_session_user : NULL;
            g_db.exec_ctx.priv_off = 0;
            executor_set_describe(true);
            r = executor_run(&g_db.exec_ctx, pr->statements[0]);
            executor_set_describe(false);
        }
        db_unlock();
    }
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return r;
}

void db_sync_tick(void) {
    if (g_lock_depth) return;                        // (per thread) questo thread ha già il motore
    if (!sv_rw_trywr(&g_writer_mx)) return;          // il motore è occupato: lo statement successivo farà il sync
    if (!sv_rw_trywr(&g_db_rw)) { sv_rw_wrunlock(&g_writer_mx); return; }
    g_lock_depth = 1;
    // g_db.initialized si legge solo con il motore: db_shutdown lo azzera tenendolo (TSan: lettura prima del lock)
    if (g_db.initialized) {
        double now = get_time_ms();
        if (g_sync_mode >= 1 && g_db.wal && g_db.wal->unsynced && !g_db.exec_ctx.tx_id && !io_failed() &&
            now - g_last_sync >= SYNC_NORMAL_MS && wal_flush(g_db.wal) == SV_OK) g_last_sync = now;
        pf_process();                                // catene liberate ora che il log è su disco
    }
    db_unlock();
}

bool db_has_users(void) {
    DB_LOCK_SAFE();
    bool r = auth_user_count() > 0;
    db_unlock();
    return r;
}

int db_list_users(DbUserInfo* out, int max) {
    DB_LOCK_SAFE();
    int n = 0;
    for (int i = 0; i < auth_user_count() && n < max; i++) {
        const char* u = auth_user_name(i);
        sv_strlcpy(out[n].name, sizeof(out[n].name), u);
        out[n].admin = auth_is_admin(u);
        n++;
    }
    db_unlock();
    return n;
}

unsigned db_user_grant(const char* user, const char* db, const char* table) {
    db_lock();
    unsigned p = auth_grant_on(user, db, table);
    db_unlock();
    return p;
}

int db_user_table_grants(const char* user, char (*db)[SV_MAX_NAME_LEN], char (*table)[SV_MAX_NAME_LEN], unsigned* privs, int max) {
    DB_LOCK_SAFE();
    int n = 0;
    for (int i = 0; i < auth_grant_count(user) && n < max; i++) {
        unsigned p;
        if (auth_grant_at(user, i, db[n], table[n], &p)) { privs[n] = p; n++; }
    }
    db_unlock();
    return n;
}

// Il nome vive nel catalogo (Catalog.databases, riallocato da CREATE DATABASE e compattato da DROP DATABASE): si
// copia sotto il lock in un buffer del thread, mai un puntatore nel catalogo oltre il lock (CR-A5). Quattro buffer
// a rotazione: il valore resta valido anche dopo altre tre chiamate dello stesso thread.
const char* db_current_database(void) {
    static _Thread_local char buf[4][SV_MAX_NAME_LEN];
    static _Thread_local unsigned next;
    char* out = buf[next++ & 3];
    DB_LOCK_SAFE();
    const char* r = db_current_database_impl();
    if (r) sv_strlcpy(out, SV_MAX_NAME_LEN, r);
    db_unlock();
    return r ? out : NULL;
}

SessionInfo* db_session_info(void) {
    DB_LOCK_SAFE();
    SessionInfo* r = db_session_info_impl();
    db_unlock();
    return r;
}

char* db_get_create_statement(const char* db_name, const char* table) {
    DB_LOCK_SAFE();
    char* r = db_get_create_statement_impl(db_name, table);
    db_unlock();
    return r;
}

char* db_get_create_statement_nofk(const char* db_name, const char* table) {
    DB_LOCK_SAFE();
    char* r = db_get_create_statement_nofk_impl(db_name, table);
    db_unlock();
    return r;
}

// viste, trigger, procedure ed eventi del database come istruzioni SQL (per il dump)
// il testo SQL contiene la parola name (non dentro un'altra parola; senza distinzione maiuscole/minuscole)?
static bool sql_mentions(const char* sql, const char* name) {
    size_t nl = strlen(name);
    for (const char* p = sql; nl && *p; p++) {
        if (strncasecmp(p, name, nl)) continue;
        bool before = p > sql && (isalnum((unsigned char)p[-1]) || p[-1] == '_');
        bool after = isalnum((unsigned char)p[nl]) || p[nl] == '_';
        if (!before && !after) return true;
    }
    return false;
}

static char* db_get_objects_sql_impl(const char* db_name, int what) {
    Database* db = g_db.initialized ? catalog_get_db(engine_state_default()->catalog, db_name) : NULL;
    if (!db) return NULL;
    SvStrBuf out = {0};                                   // buffer comune (CR-B2)
    // viste in ordine di dipendenza: una vista va dopo quelle che nomina (ciascuna viene controllata
    // quando si ricrea); con un ciclo apparente si prosegue nell'ordine del catalogo
    bool* done = what == 0 ? sv_calloc((size_t)db->num_views + 1, 1) : NULL;
    for (int left = what == 0 ? db->num_views : 0; left > 0; ) {
        int pick = -1;
        for (int i = 0; i < db->num_views && pick < 0; i++) {
            if (done[i]) continue;
            bool ready = true;
            for (int j = 0; j < db->num_views && ready; j++)
                if (j != i && !done[j] && sql_mentions(db->views[i].definition, db->views[j].name)) ready = false;
            if (ready) pick = i;
        }
        for (int i = 0; i < db->num_views && pick < 0; i++) if (!done[i]) pick = i;
        done[pick] = true;
        left--;
        svsb_printf(&out, "CREATE VIEW `%s` AS %s;\n", db->views[pick].name, db->views[pick].definition);   // nomi tra backtick (dump rieseguito)
    }
    free(done);
    for (int i = 0; what == 1 && i < db->num_triggers; i++) {
        TriggerSchema* t = &db->triggers[i];
        svsb_printf(&out, "CREATE TRIGGER `%s` %s %.15s ON `%s` %s;\n", t->name, t->before ? "BEFORE" : "AFTER", t->event, t->table_name, t->body);
    }
    for (int i = 0; what == 2 && i < db->num_routines; i++) {
        svsb_printf(&out, "CREATE %s `%s`%s;\n", db->routines[i].is_function ? "FUNCTION" : "PROCEDURE", db->routines[i].name, db->routines[i].body);
    }
    for (int i = 0; what == 3 && i < db->num_events; i++) {          // P4.1: eventi, nell'ora locale (come NOW())
        const EventSchema* e = &db->events[i];
        char ts[3][32];
        const int64_t T[3] = { e->unit[0] ? e->starts : e->execute_at, e->ends, 0 };
        for (int k = 0; k < 2; k++) {
            time_t t = (time_t)T[k];
            struct tm tm;
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            strftime(ts[k], sizeof(ts[k]), "%Y-%m-%d %H:%M:%S", &tm);
        }
        svsb_printf(&out, "CREATE EVENT `%s` ON SCHEDULE ", e->name);
        if (e->unit[0]) {
            svsb_printf(&out, "EVERY '%s' %s STARTS '%s'", e->interval, e->unit, ts[0]);
            if (e->ends) svsb_printf(&out, " ENDS '%s'", ts[1]);
        } else svsb_printf(&out, "AT '%s'", ts[0]);
        svsb_printf(&out, " ON COMPLETION %sPRESERVE %s", e->preserve ? "" : "NOT ",
                    e->status == 1 ? "ENABLE" : e->status == 2 ? "DISABLE ON SLAVE" : "DISABLE");
        if (e->comment[0]) {
            svsb_printf(&out, " COMMENT '");
            for (const char* c = e->comment; *c; c++) svsb_printf(&out, *c == '\'' ? "''" : *c == '\\' ? "\\\\" : "%c", *c);
            svsb_printf(&out, "'");
        }
        svsb_printf(&out, " DO %s;\n", e->body);
    }
    return svsb_take(&out);
}

char* db_get_objects_sql(const char* db_name, int what) {
    DB_LOCK_SAFE();
    char* r = db_get_objects_sql_impl(db_name, what);
    db_unlock();
    return r;
}


// ── chiavi esterne, eventi, avvio e chiusura ──
char* db_get_foreign_keys(const char* db_name, const char* table) {
    DB_LOCK_SAFE();
    char* r = db_get_foreign_keys_impl(db_name, table);
    db_unlock();
    return r;
}

// ── P4.1: pianificatore degli eventi ──
// Un thread parte con il primo evento (all'avvio se il catalogo ne ha, o alla prima CREATE EVENT): dorme fino alla
// prossima esecuzione (al massimo un secondo per volta, senza entrare nel motore), poi in una sessione sua esegue
// ogni corpo dovuto come CALL interna (lock, transazione, errori come una procedura) coi permessi di chi l'ha creato
static BgThread*   g_ev_thread;
static atomic_bool g_ev_stop;
static long long   g_ev_since;             // avvio del motore: le esecuzioni perse da spento non si recuperano
static atomic_llong g_ev_next;             // prossima esecuzione di tutti gli eventi (0 = nessuna)


static bool ev_push(EvItem** v, int* n, int* cap, const char* db, const EventSchema* e) {
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 8;
        EvItem* nv = sv_try_realloc(*v, sizeof(EvItem) * (size_t)nc);
        if (!nv) return false;
        *v = nv;
        *cap = nc;
    }
    EvItem* it = &(*v)[(*n)++];
    sv_strlcpy(it->db, sizeof(it->db), db);
    sv_strlcpy(it->name, sizeof(it->name), e->name);
    sv_strlcpy(it->definer, sizeof(it->definer), e->definer);
    it->preserve = e->preserve != 0;
    return true;
}

static EventSchema* ev_lookup(const char* db, const char* name) {
    Database* d = catalog_get_db(engine_state_default()->catalog, db);
    for (int i = 0; d && i < d->num_events; i++) if (!strcasecmp(d->events[i].name, name)) return &d->events[i];
    return NULL;
}

static void ev_quote(char* out, size_t n, const char* name) {   // `nome` con i ` raddoppiati
    size_t o = 0;
    if (o + 1 < n) out[o++] = '`';
    for (const char* p = name; *p && o + 3 < n; p++) { if (*p == '`') out[o++] = '`'; out[o++] = *p; }
    if (o + 1 < n) out[o++] = '`';
    out[o] = '\0';
}

static QueryResult* ev_sql(const char* db, const char* fmt, const char* name) {
    char q[300], qd[140], qn[140];
    ev_quote(qd, sizeof(qd), db);
    ev_quote(qn, sizeof(qn), name);
    snprintf(q, sizeof(q), "USE %s", qd);
    QueryResult* r = db_execute(q);
    if (!r || !r->success) return r;
    db_result_free(r);
    snprintf(q, sizeof(q), fmt, qn);
    return db_execute(q);
}

int db_events_run(long long now) {
    DbSession* s = db_session_new();
    if (!s) return 0;
    // il motore resta preso per tutta la passata (enter_hold): con db_session_enter una query della sessione
    // predefinita (la GUI) poteva entrare fra due istruzioni dell'evento e girare con lo stato di questa sessione
    // (senza database corrente, con l'utente dell'evento). Attese dei lock e fsync escono comunque dal motore
    for (;;) {
        unsigned long long seq = db_session_seq();
        if (db_session_enter_hold(s)) break;
        if (atomic_load(&g_ev_stop)) { db_session_end(s); return 0; }
        db_session_wait(seq, 100);
    }
    int ran = 0;
    EvItem *run = NULL, *fin = NULL;
    int nrun = 0, caprun = 0, nfin = 0, capfin = 0;
    if (g_db.initialized && engine_state_default()->catalog) {
        for (int d = 0; d < engine_state_default()->catalog->num_databases; d++) {
            Database* db = &engine_state_default()->catalog->databases[d];
            for (int i = 0; i < db->num_events; i++) {
                long long nx = executor_event_next(&db->events[i], g_ev_since);
                if (nx == -1) ev_push(&fin, &nfin, &capfin, db->name, &db->events[i]);
                else if (nx > 0 && nx <= now) ev_push(&run, &nrun, &caprun, db->name, &db->events[i]);
            }
        }
    }
    for (int i = 0; i < nrun; i++) {
        EvItem* it = &run[i];
        if (!db_set_user(it->definer[0] ? it->definer : NULL)) {
            fprintf(stderr, "[SegVault] event %s.%s not run: its definer '%s' no longer exists\n", it->db, it->name, it->definer);
        } else {
            char nm[SV_MAX_NAME_LEN + 1];
            snprintf(nm, sizeof(nm), "\x1e%s", it->name);
            QueryResult* r = ev_sql(it->db, "CALL %s", nm);
            if (!r || !r->success) fprintf(stderr, "[SegVault] event %s.%s failed: %s\n", it->db, it->name, r ? r->error : "out of memory");
            else ran++;
            db_result_free(r);
        }
        db_set_user(NULL);
        EventSchema* e = ev_lookup(it->db, it->name);
        if (e) {
            e->last_executed = now;
            if (executor_event_next(e, g_ev_since) == -1) ev_push(&fin, &nfin, &capfin, it->db, e);
        }
    }
    db_set_user(NULL);
    for (int i = 0; i < nfin; i++) {                      // ON COMPLETION: NOT PRESERVE lo toglie, PRESERVE lo disattiva
        QueryResult* r = ev_sql(fin[i].db, fin[i].preserve ? "ALTER EVENT %s DISABLE" : "DROP EVENT IF EXISTS %s", fin[i].name);
        if (!r || !r->success) fprintf(stderr, "[SegVault] event %s.%s: %s\n", fin[i].db, fin[i].name, r ? r->error : "out of memory");
        db_result_free(r);
    }
    long long next = 0;
    for (int d = 0; g_db.initialized && engine_state_default()->catalog && d < engine_state_default()->catalog->num_databases; d++)
        for (int i = 0; i < engine_state_default()->catalog->databases[d].num_events; i++) {
            long long nx = executor_event_next(&engine_state_default()->catalog->databases[d].events[i], g_ev_since);
            if (nx > 0 && (!next || nx < next)) next = nx;
            if (nx == -1 && (!next || now < next)) next = now;   // (finito ma non tolto: un'altra passata)
        }
    atomic_store(&g_ev_next, next);
    db_session_leave_release(s);
    db_session_end(s);
    free(run);
    free(fin);
    return ran;
}

static void ev_thread_main(void* arg) {
    (void)arg;
    int seen = -1;
    while (!atomic_load(&g_ev_stop)) {
        long long now = (long long)time(NULL), nx = atomic_load(&g_ev_next);
        int gen = executor_events_gen();
        if (executor_event_scheduler() && (gen != seen || (nx && nx <= now))) {
            seen = gen;
            db_events_run(now);
            continue;
        }
        bg_wait(1000);
    }
}

// col motore preso: il thread parte se c'è almeno un evento (nessun thread in più per chi non li usa)
void ev_ensure_thread(void) {
    if (g_ev_thread || !g_db.initialized || !engine_state_default()->catalog) return;
    bool any = false;
    for (int d = 0; d < engine_state_default()->catalog->num_databases && !any; d++) any = engine_state_default()->catalog->databases[d].num_events > 0;
    if (!any) return;
    atomic_store(&g_ev_stop, false);
    g_ev_thread = bg_thread_start(ev_thread_main, NULL);
    if (!g_ev_thread) fprintf(stderr, "[SegVault] cannot start the event scheduler thread\n");
}

static void ev_stop_thread(void) {
    if (!g_ev_thread) return;
    atomic_store(&g_ev_stop, true);
    bg_wake();
    bg_thread_join(g_ev_thread);
    g_ev_thread = NULL;
    atomic_store(&g_ev_next, 0);
}

void db_shutdown(void) {
    ev_stop_thread();                                     // P4.1: prima del motore (il thread ci entra)
    db_lock();
    db_shutdown_impl();
    executor_uservars_free(executor_uservars());          // @variabili della sessione predefinita
    db_unlock();
}

bool db_init(const char* data_directory) {
    static int once = 0;
    if (!once) { db_mutex_init(); once = 1; }
    db_lock();
    bool r = db_init_impl(data_directory);
    if (r) { g_ev_since = (long long)time(NULL); ev_ensure_thread(); }
    db_unlock();
    return r;
}

void db_set_mysql_mode(bool on) { executor_set_mysql_mode(on); }
