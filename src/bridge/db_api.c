/* 
SCOPO: Implementazione del bridge GUI <-> DB engine.
       Mantiene lo stato globale del DB (catalog, buffer pool,
       WAL, transaction manager) e li espone alla GUI
       tramite l'API definita in db_api.h.
*/
#include "db_api.h"
#include "../index/bptree.h"
#include "../table/binesc.h"
#include "auth.h"
#include "../catalog/schema.h"
#include "../storage/buffer_pool.h"
#include "../storage/page.h"
#include "../table/overflow.h"
#include "../table/heap.h"
#include "../query/lexer.h"
#include "../query/parser.h"
#include "../query/executor.h"
#include "../tx/transaction.h"
#include "../tx/wal.h"
#include "platform_compat.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <time.h>

// ── mutex del motore e lock della cartella dati ─────────────────
// Il motore non è rientrante: ogni funzione pubblica che tocca catalogo, pagine o
// transazioni passa da un mutex ricorsivo (la GUI chiama il motore da due thread).
// Il file del database viene bloccato in modo esclusivo: due processi sulla stessa
// cartella dati la corromperebbero.
#ifdef _WIN32
  // windows.h non si può includere qui (TokenType del lexer va in conflitto con quello di
  // Windows): bastano le tre funzioni della CRITICAL_SECTION, su un buffer allineato più
  // grande della struttura reale (40 byte a 64 bit)
  #include <io.h>
  #include <sys/locking.h>
  __declspec(dllimport) void __stdcall Sleep(unsigned long ms);   // (windows.h non si può includere)
  static int  db_lock_file(int fd) {
      long cur = _lseek(fd, 0, SEEK_CUR);
      _lseek(fd, 0, SEEK_SET);
      int r = _locking(fd, _LK_NBLCK, 1);   // primo byte del file
      _lseek(fd, cur, SEEK_SET);
      return r;
  }
#else
  #include <pthread.h>
  #include <sys/file.h>
  static int  db_lock_file(int fd) { return flock(fd, LOCK_EX | LOCK_NB); }
#endif

// Lock del motore: le SELECT di db_execute_readonly lo prendono in lettura (in parallelo tra loro),
// tutto il resto in scrittura (esclusivo). L'esclusivo è rientrante con un contatore per thread.
#include "../platform_lock.h"
#include "locks.h"
#include "../storage/page_migrate.h"
#include "../query/stats.h"
#include "../query/u8case.h"
#include "sv_alloc.h"
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include "sv_strbuf.h"
#ifndef _WIN32
#include <sched.h>
#endif
static SvRwLock g_db_rw;
// P1.17 fase 2: chi prende il motore in esclusiva (scrittori, via normale) prima prende g_writer_mx e lo tiene anche
// quando cede il motore ai lettori nei punti sicuri di uno statement (engine_yield): durante la cessione entrano
// solo le letture in parallelo, mai un altro scrittore (le sessioni sono scambiate in globali)
static SvRwLock g_writer_mx;
static atomic_int g_rd_waiting;           // lettori fermi davanti al lock del motore
static atomic_ullong g_writer_yields;     // cessioni fatte (diagnostica, test)
static _Thread_local int g_lock_depth;
// db_session_enter_hold: il motore resta preso fino a db_session_leave_release (una query di scrittura del server in
// un ingresso solo, invece di uno per chiamata dell'API: ognuno aspettava la fine delle letture in corso). Gli
// statement dentro girano a profondità 2 ma contano come primo livello: attese dei lock e fsync di gruppo escono
static _Thread_local int g_hold;
#define TOP_DEPTH (1 + g_hold)
// P1.17 fase 2, passo B: una lettura lunga (scansione di una tabella, via parallela) cede il motore agli scrittori fra
// una pagina e l'altra e poi riprende leggendo la versione del suo inizio. Durante la cessione tiene g_stmt_rw in
// lettura: gli statement che cambiano altro che righe registrate (DDL, VACUUM, CALL, ...: tutto ciò che non è
// dichiarato sicuro) lo prendono in esclusiva prima di cominciare, cioè aspettano la fine di quelle letture. Le
// righe (INSERT / UPDATE / DELETE / COMMIT / ROLLBACK) no: ogni loro modifica è registrata (g_chg), e le modifiche
// finite si conservano finché c'è una lettura che può cedere (g_ry_live)
static SvRwLock g_stmt_rw;
static atomic_int g_ry_live;              // letture in corso che possono cedere
static atomic_int g_wr_waiting;           // scrittori fermi sul lock del motore (le letture lunghe cedono)
static _Thread_local bool g_ro_wait_stmt;   // lettura parallela rifiutata per uno statement senza transazione (readonly_exec)
static atomic_ullong g_reader_yields;     // cessioni delle letture (diagnostica, test)
static atomic_uint g_ry_poison;           // uno statement non sicuro è passato senza aspettarle: falliscono
static atomic_int g_stmt_waiting;         // uno statement non sicuro aspetta g_stmt_rw: nessuna lettura nuova lo prende
static _Thread_local bool g_holds_stmt;   // questo thread ha g_stmt_rw in esclusiva (fino all'uscita dal motore)
static _Thread_local int g_lock_safe;     // > 0: chi prende il motore fa solo cose sicure (o le controlla dopo)
// statement non sicuri (DDL, VACUUM, ...) eseguiti mentre c'erano viste di lettura vive: una vista REPEATABLE READ
// (che non tiene g_stmt_rw fra uno statement e l'altro) si rinnova invece di leggere strutture cambiate sotto di lei.
// Contati dopo l'esecuzione (uno statement fermato da un lock non ha cambiato niente)
static atomic_uint g_unsafe_epoch;
#define UNSAFE_BUMP() do { if (atomic_load(&g_ry_live)) atomic_fetch_add(&g_unsafe_epoch, 1); } while (0)
static void wr_acquire_db(void) {
    atomic_fetch_add(&g_wr_waiting, 1);
    sv_rw_wr(&g_db_rw);
    atomic_fetch_sub(&g_wr_waiting, 1);
}
static bool chg_hook(uint64_t tx, const char* db, const char* table, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol);
static void on_chain_abandoned(uint32_t first, uint32_t total);
static bool page_guard(uint32_t pid);
static void on_table_dropped(uint32_t root);
static void pf_stmt_end(void);
static void pf_process(void);
static void pf_ddl_saved(int how);
static void on_trees_dropped(void);
static long long named_lock_hook(int op, const char* name);
static const void* lock_owner(void);
static void wait_outside_engine(unsigned long long seq, double deadline);
static bool log_durable(uint64_t* epoch_out);
static uint64_t chg_seq_now(void);
static uint64_t tx_now(void);
static int cat_save(void);
static void tails_from_catalog(void);
static void engine_yield(void);
static void db_mutex_init(void) {
    sv_rw_init(&g_db_rw);
    sv_rw_init(&g_writer_mx);
    sv_rw_init(&g_stmt_rw);
    lk_init();
    executor_set_change_hook(chg_hook);
    heap_set_abandon_hook(on_chain_abandoned);     // spazio liberato subito (P1.5)
    heap_set_page_guard(page_guard);               // P1.18: niente spazio nelle pagine con modifiche aperte altrui
    executor_set_drop_hook(on_table_dropped);
    executor_set_tree_hook(on_trees_dropped);
    executor_set_named_lock_hook(named_lock_hook);
    executor_set_tx_source(chg_seq_now, tx_now);
    executor_set_yield_hook(engine_yield);
}
static void stmt_gate(void);
static void db_lock(void) {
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
static void db_unlock(void) {
    if (--g_lock_depth == 0) {
        sv_rw_wrunlock(&g_db_rw);
        if (g_holds_stmt) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
        sv_rw_wrunlock(&g_writer_mx);
    }
}
// ingresso di chi fa solo cose sicure per le letture sospese, o le controlla statement per statement (db_execute_impl)
#define DB_LOCK_RAW() do { g_lock_safe++; db_lock(); g_lock_safe--; } while (0)
// le chiamate dell'API (la sessione predefinita: l'editor della GUI) aspettano che esca la sessione attiva di un altro
// thread: una sessione entrata senza tenere il motore (l'endpoint SQL via HTTP: db_session_enter, più istruzioni,
// db_session_leave) lascia il motore libero fra un'istruzione e l'altra, e prima una query della GUI girava lì con lo
// stato della richiesta (il suo database, il suo utente, la sua transazione). Le funzioni delle sessioni usano DB_LOCK_RAW
static void db_lock_api(void);
#define DB_LOCK_SAFE() db_lock_api()
// lock del motore in lettura su questo thread (letture in parallelo). Il lock dà la precedenza agli scrittori e
// non è rientrante: un thread che lo ha già non lo riprende (con uno scrittore in coda resterebbe fermo per
// sempre: le colonne del risultato MySQL chiedono i flag delle colonne mentre la lettura è in corso)
static _Thread_local int g_rd_depth;
static bool db_rd_lock(void) {
    if (g_lock_depth || g_rd_depth++) return false;      // già dentro (esclusivo o in lettura)
    atomic_fetch_add(&g_rd_waiting, 1);
    sv_rw_rd(&g_db_rw);
    atomic_fetch_sub(&g_rd_waiting, 1);
    return true;
}
static void db_rd_unlock(bool taken) {
    if (g_lock_depth) return;
    if (--g_rd_depth == 0 && taken) sv_rw_rdunlock(&g_db_rw);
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
static void stmt_gate(void) {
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

static char g_init_error[400];
const char* db_init_error(void) { return g_init_error; }

// ── Forward declarations ─────────────────────────────────────────
static QueryResult* result_error(const char* msg);
static void free_list_load(void);
static int g_open_tx;                     // transazioni aperte, di tutte le sessioni (con il lock del motore)
static QueryResult* result_ok(int rows_affected);

// ── Stato globale del DB engine ──────────────────────────────────

static struct {
    Catalog*    catalog;
    BufferPool* bp;
    TxManager*  txm;
    WAL*        wal;
    ExecCtx     exec_ctx;
    char          data_dir[512];
    char          db_path[512];
    char          cat_path[512];
    char          log_path[512];
    int           db_fd;
    bool          initialized;
} g_db = {0};

// salvataggio del catalogo con l'ultima pagina nota di ogni tabella (P1.15: heap_tail_of; 0 = ignota)
static int cat_save(void) {
    Catalog* c = g_db.catalog;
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
    Catalog* c = g_db.catalog;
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

static double get_time_ms(void) { return sv_get_time_ms(); }

// ── API principale ───────────────────────────────────────────────

// regola del WAL + doppia scrittura: prima di scrivere pagine modificate nel file dei dati, le loro immagini nel
// log e il log su disco (un fsync per gruppo). Una scrittura interrotta a metà di una pagina (CRC sbagliato al
// riavvio) si ripara dall'immagine
static bool wal_before_page_write(void* w, Page* const* pages, int n) {
    for (int i = 0; i < n; i++) if (wal_log_page_image((WAL*)w, pages[i]) != SV_OK) return false;
    return wal_flush((WAL*)w) == SV_OK;
}
static void wal_on_link(void* w, uint32_t prev, uint32_t page) {
    if (wal_write((WAL*)w, LOG_LINK, 0, page, (SVRID){ page, 0 }, (const uint8_t*)&prev, 4, NULL, 0) != SV_OK) return;
    bp_note_lsn(g_db.bp, page, ((WAL*)w)->last_lsn);
    if (prev) bp_note_lsn(g_db.bp, prev, ((WAL*)w)->last_lsn);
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
#define SYNC_NORMAL_MS 100
static int    g_sync_mode = 1;
static double g_last_sync;

static const char* const SYNC_NAMES[] = { "OFF", "NORMAL", "FULL" };

// ── cache delle pagine: 1/8 della RAM, fra 4 MB e 512 MB (prima: 4 MB fissi, ogni lavoro più grande
// rileggeva continuamente il disco). --cache-size / SET GLOBAL cache_size = MB ──
static long g_cache_mb;                     // 0 = automatica
#ifdef _WIN32
typedef struct { unsigned long len, load; unsigned long long total, avail, tpf, apf, tv, av, aev; } SvMemStatus;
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
static int cache_frames(long mb) { long f = mb * 1024 * 1024 / SV_PAGE_SIZE; return f < 16 ? 16 : f > (1 << 20) ? (1 << 20) : (int)f; }
static uint64_t g_engine_gen;
static uint64_t g_wal_seq_open;     // record del log all'apertura (db_shutdown: niente da salvare se uguale)       // aumenta a ogni db_init: le transazioni di prima sono finite

static bool io_failed(void) {
    return g_db.initialized && ((g_db.wal && g_db.wal->failed) || (g_db.bp && g_db.bp->io_error));
}

static const char* io_failed_msg(void) {
    if (!g_io_msg[0])
        snprintf(g_io_msg, sizeof(g_io_msg), "SegVault stopped writing after an I/O error on the %s (disk full or failing?): "
                 "fix the disk and restart; the last committed state is recovered at startup",
                 g_db.wal && g_db.wal->failed ? "transaction log" : "data file");
    return g_io_msg;
}

static bool db_init_impl(const char* data_directory) {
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
    g_db.catalog = catalog_load(g_db.cat_path);
    catalog_mark_logged(g_db.catalog);                   // il prossimo DDL registra solo ciò che cambia
    executor_trees_count(g_db.catalog);
    {                                                     // sequenze (CREATE SEQUENCE)
        char sp[600];
        snprintf(sp, sizeof(sp), "%s" SV_PATH_SEP "sequences.txt", data_directory);
        executor_set_seq_file(sp);
    }
    g_db.bp      = bp_create(cache_frames(g_cache_mb > 0 ? g_cache_mb : auto_cache_mb()), g_db.db_fd);
    g_db.txm     = txm_create();
    g_db.wal     = wal_create(g_db.log_path);

    if (!g_db.catalog || !g_db.bp || !g_db.txm || !g_db.wal) {
        sv_strlcpy(g_init_error, sizeof(g_init_error), !g_db.catalog ? (catalog_load_error()[0] ? catalog_load_error() : "cannot load the catalog")
                 : !g_db.wal ? "cannot open the transaction log" : "out of memory");
        if (g_db.bp) { bp_destroy(g_db.bp); g_db.bp = NULL; }
        if (g_db.wal) { wal_destroy(g_db.wal); g_db.wal = NULL; }
        free(g_db.txm); g_db.txm = NULL;
        catalog_free(g_db.catalog); g_db.catalog = NULL;
        sv_close(g_db.db_fd);
        return false;
    }
    tails_from_catalog();
    g_db.bp->before_write = wal_before_page_write;    // prima di scrivere una pagina, il log
    g_db.bp->before_write_ctx = g_db.wal;
    g_db.bp->on_link = wal_on_link;
    g_db.bp->on_link_ctx = g_db.wal;
    g_io_msg[0] = '\0';

    g_db.exec_ctx.catalog = g_db.catalog;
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
        txm_destroy(g_db.txm); g_db.txm = NULL;
        catalog_free(g_db.catalog); g_db.catalog = NULL;
        sv_close(g_db.db_fd);
        return false;
    }
    free_list_load();
    return true;
}

// ── annullamento ─────────────────────────────────────────────────

static atomic_int g_cancel_requested = 0;
static atomic_int g_read_running = 0;   // uno statement è in esecuzione: si può interrompere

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
#define SV_WAL_CHECKPOINT_BYTES (16L << 20)

static int64_t g_ckpt_kept;      // byte rimasti nel log dopo l'ultimo checkpoint (record delle transazioni aperte)

// ── indici su disco (P1.6) ──
// una scrittura ha azzerato gli alberi di una tabella: il catalogo cambiato va nel log prima della riga (lo stesso
// log, in ordine: il recupero rifà prima l'azzeramento). Senza memoria per il record: catalogo salvato intero
static void on_trees_dropped(void) {
    if (!g_db.wal || io_failed()) return;
    size_t n = 0;
    uint8_t* rec = catalog_delta(g_db.catalog, &n);
    if (rec) {
        wal_write(g_db.wal, LOG_CATALOG, 0, 0, (SVRID){0, 0}, rec, (uint32_t)n, NULL, 0);
        free(rec);
    } else if (n == 1 && cat_save() == SV_OK) catalog_mark_logged(g_db.catalog);
}

static void free_tree_page(void* ctx, uint32_t page) { bp_free_page_now(g_db.bp, page, *(const uint64_t*)ctx); }

// pagine degli alberi abbandonati: libere, da chiamare dopo un salvataggio del catalogo che non li nomina più
static void trees_free_garbage(void) {
    uint32_t* roots = NULL;
    int n = executor_trees_garbage(&roots);
    uint64_t lsn = (uint64_t)wal_size(g_db.wal);
    for (int i = 0; i < n; i++) bpt_pages(g_db.bp, roots[i], free_tree_page, &lsn);
    free(roots);
}

// alberi degli indici in memoria (CHECKPOINT, chiusura): solo senza transazioni aperte
// all: alla chiusura anche gli alberi delle colonne indicizzate senza indice in memoria (il prossimo avvio non le
// ricostruisce leggendo tutta la tabella); al CHECKPOINT solo quelli degli indici già in memoria
static void trees_write_ex(bool all) {
    if (g_open_tx == 0 && !io_failed() && g_db.wal) executor_trees_write(&g_db.exec_ctx, (uint64_t)wal_size(g_db.wal), all);
}
static void trees_write(void) { trees_write_ex(false); }

// Checkpoint: pagine e catalogo su disco, poi il log si accorcia. Senza transazioni aperte si svuota; con
// transazioni aperte (P1.1) resta solo ciò che serve per annullarle (i loro record), così una transazione
// dimenticata aperta non fa più crescere il log all'infinito né blocca il checkpoint
static long long g_index_mem;             // memoria massima degli indici in memoria (0 = metà della cache, almeno 64 MB)
void db_set_index_memory(long long bytes) { g_index_mem = bytes > 0 ? bytes : 0; }
static size_t index_mem_limit(void) {
    if (g_index_mem > 0) return (size_t)g_index_mem;
    size_t over = (size_t)(g_cache_mb > 0 ? g_cache_mb : auto_cache_mb()) << 19;
    return over < ((size_t)64 << 20) ? (size_t)64 << 20 : over;
}
static bool do_checkpoint(void) {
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
    catalog_mark_logged(g_db.catalog);
    trees_free_garbage();                 // il catalogo salvato non nomina più gli alberi abbandonati
    bp_checkpoint_done(g_db.bp);          // prima di accorciare il log: da qui le pagine vecchie vogliono l'immagine
    uint64_t act[SV_MAX_TRANSACTIONS];
    int n = 0;
    for (int i = 0; i < g_db.txm->num_transactions; i++)
        if (g_db.txm->transactions[i].active) act[n++] = g_db.txm->transactions[i].tx_id;
    gc_hold();                            // group commit: nessun fsync in corso mentre il file del log cambia
    bool ok = wal_checkpoint_keep(g_db.wal, act, n) == SV_OK;
    gc_release(g_db.wal->fd, g_db.wal->fsize);
    if (ok) g_ckpt_kept = wal_bytes(g_db.wal);
    if (ok) page_header_write(g_db.db_fd, (uint64_t)wal_size(g_db.wal));   // da dove ripartirebbe un log nuovo
    return ok;
}

// ── VACUUM: pagine di overflow non più usate -> riusabili ───────

static void free_list_path(char* out, size_t n) { snprintf(out, n, "%s" SV_PATH_SEP "segvault.free", g_db.data_dir); }

static void free_list_save(void) {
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

static void free_list_load(void) {
    char p[600];
    free_list_path(p, sizeof(p));
    FILE* f = fopen(p, "r" SV_FE);
    if (!f) return;
    unsigned id;
    while (fscanf(f, "%u", &id) == 1) if (id) bp_add_free(g_db.bp, id);   // validi solo se su disco sono FREE
    fclose(f);
}

static bool do_checkpoint(void);
static bool do_vacuum(int* freed);
static void free_heap(uint32_t root, uint64_t lsn);

// VACUUM FULL (P1.5): ogni tabella riscritta in pagine compatte (prima le pagine libere più basse, due giri: il
// secondo riempie i buchi lasciati dal primo), le pagine vecchie liberate, le libere in fondo al file tolte. Ritorna
// in *freed le pagine tolte dal file. Ogni tabella è un passo a sé: catalogo salvato con la radice nuova, poi le
// pagine vecchie libere (un arresto a metà lascia tabelle già compattate e altre com'erano)
static bool do_vacuum_full(int* freed) {
    int f0 = 0;
    executor_trees_drop_all(g_db.catalog);           // le righe cambiano posto: gli alberi su disco non valgono più
    if (!do_vacuum(&f0)) return false;
    for (int pass = 0; pass < 2; pass++) {
        bp_free_lowest_first(g_db.bp);
        for (int d = 0; d < g_db.catalog->num_databases; d++) {
            Database* db = &g_db.catalog->databases[d];
            int prev = g_db.catalog->current_db;
            g_db.catalog->current_db = d;
            for (int t = 0; t < db->num_tables; t++) {
                TableSchema* ts = db->tables[t];
                uint32_t old_root = ts->root_page_id, root = 0, pages = 0;
                if (!old_root) continue;
                const char* fail = executor_rebuild_table(&g_db.exec_ctx, ts, &root, &pages);
                if (fail) { g_db.catalog->current_db = prev; fprintf(stderr, "[SegVault] VACUUM FULL: %s (table %s)\n", fail, ts->name); return false; }
                ts->root_page_id = root;
                ts->num_pages = pages;
                if (bp_flush_all(g_db.bp) != SV_OK || cat_save() != SV_OK) {
                    g_db.catalog->current_db = prev;
                    return false;
                }
                executor_invalidate_table(g_db.bp, db->name, ts->name, old_root);
                free_heap(old_root, (uint64_t)wal_size(g_db.wal));
                bp_free_lowest_first(g_db.bp);
            }
            g_db.catalog->current_db = prev;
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

typedef struct { uint8_t* bits; uint32_t n; } TreeMarks;
static void mark_tree_page(void* ctx, uint32_t page) {
    TreeMarks* tm = ctx;
    if (page < tm->n) tm->bits[page / 8] |= (uint8_t)(1u << (page % 8));
}

static bool do_vacuum(int* freed) {
    *freed = 0;
    if (!do_checkpoint()) return false;                 // log vuoto: nessun record nomina le pagine
    int64_t end = sv_lseek(g_db.db_fd, 0, SEEK_END);
    uint32_t npages = end > 0 ? (uint32_t)(end / SV_PAGE_SIZE) : 0;
    heap_damage_clear();
    uint8_t* used = sv_calloc((size_t)npages / 8 + 1, 1);
    uint8_t* heapu = sv_calloc((size_t)npages / 8 + 1, 1);       // pagine raggiungibili dalla catena di una tabella
    if (!used || !heapu) { free(used); free(heapu); return false; }
    heap_pages_bitmap = heapu;
    for (int d = 0; d < g_db.catalog->num_databases; d++) {
        Database* db = &g_db.catalog->databases[d];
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
    for (int d = 0; d < g_db.catalog->num_databases; d++)
        for (int t = 0; t < g_db.catalog->databases[d].num_tables; t++) {
            TableSchema* ts = g_db.catalog->databases[d].tables[t];
            for (int k = 0; k < ts->ntrees; k++) bpt_pages(g_db.bp, ts->tree_root[k], mark_tree_page, &tm);
        }
    {                                                    // basi degli indici pigri in memoria: ancora in uso
        uint32_t* lr = NULL;
        int nl = executor_lazy_roots(&lr);
        for (int i = 0; i < nl; i++) bpt_pages(g_db.bp, lr[i], mark_tree_page, &tm);
        free(lr);
    }
    { uint32_t* g = NULL; executor_trees_garbage(&g); free(g); }   // liberate qui (non due volte; quelle in uso restano)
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
#define SV_AUTO_VACUUM_PAGES 1024
static bool do_vacuum(int* freed);

static long long g_ckpt_bytes = SV_WAL_CHECKPOINT_BYTES;
void db_set_checkpoint_bytes(long long bytes) { g_ckpt_bytes = bytes > 0 ? bytes : SV_WAL_CHECKPOINT_BYTES; }

static void maybe_checkpoint(void) {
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

static int g_num_savepoints;
static int64_t g_tx_start;      // transazione attiva: posizione del suo BEGIN nel log
static bool g_tx_ddl;           // ... e se ha cambiato lo schema (o eseguito procedure)
static bool g_chg_lost;         // una modifica non è stata registrata (memoria): ROLLBACK invalida tutto

// utente della sessione ("" = root, tutto permesso: la GUI). Lo imposta il server per ogni richiesta
static char g_session_user[64];

static const char* cur_db_name(void) {
    Database* d = catalog_current_db(g_db.catalog);
    return d ? d->name : "";
}

// Uno statement con trigger è atomico: se un trigger fallisce dopo che le righe sono state
// scritte, tutto lo statement viene annullato (transazione implicita, o savepoint se c'è
// già una transazione aperta). Senza trigger le modifiche sono già validate prima di scrivere.
static QueryResult* exec_atomic(ASTNode* stmt) {
    Database* db = catalog_current_db(g_db.catalog);
    bool dml = stmt->type == NODE_INSERT || stmt->type == NODE_UPDATE || stmt->type == NODE_DELETE;
    // CALL: la procedura è atomica come uno statement (se un'istruzione fallisce si annulla tutto)
    // INSERT IGNORE / REPLACE / ON DUPLICATE KEY UPDATE: più passi (INSERT, DELETE, UPDATE) per uno statement
    bool mysql_insert = (stmt->type == NODE_INSERT && (stmt->insert_stmt.mode != INS_NORMAL || stmt->insert_stmt.num_dup > 0)) ||
                        (stmt->type == NODE_UPDATE && stmt->update_stmt.multi_from) ||
                        (stmt->type == NODE_DELETE && stmt->delete_stmt.multi_from) ||
                        (dml && stmt->returning) ||          // RETURNING si calcola dopo la scrittura: se fallisce, niente righe
                        stmt->type == NODE_MERGE;            // MERGE: più statement interni
    if (stmt->type != NODE_CALL && !mysql_insert && (!dml || !db || db->num_triggers == 0)) return executor_run(&g_db.exec_ctx, stmt);
    if (!g_db.exec_ctx.tx_id) {
        if (!db_begin()) return executor_run(&g_db.exec_ctx, stmt);
        QueryResult* r = executor_run(&g_db.exec_ctx, stmt);
        if (r && r->success) db_commit(); else db_rollback();
        return r;
    }
    int before = g_num_savepoints;
    bool sp = db_savepoint("__sv_statement");
    if (!sp) return result_error("Too many savepoints in this transaction (max 64): COMMIT or ROLLBACK first");
    QueryResult* r = executor_run(&g_db.exec_ctx, stmt);
    if (sp && (!r || !r->success)) db_rollback_to("__sv_statement");
    if (sp) g_num_savepoints = before;          // il savepoint interno non resta visibile
    return r;
}

// database di uno statement con nomi qualificati (shop.prodotto): indice, o -1 con un messaggio
#define QUAL_INFOSCHEMA (-3)   // information_schema.x: tabelle virtuali del catalogo

static int qual_db_index(const ASTNode* stmt, int cur, char* err, size_t errn) {
    if (!stmt->qual_db[0]) return cur;
    if (!strcasecmp(stmt->qual_db, "information_schema")) {
        if (stmt->type != NODE_SELECT && stmt->type != NODE_EXPLAIN) { snprintf(err, errn, "information_schema is read-only"); return -1; }
        return QUAL_INFOSCHEMA;
    }
    int q = -1;
    for (int i = 0; i < g_db.catalog->num_databases; i++)
        if (!strcasecmp(g_db.catalog->databases[i].name, stmt->qual_db)) q = i;
    if (q < 0) { snprintf(err, errn, "Unknown database '%.63s'", stmt->qual_db); return -1; }
    if (stmt->qual_mixed && cur != q) {
        snprintf(err, errn, "Tables of different databases in one statement are not supported yet: "
                 "qualify every table with '%.63s.' or run USE %.63s first", stmt->qual_db, stmt->qual_db);
        return -1;
    }
    return q;
}

static QueryResult* exec_one_in(ASTNode* stmt);
static void tx_end(bool committed);
static void ev_ensure_thread(void);
// P1.18: DELETE con lock per riga su una tabella con UNIQUE oltre la chiave: dopo l'esecuzione (motore ancora preso)
// lock X sui valori UNIQUE delle righe cancellate (uq_lock_deleted), così chi reinserisce quei valori aspetta l'esito
typedef struct { bool on; int db; char lk_table[64]; char table[SV_MAX_NAME_LEN]; char dbname[SV_MAX_NAME_LEN]; } UqPending;
static _Thread_local UqPending g_uq;   // (per thread: mentre aspetta un lock altre sessioni preparano i loro)
static uint64_t chg_seq_now(void);
static bool uq_lock_deleted(uint64_t after);
static bool db_rollback_impl(void);
static char g_tx_err[400];
static _Thread_local char g_see_user[64];
static bool see_db_of_session(const char* db) { return auth_can_see_db(g_see_user[0] ? g_see_user : g_session_user, db); }
static bool db_backup_impl(const char* dir, char* err, size_t errn);
static bool backup_target_ok(const char* dir, char* err, size_t errn);

// statement con shop.prodotto: gira nel database shop (solo per questo statement e questo thread)
static QueryResult* exec_one(ASTNode* stmt) {
    if (!stmt->qual_db[0]) return exec_one_in(stmt);
    char err[300];
    Database* cur = catalog_current_db(g_db.catalog);
    int ci = cur ? (int)(cur - g_db.catalog->databases) : -1;
    int q = qual_db_index(stmt, ci, err, sizeof(err));
    if (q == QUAL_INFOSCHEMA) {                          // tutti la leggono; ognuno vede i suoi database
        executor_set_infoschema(true);
        executor_set_db_filter(g_session_user[0] ? see_db_of_session : NULL);
        char saved[64];
        sv_strlcpy(saved, sizeof(saved), g_session_user);
        sv_strlcpy(g_see_user, sizeof(g_see_user), saved);   // il filtro usa l'utente vero
        g_session_user[0] = '\0';                        // niente controllo dei permessi sulle tabelle virtuali
        QueryResult* r = exec_one_in(stmt);
        sv_strlcpy(g_session_user, sizeof(g_session_user), saved);
        g_see_user[0] = '\0';
        executor_set_infoschema(false);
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


// ── manutenzione delle tabelle (CHECK / ANALYZE / OPTIMIZE / REPAIR TABLE) ──
// Risultato come MySQL: Table | Op | Msg_type | Msg_text, una riga per messaggio.

typedef struct { QueryResult* r; int cap; } MaintOut;

static void maint_row(MaintOut* m, const char* table, const char* op, const char* type, const char* text) {
    if (!m->r) return;
    if (m->r->num_rows >= m->cap) {
        int nc = m->cap ? m->cap * 2 : 8;
        Row* nr = sv_realloc(m->r->rows, sizeof(Row) * (size_t)nc);
        if (!nr) return;
        m->r->rows = nr;
        m->cap = nc;
    }
    const char* v[4] = { table, op, type, text };
    if (db_row_set(&m->r->rows[m->r->num_rows], 4, v, NULL)) m->r->num_rows++;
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
    char q[1200], err[300], msg[400];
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
            TableSchema* ps = catalog_get_table(g_db.catalog, db, c->ref_table);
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

static QueryResult* exec_table_maint(ASTNode* stmt) {
    Database* d = catalog_current_db(g_db.catalog);
    if (!d) return result_error("No database selected");
    char dbname[64];
    sv_strlcpy(dbname, sizeof(dbname), d->name);
    const char* op = stmt->maint.op;
    char opl[12];
    sv_strlcpy(opl, sizeof(opl), op);
    for (char* c = opl; *c; c++) *c = (char)tolower((unsigned char)*c);
    bool optimize = !strcmp(op, "OPTIMIZE");
    if ((optimize) && g_open_tx > 0) return result_error("OPTIMIZE TABLE is not allowed while a transaction is open");
    MaintOut m = { sv_calloc(1, sizeof(QueryResult)), 0 };
    if (!m.r) return result_error("Out of memory");
    static const char* const NAMES[4] = { "Table", "Op", "Msg_type", "Msg_text" };
    m.r->success = true;
    m.r->num_cols = 4;
    m.r->col_names = sv_calloc(4, sizeof(char*));
    m.r->col_types = sv_calloc(4, sizeof(char*));
    for (int i = 0; m.r->col_names && m.r->col_types && i < 4; i++) { m.r->col_names[i] = sv_strdup(NAMES[i]); m.r->col_types[i] = sv_strdup("VARCHAR"); }
    bool vacuumed = false;
    for (int i = 0; i < stmt->maint.ntables; i++) {
        const char* tn = stmt->maint.tables[i];
        TableSchema* ts = catalog_get_table(g_db.catalog, dbname, tn);
        if (!ts) { maint_row(&m, tn, opl, "Error", "Table doesn't exist"); continue; }
        char msg[200], err[300], q[200];
        if (!strcmp(op, "CHECK")) { maint_check(&m, dbname, ts); continue; }
        // ANALYZE / REPAIR / OPTIMIZE: conteggio esatto delle righe (statistiche dell'ottimizzatore) e indici ricostruiti
        snprintf(q, sizeof(q), "SELECT COUNT(*) FROM `%s`", ts->name);
        long long rows = maint_count(q, err, sizeof(err));
        if (rows < 0) { snprintf(msg, sizeof(msg), "%.180s", err); maint_row(&m, tn, opl, "error", msg); continue; }
        ts = catalog_get_table(g_db.catalog, dbname, tn);
        if (ts) ts->num_rows = (uint64_t)rows;
        if (strcmp(op, "ANALYZE")) executor_invalidate_indexes();          // ricostruiti al primo uso
        else if (ts && !analyze_columns(dbname, ts, rows, err, sizeof(err))) {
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
static bool proc_auth(const ASTNode* st, char* err, size_t errn) {
    return auth_check(g_session_user, st, cur_db_name(), err, errn);
}

// Modifica dello schema resa durevole (P1.11): gli oggetti del catalogo cambiati vanno nel log come un record
// LOG_CATALOG (le pagine che usano, già nel log come LOG_LINK / righe, il recupero le ricrea). Prima: tutte le
// pagine sporche su disco + il catalogo intero riscritto, due fsync a ogni CREATE TABLE. L'fsync del log segue
// synchronous come le scritture in autocommit: FULL subito, NORMAL al più entro SYNC_NORMAL_MS (il record è già nel
// file: un processo che cade non lo perde), OFF mai. 1 = nel log, 2 = catalogo salvato intero (log assente o
// memoria esaurita per il record), 0 = errore
static int ddl_durable(void) {
    if (io_failed()) return 0;
    size_t n = 0;
    uint8_t* rec = g_db.wal ? catalog_delta(g_db.catalog, &n) : NULL;
    if (!rec && n == 0 && g_db.wal) return 1;                    // niente di cambiato nel catalogo
    if (rec) {
        bool ok = wal_write(g_db.wal, LOG_CATALOG, 0, 0, (SVRID){0, 0}, rec, (uint32_t)n, NULL, 0) == SV_OK;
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
    if (ok) catalog_mark_logged(g_db.catalog);
    return ok ? 2 : 0;
}

static _Thread_local DbRowSink* g_row_sink;        // db_execute_stream in corso su questo thread

// statement che in MySQL chiudono con un commit la transazione aperta (le tabelle TEMPORARY no)
static bool implicit_commit_stmt(const ASTNode* s) {
    switch (s->type) {
        case NODE_CREATE_TABLE: return !s->create_table.temporary;
        case NODE_DROP_TABLE:   return !s->drop_table.temporary;
        case NODE_CREATE_DB: case NODE_DROP_DB: case NODE_CREATE_INDEX: case NODE_DROP_INDEX: case NODE_CREATE_VIEW:
        case NODE_DROP_VIEW: case NODE_ALTER_TABLE: case NODE_TRUNCATE: case NODE_CREATE_TRIGGER: case NODE_DROP_TRIGGER:
        case NODE_CREATE_PROCEDURE: case NODE_DROP_PROCEDURE: case NODE_SEQUENCE: case NODE_TABLE_MAINT: case NODE_BEGIN:
        case NODE_EVENT:
            return true;
        default:
            return false;
    }
}

// SELECT GET_LOCK('nome', secondi) da sola: nome e attesa (secondi < 0 = senza limite, come MySQL)
static bool get_lock_stmt(const ASTNode* st, char* name, size_t nn, double* secs) {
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
static long long named_lock_hook(int op, const char* name) {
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
// ── livello di isolamento (P1.19) ───────────────────────────────
// 0 READ UNCOMMITTED e 1 READ COMMITTED: una SELECT semplice in una transazione lascia i lock S a fine statement
// e, davanti a una tabella in scrittura altrui, legge la versione confermata (READ UNCOMMITTED ha quindi le
// garanzie di READ COMMITTED). 2 REPEATABLE READ (come InnoDB): le SELECT semplici della transazione leggono la vista
// presa alla prima di loro (lettura coerente, MVCC: nessun lock tenuto, chi scrive non aspetta), più le modifiche della
// transazione stessa; UPDATE / DELETE / FOR UPDATE / FOR SHARE leggono l'ultima versione sotto lock. 3 SERIALIZABLE:
// i lock S restano fino a COMMIT e non si legge la versione confermata (si aspetta chi scrive): isolamento
// serializzabile a livello di tabella (meno concorrenza: due transazioni che leggono e poi scrivono la stessa tabella
// possono finire in un deadlock).
static const char* const ISO_NAMES[] = { "READ-UNCOMMITTED", "READ-COMMITTED", "REPEATABLE-READ", "SERIALIZABLE" };
static int  g_iso = 1;                  // della sessione attiva
static int  g_iso_next = -1;            // solo la prossima transazione (-1 = nessuno)
static bool g_iso_next_fresh;           // appena impostato: lo statement SET stesso non lo consuma
static int  g_iso_global = 1;           // delle sessioni nuove (SET GLOBAL)
static int  cur_iso(void) { return g_iso_next >= 0 ? g_iso_next : g_iso; }
// in una transazione SERIALIZABLE le letture tengono i lock fino a COMMIT (REPEATABLE READ: vista coerente, rr_install)
static bool reads_hold_locks(void) { return g_db.exec_ctx.tx_id && cur_iso() >= 3; }

static QueryResult* exec_one_in(ASTNode* stmt) {
    QueryResult* result = NULL;
    // dopo un errore di I/O: nessuno statement (nemmeno le letture, che vedrebbero pagine non salvate);
    // ROLLBACK libera comunque la transazione in memoria
    if (io_failed()) {
        if ((stmt->type == NODE_ROLLBACK || stmt->type == NODE_COMMIT) && g_db.exec_ctx.tx_id) { sv_strlcpy(g_tx_err, sizeof(g_tx_err), io_failed_msg()); tx_end(false); }
        return result_error(io_failed_msg());
    }
    g_db.exec_ctx.auth_hook = g_session_user[0] ? proc_auth : NULL;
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
    } else if (stmt->type == NODE_BEGIN) {
        result = db_begin() ? result_ok(0) : result_error("Failed to begin transaction");
    } else if (stmt->type == NODE_COMMIT) {
        // senza transazione aperta è un OK, come in MySQL (i dump finiscono spesso con COMMIT)
        result = !g_db.exec_ctx.tx_id || db_commit() ? result_ok(0) : result_error(g_tx_err[0] ? g_tx_err : "Failed to commit");
    } else if (stmt->type == NODE_ROLLBACK && stmt->rollback_to.name[0] == 0) {
        result = !g_db.exec_ctx.tx_id || db_rollback() ? result_ok(0) : result_error(g_tx_err[0] ? g_tx_err : "Failed to rollback");
    } else if (stmt->type == NODE_TABLE_MAINT) {
        result = exec_table_maint(stmt);
    } else if (stmt->type == NODE_BACKUP) {
        char err[600];
        result = backup_target_ok(stmt->backup.path, err, sizeof(err)) && db_backup_impl(stmt->backup.path, err, sizeof(err))
                 ? result_ok(0) : result_error(err);
    } else if (stmt->type == NODE_VACUUM) {
        int freed = 0;
        bool full = stmt->delete_stmt.num_targets == 1;
        result = g_open_tx > 0 ? result_error("VACUUM is not allowed while a transaction is open")
               : (full ? do_vacuum_full(&freed) : do_vacuum(&freed)) ? result_ok(freed) : result_error("VACUUM failed");
    } else if (stmt->type == NODE_CHECKPOINT) {
        trees_write();                                    // indici su disco (P1.6)
        result = do_checkpoint() ? result_ok(0) : result_error("Checkpoint failed");   // anche con transazioni aperte (P1.1)
    } else if (stmt->type == NODE_SAVEPOINT) {
        result = db_savepoint(stmt->savepoint.name) ? result_ok(0) : result_error("Failed to set savepoint");
    } else if (stmt->type == NODE_ROLLBACK_TO) {
        result = db_rollback_to(stmt->rollback_to.name) ? result_ok(0) : result_error(io_failed() ? io_failed_msg() : "Failed to rollback to savepoint");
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
    // DDL (o procedure, che possono contenerne) dentro una transazione: il suo ROLLBACK invalida tutta la cache
    if (g_db.exec_ctx.tx_id && stmt->type != NODE_SELECT && stmt->type != NODE_INSERT && stmt->type != NODE_UPDATE &&
        stmt->type != NODE_DELETE && stmt->type != NODE_MERGE && stmt->type != NODE_SET && stmt->type != NODE_SHOW &&
        stmt->type != NODE_DESCRIBE && stmt->type != NODE_EXPLAIN && stmt->type != NODE_SAVEPOINT &&
        stmt->type != NODE_ROLLBACK_TO && stmt->type != NODE_BEGIN && stmt->type != NODE_USE) g_tx_ddl = true;
    // scrittura in autocommit: su disco secondo synchronous
    if (result && result->success && !g_db.exec_ctx.tx_id && g_db.wal && g_db.wal->unsynced && !io_failed() &&
        stmt->type != NODE_SELECT && stmt->type != NODE_SHOW && stmt->type != NODE_DESCRIBE && stmt->type != NODE_EXPLAIN) {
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
            if (!c->is_null && auth_can_see_db(g_session_user, c->value)) result->rows[k++] = result->rows[i];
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


typedef struct { char name[64]; int64_t offset; uint64_t chg_seq; } SavepointRec;

struct DbSession {
    bool         fk_off;            // SET FOREIGN_KEY_CHECKS = 0 in questa sessione
    UserVars*    uvars;             // variabili @x della sessione
    int          cur_db;            // indice nel catalogo (-1 = nessuno)
    uint64_t     tx_id;
    SavepointRec sp[64];
    int          nsp;
    char         user[64];
    uint64_t     gen;               // avvio del motore a cui appartiene tx_id (dopo un riavvio non vale più)
    int64_t      tx_start;          // posizione del BEGIN nel log (l'annullamento parte da lì)
    uint64_t     tx_begin_seq;      // sequenza delle modifiche al BEGIN (diario degli indici)
    bool         tx_ddl;            // la transazione ha cambiato lo schema: ROLLBACK invalida tutto
    ExecSessionState ex;            // LAST_INSERT_ID(), FOUND_ROWS(), ROW_COUNT() della sessione (AUD-6)
    int          iso_p1;            // livello di isolamento della sessione + 1 (0 = READ COMMITTED, P1.19)
    int          iso_next_p1;       // SET TRANSACTION ISOLATION LEVEL senza SESSION: la prossima transazione + 1 (0 = nessuno)
    bool         rr_on;             // vista REPEATABLE READ della transazione (rr_install): inizio, contatori
    uint64_t     rr_S;
    unsigned     rr_epoch, rr_losses;
};




// ── letture della versione confermata (MVCC) ────────────────────
// Ogni modifica di una transazione aperta resta qui (riga di prima, posizione) finché la transazione
// finisce. Una SELECT che troverebbe una tabella in scrittura altrui non aspetta: legge la versione
// confermata (heap_snapshot), ricostruita da queste voci. Le scritture restano serializzate dai lock.

// (database, tabella) delle modifiche: un id piccolo invece di due nomi copiati in ogni voce (184 -> 56 byte
// per riga modificata); l'elenco degli id si svuota quando non ci sono più modifiche in sospeso
typedef struct { char db[64], table[64]; } ChgTable;
static ChgTable* g_ctab;
static int       g_nctab, g_capctab;
static int       g_ctab_last = -1;

// id della tabella; create: aggiunto se manca. -1 = non c'è (o memoria esaurita)
static int ctab_id(const char* db, const char* table, bool create) {
    if (g_ctab_last >= 0 && g_ctab_last < g_nctab && !strcasecmp(g_ctab[g_ctab_last].table, table) && !strcasecmp(g_ctab[g_ctab_last].db, db))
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

typedef struct {
    uint64_t tx, seq;
    uint8_t* old;
    uint32_t ol;
    uint16_t tid;                  // ctab_id
    uint8_t  type;                 // LOG_INSERT / LOG_DELETE / LOG_UPDATE / LOG_UPDATE_MOVE; 0 = non registrata (memoria)
    uint8_t  ended;                // transazione finita, voce conservata per le letture che cedono il motore (passo B)
    RID      rid, nrid;
    uint64_t end_seq;              // finita: g_chg_seq quando è finita (le viste di lettura dopo quell'istante la vedono)
} TxChange;

static TxChange* g_chg;
static int       g_nchg, g_capchg;
static int       g_nended;                       // voci di transazioni finite ancora nell'elenco (g_ry_live)
static unsigned  g_chg_losses;                   // modifiche non registrate (memoria): le letture sospese falliscono
static uint64_t  g_chg_seq;
static uint64_t chg_seq_now(void) { return g_chg_seq; }
static uint64_t g_tx_begin_seq;                  // g_chg_seq al BEGIN della transazione corrente
// transazione corrente per il diario degli indici (solo transazioni vere: uno statement senza transazione non si annulla
// col diario, e un diario per ogni riga di ogni statement in autocommit costava ~5 % sulle scritture brevi)
static uint64_t tx_now(void) { return g_db.exec_ctx.tx_id; }
#define STMT_TX_BASE (1ULL << 62)                  // id di statement (exec_tracked): da qui in su

static void pg_note(const TxChange* c);
static void chg_gc(void);
// ── viste di lettura vive (P1.17, lettura multipla) ──
// Una lettura che ha ceduto il motore legge la versione del suo inizio S (= g_chg_seq quando ha ceduto la prima volta:
// prima nessuno scrittore è entrato). Le servono le modifiche finite dopo S: si conservano le voci finite con
// end_seq > S della vista più vecchia (orizzonte), le altre si liberano. Prima si conservavano tutte finché c'era
// una lettura sospesa qualunque: con letture continue non si liberavano mai
#define RV_MAX 512
static SvRwLock g_rv_lock = SV_RWLOCK_INIT;
static uint64_t g_rv_s[RV_MAX];
static int      g_rv_n;
static int      g_gc_next = 1024;                 // voci finite oltre le quali si pulisce anche con viste vive
static bool rv_register(uint64_t S) {
    sv_rw_wr(&g_rv_lock);
    bool ok = g_rv_n < RV_MAX;
    if (ok) { g_rv_s[g_rv_n++] = S; atomic_fetch_add(&g_ry_live, 1); }
    sv_rw_wrunlock(&g_rv_lock);
    return ok;
}
static void rv_unregister(uint64_t S) {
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
#define CHG_GC_DUE() (g_nended && (!atomic_load(&g_ry_live) || g_nended >= g_gc_next))
static bool chg_hook(uint64_t tx, const char* db, const char* table, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol) {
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

// ── pagine con modifiche aperte, per transazione (P1.18) ──
// Righe diverse di una tabella possono essere di transazioni aperte diverse: una pagina con modifiche di A non
// riceve spazio nuovo da B (heap_set_page_guard), così il ROLLBACK di A trova il posto per rimettere le sue righe.
// Indirizzamento aperto per pagina (le voci di una pagina stanno nella stessa sequenza di sondaggio); n == 0 libero.
// Si aggiunge a ogni modifica, si ricostruisce a fine transazione (chg_drop, che è già O(voci)).
typedef struct { uint32_t pid; int n; uint64_t tx; } PgUse;
static PgUse*  g_pg;
static size_t  g_pgcap, g_pgn;
static size_t pg_hash(uint32_t pid, size_t cap) { return (size_t)((pid * 0x9E3779B1u) >> 7) & (cap - 1); }
static bool pg_add(uint32_t pid, uint64_t tx);
static bool pg_grow(void) {
    size_t nc = g_pgcap ? g_pgcap * 2 : 1024;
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
static bool page_guard(uint32_t pid) {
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
    if (g_pgcap) memset(g_pg, 0, sizeof(PgUse) * g_pgcap);
    g_pgn = 0;
    g_pg_lost = false;
    for (int i = 0; i < g_nchg; i++) if (!g_chg[i].ended) pg_note(&g_chg[i]);
}

// via le voci della transazione tx dopo il numero after (0 = tutte): COMMIT, ROLLBACK, ROLLBACK TO
// voce sintetica (solo con letture che possono cedere in corso): l'annullamento della voce con seq = tx (ROLLBACK,
// ROLLBACK TO: pagine rimesse esattamente com'erano, CLR). Già finita: la leggono solo le versioni private (passo B)
#define CHG_UNDO 250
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
static void chg_drop(uint64_t tx, uint64_t after, bool undone) {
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

typedef struct { RID rid; const uint8_t* old; size_t ol; bool fresh, dead; } SnapRow;

static int snaprow_cmp(const void* a, const void* b) {
    const SnapRow* x = a; const SnapRow* y = b;
    if (x->rid.page_id != y->rid.page_id) return x->rid.page_id < y->rid.page_id ? -1 : 1;
    return x->rid.slot_id < y->rid.slot_id ? -1 : x->rid.slot_id > y->rid.slot_id;
}

// RID -> posizione in SnapRow (indirizzamento aperto; -1 libero): la ricostruzione della versione confermata
// era quadratica (ricerca lineare per ogni modifica), con 100 000 righe modificate ~5·10^9 confronti
typedef struct { int* h; size_t cap; } RidMap;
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

#define KEY_BUF_DB 4096                   // (KEY_BUF dell'esecutore: chiave di indice)
// ── versione confermata incrementale (P1.17 fase 2) ─────────────
// La versione confermata di una tabella scritta da transazioni aperte (o da uno statement senza transazione che cede
// il motore) si teneva come array ordinati ricostruiti da tutte le modifiche registrate a ogni lettura: con un UPDATE
// di 300 000 righe in corso ogni lettura costava 300 000 passi (l'UPDATE da 0,5 a 100 s con letture in parallelo).
// Qui una struttura per (transazione, tabella), condivisa dai lettori, avanzata solo con le modifiche nuove: posizioni
// attuali (RID -> origine o "nuova"), origini (la riga confermata: immagine vecchia), righe cancellate, e per le
// ricerche per chiave una mappa chiave -> origini costruita a richiesta per colonna. Lettori della stessa finestra la
// condividono (le modifiche non cambiano finché tengono il motore in lettura); si libera a fine transazione (chg_drop)
typedef struct { RID rid; int origin; bool fresh, dead; } SpPos;
// orig: posto d'origine. hidden: la riga è stata cambiata da chi legge (REPEATABLE READ), che vede la sua versione;
// keep_cur: chi legge ha messo una riga sua nello slot d'origine (cancellata da altri): si leggono tutte e due
typedef struct { const uint8_t* old; uint32_t ol; int pos; bool deleted; RID orig; int pgnext; bool hidden, keep_cur; } SpOrg;
typedef struct { int col; uint64_t* h; int* next; int* head; size_t hcap; int done; } SpKeys;
typedef struct SnapInc {
    uint64_t tx, except, seq_done;
    int dbi, tid;
    const TableSchema* ts;                    // (privata: la tabella, per ritrovarne l'id nelle modifiche)
    uint32_t root;
    bool bad;
    SpPos* pos; int npos, cappos;
    int* map; size_t mcap;                    // RID -> posizione viva (-1 vuoto)
    SpOrg* org; int norg, caporg;
    int* del; int ndel, capdel;               // origini cancellate (in fondo alle scansioni)
    SpKeys keys[8]; int nkeys;
    SvRwLock klock;                           // mappe delle chiavi (costruite dai lettori, anche in parallelo)
    uint32_t* pgk; int* pgh; size_t pgcap; int npg;   // pagina d'origine -> prima origine (catena pgnext)
    unsigned losses;                          // g_chg_losses quando è stata costruita (privata: passo B)
    bool priv;                                // privata di una lettura (passo B): tiene il diario per gli annullamenti
    struct SpJ* jr; int njr, capjr;           // cosa ha fatto ogni modifica applicata (in ordine di seq)
    struct SnapInc* next;
} SnapInc;
// diario di una versione privata: la posizione tolta, quella creata, l'origine creata da una modifica (-1 = nessuna)
// modifica di chi legge (own): killed / orgn la posizione e l'origine nascoste in rid, killed2 / org2 in nrid, created
// l'origine marcata keep_cur
typedef struct SpJ { uint64_t seq; int killed, created, orgn, killed2, org2; uint8_t type; bool own; } SpJ;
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
static void sinc_drop_all(void) {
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
static bool sinc_snapshot(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out) {
    if (dbi < 0 || dbi >= g_db.catalog->num_databases) return false;
    Database* d = &g_db.catalog->databases[dbi];
    TableSchema* ts = catalog_get_table(g_db.catalog, d->name, table);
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

#define SNAP_MAX 32
static _Thread_local HeapSnapshot g_snaps[SNAP_MAX];   // per thread: anche le letture in parallelo (readonly_run) ne costruiscono
static _Thread_local int g_nsnaps;

static void snapshot_clear(void) {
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
static _Thread_local struct {
    bool on;                    // può cedere (SELECT della via parallela)
    bool view;                  // vista S attiva: risolutore delle versioni private (dopo la prima cessione, o da subito
                                // per le letture dentro una transazione e per REPEATABLE READ)
    bool reg;                   // S registrata da questo statement (rv_register): si toglie alla fine
    bool yielded;               // ha ceduto almeno una volta
    bool stmt_rd;               // tiene g_stmt_rw in lettura
    uint64_t S;                 // inizio della vista (g_chg_seq)
    uint64_t own;               // transazione di chi legge (REPEATABLE READ): le sue modifiche si vedono come sono
    unsigned losses;            // g_chg_losses all'inizio
    unsigned poison;
    bool failed;
    bool sess_reg;              // S è la vista REPEATABLE READ della sessione (già registrata)
    uint32_t noroot[32];         // radici senza versione (fuori dal catalogo, o uguali alla vista): si leggono come sono
    int nnoroot;
} g_ry;
#define RY_FAIL_MSG "Query interrupted: the table changed in a way this read could not follow; run it again"

static bool rv_table_of(uint32_t root, int* dbi, TableSchema** ts) {
    Catalog* c = g_db.catalog;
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
    si->tid = ctab_id(g_db.catalog->databases[dbi].name, ts->name, false);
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
static const HeapSnapshot* rv_resolve(uint32_t root) {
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
static bool ry_first(bool registered) {
    if (atomic_load(&g_stmt_waiting) || !sv_rw_tryrd(&g_stmt_rw)) return false;   // uno statement non sicuro aspetta
    g_ry.stmt_rd = true;
    if (!g_ry.view) { g_ry.S = g_chg_seq; g_ry.losses = g_chg_losses; }
    if (!registered && !g_ry.reg) {
        if (!rv_register(g_ry.S)) { g_ry.on = false; return false; }
        g_ry.reg = true;
    }
    g_ry.yielded = true;
    g_ry.view = true;
    for (int k = 0; k < g_nsnaps; k++) {
        if (rv_priv(k)) continue;
        int dbi = -1;
        TableSchema* ts = NULL;
        SnapInc* si = rv_table_of(g_snaps[k].root, &dbi, &ts) ? rv_build(dbi, ts) : NULL;
        if (!si) { g_ry.on = false; return false; }      // (si legge senza cedere; la vista resta registrata fino alla fine)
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
        if (si->tid < 0) si->tid = ctab_id(g_db.catalog->databases[si->dbi].name, si->ts->name, false);
        if (si->tid >= 0) sinc_advance_mode(si, true);
        si->seq_done = g_chg_seq;
        if (si->bad) return false;
    }
    return true;
}
static void reader_yield(HeapScan* scan) {
    if (!g_ry.on || !atomic_load_explicit(&g_wr_waiting, memory_order_relaxed)) return;
    if (!g_ry.yielded && !ry_first(g_ry.sess_reg)) return;
    sv_rw_rdunlock(&g_db_rw);
    atomic_fetch_add(&g_rd_waiting, 1);                  // (lo scrittore entra prima: il lock dà la precedenza a loro)
    sv_rw_rd(&g_db_rw);
    atomic_fetch_sub(&g_rd_waiting, 1);
    atomic_fetch_add_explicit(&g_reader_yields, 1, memory_order_relaxed);
    g_ry.nnoroot = 0;                                    // (tabelle uguali alla vista: gli scrittori le hanno forse cambiate)
    bool adv = ry_advance_all();
    scan->snap = adv ? heap_snapshot_of(scan->hf->root_page_id) : NULL;   // (NULL: la tabella è uguale alla vista)
    if (!adv || g_ry.failed) {
        g_ry.on = false;
        g_ry.failed = true;
        sv_scan_abort(RY_FAIL_MSG);
    }
}
// fine dello statement (col motore ancora in lettura)
static void ry_end(void) {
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
static struct { bool on; uint64_t S; unsigned epoch, losses; } g_rr;   // della sessione attiva (session_save / load)
static bool stmt_safe(const ASTNode* st, const TokenList* tokens);
static void rr_end(void) {
    if (g_rr.on) rv_unregister(g_rr.S);
    memset(&g_rr, 0, sizeof(g_rr));
}
// la SELECT semplice st della transazione va letta nella vista? (niente funzioni dell'utente: possono scrivere)
static bool rr_wanted(bool plain, const ASTNode* st, const TokenList* tokens) {
    return plain && g_db.exec_ctx.tx_id && cur_iso() == 2 && st && st->type == NODE_SELECT && stmt_safe(st, tokens);
}
static bool rr_install(void) {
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
static void rr_uninstall(void) {
    heap_set_snapshot_resolver(NULL);
    for (int k = 0; k < g_nsnaps; k++) if (rv_priv(k)) { sinc_free((SnapInc*)g_snaps[k].inc); g_snaps[k].inc = NULL; }
    snapshot_clear();
    memset(&g_ry, 0, sizeof(g_ry));
}

// versione confermata della tabella (db, table) rispetto alla transazione tx
// tx != 0: le modifiche di quella transazione; tx == 0 (P1.18, più transazioni scrivono righe diverse della
// tabella): quelle di tutte le transazioni aperte tranne except (chi legge vede le sue)
static bool snapshot_build(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out) {
    if (dbi < 0 || dbi >= g_db.catalog->num_databases || g_nsnaps >= SNAP_MAX) return false;
    Database* d = &g_db.catalog->databases[dbi];
    TableSchema* ts = catalog_get_table(g_db.catalog, d->name, table);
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
static bool share_read(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")) return true;
        if (t->text && !strcasecmp(t->text, "LOCK") && tl->tokens[i + 1].type == TOK_IN) return true;
    }
    return false;
}

static bool skip_locked_tokens(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++)
        if (tl->tokens[i].text && !strcasecmp(tl->tokens[i].text, "SKIP") && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "LOCKED"))
            return true;
    return false;
}

static bool locking_read(const TokenList* tl) {
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && (tl->tokens[i + 1].type == TOK_UPDATE ||
                                   (tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")))) return true;
        if (t->text && !strcasecmp(t->text, "LOCK") && tl->tokens[i + 1].type == TOK_IN) return true;
    }
    return false;
}

// ── lock delle tabelle per statement (transazioni concorrenti, vedi locks.h) ──

static int g_lock_wait_ms = 30000;
static bool g_row_locks_on = true;        // P1.18: lock per riga (db_set_row_locks: false = solo tabelle)
void db_set_row_locks(bool on) { g_row_locks_on = on; }
void db_set_lock_wait_timeout(int ms) { g_lock_wait_ms = ms > 0 ? ms : 30000; }
#define MAX_STMT_LOCKS 96

static _Thread_local void (*g_wait_leave)(void*);
static _Thread_local void (*g_wait_enter)(void*);
static _Thread_local void* g_wait_ud;

void db_set_lock_wait_hooks(void (*leave)(void* ud), void (*enter)(void* ud), void* ud) {
    g_wait_leave = leave;
    g_wait_enter = enter;
    g_wait_ud = ud;
}

// attesa senza polling: fuori dal motore (e dal turno del server) finché un lock viene rilasciato o una
// sessione esce; al massimo 200 ms per ricontrollare tempo scaduto e annullamento
static void wait_lock_change(unsigned long long seq, double deadline) {
    if (g_wait_leave) g_wait_leave(g_wait_ud);
    double left = deadline - get_time_ms();
    int ms = left > 200 ? 200 : left < 1 ? 1 : (int)left;
    lk_wait_change(seq, ms);
    if (g_wait_enter) g_wait_enter(g_wait_ud);
}

typedef struct {
    LkReq r[MAX_STMT_LOCKS];
    int   n;
    bool  overflow;               // troppe tabelle: si usa il lock globale esclusivo
    bool  nowait;                 // FOR UPDATE / FOR SHARE NOWAIT: un lock occupato è subito un errore (3572)
    // FOR UPDATE SKIP LOCKED (P1.18): IX sulla tabella, poi le righe del risultato prese una a una senza aspettare
    bool  skip;
    int   skip_db;
    char  skip_table[64];         // in minuscolo, come le voci dei lock
    char  skip_pk[SV_MAX_NAME_LEN];
} LockSet;

static void ls_add(LockSet* ls, int db, const char* name, uint8_t mode) {
    char low[64];
    size_t l = strlen(name);
    if (l >= sizeof(low)) l = sizeof(low) - 1;
    for (size_t i = 0; i < l; i++) low[i] = (char)tolower((unsigned char)name[i]);
    low[l] = '\0';
    for (int i = 0; i < ls->n; i++)
        if (ls->r[i].db == db && !strcmp(ls->r[i].table, low)) { if (mode > ls->r[i].mode) ls->r[i].mode = mode; return; }
    if (ls->n >= MAX_STMT_LOCKS) { ls->overflow = true; return; }
    ls->r[ls->n].db = db;
    memcpy(ls->r[ls->n].table, low, l + 1);
    ls->r[ls->n].mode = mode;
    ls->n++;
}

static uint8_t ls_mode(const LockSet* ls, int db, const char* name) {
    for (int i = 0; i < ls->n; i++) if (ls->r[i].db == db && !strcasecmp(ls->r[i].table, name)) return ls->r[i].mode;
    return 0;
}

static void ls_scan_text(LockSet* ls, int dbi, const char* sql, uint8_t mode, int depth);

// una tabella (o vista, o procedura) con quello che può toccare: trigger, chiavi esterne, definizioni
static void ls_name(LockSet* ls, int dbi, const char* name, uint8_t mode, int depth) {
    if (dbi < 0 || dbi >= g_db.catalog->num_databases || depth > 8 || !name[0]) return;
    Database* d = &g_db.catalog->databases[dbi];
    for (int t = 0; t < d->num_tables; t++) {
        if (strcasecmp(d->tables[t]->name, name)) continue;
        if (ls_mode(ls, dbi, name) >= mode) return;            // già visto (anche nei cicli di riferimenti)
        ls_add(ls, dbi, name, mode);
        if (mode != LK_X) return;
        for (int g = 0; g < d->num_triggers; g++)               // i trigger possono scrivere ovunque
            if (!strcasecmp(d->triggers[g].table_name, name)) ls_scan_text(ls, dbi, d->triggers[g].body, LK_X, depth + 1);
        const TableSchema* ts = d->tables[t];
        for (int c = 0; c < ts->num_constraints; c++)           // tabelle riferite: controllate (lettura)
            if (ts->constraints[c].kind == CONS_FOREIGN) ls_name(ls, dbi, ts->constraints[c].ref_table, LK_S, depth + 1);
        for (int u = 0; u < d->num_tables; u++)                 // tabelle che la riferiscono: CASCADE / SET NULL
            for (int c = 0; c < d->tables[u]->num_constraints; c++)
                if (d->tables[u]->constraints[c].kind == CONS_FOREIGN && !strcasecmp(d->tables[u]->constraints[c].ref_table, name))
                    ls_name(ls, dbi, d->tables[u]->name, LK_X, depth + 1);
        return;
    }
    for (int v = 0; v < d->num_views; v++)
        if (!strcasecmp(d->views[v].name, name)) { ls_scan_text(ls, dbi, d->views[v].definition, mode, depth + 1); return; }
    for (int r = 0; r < d->num_routines; r++)
        if (!strcasecmp(d->routines[r].name, name)) { ls_scan_text(ls, dbi, d->routines[r].body, LK_X, depth + 1); return; }
    if (name[0] == '\x1e')                                    // P4.1: il corpo di un evento (CALL interna del pianificatore)
        for (int e = 0; e < d->num_events; e++)
            if (!strcasecmp(d->events[e].name, name + 1)) { ls_scan_text(ls, dbi, d->events[e].body, LK_X, depth + 1); return; }
}

static int db_index_of(const char* name) {
    for (int i = 0; i < g_db.catalog->num_databases; i++) if (!strcasecmp(g_db.catalog->databases[i].name, name)) return i;
    return -1;
}

// ogni parola del testo che è il nome di una tabella / vista / procedura (sovrastima: sempre sicura)
static void ls_scan_tokens(LockSet* ls, int dbi, const TokenList* tl, uint8_t mode, int depth) {
    for (int i = 0; tl && i < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_STRING || t->type == TOK_INTEGER || t->type == TOK_FLOAT || !t->text || !t->text[0]) continue;
        if (t->text[0] == '\x1e') { ls_name(ls, dbi, t->text, LK_X, depth); continue; }   // evento (P4.1)
        if (!isalpha((unsigned char)t->text[0]) && t->text[0] != '_' && (unsigned char)t->text[0] < 0x80) continue;
        if (i + 2 < tl->count && tl->tokens[i + 1].type == TOK_DOT && tl->tokens[i + 2].text) {   // db.tabella
            int q = db_index_of(t->text);
            if (q >= 0) { ls_name(ls, q, tl->tokens[i + 2].text, mode, depth); i += 2; continue; }
        }
        ls_name(ls, dbi, t->text, mode, depth);
    }
}

static void ls_scan_text(LockSet* ls, int dbi, const char* sql, uint8_t mode, int depth) {
    if (!sql || !sql[0] || depth > 8) return;
    TokenList* tl = lexer_tokenize(sql);
    ls_scan_tokens(ls, dbi, tl, mode, depth);
    if (tl) lexer_free(tl);
}

// 0 = nessun lock (controllo delle transazioni, USE), 1 = lettura, 2 = scrittura, 3 = schema / manutenzione
static int stmt_lock_kind(const ASTNode* st) {
    switch (st->type) {
    case NODE_BEGIN: case NODE_COMMIT: case NODE_ROLLBACK: case NODE_SAVEPOINT: case NODE_ROLLBACK_TO: case NODE_USE: case NODE_SET:
        return 0;
    case NODE_SELECT: case NODE_SHOW: case NODE_DESCRIBE: case NODE_EXPLAIN:
        return 1;
    case NODE_INSERT: case NODE_UPDATE: case NODE_DELETE: case NODE_CALL:
        return 2;
    default:
        return 3;
    }
}

// CALL di una procedura che crea tabelle TEMPORARY (anche in quelle che chiama): cambia lo schema
static bool call_changes_schema(const ASTNode* st, int dbi) {
    if (st->type != NODE_CALL || dbi < 0 || dbi >= g_db.catalog->num_databases) return false;
    const Database* d = &g_db.catalog->databases[dbi];
    for (int r = 0; r < d->num_routines; r++)
        for (const char* p = d->routines[r].body; *p; p++)
            if ((*p == 'T' || *p == 't') && !strncasecmp(p, "TEMPORARY", 9)) return true;
    for (int e = 0; e < d->num_events; e++)
        for (const char* p = d->events[e].body; *p; p++)
            if ((*p == 'T' || *p == 't') && !strncasecmp(p, "TEMPORARY", 9)) return true;
    return false;
}

// lock di uno statement: le tabelle del suo testo, più il lock globale (S per tutti, X per lo schema)
// ── lock per riga (P1.18) ──
// Una scrittura semplice non prende tutta la tabella (X) ma un lock d'intenzione (IX, compatibile con gli altri IX)
// più un lock X per ogni riga che tocca, deciso prima di eseguire come i lock delle tabelle:
//   UPDATE t SET ... WHERE pk = v [OR pk = w ...]  (anche IN (...) e AND con altre condizioni)
//   DELETE FROM t WHERE pk = v ...
//   INSERT INTO t ... VALUES (...)   (le chiavi esplicite; AUTO_INCREMENT generato: nessuna riga da bloccare)
// Solo su una tabella senza trigger e senza chiavi esterne (né sue né che la riferiscono: nella LockSet
// ci sarebbero altre tabelle), con chiave primaria di una colonna intera o di testo, e senza toccare valori UNIQUE
// che un'altra transazione potrebbe voler reinserire (UPDATE di colonne UNIQUE, DELETE con UNIQUE oltre la chiave
// primaria): così una riga rimessa da un ROLLBACK non può mai scontrarsi con una confermata nel frattempo.
// Tutto il resto resta col lock X della tabella. Due transazioni che toccano righe diverse lavorano insieme;
// sulla stessa riga la seconda aspetta (o deadlock, 1213).
#define ROW_LOCK_MAX 64

// testo canonico della chiave: lo stesso per ogni forma con cui il motore troverebbe la riga; false = non si sa
static bool row_key_text(const Column* col, const ASTExpr* v, char* out, size_t n) {
    if (!v) return false;
    bool ints = col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT;
    bool text = col->type == SV_TYPE_VARCHAR || col->type == SV_TYPE_CHAR || col->type == SV_TYPE_TEXT;
    if (ints) {
        long long x;
        if (v->type == EXPR_INT) x = v->int_val;
        else if (v->type == EXPR_UNARY && v->op == OP_NEG && v->left && v->left->type == EXPR_INT) x = -v->left->int_val;
        else if (v->type == EXPR_STRING && v->str_val && v->str_val[0]) {
            char* end;
            errno = 0;
            x = strtoll(v->str_val, &end, 10);
            if (*end || errno) return false;                   // '5.0', '5 ', '05x': come li confronta il motore? non si sa
        } else return false;
        snprintf(out, n, "i%lld", x);
        return true;
    }
    if (text && v->type == EXPR_STRING && v->str_val) {
        // collation _ci (u8_ci_hash, come u8_ci_cmp) e spazi finali tolti: due forme della stessa riga danno lo stesso
        // lock; due righe diverse con lo stesso hash si aspettano soltanto (mai il contrario)
        size_t l = strlen(v->str_val);
        while (l && v->str_val[l - 1] == ' ') l--;
        char* t = sv_malloc(l + 1);
        if (!t) return false;
        memcpy(t, v->str_val, l);
        t[l] = '\0';
        snprintf(out, n, "s%016llx", (unsigned long long)u8_ci_hash(t));
        free(t);
        return true;
    }
    return false;
}

// la stessa chiave di row_key_text dal testo di una cella del risultato (SKIP LOCKED)
static bool row_key_of_value(const Column* col, const char* v, char* out, size_t n) {
    if (!v) return false;
    if (col->type == SV_TYPE_INT || col->type == SV_TYPE_BIGINT) {
        char* end;
        errno = 0;
        long long x = strtoll(v, &end, 10);
        if (!v[0] || *end || errno) return false;
        snprintf(out, n, "i%lld", x);
        return true;
    }
    if (col->type == SV_TYPE_VARCHAR || col->type == SV_TYPE_CHAR || col->type == SV_TYPE_TEXT) {
        size_t l = strlen(v);
        while (l && v[l - 1] == ' ') l--;
        char* t = sv_malloc(l + 1);
        if (!t) return false;
        memcpy(t, v, l);
        t[l] = '\0';
        snprintf(out, n, "s%016llx", (unsigned long long)u8_ci_hash(t));
        free(t);
        return true;
    }
    return false;
}

static bool row_is_pk(const ASTExpr* c, const char* pk, const char* table) {
    return c && c->type == EXPR_COLUMN && !strcasecmp(c->col_name, pk) && (!c->table_name[0] || !strcasecmp(c->table_name, table));
}

// chiavi della condizione: -1 = può toccare righe qualsiasi
static int row_where_keys(const ASTExpr* e, const Column* pkc, const char* table, char (*keys)[24], int n) {
    if (!e || e->type != EXPR_BINARY) return -1;
    if (e->op == OP_OR) {
        int a = row_where_keys(e->left, pkc, table, keys, n);
        return a < 0 ? -1 : row_where_keys(e->right, pkc, table, keys, a);
    }
    if (e->op == OP_AND) {
        int a = row_where_keys(e->left, pkc, table, keys, n);
        return a >= 0 ? a : row_where_keys(e->right, pkc, table, keys, n);
    }
    if (e->op != OP_EQ || n >= ROW_LOCK_MAX) return -1;
    const ASTExpr* c = e->left, *v = e->right;
    if (!row_is_pk(c, pkc->name, table)) { c = e->right; v = e->left; }
    if (!row_is_pk(c, pkc->name, table) || !row_key_text(pkc, v, keys[n], sizeof(keys[n]))) return -1;
    return n + 1;
}

static bool col_is_unique(const TableSchema* ts, int ci) {
    if (ts->columns[ci].primary_key || ts->columns[ci].unique) return true;
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE) continue;
        for (int j = 0; j < c->ncols; j++) if (c->cols[j] == ci) return true;
    }
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        if (!strcasecmp(ix->col_name, ts->columns[ci].name)) return true;
        for (int j = 0; j < ix->ncols; j++) if (!strcasecmp(ix->cols[j], ts->columns[ci].name)) return true;
    }
    return false;
}

// vincoli di unicità oltre alla chiave primaria (colonna pk)
static bool table_has_other_unique(const TableSchema* ts, int pk) {
    for (int c = 0; c < ts->num_columns; c++) if (c != pk && col_is_unique(ts, c)) return true;
    for (int k = 0; k < ts->num_constraints; k++)               // UNIQUE di più colonne che comprende la chiave
        if (ts->constraints[k].kind == CONS_UNIQUE && ts->constraints[k].ncols > 1) return true;
    for (int k = 0; k < ts->num_indexes; k++) if (ts->indexes[k].unique && ts->indexes[k].ncols > 1) return true;
    return false;
}

// ── chiavi primarie di più colonne (P1.18) ──
// La chiave di una riga è l'hash dei testi canonici delle sue colonne (row_key_text), nell'ordine della chiave
// primaria: stesso valore per ogni forma con cui il motore troverebbe la riga. Una collisione fa solo aspettare
static void row_key_combine(char parts[][24], int np, char* out, size_t n) {
    unsigned long long h = 1469598103934665603ULL;           // FNV-1a
    for (int i = 0; i < np; i++) {
        for (const char* p = parts[i]; *p; p++) { h ^= (unsigned char)*p; h *= 1099511628211ULL; }
        h ^= 0x1e; h *= 1099511628211ULL;                     // (separatore: "1|23" e "12|3" diversi)
    }
    snprintf(out, n, "c%016llx", h);
}

// le colonne di un vincolo / indice (posizioni o nomi) sono esattamente quelle della chiave primaria?
static bool same_cols_as_pk(const TableSchema* ts, const int* pkc, int npk, char (*names)[SV_MAX_NAME_LEN], const uint8_t* idx, int n) {
    if (n != npk) return false;
    for (int i = 0; i < npk; i++) {
        bool found = false;
        for (int j = 0; j < n && !found; j++)
            found = names ? !strcasecmp(names[j], ts->columns[pkc[i]].name) : idx[j] == pkc[i];
        if (!found) return false;
    }
    return true;
}
// UNIQUE oltre la chiave primaria pkc[0..npk) (DELETE con lock per riga: vedi sopra); uno che è la chiave non conta
static bool table_has_unique_beyond_pk(const TableSchema* ts, const int* pkc, int npk) {
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].unique) return true;
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_UNIQUE && !same_cols_as_pk(ts, pkc, npk, NULL, ts->constraints[k].cols, ts->constraints[k].ncols)) return true;
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        if (ix->ncols > 0 ? !same_cols_as_pk(ts, pkc, npk, (char (*)[SV_MAX_NAME_LEN])ix->cols, NULL, ix->ncols)
                          : !(npk == 1 && !strcasecmp(ix->col_name, ts->columns[pkc[0]].name))) return true;
    }
    return false;
}

// ── valori UNIQUE oltre la chiave (P1.18) ──
// Un gruppo è l'insieme delle colonne di un vincolo / indice UNIQUE (in ordine crescente: due dichiarazioni delle
// stesse colonne danno lo stesso lock). Il lock di un valore è tabella\x1fu<hash del gruppo e dei testi canonici>:
// lo prendono X un INSERT (i valori che scrive) e un DELETE (i valori delle righe che toglie, dopo averle tolte). Un
// INSERT dello stesso valore aspetta il COMMIT / ROLLBACK di chi l'ha tolto o inserito: il ROLLBACK di un DELETE non
// rimette mai un valore che un'altra transazione ha già confermato
#define UQ_MAX_GROUPS 16
typedef struct { int n; int c[16]; } UqGroup;
static bool uq_add_group(UqGroup* g, int* ng, const int* cols, int n, const TableSchema* ts, const int* pkc, int npk) {
    if (n < 1 || n > 16) return false;
    UqGroup x = { n, { 0 } };
    for (int i = 0; i < n; i++) x.c[i] = cols[i];
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && x.c[j - 1] > x.c[j]; j--) { int t = x.c[j]; x.c[j] = x.c[j - 1]; x.c[j - 1] = t; }
    if (n == npk) {                                          // la chiave primaria stessa: già coperta dai lock di riga
        bool same = true;
        for (int i = 0; i < n && same; i++) { same = false; for (int j = 0; j < npk; j++) if (pkc[j] == x.c[i]) same = true; }
        if (same) return true;
    }
    for (int i = 0; i < n; i++) {                             // solo tipi con un testo canonico (row_key_text)
        DataType t = ts->columns[x.c[i]].type;
        if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_VARCHAR && t != SV_TYPE_CHAR && t != SV_TYPE_TEXT) return false;
    }
    for (int k = 0; k < *ng; k++) if (g[k].n == x.n && !memcmp(g[k].c, x.c, sizeof(int) * (size_t)n)) return true;
    if (*ng >= UQ_MAX_GROUPS) return false;
    g[(*ng)++] = x;
    return true;
}
// i gruppi UNIQUE oltre la chiave primaria; false = non si sa farne i lock (tipo senza testo canonico, troppi gruppi)
static bool uq_groups(const TableSchema* ts, const int* pkc, int npk, UqGroup* g, int* ng) {
    *ng = 0;
    for (int c = 0; c < ts->num_columns; c++)
        if (ts->columns[c].unique && !uq_add_group(g, ng, &c, 1, ts, pkc, npk)) return false;
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_UNIQUE) continue;
        int cols[16];
        if (c->ncols > 16) return false;
        for (int j = 0; j < c->ncols; j++) cols[j] = c->cols[j];
        if (!uq_add_group(g, ng, cols, c->ncols, ts, pkc, npk)) return false;
    }
    for (int k = 0; k < ts->num_indexes; k++) {
        const Index* ix = &ts->indexes[k];
        if (!ix->unique) continue;
        int cols[16], n = 0;
        if (ix->ncols > 16) return false;
        if (ix->ncols > 0) for (int j = 0; j < ix->ncols; j++) cols[n++] = catalog_get_col_index((TableSchema*)ts, ix->cols[j]);
        else cols[n++] = catalog_get_col_index((TableSchema*)ts, ix->col_name);
        for (int j = 0; j < n; j++) if (cols[j] < 0) return false;   // (indice su un'espressione: non si sa)
        if (!uq_add_group(g, ng, cols, n, ts, pkc, npk)) return false;
    }
    return true;
}
// chiave del lock di un valore del gruppo g: parts = testi canonici delle sue colonne, nell'ordine di g->c
static void uq_key(const UqGroup* g, char parts[][24], char* out, size_t n) {
    char all[17][24];
    int k = 0;
    char* p = all[k++];
    size_t o = (size_t)snprintf(p, 24, "g");
    for (int i = 0; i < g->n && o < 20; i++) o += (size_t)snprintf(p + o, 24 - o, "%d,", g->c[i]);
    for (int i = 0; i < g->n; i++) memcpy(all[k++], parts[i], 24);
    row_key_combine(all, k, out, n);
    out[0] = 'u';
}

// uguaglianze in AND (appiattite) di e: per ogni colonna della chiave il suo testo canonico; false se non si sa
static bool row_and_eqs(const ASTExpr* e, const TableSchema* ts, const int* pkc, int npk, char parts[][24], bool* have) {
    if (!e || e->type != EXPR_BINARY) return true;              // (altre condizioni in AND restringono soltanto)
    if (e->op == OP_AND) return row_and_eqs(e->left, ts, pkc, npk, parts, have) && row_and_eqs(e->right, ts, pkc, npk, parts, have);
    if (e->op != OP_EQ) return true;
    for (int i = 0; i < npk; i++) {
        const Column* col = &ts->columns[pkc[i]];
        const ASTExpr* c = e->left, *v = e->right;
        if (!row_is_pk(c, col->name, ts->name)) { c = e->right; v = e->left; }
        if (!row_is_pk(c, col->name, ts->name)) continue;
        char t[24];
        if (!row_key_text(col, v, t, sizeof(t))) return false;
        if (have[i] && strcmp(parts[i], t)) return false;       // a = 1 AND a = 2: nessuna riga, ma non si complica
        memcpy(parts[i], t, sizeof(t));
        have[i] = true;
    }
    return true;
}
// chiavi composte della condizione: OR di gruppi, ognuno un AND che fissa tutte le colonne della chiave; -1 = non si sa
static int row_where_keys_multi(const ASTExpr* e, const TableSchema* ts, const int* pkc, int npk, char (*keys)[24], int n) {
    if (!e) return -1;
    if (e->type == EXPR_BINARY && e->op == OP_OR) {
        int a = row_where_keys_multi(e->left, ts, pkc, npk, keys, n);
        return a < 0 ? -1 : row_where_keys_multi(e->right, ts, pkc, npk, keys, a);
    }
    if (n >= ROW_LOCK_MAX || npk > 16) return -1;
    char parts[16][24];
    bool have[16] = { false };
    if (!row_and_eqs(e, ts, pkc, npk, parts, have)) return -1;
    for (int i = 0; i < npk; i++) if (!have[i]) return -1;
    row_key_combine(parts, npk, keys[n], sizeof(keys[n]));
    return n + 1;
}

static int g_row_stmts;                    // statement eseguiti con i lock per riga (diagnostica, test)
int db_row_lock_statements(void) { return g_row_stmts; }

// la tabella ha chiavi esterne sue o è riferita da una chiave esterna (anche da se stessa)
static bool table_in_fk(const Database* d, const TableSchema* ts) {
    for (int k = 0; k < ts->num_constraints; k++) if (ts->constraints[k].kind == CONS_FOREIGN) return true;
    for (int t = 0; t < d->num_tables; t++)
        for (int k = 0; k < d->tables[t]->num_constraints; k++)
            if (d->tables[t]->constraints[k].kind == CONS_FOREIGN && !strcasecmp(d->tables[t]->constraints[k].ref_table, ts->name)) return true;
    return false;
}

static void row_lock_refine(const ASTNode* st, LockSet* ls) {
    if (g_chg_lost || ls->overflow || ls->n < 2 || ls->r[ls->n - 1].db != -1 || ls->r[0].db < 0 || ls->r[0].mode != LK_X) return;
    if (st->returning || st->nret) return;
    const char* tname = st->type == NODE_INSERT ? st->insert_stmt.table_name : st->type == NODE_UPDATE ? st->update_stmt.table_name
                      : st->type == NODE_DELETE ? st->delete_stmt.table_name : NULL;
    if (!tname || strcasecmp(tname, ls->r[0].table)) return;
    if (ls->r[0].db >= g_db.catalog->num_databases) return;
    Database* d = &g_db.catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(g_db.catalog, d->name, tname);
    if (!ts) return;
    for (int g = 0; g < d->num_triggers; g++) if (!strcasecmp(d->triggers[g].table_name, ts->name)) return;
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].flags & COLF_GENERATED) return;
    // chiavi esterne: solo INSERT su una tabella figlia (lock S sulla chiave del padre, IS sul padre); UPDATE e DELETE
    // su una tabella con chiavi esterne (o riferita, anche da se stessa: CASCADE / RESTRICT leggono righe di altri) no
    bool fk = table_in_fk(d, ts);
    if (fk && st->type != NODE_INSERT) return;
    for (int i = 1; i < ls->n - 1; i++) {                      // le altre voci: solo i padri delle sue chiavi esterne
        if (ls->r[i].db != ls->r[0].db || ls->r[i].mode != LK_S) return;
        bool parent = false;
        for (int k = 0; k < ts->num_constraints && !parent; k++)
            parent = ts->constraints[k].kind == CONS_FOREIGN && !strcasecmp(ts->constraints[k].ref_table, ls->r[i].table);
        if (!parent) return;
    }
    int pk = -1, npk = 0;
    int pkc[16];                                                // colonne della chiave, nell'ordine della chiave
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; if (npk < 16) pkc[npk] = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk && j < 16; j++) pkc[j] = ts->constraints[k].cols[j];
            if (npk == 1) pk = ts->constraints[k].cols[0];
        }
    if (npk > 16) return;                                       // (non succede: resta la tabella intera)
    char (*keys)[24] = sv_malloc(sizeof(*keys) * ROW_LOCK_MAX);
    if (!keys) return;
    int nk = -1;
    UqGroup ug[UQ_MAX_GROUPS];
    int nug = 0;
    bool uq_delete = false;
    if (st->type == NODE_UPDATE || st->type == NODE_DELETE) {
        if (npk < 1 || (npk == 1 && pk < 0)) { free(keys); return; }
        if (st->type == NODE_UPDATE) {
            if (st->update_stmt.multi_from) { free(keys); return; }
            for (int k = 0; k < st->update_stmt.num_sets; k++) {
                int ci = catalog_get_col_index(ts, st->update_stmt.set_cols[k]);
                if (ci < 0 || col_is_unique(ts, ci)) { free(keys); return; }   // (anche una colonna della chiave)
            }
            nk = npk == 1 ? row_where_keys(st->update_stmt.where, &ts->columns[pk], ts->name, keys, 0)
                          : row_where_keys_multi(st->update_stmt.where, ts, pkc, npk, keys, 0);
        } else {
            if (st->delete_stmt.multi_from) { free(keys); return; }
            if (npk == 1 ? table_has_other_unique(ts, pk) : table_has_unique_beyond_pk(ts, pkc, npk)) {
                if (!uq_groups(ts, pkc, npk, ug, &nug)) { free(keys); return; }
                uq_delete = nug > 0;                             // i valori dopo l'esecuzione (uq_lock_deleted)
            }
            nk = npk == 1 ? row_where_keys(st->delete_stmt.where, &ts->columns[pk], ts->name, keys, 0)
                          : row_where_keys_multi(st->delete_stmt.where, ts, pkc, npk, keys, 0);
        }
    } else if (st->type == NODE_INSERT) {
        const ASTNode* n = st;
        if (n->insert_stmt.select || n->insert_stmt.mode != INS_NORMAL || n->insert_stmt.num_dup || n->insert_stmt.num_rows <= 0) { free(keys); return; }
        nk = 0;
        if (npk == 1 && pk >= 0) {
            int at = -1;                                         // posizione della chiave fra i valori
            if (n->insert_stmt.num_cols == 0) at = pk;
            else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], ts->columns[pk].name)) at = k;
            bool gen = ts->columns[pk].auto_increment;
            if (at < 0 && !gen) { free(keys); return; }          // chiave dal DEFAULT: non si sa
            for (int r = 0; at >= 0 && r < n->insert_stmt.num_rows && nk >= 0; r++) {
                const ASTExpr* v = at < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at] : NULL;
                if (gen && v && (v->type == EXPR_NULL || (v->type == EXPR_INT && v->int_val == 0))) continue;   // generata
                if (nk >= ROW_LOCK_MAX || !row_key_text(&ts->columns[pk], v, keys[nk], sizeof(keys[nk]))) nk = -1;
                else nk++;
            }
        } else if (npk > 1) {                                   // chiave di più colonne: ogni riga deve darle tutte
            int at[16];
            for (int i = 0; i < npk && nk >= 0; i++) {
                at[i] = -1;
                if (n->insert_stmt.num_cols == 0) at[i] = pkc[i];
                else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], ts->columns[pkc[i]].name)) at[i] = k;
                if (at[i] < 0 || ts->columns[pkc[i]].auto_increment) nk = -1;   // dal DEFAULT o generata: non si sa
            }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                char parts[16][24];
                for (int i = 0; i < npk && nk >= 0; i++) {
                    const ASTExpr* v = at[i] < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at[i]] : NULL;
                    if (!row_key_text(&ts->columns[pkc[i]], v, parts[i], sizeof(parts[i]))) nk = -1;
                }
                if (nk < 0) break;
                if (nk >= ROW_LOCK_MAX) { nk = -1; break; }
                row_key_combine(parts, npk, keys[nk], sizeof(keys[nk]));
                nk++;
            }
        }
    }
    // INSERT in una tabella con UNIQUE oltre la chiave: X su ogni valore scritto (NULL: nessun conflitto, nessun lock).
    // Un valore che non si conosce prima di eseguire (espressione, DEFAULT non NULL, AUTO_INCREMENT): la tabella intera
    if (nk >= 0 && st->type == NODE_INSERT && (npk == 1 && pk >= 0 ? table_has_other_unique(ts, pk) : table_has_unique_beyond_pk(ts, pkc, npk))) {
        const ASTNode* n = st;
        if (!uq_groups(ts, pkc, npk, ug, &nug)) nk = -1;
        for (int g = 0; g < nug && nk >= 0; g++) {
            int at[16];
            bool omitted_null = true;                            // colonne omesse: solo se il DEFAULT è NULL
            for (int i = 0; i < ug[g].n; i++) {
                const Column* col = &ts->columns[ug[g].c[i]];
                at[i] = -1;
                if (n->insert_stmt.num_cols == 0) at[i] = ug[g].c[i];
                else for (int k = 0; k < n->insert_stmt.num_cols; k++) if (!strcasecmp(n->insert_stmt.columns[k], col->name)) at[i] = k;
                if (at[i] < 0 && (col->auto_increment || (col->has_default && strcasecmp(col->default_val, "NULL")))) omitted_null = false;
            }
            if (!omitted_null) { nk = -1; break; }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                char parts[16][24];
                bool null = false;
                for (int i = 0; i < ug[g].n && nk >= 0 && !null; i++) {
                    const Column* col = &ts->columns[ug[g].c[i]];
                    const ASTExpr* v = at[i] < 0 ? NULL : at[i] < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at[i]] : NULL;
                    if (at[i] < 0 || (v && v->type == EXPR_NULL)) { null = true; break; }
                    if (col->auto_increment || !row_key_text(col, v, parts[i], sizeof(parts[i]))) nk = -1;
                }
                if (nk < 0 || null) continue;
                if (nk >= ROW_LOCK_MAX) { nk = -1; break; }
                uq_key(&ug[g], parts, keys[nk], sizeof(keys[nk]));
                nk++;
            }
        }
    }
    // padri: la chiave riferita da ogni riga inserita (valore letterale, sulla chiave primaria di una colonna del padre)
    LkReq* par = NULL;
    int npar = 0;
    if (nk >= 0 && fk) {
        par = sv_malloc(sizeof(LkReq) * MAX_STMT_LOCKS);
        if (!par) { free(keys); return; }
        const ASTNode* n = st;
        for (int k = 0; k < ts->num_constraints && nk >= 0; k++) {
            const Constraint* c = &ts->constraints[k];
            if (c->kind != CONS_FOREIGN) continue;
            TableSchema* pt = catalog_get_table(g_db.catalog, d->name, c->ref_table);
            int ppk = -1, nppk = 0;
            for (int q = 0; pt && q < pt->num_columns; q++) if (pt->columns[q].primary_key) { ppk = q; nppk++; }
            if (!pt || c->ncols != 1 || nppk != 1 || strcasecmp(pt->columns[ppk].name, c->ref_cols[0])) { nk = -1; break; }
            int fc = c->cols[0], at = -1;
            if (n->insert_stmt.num_cols == 0) at = fc;
            else for (int q = 0; q < n->insert_stmt.num_cols; q++) if (!strcasecmp(n->insert_stmt.columns[q], ts->columns[fc].name)) at = q;
            if (at < 0) {                                        // dal DEFAULT: solo se NULL (nessun padre da controllare)
                if (ts->columns[fc].has_default && strcasecmp(ts->columns[fc].default_val, "NULL")) nk = -1;
                continue;
            }
            char low[64];
            size_t ll = strlen(pt->name);
            if (ll >= sizeof(low)) ll = sizeof(low) - 1;
            for (size_t q = 0; q < ll; q++) low[q] = (char)tolower((unsigned char)pt->name[q]);
            low[ll] = '\0';
            bool have_tab = false;
            for (int q = 0; q < npar && !have_tab; q++) have_tab = par[q].mode == LK_IS && !strcmp(par[q].table, low);
            if (!have_tab) { if (npar >= MAX_STMT_LOCKS) { nk = -1; break; } par[npar].db = ls->r[0].db; par[npar].mode = LK_IS; sv_strlcpy(par[npar].table, sizeof(par[npar].table), low); npar++; }
            for (int r = 0; r < n->insert_stmt.num_rows && nk >= 0; r++) {
                const ASTExpr* v = at < n->insert_stmt.num_values ? n->insert_stmt.values[r * n->insert_stmt.num_values + at] : NULL;
                if (v && v->type == EXPR_NULL) continue;         // NULL: nessun padre
                char kt[24];
                if (!row_key_text(&pt->columns[ppk], v, kt, sizeof(kt)) || npar >= MAX_STMT_LOCKS || npar >= ROW_LOCK_MAX) { nk = -1; break; }
                LkReq q;
                q.db = ls->r[0].db;
                q.mode = LK_S;
                snprintf(q.table, sizeof(q.table), "%.63s\x1f%.23s", low, kt);
                bool dup = false;
                for (int j = 0; j < npar && !dup; j++) dup = !strcmp(par[j].table, q.table);
                if (!dup) par[npar++] = q;
            }
        }
    }
    if (nk < 0 || nk + npar + 2 > MAX_STMT_LOCKS) { free(keys); free(par); return; }
    LkReq tab = ls->r[0], glob = ls->r[ls->n - 1];
    tab.mode = LK_IX;
    ls->n = 0;
    ls->r[ls->n++] = tab;
    for (int j = 0; j < npar; j++) ls->r[ls->n++] = par[j];
    free(par);
    for (int k = 0; k < nk; k++) {
        LkReq q;
        q.db = tab.db;
        q.mode = LK_X;
        snprintf(q.table, sizeof(q.table), "%.63s\x1f%.23s", tab.table, keys[k]);
        bool dup = false;
        for (int j = 1; j < ls->n && !dup; j++) dup = !strcmp(ls->r[j].table, q.table);
        if (!dup) ls->r[ls->n++] = q;
    }
    ls->r[ls->n++] = glob;
    g_row_stmts++;
    free(keys);
    if (uq_delete) {
        g_uq.on = true;
        g_uq.db = tab.db;
        sv_strlcpy(g_uq.lk_table, sizeof(g_uq.lk_table), tab.table);
        sv_strlcpy(g_uq.table, sizeof(g_uq.table), ts->name);
        sv_strlcpy(g_uq.dbname, sizeof(g_uq.dbname), d->name);
    }
}

// dopo un DELETE con lock per riga (g_uq): X sui valori UNIQUE delle righe che ha tolto (le immagini nelle voci delle
// modifiche, seq > after). Senza attese: lo statement tiene ancora il motore, e nessun altro può tenere quei valori (chi
// li ha inseriti tiene anche la chiave della riga, che questo DELETE ha già preso). false solo per una collisione
// dell'hash con un valore tenuto da un altro: il chiamante annulla la transazione (come un deadlock)
static bool uq_lock_deleted(uint64_t after) {
    TableSchema* ts = catalog_get_table(g_db.catalog, g_uq.dbname, g_uq.table);
    int tid = ctab_id(g_uq.dbname, g_uq.table, false);
    if (!ts || tid < 0) return true;
    int pkc[16], npk = 0;
    for (int c = 0; c < ts->num_columns && npk < 16; c++) if (ts->columns[c].primary_key) pkc[npk++] = c;
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY && ts->constraints[k].ncols <= 16) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk; j++) pkc[j] = ts->constraints[k].cols[j];
        }
    UqGroup ug[UQ_MAX_GROUPS];
    int nug = 0;
    if (!uq_groups(ts, pkc, npk, ug, &nug) || !nug) return true;
    uint64_t tx = g_db.exec_ctx.tx_id;
    const void* owner = lock_owner();
    bool ok = true;
    for (int i = g_nchg - 1; i >= 0 && g_chg[i].seq > after && ok; i--) {
        const TxChange* c = &g_chg[i];
        if (c->tx != tx || c->tid != (uint16_t)tid || c->type != LOG_DELETE || !c->old) continue;
        Tuple* t = tuple_deserialize(c->old, c->ol, ts);
        if (!t) continue;
        for (int g = 0; g < nug && ok; g++) {
            char parts[16][24];
            bool skip = false;
            for (int j = 0; j < ug[g].n && !skip; j++) {
                int ci = ug[g].c[j];
                Value* v = ci < t->num_values ? &t->values[ci] : NULL;
                char txt[32];
                if (!v || v->is_null) { skip = true; break; }
                if (ts->columns[ci].type == SV_TYPE_INT || ts->columns[ci].type == SV_TYPE_BIGINT) {
                    snprintf(txt, sizeof(txt), "%lld", ts->columns[ci].type == SV_TYPE_INT ? (long long)v->int_val : (long long)v->bigint_val);
                    if (!row_key_of_value(&ts->columns[ci], txt, parts[j], sizeof(parts[j]))) skip = true;
                } else if (!row_key_of_value(&ts->columns[ci], v->str_val ? v->str_val : "", parts[j], sizeof(parts[j]))) skip = true;
            }
            if (skip) continue;
            char key[24];
            uq_key(&ug[g], parts, key, sizeof(key));
            LkReq q;
            q.db = g_uq.db;
            q.mode = LK_X;
            snprintf(q.table, sizeof(q.table), "%.63s\x1f%.23s", g_uq.lk_table, key);
            ok = lk_try(owner, &q, 1);
        }
        tuple_free_with_schema(t, ts);
    }
    return ok;
}


// P1.18: SELECT ... WHERE pk = v [OR / IN ...] FOR UPDATE (FOR SHARE) su una tabella: IX + X sulle chiavi (IS + S). Prima un
// lock S sulla tabella fino al COMMIT: due transazioni che leggevano con FOR UPDATE righe diverse e poi le aggiornavano
// (il carrello di un negozio) convertivano entrambe S -> X e una finiva in deadlock (1213)
static void row_lock_select(const ASTNode* st, const TokenList* tl, LockSet* ls) {
    if (g_chg_lost || ls->overflow || ls->n != 2 || ls->r[1].db != -1 || ls->r[0].db < 0 || (ls->r[0].mode != LK_S && ls->r[0].mode != LK_X)) return;
    if (st->type != NODE_SELECT || st->select_stmt.num_joins || st->select_stmt.from_sub || st->select_stmt.set_next ||
        st->select_stmt.from_tf || st->select_stmt.num_ctes || !st->select_stmt.where) return;
    const char* tname = st->select_stmt.table_name;
    if (!tname[0] || strcasecmp(tname, ls->r[0].table) || ls->r[0].db >= g_db.catalog->num_databases) return;
    Database* d = &g_db.catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(g_db.catalog, d->name, tname);
    if (!ts) return;
    int pk = -1, npk = 0;
    int pkc[16];                                                // (anche chiavi di più colonne, come row_lock_refine)
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; if (npk < 16) pkc[npk] = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) {
            npk = ts->constraints[k].ncols;
            for (int j = 0; j < npk && j < 16; j++) pkc[j] = ts->constraints[k].cols[j];
            if (npk == 1) pk = ts->constraints[k].cols[0];
        }
    if (npk < 1 || npk > 16 || (npk == 1 && pk < 0)) return;
    bool share = false;
    for (int i = 0; tl && i + 1 < tl->count; i++) {
        const Token* t = &tl->tokens[i];
        if (t->type == TOK_FOR && tl->tokens[i + 1].text && !strcasecmp(tl->tokens[i + 1].text, "SHARE")) share = true;
        if (t->text && !strcasecmp(t->text, "LOCK") && tl->tokens[i + 1].type == TOK_IN) share = true;
    }
    char (*keys)[24] = sv_malloc(sizeof(*keys) * ROW_LOCK_MAX);
    if (!keys) return;
    const char* alias = st->select_stmt.table_alias[0] ? st->select_stmt.table_alias : ts->name;
    int nk;
    if (npk == 1) {
        nk = row_where_keys(st->select_stmt.where, &ts->columns[pk], alias, keys, 0);
        if (nk < 0 && strcasecmp(alias, ts->name)) nk = row_where_keys(st->select_stmt.where, &ts->columns[pk], ts->name, keys, 0);
    } else nk = strcasecmp(alias, ts->name) ? -1 : row_where_keys_multi(st->select_stmt.where, ts, pkc, npk, keys, 0);   // (alias: la tabella)
    if (nk < 0 || nk + 2 > MAX_STMT_LOCKS) { free(keys); return; }
    LkReq tab = ls->r[0], glob = ls->r[1];
    tab.mode = share ? LK_IS : LK_IX;
    ls->n = 0;
    ls->r[ls->n++] = tab;
    for (int k = 0; k < nk; k++) {
        LkReq q;
        q.db = tab.db;
        q.mode = share ? LK_S : LK_X;
        snprintf(q.table, sizeof(q.table), "%.63s\x1f%.23s", tab.table, keys[k]);
        bool dup = false;
        for (int j = 1; j < ls->n && !dup; j++) dup = !strcmp(ls->r[j].table, q.table);
        if (!dup) ls->r[ls->n++] = q;
    }
    ls->r[ls->n++] = glob;
    g_row_stmts++;
    free(keys);
}

// P1.18: SKIP LOCKED possibile? Una sola tabella (niente join, sottoquery da tabella, UNION, CTE, GROUP BY), chiave
// primaria di una colonna intera o di testo, e il risultato la riporta (SELECT * o la colonna): IX sulla tabella
static bool skip_locked_prepare(const ASTNode* st, LockSet* ls) {
    if (ls->overflow || ls->n != 2 || ls->r[1].db != -1 || ls->r[0].db < 0 || ls->r[0].mode != LK_X) return false;
    if (st->type != NODE_SELECT || st->select_stmt.num_joins || st->select_stmt.from_sub || st->select_stmt.set_next ||
        st->select_stmt.from_tf || st->select_stmt.num_ctes || st->select_stmt.num_group || st->select_stmt.distinct) return false;
    if (ls->r[0].db >= g_db.catalog->num_databases) return false;
    Database* d = &g_db.catalog->databases[ls->r[0].db];
    TableSchema* ts = catalog_get_table(g_db.catalog, d->name, st->select_stmt.table_name);
    if (!ts || strcasecmp(ts->name, ls->r[0].table)) return false;
    int pk = -1, npk = 0;
    for (int c = 0; c < ts->num_columns; c++) if (ts->columns[c].primary_key) { pk = c; npk++; }
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY) { npk = ts->constraints[k].ncols; if (npk == 1) pk = ts->constraints[k].cols[0]; }
    if (npk != 1 || pk < 0) return false;
    int t = ts->columns[pk].type;
    if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_VARCHAR && t != SV_TYPE_CHAR && t != SV_TYPE_TEXT) return false;
    bool has = false;
    for (int i = 0; i < st->select_stmt.num_cols && !has; i++) {
        const ASTExpr* e = st->select_stmt.columns[i];
        has = e && (e->type == EXPR_STAR || (e->type == EXPR_COLUMN && !strcasecmp(e->col_name, ts->columns[pk].name) && !e->alias[0]));
    }
    if (!has) return false;
    ls->r[0].mode = LK_IX;
    ls->skip = true;
    ls->skip_db = ls->r[0].db;
    sv_strlcpy(ls->skip_table, sizeof(ls->skip_table), ls->r[0].table);
    sv_strlcpy(ls->skip_pk, sizeof(ls->skip_pk), ts->columns[pk].name);
    g_row_stmts++;
    return true;
}

static QueryResult* exec_tracked(ASTNode* st);
// P1.18: esegue la SELECT ... FOR UPDATE SKIP LOCKED senza LIMIT / OFFSET, poi tiene nell'ordine le righe di cui prende
// il lock X senza aspettare, fino al LIMIT. Le righe bloccate da altri non escono (come InnoDB)
static QueryResult* skip_locked_rows(ASTNode* st, const LockSet* ls) {
    bool had = st->select_stmt.has_limit;
    int lim = st->select_stmt.limit, off = st->select_stmt.offset;
    st->select_stmt.has_limit = false;
    st->select_stmt.offset = 0;
    QueryResult* r = exec_tracked(st);
    st->select_stmt.has_limit = had;
    st->select_stmt.limit = lim;
    st->select_stmt.offset = off;
    if (!r || !r->success) return r;
    int pc = -1;
    for (int c = 0; c < r->num_cols && pc < 0; c++) {
        const char* nm = r->col_names[c];
        const char* dot = nm ? strrchr(nm, '.') : NULL;
        if (nm && (!strcasecmp(nm, ls->skip_pk) || (dot && !strcasecmp(dot + 1, ls->skip_pk)))) pc = c;
    }
    TableSchema* ts = ls->skip_db < g_db.catalog->num_databases ? catalog_get_table(g_db.catalog, g_db.catalog->databases[ls->skip_db].name, ls->skip_table) : NULL;
    int ci = ts ? catalog_get_col_index(ts, ls->skip_pk) : -1;
    if (pc < 0 || ci < 0) { db_result_free(r); return result_error("SKIP LOCKED: the primary key is not in the result"); }
    const void* owner = lock_owner();
    long long want = had ? (long long)off + lim : -1;
    int kept = 0, seen = 0;
    for (int i = 0; i < r->num_rows; i++) {
        bool keep = false;
        if (want < 0 || seen < want) {
            char key[24];
            LkReq q;
            q.db = ls->skip_db;
            q.mode = LK_X;
            if (!r->rows[i].cells[pc].is_null && row_key_of_value(&ts->columns[ci], r->rows[i].cells[pc].value, key, sizeof(key))) {
                snprintf(q.table, sizeof(q.table), "%.63s\x1f%.23s", ls->skip_table, key);
                keep = lk_try(owner, &q, 1);
            }
        }
        if (keep) { seen++; if (seen > off) { r->rows[kept++] = r->rows[i]; continue; } }
        if (!r->block_cells) free(r->rows[i].cells);         // (in un blocco unico: si libera tutto con il risultato)
    }
    r->num_rows = kept;
    return r;
}

// P1.22: una DDL che dice le sue tabelle (quelle del suo testo, con le chiavi esterne, viste e procedure che nomina):
// aspetta solo le transazioni che le hanno usate. Le altre (DATABASE, VACUUM, OPTIMIZE, BACKUP, utenti, CALL che crea
// tabelle) prendono il lock globale esclusivo come prima
static bool ddl_table_scoped(const ASTNode* st) {
    switch (st->type) {
    case NODE_CREATE_TABLE: case NODE_CREATE_INDEX: case NODE_CREATE_VIEW: case NODE_DROP_TABLE: case NODE_DROP_VIEW:
    case NODE_DROP_INDEX: case NODE_ALTER_TABLE: case NODE_TRUNCATE: case NODE_CREATE_TRIGGER: case NODE_DROP_TRIGGER:
    case NODE_CREATE_PROCEDURE: case NODE_DROP_PROCEDURE:
        return true;
    default:
        return false;
    }
}

// P1.22: lock dei metadati, come i metadata lock di MySQL: voce "\x1d<tabella>" per ogni tabella dello statement,
// IS per chi la usa (tenuta fino a COMMIT / ROLLBACK anche da una lettura: lk_release_reads lascia gli IS) e X per la
// DDL che la cambia. false se non ci stanno (il chiamante torna al lock globale)
static bool ls_add_mdl(LockSet* ls, uint8_t mode) {
    int base = ls->n, add = 0;
    for (int i = 0; i < base; i++) if (ls->r[i].db >= 0 && !strchr(ls->r[i].table, '\x1f')) add++;
    if (base + add > MAX_STMT_LOCKS) return false;
    for (int i = 0; i < base; i++) {
        if (ls->r[i].db < 0 || strchr(ls->r[i].table, '\x1f')) continue;
        LkReq* m = &ls->r[ls->n++];
        m->db = ls->r[i].db;
        snprintf(m->table, sizeof(m->table), "\x1d%.63s", ls->r[i].table);
        m->mode = mode;
    }
    return true;
}

static void stmt_locks(const ASTNode* st, const TokenList* tl, LockSet* ls, int dbi) {
    g_uq.on = false;
    ls->n = 0;
    ls->overflow = false;
    ls->nowait = false;
    ls->skip = false;
    for (int i = 1; tl && i < tl->count; i++)                   // ... FOR UPDATE NOWAIT / FOR SHARE NOWAIT
        if (tl->tokens[i].text && !strcasecmp(tl->tokens[i].text, "NOWAIT") && tl->tokens[i - 1].text &&
            (!strcasecmp(tl->tokens[i - 1].text, "UPDATE") || !strcasecmp(tl->tokens[i - 1].text, "SHARE"))) ls->nowait = true;
    int kind = stmt_lock_kind(st);
    if (kind == 2 && call_changes_schema(st, dbi)) kind = 3;
    if (kind == 0) return;
    bool scoped = kind == 3 && ddl_table_scoped(st);
    // SELECT ... FOR UPDATE: X sulle tabelle (prima S, come una lettura: due transazioni leggevano la stessa riga "per
    // aggiornarla" e poi andavano in deadlock all'UPDATE, la coda dei job di Laravel con due worker). row_lock_select
    // lo riduce a IX + X sulle righe quando la condizione dice le chiavi
    bool for_upd = kind == 1 && locking_read(tl) && !share_read(tl);
    if (kind != 3 || scoped) ls_scan_tokens(ls, dbi, tl, kind == 1 && !for_upd ? LK_S : LK_X, 0);
    bool global_x = (kind == 3 && !scoped) || ls->overflow;
    if (global_x) ls->n = 0;
    LkReq* g = &ls->r[ls->n < MAX_STMT_LOCKS ? ls->n : MAX_STMT_LOCKS - 1];
    g->db = -1;
    snprintf(g->table, sizeof(g->table), "*");
    // la voce globale: IS per gli statement, IX per una DDL con le sue tabelle (compatibili: aspettano solo i lock dei
    // metadati delle stesse tabelle), X per il resto (in conflitto con ogni transazione aperta)
    g->mode = global_x ? LK_X : scoped ? LK_IX : LK_IS;
    if (ls->n < MAX_STMT_LOCKS) ls->n++;
    // P1.18: FOR UPDATE SKIP LOCKED (le code: un worker prende il primo job libero, gli altri il successivo) su una
    // tabella con chiave di una colonna che il risultato riporta: IX sulla tabella invece di X, poi le righe del
    // risultato prese senza aspettare (skip_locked_rows). Le righe non confermate di altri hanno il loro lock X: saltate
    if (for_upd && g_row_locks_on && !global_x && skip_locked_tokens(tl) && skip_locked_prepare(st, ls)) {}
    else if (kind == 2 && g_row_locks_on) row_lock_refine(st, ls);
    else if (kind == 1 && g_row_locks_on && locking_read(tl)) row_lock_select(st, tl, ls);
    if (global_x) return;
    if (!ls_add_mdl(ls, scoped ? LK_X : LK_IS)) {      // troppe voci: come prima di P1.22 (S globale, X per la DDL)
        for (int i = 0; i < ls->n; i++) if (ls->r[i].db < 0) ls->r[i].mode = scoped ? LK_X : LK_S;
    }
}

static const void* lock_owner(void);
static void session_save(DbSession* s);
static void session_load(const DbSession* s);
static DbSession  g_default_session;
static DbSession* g_active;
static _Thread_local DbSession* g_thr_sess;      // la sessione che questo thread ha reso attiva (NULL = la predefinita)
static void db_lock_api(void) {
    for (;;) {
        unsigned long long seq = lk_sess_seq();
        DB_LOCK_RAW();
        if (g_lock_depth > 1 || !g_active || g_active == g_thr_sess) return;   // (già dentro, nessuna sessione, la mia)
        db_unlock();
        lk_wait_sess(seq, 200);                       // fino a db_session_leave (lk_notify) o 200 ms
    }
}

// prende i lock; 0 = presi, 1 = deadlock, 2 = tempo scaduto. Mentre aspetta lascia il motore
// (la sessione esce, il lock del motore si libera, l'hook del thread lascia passare gli altri)
static uint64_t g_stmt_tx;                // statement DML senza transazione in corso (P1.17): id delle sue modifiche
static uint64_t owner_tx(const void* owner) {
    if (owner == (const void*)&g_default_session) return g_active ? g_default_session.tx_id : g_db.exec_ctx.tx_id ? g_db.exec_ctx.tx_id : g_stmt_tx;
    if (owner == (const void*)g_active) return g_db.exec_ctx.tx_id ? g_db.exec_ctx.tx_id : g_stmt_tx;
    return ((const DbSession*)owner)->tx_id;
}

// lettura senza attesa: le tabelle in scrittura altrui si leggono nella versione confermata, le altre
// con il lock S solito. true = fatto (heap_snapshot impostato per questo thread)
static bool try_snapshot(const LockSet* ls) {
    const void* owner = lock_owner();
    LkReq rest[MAX_STMT_LOCKS];
    int nr = 0;
    snapshot_clear();
    uint64_t mytx = owner_tx(owner);
    for (int i = 0; i < ls->n; i++) {
        const LkReq* q = &ls->r[i];
        // chi scrive la tabella: una transazione col lock X, o (P1.18) più transazioni con IX, ognuna sulle sue righe
        const void* hs[16];
        int nh = q->mode == LK_S && q->db >= 0 ? lk_holders(q->db, q->table, owner, LK_S, hs, 16) : 0;
        if (nh > 0) {
            bool ok = nh <= 16;
            for (int h = 0; ok && h < nh; h++) if (!owner_tx(hs[h])) ok = false;   // statement in autocommit: si aspetta
            if (!ok || !snapshot_build(nh == 1 ? owner_tx(hs[0]) : 0, mytx, q->db, q->table, &g_snaps[g_nsnaps])) { snapshot_clear(); return false; }
            g_nsnaps++;
        } else rest[nr++] = *q;
    }
    if (!g_nsnaps) return false;
    if (lk_acquire(owner, rest, nr) != LK_GRANTED) { lk_cancel_wait(owner); snapshot_clear(); return false; }
    heap_snapshot_set(g_snaps, g_nsnaps);
    return true;
}

// fuori dal motore e dalla sessione finché un lock cambia (o arriva deadline), poi di nuovo dentro con la sessione.
// Solo al primo livello (g_lock_depth == 1): chi aspetta non tiene il motore, così chi deve rilasciare può entrare.
// Usata dall'attesa dei lock delle tabelle e da SELECT GET_LOCK(nome, secondi) (AUD-8)
// fn(arg) fuori dal motore (col motore in esclusiva a profondità 1): la sessione attiva esce (le altre entrano),
// poi rientra. Per le attese dei lock e per l'fsync del group commit (P1.20)
static void engine_step_out(void (*fn)(void*), void* arg) {
    DbSession* s = g_active;
    int depth = g_lock_depth;                       // 1, o 2 dentro db_session_enter_hold
    if (s) { session_save(s); session_load(&g_default_session); g_active = NULL; }
    g_lock_depth = 0;
    if (s) lk_notify();                             // la sessione è uscita: chi aspettava di entrare entra
    bool hs = g_holds_stmt;                         // (anche g_stmt_rw: chi tiene il lock aspettato può essere non sicuro)
    sv_rw_wrunlock(&g_db_rw);
    if (hs) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
    sv_rw_wrunlock(&g_writer_mx);                   // (anche gli altri scrittori: chi tiene il lock deve poter finire)
    fn(arg);
    sv_rw_wr(&g_writer_mx);
    if (hs) { atomic_fetch_add(&g_stmt_waiting, 1); sv_rw_wr(&g_stmt_rw); atomic_fetch_sub(&g_stmt_waiting, 1); g_holds_stmt = true; }
    wr_acquire_db();
    g_lock_depth = depth;
    if (s) {
        while (g_active) {                          // un'altra sessione è dentro: si aspetta che esca
            unsigned long long seq2 = lk_sess_seq();
            g_lock_depth = 0;
            sv_rw_wrunlock(&g_db_rw);
            if (hs) { g_holds_stmt = false; sv_rw_wrunlock(&g_stmt_rw); }
            sv_rw_wrunlock(&g_writer_mx);
            if (g_wait_leave) g_wait_leave(g_wait_ud);
            lk_wait_sess(seq2, 200);
            if (g_wait_enter) g_wait_enter(g_wait_ud);
            sv_rw_wr(&g_writer_mx);
            if (hs) { atomic_fetch_add(&g_stmt_waiting, 1); sv_rw_wr(&g_stmt_rw); atomic_fetch_sub(&g_stmt_waiting, 1); g_holds_stmt = true; }
            wr_acquire_db();
            g_lock_depth = depth;
        }
        session_save(&g_default_session);
        session_load(s);
        g_active = s;
    }
}

typedef struct { unsigned long long seq; double deadline; } LockWaitArg;
static void lock_wait_fn(void* a) { LockWaitArg* w = a; wait_lock_change(w->seq, w->deadline); }
static void wait_outside_engine(unsigned long long seq, double deadline) {
    LockWaitArg w = { seq, deadline };
    engine_step_out(lock_wait_fn, &w);
}

// ── group commit (P1.20) ──
// Il log su disco fino a quanto scritto finora. Col motore in esclusiva a profondità 1: le voci nel file, poi
// fuori dal motore (e dal turno del server) l'fsync di gruppo, uno per tutti i COMMIT scritti nel frattempo
// (locks.c: gc_wait); intanto le altre sessioni lavorano. I lock della transazione restano fino al ritorno: chi
// legge non vede dati confermati prima che siano su disco. Annidati (profondità > 1): l'fsync qui, come prima.
static int gc_fsync_fd(int fd) { return fd >= 0 ? sv_fsync(fd) : -1; }
typedef struct { int64_t target; uint64_t epoch; bool ok; } GcArg;
static void gc_wait_fn(void* a) {
    GcArg* g = a;
    if (g_wait_leave) g_wait_leave(g_wait_ud);
    g->ok = gc_wait(g->target, g->epoch, gc_fsync_fd);
    if (g_wait_enter) g_wait_enter(g_wait_ud);
}
static bool log_durable(uint64_t* epoch_out) {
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

static bool db_rollback_impl(void);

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
static void schema_maybe_changed(const ASTNode* st) {
    if (!st || (st->type != NODE_SELECT && st->type != NODE_INSERT && st->type != NODE_UPDATE && st->type != NODE_DELETE))
        g_schema_gen++;
}

// passo B: lo statement cambia solo righe registrate (o niente), quindi non deve aspettare le letture sospese a metà?
// Righe sì; DDL, VACUUM, CALL, MERGE, ... no; statement che chiamano funzioni dell'utente o scrivono tabelle con
// trigger no (i loro corpi possono fare altro); ROLLBACK no se la transazione ha fatto DDL (la annullerebbe)
static bool stmt_safe(const ASTNode* st, const TokenList* tokens) {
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
        for (int di = 0; di < g_db.catalog->num_databases; di++) {
            const Database* d = &g_db.catalog->databases[di];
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
static QueryResult* exec_tracked(ASTNode* st) {
    int ty = (int)st->type;
    bool rows = ty == NODE_INSERT || ty == NODE_UPDATE || ty == NODE_DELETE || ty == NODE_SELECT;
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

static QueryResult* db_execute_impl(const char* sql) {
    if (!g_db.initialized) return result_error("DB non inizializzato");
    if (!sql || !sql[0])   return result_error("Query vuota");

    double t_start = get_time_ms();

    // Pipeline: tokenize → parse → execute
    TokenList*   tokens = lexer_tokenize(sql);
    QueryResult* prep = tokens ? prepared_statement(tokens) : NULL;
    if (prep) { lexer_free(tokens); prep->exec_time_ms = get_time_ms() - t_start; return prep; }
    void* admin = NULL;               // CREATE USER, GRANT, SHOW GRANTS, ...: gestiti da auth.c
    if (tokens && tokens->count && maybe_account_stmt(tokens)) stmt_gate();   // (prudente: prima di auth.c)
    if (tokens && auth_statement(tokens, g_session_user, cur_db_name(), &admin)) {
        lexer_free(tokens);
        QueryResult* r = admin ? (QueryResult*)admin : result_error("Out of memory");
        r->exec_time_ms = get_time_ms() - t_start;
        return r;
    }
    ParseResult* parsed = parser_parse(tokens);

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
            stmt_locks(parsed->statements[0], tokens, ls, g_db.catalog->current_db);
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
    if (!g_db.exec_ctx.tx_id && !rolled_back) wal_write_buffer(g_db.wal);
    pf_stmt_end();
    pf_process();
    maybe_checkpoint();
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
        // i lock di ogni statement dal testo intero (sovrastima: più tabelle, mai meno)
        int why = 0;
        bool plain = false;
        uint8_t prior[MAX_STMT_LOCKS];
        if (ls) {
            stmt_locks(parsed->statements[i], tokens, ls, g_db.catalog->current_db);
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
    if (!g_db.exec_ctx.tx_id) wal_write_buffer(g_db.wal);   // (vedi db_execute_impl)
    pf_stmt_end();
    pf_process();
    maybe_checkpoint();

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
    Transaction* tx = txm_begin(g_db.txm);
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

static const void* lock_owner(void);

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
        TableSchema* ts = catalog_get_table(g_db.catalog, g_ctab[c->tid].db, g_ctab[c->tid].table);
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
        TableSchema* ts = catalog_get_table(g_db.catalog, ct->db, ct->table);
        // dal diario, senza rileggere; ROLLBACK intero (after = 0): dal BEGIN, così un indice costruito prima della
        // transazione non viene scartato
        if (ts) executor_index_undo(g_db.bp, ct->db, ct->table, ts->root_page_id, tx, after ? after : g_tx_begin_seq);
        else { executor_invalidate_indexes(); break; }
    }
    free(seen);
}

// ── spazio liberato subito (P1.5) ────────────────────────────────
// Una catena di overflow sostituita o eliminata, e le pagine di una tabella eliminata, tornano nella lista delle
// pagine libere appena la modifica che le ha abbandonate è durevole nel log (prima: solo un VACUUM, che vuole
// zero transazioni aperte). Fino ad allora un arresto potrebbe far tornare la riga di prima, che le usa ancora.
// tx != 0: aspetta la fine della transazione (COMMIT o ROLLBACK: dopo l'annullamento le righe rimesse hanno
// catene nuove); ready = LSN da cui la si può liberare (-1 = non ancora deciso); heap: radice di una tabella
typedef struct { uint64_t tx; int64_t ready; uint32_t first, total; uint8_t heap; } PendFree;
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
static void pf_ddl_saved(int how) {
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

static void free_heap(uint32_t root, uint64_t lsn) {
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
#define PF_SYNC_PAGES 16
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

// fine della transazione in memoria (dopo COMMIT, ROLLBACK, o un errore che li ha interrotti)
static void tx_end(bool committed) {
    rr_end();                              // (prima di chg_drop: senza altre viste le voci si liberano subito)
    pf_tx_end(g_db.exec_ctx.tx_id);
    if (committed) txm_commit(g_db.txm, g_db.exec_ctx.tx_id);
    else txm_abort(g_db.txm, g_db.exec_ctx.tx_id);
    chg_drop(g_db.exec_ctx.tx_id, 0, !committed);
    g_db.exec_ctx.tx_id = 0;
    g_num_savepoints = 0;
    if (g_open_tx > 0) g_open_tx--;
    if (g_open_tx == 0) g_chg_lost = false;
    lk_release_all(lock_owner());          // fine della transazione: i lock delle tabelle si liberano
}

static char g_tx_err[400];               // perché l'ultimo COMMIT / ROLLBACK non è riuscito

static bool db_commit_impl(void) {
    if (!g_db.initialized || !g_db.exec_ctx.tx_id) return false;
    g_tx_err[0] = '\0';
    if (io_failed()) {                     // nessuna garanzia: il recupero all'avvio la annullerà
        sv_strlcpy(g_tx_err, sizeof(g_tx_err), io_failed_msg());
        tx_end(false);
        return false;
    }
    if (g_sync_mode == 0) {                // synchronous = OFF: il COMMIT resta nel log, senza fsync
        bool w = wal_write(g_db.wal, LOG_COMMIT, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, NULL, 0, NULL, 0) == SV_OK &&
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
    ok = ok && wal_write(g_db.wal, LOG_COMMIT, g_db.exec_ctx.tx_id, 0, (SVRID){0,0}, NULL, 0, NULL, 0) == SV_OK &&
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
static bool db_rollback_impl(void) {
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
static int g_num_savepoints = 0;   // (dichiarato prima di exec_atomic)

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
    g_num_savepoints = sp_idx + 1;      // il savepoint resta (come in SQL): ci si può tornare ancora
    return true;
}

// ── Sidebar API ──────────────────────────────────────────────────

static NameList* db_list_databases_impl(void) {
    if (!g_db.initialized || !g_db.catalog) return NULL;
    Catalog* c  = g_db.catalog;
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
    Database* db = catalog_get_db(g_db.catalog, db_name);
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
    Database* db = catalog_get_db(g_db.catalog, db_name);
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
    Database* db = catalog_get_db(g_db.catalog, db_name);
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
    Database* db = catalog_get_db(g_db.catalog, db_name);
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
    TableSchema* t = catalog_get_table(g_db.catalog, db_name, table);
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
                snprintf(cols[i].unique_name, sizeof(cols[i].unique_name), "%.63s", c->name);
            }
        }
        for (int k = 0; k < t->num_indexes; k++)
            if (!strcasecmp(t->indexes[k].col_name, t->columns[i].name)) {
                cols[i].indexed = true;
                snprintf(cols[i].index_name, sizeof(cols[i].index_name), "%.63s", t->indexes[k].name);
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
    Database* db = catalog_current_db(g_db.catalog);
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
    s->auto_commit    = g_db.txm ? g_db.txm->autocommit : true;
    strncpy(s->server_version, SV_VERSION_STR, 31);
    return s;
}

void db_session_free(SessionInfo* s) { free(s); }

// CREATE TABLE che ricrea la struttura della tabella (dump, "Copy as SQL")
static char* db_get_create_statement_impl(const char* db_name, const char* table) {
    return executor_create_statement(g_db.catalog, db_name, table, true);
}

static char* db_get_create_statement_nofk_impl(const char* db_name, const char* table) {
    return executor_create_statement(g_db.catalog, db_name, table, false);
}

static char* db_get_foreign_keys_impl(const char* db_name, const char* table) {
    return executor_fk_statements(g_db.catalog, db_name, table);
}

void db_free_string(char* s) { free(s); }

static void db_shutdown_impl(void) {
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
        bool flushed = wal_flush(g_db.wal) == SV_OK && bp_flush_all(g_db.bp) == SV_OK;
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
    if (clean) remove(g_db.log_path);
    // le transazioni delle altre sessioni finiscono qui (il recupero al prossimo avvio le annulla):
    // niente contatori, modifiche in sospeso o lock che sopravvivono al riavvio
    g_open_tx = 0;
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
    txm_destroy(g_db.txm);
    catalog_free(g_db.catalog);
    executor_invalidate_indexes();
    heap_tail_reset();      // (i suggerimenti sono di questo buffer pool: il prossimo avvio li rilegge dal catalogo)
    sv_close(g_db.db_fd);   // rilascia anche il lock del file
    g_db.initialized = false;
}

// ── Helper per l'executor ────────────────────────────────────────

static QueryResult* result_error(const char* msg) {
    QueryResult* r = make_result();
    r->success = false;
    strncpy(r->error, msg, sizeof(r->error) - 1);
    return r;
}

static QueryResult* result_ok(int rows_affected) {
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
    DB_LOCK_SAFE();
    QueryResult* r = db_execute_impl(sql);
    db_unlock();
    return r;
}

// ── prepared statement analizzati una volta (P2.2) ───────────────
// Il testo con i '?' si analizza una volta: i segnaposto diventano nodi letterali dell'albero (il parser li
// elenca, copie comprese), e ogni esecuzione vi scrive i valori e riusa albero e token. Solo SELECT, INSERT,
// UPDATE e DELETE di un solo statement; tutto il resto (e ciò che l'executor rianalizza dal testo, come le
// condizioni degli UPDATE / DELETE su più tabelle) torna NULL e il chiamante usa il testo con i valori.
struct DbPrepared {
    char*        sql;
    TokenList*   tokens;
    ParseResult* parsed;
    ASTExpr**    nodes;
    int          nnodes, nparams;
    uint64_t     gen;               // g_schema_gen dell'analisi
    uint64_t     engine_gen;        // avvio del motore (dopo un riavvio si rianalizza)
    bool         broken;            // da non usare più: il chiamante passa al testo
};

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
        stmt_locks(st, p->tokens, ls, g_db.catalog->current_db);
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
    wal_write_buffer(g_db.wal);
    pf_stmt_end();
    pf_process();
    maybe_checkpoint();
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
    Database* db = db_name ? catalog_get_db(g_db.catalog, db_name) : NULL;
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
            snprintf(f->name, sizeof(f->name), "%.63s", c->name);
            snprintf(f->table, sizeof(f->table), "%.63s", ts->name);
            snprintf(f->ref_table, sizeof(f->ref_table), "%.63s", c->ref_table);
            f->ncols = c->ncols > SV_MAX_KEY_COLS ? SV_MAX_KEY_COLS : c->ncols;
            for (int i = 0; i < f->ncols; i++) {
                if (c->cols[i] < ts->num_columns) snprintf(f->cols[i], 64, "%.63s", ts->columns[c->cols[i]].name);
                snprintf(f->ref_cols[i], 64, "%.63s", c->ref_cols[i]);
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
    TableSchema* t = catalog_get_table(g_db.catalog, db_name, table);
    if (t) {
        snprintf(out->name, sizeof(out->name), "%.63s", t->name);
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
static const void* lock_owner(void) { return g_active ? (const void*)g_active : (const void*)&g_default_session; }

static void session_save(DbSession* s) {
    s->cur_db = g_db.catalog ? g_db.catalog->current_db : -1;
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
    memcpy(s->sp, g_savepoints, sizeof(s->sp));
    s->rr_on = g_rr.on; s->rr_S = g_rr.S; s->rr_epoch = g_rr.epoch; s->rr_losses = g_rr.losses;
    sv_strlcpy(s->user, sizeof(s->user), g_session_user);
}

static void session_load(const DbSession* s) {
    if (g_db.catalog) g_db.catalog->current_db = s->cur_db < g_db.catalog->num_databases ? s->cur_db : -1;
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
    memcpy(g_savepoints, s->sp, sizeof(g_savepoints));
    g_rr.on = same && s->rr_on; g_rr.S = s->rr_S; g_rr.epoch = s->rr_epoch; g_rr.losses = s->rr_losses;
    sv_strlcpy(g_session_user, sizeof(g_session_user), s->user);
}

DbSession* db_session_new(void) {
    DbSession* s = sv_calloc(1, sizeof(DbSession));
    if (s) { s->cur_db = -1; s->ex.row_count = -1; s->iso_p1 = g_iso_global + 1; }    // ROW_COUNT() come all'avvio: nessuno statement ancora
    return s;
}

DbSession* db_session_new_temp(void) {
    DbSession* s = sv_calloc(1, sizeof(DbSession));
    if (!s) return NULL;
    s->ex.row_count = -1;                        // come all'avvio: nessuno statement ancora
    s->iso_p1 = g_iso_global + 1;
    db_lock();
    s->cur_db = g_active ? g_default_session.cur_db : (g_db.catalog ? g_db.catalog->current_db : -1);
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
    TableSchema* t = catalog_get_table(g_db.catalog, db, table);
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
    TableSchema* t = catalog_get_table(g_db.catalog, db, table);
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
            for (int di = 0; ok && di < g_db.catalog->num_databases; di++) {
                const Database* d = &g_db.catalog->databases[di];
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
#define READ_DB_DEFAULT (-100)
// il nucleo, col lock in lettura già preso, su uno statement già analizzato (testo o prepared statement)
static QueryResult* readonly_run(TokenList* tokens, ParseResult* parsed, const char* dbname, int sess_db, const char* user,
                                 int timeout_ms, DbRowSink* sink, bool* refused, double t0, DbSession* sess) {
    QueryResult* r = NULL;
    // database della richiesta, altrimenti quello della sessione (predefinita: non di una sessione attiva)
    int idx = sess_db != READ_DB_DEFAULT ? sess_db : g_active ? g_default_session.cur_db : g_db.catalog->current_db;
    if (idx >= g_db.catalog->num_databases) idx = -1;        // database eliminato dopo l'USE della sessione
    if (dbname && dbname[0]) {
        idx = -1;
        for (int i = 0; i < g_db.catalog->num_databases; i++) if (!strcasecmp(g_db.catalog->databases[i].name, dbname)) idx = i;
    }
    // solo una SELECT, in un database esistente, con un utente che esiste; il resto va per la via normale
    bool ok = parsed && parsed->success && parsed->count == 1 && parsed->statements[0]->type == NODE_SELECT &&
              parsed->statements[0]->select_stmt.num_into == 0 && parsed->statements[0]->nqual_dbs <= 1 &&
              (!dbname || !dbname[0] || idx >= 0) && (!user || !user[0] || auth_user_exists(user));
    // @variabili (stato della sessione) e funzioni dell'utente (possono scrivere): via normale
    for (int i = 0; ok && tokens && i < tokens->count; i++) {
        const Token* t = &tokens->tokens[i];
        if (t->type != TOK_IDENTIFIER || !t->text) continue;
        if (t->text[0] == '@') { ok = false; break; }
        if (!strcasecmp(t->text, "NEXTVAL") || !strcasecmp(t->text, "SETVAL") || !strcasecmp(t->text, "NEXT")) { ok = false; break; }   // sequenze
        if (!strcasecmp(t->text, "GET_LOCK") || !strcasecmp(t->text, "RELEASE_LOCK") || !strcasecmp(t->text, "RELEASE_ALL_LOCKS")) { ok = false; break; }   // lock con nome: della sessione
        if (idx >= 0 && i + 1 < tokens->count && tokens->tokens[i + 1].type == TOK_LPAREN) {
            const Database* d = &g_db.catalog->databases[idx];
            for (int ri = 0; ri < d->num_routines && ok; ri++)
                if (d->routines[ri].is_function && !strcasecmp(d->routines[ri].name, t->text)) ok = false;
        }
    }
    char err[300];
    bool infos = false;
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
        const char* dn = idx >= 0 ? g_db.catalog->databases[idx].name : "";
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
    QueryResult* r = readonly_exec(sql, NULL, s->cur_db < 0 ? -1 : s->cur_db, user, timeout_ms, sink, refused, s);
    if (!*refused) executor_session_state(&s->ex);
    executor_set_session_state(&saved);
    return r;
}

// nome del database corrente di una sessione non attiva ("" = nessuno)
void db_session_db(const DbSession* s, char* out, size_t n) {
    if (n) out[0] = '\0';
    if (!s || !g_db.initialized || !n) return;
    bool lk = db_rd_lock();
    if (s->cur_db >= 0 && s->cur_db < g_db.catalog->num_databases) sv_strlcpy(out, n, g_db.catalog->databases[s->cur_db].name);
    db_rd_unlock(lk);
}

// P1.17: un prepared statement (COM_STMT_EXECUTE) come db_session_read, riusando l'albero già analizzato coi
// valori dei '?' (P2.2): l'albero è della connessione, che lo usa da un solo thread. Albero da rifare (lo schema è
// cambiato), statement non adatto, un '?' rianalizzato dal testo: *refused, e la via normale (db_prepared_exec)
QueryResult* db_session_read_prepared(DbSession* s, DbPrepared* p, const char* const* lits, int n, const char* user,
                                      int timeout_ms, bool* refused) {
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
        r = readonly_run(p->tokens, p->parsed, NULL, s->cur_db < 0 ? -1 : s->cur_db, user, timeout_ms, NULL, refused, t0, s);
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
    int idx = -1;
    for (int i = 0; i < g_db.catalog->num_databases; i++) if (!strcasecmp(g_db.catalog->databases[i].name, name)) idx = i;
    bool ok = idx >= 0;
    if (!ok) snprintf(err, errn, "Database not found");
    if (ok && user && user[0]) {
        ASTNode* u = sv_calloc(1, sizeof(ASTNode));          // lo stesso controllo dello statement USE
        if (!u) { ok = false; snprintf(err, errn, "Out of memory"); }
        else {
            u->type = NODE_USE;
            sv_strlcpy(u->use_stmt.db_name, sizeof(u->use_stmt.db_name), name);
            const char* cur = s->cur_db >= 0 && s->cur_db < g_db.catalog->num_databases ? g_db.catalog->databases[s->cur_db].name : "";
            ok = auth_user_exists(user) && auth_check(user, u, cur, err, errn);
            if (!ok && !err[0]) snprintf(err, errn, "The user no longer exists");
            free(u);
        }
    }
    if (ok) s->cur_db = idx;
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
        out->databases = g_db.catalog ? g_db.catalog->num_databases : 0;
        for (int i = 0; g_db.catalog && i < g_db.catalog->num_databases; i++) out->tables += g_db.catalog->databases[i].num_tables;
        out->in_transaction = g_db.exec_ctx.tx_id != 0;
        for (int i = 0; g_db.txm && i < g_db.txm->num_transactions; i++) if (g_db.txm->transactions[i].active) out->open_transactions++;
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

int db_user_table_grants(const char* user, char (*db)[64], char (*table)[64], unsigned* privs, int max) {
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
    Database* db = g_db.initialized ? catalog_get_db(g_db.catalog, db_name) : NULL;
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


// ── BACKUP / ripristino ─────────────────────────────────────────
// Un backup è una cartella di dati completa (si apre direttamente con segvault o segvault-server):
// dopo un checkpoint si copiano il file delle pagine, il catalogo, la lista delle pagine libere e
// gli utenti; il log resta vuoto. Il lock esclusivo del motore ferma tutto durante la copia.
static const char* const BK_FILES[5] = { "segvault.db", "segvault.cat", "segvault.free", "users.dat", "sequences.txt" };

static bool bk_copy(const char* from, const char* to, bool must_exist, char* err, size_t errn) {
    int in = sv_open(from, SV_O_RDONLY, 0);
    if (in < 0) {
        if (!must_exist) { remove(to); return true; }
        snprintf(err, errn, "cannot read %.400s", from);
        return false;
    }
    int out = sv_open(to, SV_O_WRONLY | SV_O_CREAT | SV_O_TRUNC, 0600);
    if (out < 0) { sv_close(in); snprintf(err, errn, "cannot write %.400s", to); return false; }
    char* buf = sv_malloc(1 << 20);
    bool ok = buf != NULL;
    while (ok) {
        int n = (int)sv_read(in, buf, 1u << 20);
        if (n < 0) ok = false;
        if (n <= 0) break;
        ok = sv_write_full(out, buf, (size_t)n);
    }
    if (ok) ok = sv_fsync(out) == 0;
    free(buf);
    sv_close(in);
    if (sv_close(out) != 0) ok = false;
    if (!ok) snprintf(err, errn, "copy to %.400s failed", to);
    return ok;
}

static bool bk_has_data(const char* dir) {
    char p[700];
    snprintf(p, sizeof(p), "%.600s" SV_PATH_SEP "segvault.db", dir);
    int fd = sv_open(p, SV_O_RDONLY, 0);
    if (fd < 0) return false;
    sv_close(fd);
    return true;
}

static bool bk_copy_dir(const char* from, const char* to, char* err, size_t errn) {
    for (int i = 0; i < 5; i++) {
        char a[700], b[700];
        snprintf(a, sizeof(a), "%.600s" SV_PATH_SEP "%s", from, BK_FILES[i]);
        snprintf(b, sizeof(b), "%.600s" SV_PATH_SEP "%s", to, BK_FILES[i]);
        if (!bk_copy(a, b, i < 2, err, errn)) return false;
    }
    char w[700];
    snprintf(w, sizeof(w), "%.600s" SV_PATH_SEP "segvault.wal", to);
    remove(w);                                            // log vuoto: niente da rifare
    return true;
}

static bool db_backup_impl(const char* dir, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (!dir || !dir[0]) { snprintf(err, errn, "Missing backup folder"); return false; }
    if (g_open_tx > 0) { snprintf(err, errn, "BACKUP is not allowed while a transaction is open"); return false; }
    if (!strcmp(dir, g_db.data_dir)) { snprintf(err, errn, "The backup folder must not be the data folder"); return false; }
    char part[600];                                      // crea anche le cartelle intermedie
    sv_strlcpy(part, sizeof(part), dir);
    for (char* q = part + 1; *q; q++)
        if (*q == '/' || *q == '\\') { char c = *q; *q = '\0'; sv_mkdir(part); *q = c; }
    sv_mkdir(dir);                                        // può esistere già
    if (bk_has_data(dir)) { snprintf(err, errn, "%.300s already contains a database: choose an empty folder", dir); return false; }
    if (!do_checkpoint()) { snprintf(err, errn, "Checkpoint failed"); return false; }
    free_list_save();
    sv_fsync(g_db.db_fd);
    return bk_copy_dir(g_db.data_dir, dir, err, errn);
}

static bool db_init_impl(const char* data_directory);

static bool db_restore_impl(const char* dir, char* err, size_t errn) {
    if (!g_db.initialized) { snprintf(err, errn, "Database not initialized"); return false; }
    if (g_open_tx > 0) { snprintf(err, errn, "Restore is not allowed while a transaction is open"); return false; }
    if (!dir || !bk_has_data(dir)) { snprintf(err, errn, "%.300s is not a SegVault backup (segvault.db missing)", dir ? dir : ""); return false; }
    if (!strcmp(dir, g_db.data_dir)) { snprintf(err, errn, "That is the data folder itself"); return false; }
    // i dati attuali restano in <dati>/before-restore: un ripristino sbagliato si può annullare
    char keep[600];
    snprintf(keep, sizeof(keep), "%.560s" SV_PATH_SEP "before-restore", g_db.data_dir);
    sv_mkdir(keep);
    char dd[512];
    sv_strlcpy(dd, sizeof(dd), g_db.data_dir);
    if (!do_checkpoint()) { snprintf(err, errn, "Checkpoint failed"); return false; }
    free_list_save();
    sv_fsync(g_db.db_fd);
    if (!bk_copy_dir(dd, keep, err, errn)) return false;
    db_shutdown_impl();
    bool ok = bk_copy_dir(dir, dd, err, errn);
    if (!ok) {                                            // rimette i dati di prima
        char e2[300];
        bk_copy_dir(keep, dd, e2, sizeof(e2));
    }
    if (!db_init_impl(dd)) { snprintf(err, errn, "Restored files cannot be opened: %.200s (previous data in %.200s)", g_init_error, keep); return false; }
    return ok;
}

// ── cartelle che lo statement SQL BACKUP TO non può usare (CR-B6) ──
// Il server registra la sua cartella web e quelle dei siti: un backup lì dentro metterebbe database e users.dat
// nella radice di un sito. Il backup dalla GUI (db_backup) non passa di qui: il percorso lo sceglie l'utente.
static SvRwLock g_bk_deny_lock = SV_RWLOCK_INIT;
static char**   g_bk_deny;
static int      g_bk_deny_n;

// percorso assoluto con i link risolti, anche se le ultime cartelle non esistono ancora (".." vietato dopo di esse)
static bool bk_existing(const char* p, char* abs, size_t absn) {
#ifdef _WIN32
    struct _stat64 st;
    char probe[8];
    if (strlen(p) == 2 && p[1] == ':') { snprintf(probe, sizeof(probe), "%s/", p); p = probe; }   // "C:" = radice del disco
    if (_stat64(p, &st) != 0 || !_fullpath(abs, p, absn)) return false;
    for (char* q = abs; *q; q++) if (*q == '\\') *q = '/';
    return true;
#else
    char tmp[PATH_MAX];
    if (!realpath(p, tmp) || strlen(tmp) >= absn) return false;
    memcpy(abs, tmp, strlen(tmp) + 1);
    return true;
#endif
}

static bool bk_resolve(const char* path, char* out, size_t outn) {
    char tmp[4096];
    int n;
    bool absolute = path[0] == '/' || path[0] == '\\' || (isalpha((unsigned char)path[0]) && path[1] == ':');
    if (absolute) n = snprintf(tmp, sizeof(tmp), "%s", path);
    else {
        char cwd[2048];
        if (!getcwd(cwd, sizeof(cwd))) return false;
        n = snprintf(tmp, sizeof(tmp), "%s/%s", cwd, path);
    }
    if (n < 0 || n >= (int)sizeof(tmp)) return false;
    for (char* q = tmp; *q; q++) if (*q == '\\') *q = '/';
    size_t cut = strlen(tmp);
    while (cut > 1 && tmp[cut - 1] == '/') tmp[--cut] = '\0';
    for (;;) {                                           // tmp[0, cut) = cartella che forse esiste, il resto è nuovo
        char abs[4096];
        char save = tmp[cut];
        tmp[cut] = '\0';
        bool ok = bk_existing(cut ? tmp : "/", abs, sizeof(abs));
        tmp[cut] = save;
        if (ok) {
            const char* rest = tmp + cut;                 // "" oppure "/a/b"
            for (const char* c = rest; *c; ) {            // ".." nella parte nuova non si potrebbe risolvere
                c++;
                const char* e = strchr(c, '/');
                size_t cl = e ? (size_t)(e - c) : strlen(c);
                if (cl == 2 && c[0] == '.' && c[1] == '.') return false;
                c += cl;
            }
            size_t al = strlen(abs);
            while (al > 0 && abs[al - 1] == '/') abs[--al] = '\0';   // "/" -> "", "C:/" -> "C:"
            n = snprintf(out, outn, "%s%s", abs, rest);
            if (!out[0] && outn > 1) { out[0] = '/'; out[1] = '\0'; }
            return n >= 0 && n < (int)outn;
        }
        if (cut == 0) return false;
        size_t k = cut;
        while (k > 0 && tmp[k - 1] != '/') k--;
        if (k == 0) return false;
        cut = k - 1;
    }
}

static bool bk_under(const char* p, const char* root) {   // p è root o una sua sottocartella
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') rl--;
#ifdef _WIN32
    if (strncasecmp(p, root, rl)) return false;
#else
    if (strncmp(p, root, rl)) return false;
#endif
    return p[rl] == '\0' || p[rl] == '/' || (rl == 1 && root[0] == '/');
}

void db_backup_protect(const char* dir, bool on) {
    char abs[4096];
    if (!dir || !dir[0] || !bk_resolve(dir, abs, sizeof(abs))) return;
    sv_rw_wr(&g_bk_deny_lock);
    if (on) {
        char** nv = realloc(g_bk_deny, sizeof(char*) * (size_t)(g_bk_deny_n + 1));
        char* d = nv ? strdup(abs) : NULL;
        if (nv) g_bk_deny = nv;
        if (d) g_bk_deny[g_bk_deny_n++] = d;
    } else {
        for (int i = 0; i < g_bk_deny_n; i++)
            if (!strcmp(g_bk_deny[i], abs)) { free(g_bk_deny[i]); g_bk_deny[i] = g_bk_deny[--g_bk_deny_n]; break; }
    }
    sv_rw_wrunlock(&g_bk_deny_lock);
}

static bool backup_target_ok(const char* dir, char* err, size_t errn) {
    char abs[4096], data[4096];
    if (!dir || !dir[0]) { snprintf(err, errn, "Missing backup folder"); return false; }
    if (!bk_resolve(dir, abs, sizeof(abs))) { snprintf(err, errn, "Invalid backup folder: %.300s", dir); return false; }
    if (bk_resolve(g_db.data_dir, data, sizeof(data)) && bk_under(abs, data)) {
        snprintf(err, errn, "The backup folder must not be inside the data folder");
        return false;
    }
    bool deny = false;
    sv_rw_rd(&g_bk_deny_lock);
    for (int i = 0; i < g_bk_deny_n && !deny; i++) deny = bk_under(abs, g_bk_deny[i]);
    sv_rw_rdunlock(&g_bk_deny_lock);
    if (deny) { snprintf(err, errn, "The backup folder must not be inside a folder served by the web server"); return false; }
    return true;
}

bool db_backup(const char* dir, char* err, size_t errn) {
    db_lock();
    bool r = db_backup_impl(dir, err, errn);
    db_unlock();
    return r;
}

bool db_restore(const char* dir, char* err, size_t errn) {
    db_lock();
    UNSAFE_BUMP();
    bool r = db_restore_impl(dir, err, errn);
    db_unlock();
    return r;
}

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

typedef struct { char db[SV_MAX_NAME_LEN]; char name[SV_MAX_NAME_LEN]; char definer[SV_MAX_NAME_LEN]; bool preserve; } EvItem;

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
    Database* d = catalog_get_db(g_db.catalog, db);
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
    if (g_db.initialized && g_db.catalog) {
        for (int d = 0; d < g_db.catalog->num_databases; d++) {
            Database* db = &g_db.catalog->databases[d];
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
    for (int d = 0; g_db.initialized && g_db.catalog && d < g_db.catalog->num_databases; d++)
        for (int i = 0; i < g_db.catalog->databases[d].num_events; i++) {
            long long nx = executor_event_next(&g_db.catalog->databases[d].events[i], g_ev_since);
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
static void ev_ensure_thread(void) {
    if (g_ev_thread || !g_db.initialized || !g_db.catalog) return;
    bool any = false;
    for (int d = 0; d < g_db.catalog->num_databases && !any; d++) any = g_db.catalog->databases[d].num_events > 0;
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
