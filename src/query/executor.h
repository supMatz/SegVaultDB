#ifndef EXECUTOR_H
#define EXECUTOR_H

#include "../../include/common.h"
#include "../catalog/schema.h"
#include "../storage/buffer_pool.h"
#include "../table/tuple.h"
#include "../table/heap.h"
#include "../index/bptree.h"
#include "../bridge/db_api.h"
#include "../tx/wal.h"
#include "parser.h"

struct BindCtx;
struct EvalCtx;

typedef struct ExecCtx {
    Catalog*    catalog;
    BufferPool* bp;
    WAL*        wal;
    uint64_t    tx_id;
    uint64_t    stmt_tx;    // P1.17: statement DML senza transazione che può cedere il motore: le sue modifiche si registrano
                            // sotto questo id (versione confermata per i lettori), tolte alla fine dello statement
    // istruzioni del corpo di un trigger: NEW e OLD sono visibili come una query esterna
    struct BindCtx* trig_bind;
    struct EvalCtx* trig_eval;
    int         trig_depth;       // trigger annidati (un trigger che ne attiva altri)
    // permessi delle istruzioni di una procedura (utente che la chiama); NULL = tutto permesso
    bool      (*auth_hook)(const ASTNode* stmt, char* err, size_t errn);
    // START TRANSACTION / COMMIT / ROLLBACK / SAVEPOINT in una procedura: le transazioni della sessione (P4.28)
    QueryResult* (*tx_hook)(const ASTNode* stmt);
    QueryResult* (*dyn_hook)(struct ExecCtx* ctx, const char* text);   // PREPARE / EXECUTE / DEALLOCATE in una procedura
    // routine in esecuzione (variabili locali, cursori, handler): NULL fuori dalle routine
    void*       routine;
    bool        rt_notfound;      // l'ultima SELECT ... INTO non ha trovato righe (condizione NOT FOUND)
    // permessi sulle tabelle: ogni tabella letta o scritta si controlla qui, dove l'executor la apre
    // (NULL o "" = tutto permesso). priv_off > 0 dentro il corpo di una vista: i permessi del corpo
    // sono stati controllati per chi l'ha creata (CREATE VIEW esegue la definizione)
    const char* user;
    int         priv_off;
    bool        timed;            // EXPLAIN ANALYZE: misurare il tempo di ogni SELECT (st_ms)
} ExecCtx;

// l'utente ha il permesso priv (AUTH_*) sulla tabella db.table? Altrimenti scrive l'errore in err
bool executor_priv_ok(const ExecCtx* x, const char* db, const char* table, unsigned priv, char* err, size_t errn);

// variabili di sessione (@x): ogni sessione ha le sue; db_api le scambia insieme al resto dello stato
typedef struct UserVars UserVars;
UserVars* executor_uservars(void);
void      executor_set_uservars(UserVars* v);
void      executor_uservars_free(UserVars* v);
// avvisi di MySQL (P4.5): i valori che il motore ha corretto senza strict, come in SHOW WARNINGS. Il massimo è quello
// predefinito di max_error_count; oltre si contano ma non si mostrano piu'
#define SV_MAX_WARNINGS 64
typedef struct {
    int  code;
    char message[160];
} ExecWarning;
// stato che MySQL tiene per connessione: LAST_INSERT_ID(), FOUND_ROWS(), ROW_COUNT(). Nell'executor è per thread;
// db_api lo salva e lo ripristina con la sessione (AUD-6: prima una sessione vedeva l'id generato da un'altra)
typedef struct {
    int64_t   last_insert_id;
    long long found_rows;
    long long row_count;
    char      sql_mode[256];      // SET sql_mode della sessione (P4.5)
    bool      sql_mode_set;       // false = il valore predefinito
    bool      no_triggers;        // sessione della replica: i trigger del primario sono già nel binlog (PD1)
    int       nwarnings;          // avvisi dell'ultimo statement (P4.5)
    int       warnings_total;     // anche oltre SV_MAX_WARNINGS
    ExecWarning warnings[SV_MAX_WARNINGS];
} ExecSessionState;
// avvisi dello statement in corso e dell'ultimo (per SHOW WARNINGS e @@warning_count)
void      executor_warning(int code, const char* fmt, ...);
void      executor_warnings_clear(void);
void      executor_warnings_finish(void);
int       executor_warning_count(void);
int       executor_last_warning_count(void);   // anche dopo che la sessione ha ripristinato il suo stato (OK packet)
void      executor_warning_row_base(int base); // P4.6: riga del file da cui partono gli avvisi dello statement
int       executor_warning_row(int row);
void      executor_client_local_infile(bool on); // P4.6: il file di LOAD DATA LOCAL è arrivato dal client (niente FILE)
const ExecWarning* executor_warnings(int* n);
void      executor_session_state(ExecSessionState* out);
void      executor_set_session_state(const ExecSessionState* in);
// lock con nome (GET_LOCK, RELEASE_LOCK, IS_FREE_LOCK, IS_USED_LOCK, RELEASE_ALL_LOCKS): li tiene db_api per la
// sessione (AUD-8). op: 0 GET (senza attesa), 1 RELEASE, 2 IS_FREE, 3 IS_USED (id di chi lo tiene), 4 RELEASE_ALL.
// Ritorna il valore SQL, -1 = NULL
typedef long long (*ExecNamedLockHook)(int op, const char* name);
void      executor_set_named_lock_hook(ExecNamedLockHook h);
// risultato di GET_LOCK già deciso da db_api (attesa fatta fuori dal motore per SELECT GET_LOCK(nome, secondi)):
// la prossima chiamata a GET_LOCK di questo thread lo restituisce senza riprovare
void      executor_named_lock_preset(int r);
// PREPARE / EXECUTE / DEALLOCATE PREPARE della sessione
bool        executor_prepare_store(const char* name, const char* sql);
const char* executor_prepare_get(const char* name);
bool        executor_prepare_drop(const char* name);
char*       executor_uservar_literal(const char* name);      // @nome come letterale SQL (malloc'd)
// sequenze (CREATE SEQUENCE): file di stato nella cartella dei dati (caricato qui)
void        executor_set_seq_file(const char* path);
void        executor_drop_db_sequences(const char* db);
// assegnazioni di SET @a = espr, ... (NODE_SET)
QueryResult* executor_set_session_vars(ExecCtx* ctx, ASTNode* stmt);

QueryResult* executor_run(ExecCtx* ctx, ASTNode* stmt);

// scarta gli indici in memoria (da chiamare dopo ROLLBACK o modifiche alle pagine fuori dall'executor)
void executor_invalidate_indexes(void);
// solo quella tabella (indici in memoria e mappa dello spazio libero): dopo un ROLLBACK che l'ha toccata
void executor_invalidate_table(BufferPool* bp, const char* db, const char* table, uint32_t root_page_id);

// information_schema: lo statement (di questo thread) legge le tabelle virtuali del catalogo;
// see (NULL = tutto) dice quali database mostrare all'utente
void executor_set_infoschema(int id);   // id da catalog_sys_schema (0 = nessuno)
void executor_set_db_filter(bool (*see)(const char* db));

// modalità MySQL (connessioni del protocollo MySQL): le regole permissive di MySQL al posto di quelle
// dello standard, es. SELECT DISTINCT ... ORDER BY una colonna non selezionata
void executor_set_mysql_mode(bool on);
// descrizione (PREPARE): le tabelle sembrano vuote, una SELECT senza FROM non produce righe, NEXTVAL / SETVAL e le
// funzioni dell'utente non fanno niente. Il risultato ha le colonne giuste e nessuna riga
void executor_set_describe(bool on);
bool executor_mysql_mode(void);

// CREATE TABLE della tabella (with_fk: con le chiavi esterne) e ALTER TABLE per le sue chiavi
// esterne; stringhe da liberare con free
char* executor_create_statement(Catalog* cat, const char* db, const char* table, bool with_fk);
char* executor_fk_statements(Catalog* cat, const char* db, const char* table);

// ogni modifica di una riga dentro una transazione (tx_id != 0): per le letture della versione confermata
// (vedi heap_snapshot). type: LOG_INSERT / LOG_DELETE / LOG_UPDATE / LOG_UPDATE_MOVE; old: la riga di prima
// serializzata (NULL per INSERT), presa in carico se la funzione torna true (niente copia: chi chiama non la libera);
// new_rid: la nuova posizione (UPDATE_MOVE)
typedef bool (*ExecChangeHook)(uint64_t tx_id, const char* db, const char* table, uint8_t type, RID rid, RID new_rid,
                               uint8_t* old, size_t old_len);
void executor_set_change_hook(ExecChangeHook hook);

// ogni riga scritta (anche fuori transazione, dopo il WAL): per il log binario (P4.4). db: il database corrente
typedef void (*ExecRowHook)(const char* db, const TableSchema* ts, uint8_t type, const Tuple* newt, const Tuple* oldt);
void executor_set_row_hook(ExecRowHook hook);

// SET FOREIGN_KEY_CHECKS = 0 / 1 (dei dump di MySQL): con i controlli spenti una riga può riferire una
// riga che non c'è ancora (i dati arrivano in qualunque ordine), come in MySQL
// P4.1: eventi. Prossima esecuzione di un evento (secondi Unix): 0 = nessuna (disattivato), -1 = finito (va tolto o
// disattivato: ON COMPLETION). since = da quando il pianificatore guarda (avvio del motore): le esecuzioni perse da
// spento non si recuperano, come MySQL
long long executor_event_next(const void* event, long long since);
int       executor_events_gen(void);                 // cambia a ogni CREATE / ALTER / DROP EVENT
void      executor_set_event_scheduler(bool on);     // SET GLOBAL event_scheduler (default ON, come MySQL 8)
bool      executor_event_scheduler(void);
void executor_set_fk_checks(bool on);
bool executor_fk_checks(void);
// solo dal C (la replica): con true i trigger non scattano in questa sessione
void executor_set_no_triggers(bool on);
bool executor_no_triggers(void);

// tabella eliminata: la sua catena di pagine (root) non è più riferita dal catalogo (P1.5: il motore la libera)
void executor_set_drop_hook(void (*hook)(uint32_t root));
// indici su disco (P1.6): hook chiamato quando una scrittura azzera gli alberi di una tabella (il motore lo registra
// nel log prima della riga); scrittura degli alberi al checkpoint; radici abbandonate da liberare; contatore
void executor_set_tree_hook(void (*hook)(void));
// diario degli indici in memoria (ROLLBACK senza ricostruirli): sorgenti di sequenza / transazione, annullamento
// per tabella dopo il ripristino delle pagine, voci da buttare a COMMIT / ROLLBACK [TO]
void executor_set_tx_source(uint64_t (*seq)(void), uint64_t (*tx)(void));
// punti sicuri di uno statement di scrittura (fra una riga e l'altra, nelle scansioni): fn può cedere il motore
void executor_set_yield_hook(void (*fn)(void));
// la tabella db.table è quella che un ALTER TABLE sta copiando mentre cede il motore (catalogo e righe vecchie intatti)
bool executor_alter_copying(const char* db, const char* table);
// chiave di indice della colonna col di una riga serializzata (versione confermata incrementale, db_api.c)
bool executor_row_key(const TableSchema* ts, const uint8_t* data, size_t len, int col, char* buf, size_t n);
void executor_index_undo(BufferPool* bp, const char* db, const char* table, uint32_t root_page_id, uint64_t tx, uint64_t after);
void executor_index_journal_drop(uint64_t tx, uint64_t after);
// risultati in streaming (P1.14): per la prossima SELECT di primo livello di questo thread. begin riceve il primo
// blocco (nomi e tipi delle colonne), rows ogni blocco (anche il primo); false = interrompere. La SELECT restituisce
// allora un QueryResult senza righe con streamed = true e streamed_rows (se la query non si può fare a blocchi,
// il risultato normale con streamed = false: le righe le manda chi chiama)
typedef struct {
    void* ud;
    bool (*begin)(void* ud, const QueryResult* first_block);
    bool (*rows)(void* ud, const QueryResult* block);
} ExecRowSink;
void executor_set_stream_sink(ExecRowSink* sink);
// chiusura: sequenze salvate col valore esatto (senza la riserva di NEXTVAL)
void executor_seq_flush(void);
// build_missing (chiusura): anche le colonne indicizzate senza indice in memoria (costruito qui e poi liberato)
int  executor_trees_write(ExecCtx* ctx, uint64_t lsn, bool build_missing);
// P1.15: indici in memoria oltre over byte: alberi su disco e indici pigri (solo le modifiche in memoria). 0 = niente
int  executor_trees_shrink(ExecCtx* ctx, uint64_t lsn, size_t over);
size_t executor_index_bytes(void);
int  executor_trees_garbage(uint32_t** roots);
int  executor_trees_garbage_pages(uint32_t** pages);   // pagine lasciate dagli aggiornamenti copy-on-write (P1.15)
void executor_trees_drop_all(Catalog* c);
void executor_trees_count(Catalog* c);
void executor_owner_reset(void);   // P1.24: al checkpoint, dopo il salvataggio del catalogo
void executor_trees_readopt(ExecCtx* ctx, const char* db, TableSchema* ts, const TableSchema* base,
                            const WalTouched* t, int n);   // P1.24: alberi ritrovati dal recupero
int  executor_lazy_roots(uint32_t** roots);     // basi su disco degli indici pigri in memoria (P1.15)

// VACUUM FULL: riscrive le righe della tabella in pagine nuove; NULL = fatto (radice e pagine in out_*)
const char* executor_rebuild_table(ExecCtx* ctx, TableSchema* ts, uint32_t* out_root, uint32_t* out_pages);

#endif
