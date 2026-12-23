// Tipi, macro e funzioni comuni ai file del motore (db_api.c e db_*.c): privato di src/bridge. CR-M6: db_api.c era di 6 100 righe.
#ifndef SV_DB_INT_H
#define SV_DB_INT_H

#include "db_api.h"
#include "../storage/engine_state.h"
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
#include "../tx/binlog.h"
#include "../tx/binlog_apply.h"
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
  static inline int db_lock_file(int fd) {
      long cur = _lseek(fd, 0, SEEK_CUR);
      _lseek(fd, 0, SEEK_SET);
      int r = _locking(fd, _LK_NBLCK, 1);   // primo byte del file
      _lseek(fd, cur, SEEK_SET);
      return r;
  }
#else
  #include <pthread.h>
  #include <sys/file.h>
  static inline int db_lock_file(int fd) { return flock(fd, LOCK_EX | LOCK_NB); }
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


#define TOP_DEPTH (1 + g_hold)
#define UNSAFE_BUMP() do { if (atomic_load(&g_ry_live)) atomic_fetch_add(&g_unsafe_epoch, 1); } while (0)
#define DB_LOCK_RAW() do { g_lock_safe++; db_lock(); g_lock_safe--; } while (0)
#define DB_LOCK_SAFE() db_lock_api()
#define SYNC_NORMAL_MS 100
typedef struct { unsigned long len, load; unsigned long long total, avail, tpf, apf, tv, av, aev; } SvMemStatus;
#define SV_WAL_CHECKPOINT_BYTES (16L << 20)
typedef struct { uint8_t* bits; uint32_t n; } TreeMarks;
#define SV_AUTO_VACUUM_PAGES 1024
#define QUAL_INFOSCHEMA (-3)   // information_schema.x: tabelle virtuali del catalogo
// P1.18: DELETE con lock per riga su una tabella con UNIQUE oltre la chiave: dopo l'esecuzione (motore ancora preso)
// lock X sui valori UNIQUE delle righe cancellate (uq_lock_deleted), così chi reinserisce quei valori aspetta l'esito
typedef struct { bool on; int db; char lk_table[SV_MAX_NAME_LEN]; char table[SV_MAX_NAME_LEN]; char dbname[SV_MAX_NAME_LEN]; } UqPending;
typedef struct { QueryResult* r; int cap; } MaintOut;
typedef struct { char name[SV_MAX_NAME_LEN]; int64_t offset; uint64_t chg_seq; size_t bl_mark; } SavepointRec;
struct DbSession {
    bool         fk_off;            // SET FOREIGN_KEY_CHECKS = 0 in questa sessione
    UserVars*    uvars;             // variabili @x della sessione
    int          cur_db;            // indice nel catalogo (-1 = nessuno)
    char         cur_db_name[SV_MAX_NAME_LEN];   // il suo nome: l'indice vale solo se lì c'è ancora lui (sess_db)
    uint64_t     tx_id;
    SavepointRec sp[64];
    int          nsp;
    char         user[64];
    uint64_t     gen;               // avvio del motore a cui appartiene tx_id (dopo un riavvio non vale più)
    int64_t      tx_start;          // posizione del BEGIN nel log (l'annullamento parte da lì)
    uint64_t     tx_begin_seq;      // sequenza delle modifiche al BEGIN (diario degli indici)
    bool         tx_ddl;            // la transazione ha cambiato lo schema: ROLLBACK invalida tutto
    ExecSessionState ex;            // LAST_INSERT_ID(), FOUND_ROWS(), ROW_COUNT() della sessione (AUD-6)
    int          iso_p1;            // livello di isolamento della sessione + 1 (2 = REPEATABLE READ predefinito, P1.19)
    int          iso_next_p1;       // SET TRANSACTION ISOLATION LEVEL senza SESSION: la prossima transazione + 1 (0 = nessuno)
    bool         rr_on;             // vista REPEATABLE READ della transazione (rr_install): inizio, contatori
    uint64_t     rr_S;
    unsigned     rr_epoch, rr_losses;
    BlTx*        bl;                // righe della transazione per il binlog (P4.4), scritte al COMMIT
};
// (database, tabella) delle modifiche: un id piccolo invece di due nomi copiati in ogni voce (184 -> 56 byte
// per riga modificata); l'elenco degli id si svuota quando non ci sono più modifiche in sospeso
typedef struct { char db[SV_MAX_NAME_LEN], table[SV_MAX_NAME_LEN]; } ChgTable;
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
#define STMT_TX_BASE (1ULL << 62)                  // id di statement (exec_tracked): da qui in su
#define RV_MAX 512
#define CHG_GC_DUE() (g_nended && (!atomic_load(&g_ry_live) || g_nended >= g_gc_next))
// ── pagine con modifiche aperte, per transazione (P1.18) ──
// Righe diverse di una tabella possono essere di transazioni aperte diverse: una pagina con modifiche di A non
// riceve spazio nuovo da B (heap_set_page_guard), così il ROLLBACK di A trova il posto per rimettere le sue righe.
// Indirizzamento aperto per pagina (le voci di una pagina stanno nella stessa sequenza di sondaggio); n == 0 libero.
// Si aggiunge a ogni modifica, si ricostruisce a fine transazione (chg_drop, che è già O(voci)).
typedef struct { uint32_t pid; int n; uint64_t tx; } PgUse;
#define CHG_UNDO 250
typedef struct { RID rid; const uint8_t* old; size_t ol; bool fresh, dead; } SnapRow;
// RID -> posizione in SnapRow (indirizzamento aperto; -1 libero): la ricostruzione della versione confermata
// era quadratica (ricerca lineare per ogni modifica), con 100 000 righe modificate ~5·10^9 confronti
typedef struct { int* h; size_t cap; } RidMap;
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
#define SNAP_MAX 32
#define RY_FAIL_MSG "Query interrupted: the table changed in a way this read could not follow; run it again"
#define MAX_STMT_LOCKS 96
typedef struct {
    LkReq r[MAX_STMT_LOCKS];
    int   n;
    bool  overflow;               // troppe tabelle: si usa il lock globale esclusivo
    bool  nowait;                 // FOR UPDATE / FOR SHARE NOWAIT: un lock occupato è subito un errore (3572)
    // FOR UPDATE SKIP LOCKED (P1.18): IX sulla tabella, poi le righe del risultato prese una a una senza aspettare
    bool  skip;
    int   skip_db;
    char  skip_table[SV_MAX_NAME_LEN];         // in minuscolo, come le voci dei lock
    char  skip_pk[SV_MAX_NAME_LEN];
} LockSet;
#define ROW_LOCK_MAX 64
#define UQ_MAX_GROUPS 16
// ── valori UNIQUE oltre la chiave (P1.18) ──
// Un gruppo è l'insieme delle colonne di un vincolo / indice UNIQUE (in ordine crescente: due dichiarazioni delle
// stesse colonne danno lo stesso lock). Il lock di un valore è tabella\x1fu<hash del gruppo e dei testi canonici>:
// lo prendono X un INSERT (i valori che scrive) e un DELETE (i valori delle righe che toglie, dopo averle tolte). Un
// INSERT dello stesso valore aspetta il COMMIT / ROLLBACK di chi l'ha tolto o inserito: il ROLLBACK di un DELETE non
// rimette mai un valore che un'altra transazione ha già confermato
typedef struct { int n; int c[16]; } UqGroup;
typedef struct { unsigned long long seq; double deadline; } LockWaitArg;
typedef struct { int64_t target; uint64_t epoch; bool ok; } GcArg;
// ── spazio liberato subito (P1.5) ────────────────────────────────
// Una catena di overflow sostituita o eliminata, e le pagine di una tabella eliminata, tornano nella lista delle
// pagine libere appena la modifica che le ha abbandonate è durevole nel log (prima: solo un VACUUM, che vuole
// zero transazioni aperte). Fino ad allora un arresto potrebbe far tornare la riga di prima, che le usa ancora.
// tx != 0: aspetta la fine della transazione (COMMIT o ROLLBACK: dopo l'annullamento le righe rimesse hanno
// catene nuove); ready = LSN da cui la si può liberare (-1 = non ancora deciso); heap: radice di una tabella
typedef struct { uint64_t tx; int64_t ready; uint32_t first, total; uint8_t heap; } PendFree;
#define PF_SYNC_PAGES 16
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
#define READ_DB_DEFAULT (-100)
typedef struct { char db[SV_MAX_NAME_LEN]; char name[SV_MAX_NAME_LEN]; char definer[SV_MAX_NAME_LEN]; bool preserve; } EvItem;

// stato globale del motore (db_api.c)
typedef struct {
    Catalog*    catalog;
    BufferPool* bp;
    WAL*        wal;
    ExecCtx     exec_ctx;
    char          data_dir[512];
    char          db_path[512];
    char          cat_path[512];
    char          log_path[512];
    int           db_fd;
    bool          initialized;
} DbEngine;
extern DbEngine g_db;
extern int g_nchg;

// una lettura parallela che può cedere il motore agli scrittori (db_mvcc.c)
typedef struct {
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
} ReaderYield;
extern _Thread_local ReaderYield g_ry;

// vista REPEATABLE READ della sessione attiva (session_save / load)
typedef struct { bool on; uint64_t S; unsigned epoch, losses; } RrView;
extern RrView g_rr;

extern int g_nctab;
extern _Thread_local void (*g_wait_leave)(void*);
extern _Thread_local void (*g_wait_enter)(void*);

// ── funzioni condivise fra i file del motore (db_*.c) ──
void stmt_gate(void);   // lo statement di questo thread non è sicuro per le letture sospese: le aspetta
void wr_acquire_db(void);
void wait_outside_engine(unsigned long long seq, double deadline);
bool uq_lock_deleted(uint64_t after);
uint64_t tx_now(void);
void tx_end(bool committed);
bool try_snapshot(const LockSet* ls);
// B5: la LockSet di uno statement (22 KB) da uno slot del thread, sv_malloc solo se è già in uso (rientro)
LockSet* ls_take(void);
void ls_give(LockSet* ls);
void trees_write(void);
void trees_free_garbage(void);
bool stmt_safe(const ASTNode* st, const TokenList* tokens);
void stmt_locks(const ASTNode* st, const TokenList* tl, LockSet* ls, int dbi);
int stmt_lock_kind(const ASTNode* st);
void snapshot_clear(void);
bool snapshot_build(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out);
bool skip_locked_tokens(const TokenList* tl);
QueryResult* skip_locked_rows(ASTNode* st, const LockSet* ls);
bool sinc_snapshot(uint64_t tx, uint64_t except, int dbi, const char* table, HeapSnapshot* out);
void sinc_drop_all(void);
bool share_read(const TokenList* tl);
void session_save(DbSession* s);
void session_load(const DbSession* s);
bool see_db_of_session(const char* db);
void ry_end(void);
void rv_unregister(uint64_t S);
const HeapSnapshot* rv_resolve(uint32_t root);
bool rv_register(uint64_t S);
bool rr_wanted(bool plain, const ASTNode* st, const TokenList* tokens);
void rr_uninstall(void);
bool rr_install(void);
void rr_end(void);
QueryResult* result_ok(int rows_affected);
QueryResult* result_error(const char* msg);
bool reads_hold_locks(void);
void reader_yield(HeapScan* scan);
int qual_db_index(const ASTNode* stmt, int cur, char* err, size_t errn);
bool proc_auth(const ASTNode* st, char* err, size_t errn);
void pf_ddl_saved(int how);
bool page_guard(uint32_t pid);
uint64_t owner_tx(const void* owner);
long long named_lock_hook(int op, const char* name);
void maybe_checkpoint(void);
bool checkpoint_due(void);                      // (P1.23) la corsia di scrittura cede alla via normale quando la manutenzione è dovuta
bool log_durable(uint64_t* epoch_out);
bool locking_read(const TokenList* tl);
const void* lock_owner(void);
const char* io_failed_msg(void);
bool io_failed(void);
size_t index_mem_limit(void);
bool implicit_commit_stmt(const ASTNode* s);
double get_time_ms(void);
bool get_lock_stmt(const ASTNode* st, char* name, size_t nn, double* secs);
extern SvRwLock g_writer_mx;
extern atomic_int g_wr_waiting;           // scrittori fermi sul lock del motore (le letture lunghe cedono);
extern _Thread_local void* g_wait_ud;
extern _Thread_local UqPending g_uq;   // (per thread: mentre aspetta un lock altre sessioni preparano i loro);
extern atomic_uint g_unsafe_epoch;
extern int64_t g_tx_start;      // transazione attiva: posizione del suo BEGIN nel log;
extern char g_tx_err[400];               // perché l'ultimo COMMIT / ROLLBACK non è riuscito;
extern bool g_tx_ddl;           // ... e se ha cambiato lo schema (o eseguito procedure);
extern uint64_t g_tx_begin_seq;                  // g_chg_seq al BEGIN della transazione corrente;
extern _Thread_local DbSession* g_thr_sess;      // la sessione che questo thread ha reso attiva (NULL;
extern int    g_sync_mode;
extern atomic_int g_stmt_waiting;         // uno statement non sicuro aspetta g_stmt_rw: nessuna lettura nuova lo prende;
extern uint64_t g_stmt_tx;                // statement DML senza transazione in corso (P1.17): id delle sue modifiche;
extern SvRwLock g_stmt_rw;
extern _Thread_local HeapSnapshot g_snaps[SNAP_MAX];   // per thread: anche le letture in parallelo (readonly_run) ne costruiscono;
extern char g_session_user[64];
extern _Thread_local char g_see_user[64];
extern atomic_uint g_ry_poison;           // uno statement non sicuro è passato senza aspettarle: falliscono;
extern atomic_int g_ry_live;              // letture in corso che possono cedere;
extern int      g_rv_n;
extern SvRwLock g_rv_lock;
extern _Thread_local DbRowSink* g_row_sink;        // db_execute_stream in corso su questo thread;
extern atomic_ullong g_reader_yields;     // cessioni delle letture (diagnostica, test);
extern atomic_ullong g_reader_skips[3];   // prime cessioni mancate: statement non sicuro in attesa, vista non registrata, versione non costruita;
extern atomic_int g_read_running;
extern atomic_int g_rd_waiting;           // lettori fermi davanti al lock del motore;
extern int g_open_tx;                     // transazioni aperte, di tutte le sessioni (con il lock del motore);
extern int g_num_savepoints;
extern BlTx* g_bl_tx;                   // righe per il binlog della sessione attiva (P4.4)
extern _Thread_local int g_nsnaps;
extern int       g_nended;                       // voci di transazioni finite ancora nell'elenco (g_ry_live);
extern int g_lock_wait_ms;
extern _Thread_local int g_lock_safe;     // > 0: chi prende il motore fa solo cose sicure (o le controlla dopo);
extern _Thread_local int g_lock_depth;
extern _Atomic double g_last_sync;
extern bool g_iso_next_fresh;           // appena impostato: lo statement SET stesso non lo consuma;
extern int  g_iso_next;
extern int  g_iso_global;
extern int  g_iso;
extern char g_init_error[400];
extern _Thread_local bool g_holds_stmt;   // questo thread ha g_stmt_rw in esclusiva (fino all'uscita dal motore);
extern _Thread_local int g_hold;
extern DbSession  g_default_session;
extern SvRwLock g_db_rw;
extern int       g_ctab_last;
extern ChgTable* g_ctab;
extern int64_t g_ckpt_kept;      // byte rimasti nel log dopo l'ultimo checkpoint (record delle transazioni aperte);
extern uint64_t  g_chg_seq;
extern bool g_chg_lost;         // una modifica non è stata registrata (memoria): ROLLBACK invalida tutto;
extern unsigned  g_chg_losses;                   // modifiche non registrate (memoria): le letture sospese falliscono;
extern TxChange* g_chg;
extern atomic_int g_cancel_requested;
extern long g_cache_mb;                     // 0;
extern DbSession* g_active;
void free_list_save(void);
void free_list_load(void);
void free_heap(uint32_t root, uint64_t lsn);
QueryResult* exec_tracked(ASTNode* st);
QueryResult* exec_table_maint(ASTNode* stmt);
QueryResult* exec_one_in(ASTNode* stmt);
QueryResult* exec_one(ASTNode* stmt);
QueryResult* exec_atomic(ASTNode* stmt);
bool         is_tx_control(const ASTNode* st);
QueryResult* routine_tx(const ASTNode* stmt);                    // COMMIT / ROLLBACK / ... dentro una procedura
QueryResult* routine_dyn(ExecCtx* ctx, const char* text);        // PREPARE / EXECUTE / DEALLOCATE dentro una procedura
extern _Thread_local int g_call_wrap, g_call_sp_before;   // CALL atomica: 1 transazione sua, 2 savepoint (routine_tx)
void ev_ensure_thread(void);
void engine_step_out(void (*fn)(void*), void* arg);
bool do_vacuum_full(int* freed);
bool do_vacuum(int* freed);
bool do_checkpoint(void);
int ddl_durable(void);
void db_unlock(void);
void db_shutdown_impl(void);
bool db_rollback_impl(void);
void db_lock_api(void);
void db_lock(void);
bool db_init_impl(const char* data_directory);
bool db_backup_impl(const char* dir, char* err, size_t errn);
bool db_restore_impl(const char* dir, char* err, size_t errn);                      // RESTORE FROM 'dir' (motore preso)
bool db_restore_at_impl(const char* dir, const char* when, char* err, size_t errn); // ... UNTIL 'istante' (P4.4)
QueryResult* exec_purge_logs(const ASTNode* stmt);                                 // PURGE BINARY LOGS, RESET MASTER
bool db_wal_archive_set_mb(long long mb, char* err, size_t errn);   // SET GLOBAL wal_archive_max_mb (P4.4)
int64_t db_now_us(void);          // microsecondi UTC dall'epoca (istanti di COMMIT e DDL nel log, P4.4)
bool db_wal_archive_set(bool on, char* err, size_t errn);   // SET GLOBAL wal_archive (P4.4)
bool db_log_bin_set(bool on, char* err, size_t errn);      // SET GLOBAL log_bin (P4.4 fase 3)
void db_wal_archive_load(const char* data_dir);               // archivio acceso se c'è <dati>/wal-archive/max_mb
const char* cur_db_name(void);
int ctab_id(const char* db, const char* table, bool create);
uint64_t chg_seq_now(void);
bool chg_hook(uint64_t tx, const char* db, const char* table, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol);
void chg_drop(uint64_t tx, uint64_t after, bool undone);
int cat_save(void);
int cache_frames(long mb);
bool backup_target_ok(const char* dir, char* err, size_t errn);
extern const char* const ISO_NAMES[];

void lane_mx_init(void);                              // strisce delle corsie (db_session_rw.c)
// condivisi fra db_api.c e db_session_rw.c (vie di lettura e corsie di scrittura, P3.17)
extern _Thread_local bool g_ro_wait_stmt;
extern _Thread_local int g_rd_depth;
extern uint64_t g_engine_gen;
extern int g_npf;
bool db_rd_lock(void);
void db_rd_unlock(bool taken);
bool phase_d_try(void);
void phase_d_exit(void);
int gc_fsync_fd(int fd);
int session_db_index(const DbSession* s);
extern uint64_t g_schema_gen;
extern unsigned long long g_prep_runs;
bool prep_parse(DbPrepared* p);
bool prep_bind(ASTExpr* e, const char* lit);

#endif
