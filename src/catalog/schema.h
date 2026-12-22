#ifndef SCHEMA_H
#define SCHEMA_H

/* 
SCOPO: Definisce la struttura dei metadati del database:
       tipi, colonne, tabelle, viste, indici, procedure, trigger.
       Il catalogo è il "dizionario" del DB: senza di esso
       non si può interpretare i byte nelle pagine.
*/ 

#include "../../include/common.h"

// -- tipi di dato supportati --
typedef enum {
    SV_TYPE_INT,          // 4 byte, signed
    SV_TYPE_BIGINT,       // 8 byte, signed
    SV_TYPE_FLOAT,        // 8 byte (double)
    SV_TYPE_VARCHAR,      // stringa a lunghezza variabile (max size byte)
    SV_TYPE_CHAR,         // stringa a lunghezza fissa
    SV_TYPE_TEXT,         // stringa lunga (max 65535 byte)
    SV_TYPE_BOOL,         // 1 byte: 0 o 1
    SV_TYPE_DATE,         // 4 byte: giorni dal 1970-01-01
    SV_TYPE_DATETIME,     // 8 byte: millisecondi dal 1970-01-01
    SV_TYPE_BLOB,         // dati binari
    SV_TYPE_DECIMAL,      // numero decimale (precisione fissa)
} DataType;

// ritorna la dimensione in byte di un tipo (0 = variabile)
int datatype_size(DataType t);
const char* datatype_name(DataType t);

// -- definizione colonna --
typedef struct {
    char       name[SV_MAX_NAME_LEN];
    DataType type;
    int        size;           // per VARCHAR/CHAR: lunghezza max
    int        decimal_prec;   //per DECIMAL: cifre decimali
    bool       nullable;
    bool       primary_key;
    bool       auto_increment;
    bool       unique;
    bool       has_default;
    char       default_val[128];
    char       comment[256];
    // ── dal formato v5 del catalogo ──
    char       sqltype[48];    // tipo come è stato scritto ("bigint(20) unsigned", "longtext"); "" = dal tipo
    uint8_t    flags;          // COLF_*
} Column;

#define COLF_UNSIGNED      0x01   // UNSIGNED: niente valori negativi
#define COLF_ON_UPDATE_NOW 0x02   // ON UPDATE CURRENT_TIMESTAMP
#define COLF_GENERATED     0x04   // GENERATED ALWAYS AS (espressione): l'espressione sta in comment
#define COLF_CI            0x08   // COLLATE ..._ci sulla colonna: confronti senza maiuscole (prevale sulla tabella)
#define COLF_BIN           0x10   // COLLATE ..._bin / _cs sulla colonna: confronti byte per byte (prevale sulla tabella)
#define COLF_HIDDEN        0x20   // colonna nascosta di un indice funzionale (P4.26): fuori da *, DESCRIBE, INSERT posizionale
// VIRTUAL (o nessuna parola, come MySQL) di una colonna calcolata: SHOW CREATE e information_schema la riportano così.
// shortcut: il valore sta comunque nella riga come STORED (stesse letture, più spazio); calcolarlo in lettura se lo spazio pesa
#define COLF_VIRTUAL       0x40
#define FUNC_KEY_MARK      '\x02' // parte di chiave = FUNC_KEY_MARK + testo dell'espressione (dal parser all'executor)

// -- definizione indice --
#define SV_MAX_KEY_COLS    16     // colonne di una chiave / di un indice, come MySQL (P3.12: erano 8)

typedef struct {
    char     name[SV_MAX_NAME_LEN];
    char     col_name[SV_MAX_NAME_LEN];
    bool     unique;
    char     type[16];         // "BTREE" o "HASH"
    uint32_t root_page_id;     // Prima pagina del B+Tree di questo indice
    // ── dal formato v5: tutte le colonne (col_name è la prima, quella usata per cercare) ──
    uint8_t  ncols;            // 0 = solo col_name (cataloghi precedenti)
    uint8_t  fulltext;         // FULLTEXT KEY (1), SPATIAL (2)
    bool     invisible;        // INVISIBLE: il planner non lo usa, i vincoli sì (su disco: bit 0x80 di fulltext, v10)
    char     cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];   // (P3.12: 16 come MySQL; nei cataloghi v5-v7 erano 8)
} Index;

// -- vincoli di integrità --
#define SV_MAX_CONSTRAINTS 64     // come gli indici di MySQL (P3.12: erano 16); liste dinamiche dal formato v6
#define SV_V5_NAME_LEN     64     // nomi nei formati fissi v1-v5 del catalogo (63 byte + NUL): non cambiare
#define SV_V5_INDEXES      16     // disposizione fissa dei cataloghi v4 / v5 (SegVault <= 1.3): non cambiare
#define SV_V5_CONSTRAINTS  16
#define SV_V5_KEY_COLS     8      // disposizione fissa dei cataloghi v4 / v5 e codifica v6 / v7: non cambiare
#define SV_CHECK_LEN       512
#define SV_MAX_TREES       16     // indici su disco per tabella

typedef enum { CONS_PRIMARY = 1, CONS_UNIQUE, CONS_FOREIGN, CONS_CHECK } ConstraintKind;
// azione referenziale (ON DELETE / ON UPDATE)
typedef enum { FK_NO_ACTION = 0, FK_RESTRICT, FK_CASCADE, FK_SET_NULL, FK_SET_DEFAULT } FkAction;

typedef struct {
    char     name[SV_MAX_NAME_LEN];
    uint8_t  kind;                       // ConstraintKind
    uint8_t  ncols;
    uint8_t  on_delete, on_update;       // FkAction (FOREIGN KEY)
    uint8_t  cols[SV_MAX_KEY_COLS];      // colonne della tabella (posizioni)
    char     ref_table[SV_MAX_NAME_LEN]; // FOREIGN KEY: tabella riferita
    char     ref_cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];
    char     check[SV_CHECK_LEN];        // CHECK: testo SQL della condizione
} Constraint;

// -- definizione tabella --
// Dal formato v6 del catalogo (P1.11) le colonne non sono più dentro la struttura: columns punta a cap_columns
// colonne. Una tabella del catalogo le ha in un'allocazione sua (own_columns = 1, cresce con ALTER TABLE ... ADD);
// una tabella di lavoro dell'executor (risultati, viste, variabili) le ha nello stesso blocco della struttura
// (schema_new: own_columns = 0, si libera con un solo free). Copiare una TableSchema con '=' condividerebbe le
// colonne: si usano schema_dup / schema_assign.
typedef struct {
    char      name[SV_MAX_NAME_LEN];
    Column*   columns;
    int       num_columns;
    int       cap_columns;
    uint8_t   own_columns;     // 1 = columns è un'allocazione a parte (catalogo), 0 = nello stesso blocco o nessuna
    // indici e vincoli: come le colonne (P1.11: erano 16 + 16 dentro ogni struttura, 29 KB per tabella anche senza
    // nessuno). Tabella del catalogo: allocazioni a parte che crescono (own_aux = 1, schema_add_index /
    // schema_add_constraint); tabella di lavoro (schema_new): SV_MAX_INDEXES / SV_MAX_CONSTRAINTS posti nel blocco
    uint8_t   own_aux;
    Index*    indexes;
    int       num_indexes, cap_indexes;
    uint32_t  root_page_id;    // prima pagina dell'heap file
    uint32_t  num_pages;       // numero di pagine allocate
    uint64_t  num_rows;        // numero di righe (approssimativo)
    char      comment[256];
    int       num_constraints, cap_constraints;
    Constraint* constraints;
    char      collation[40];   // DEFAULT COLLATE della tabella ("" = utf8mb4_general_ci)
    uint64_t  auto_increment;  // AUTO_INCREMENT = n di CREATE TABLE (prossimo valore minimo; 0 = nessuno)
    // dal formato v8 (P1.15): ultima pagina nota della catena e la radice a cui si riferisce (vale solo se è ancora
    // quella della tabella): la prima scrittura dopo un riavvio non legge tutta la tabella (heap_tail_hint)
    uint32_t  tail_page, tail_root;
    // solo in memoria: impronta dell'ultima versione scritta nel log (catalog_delta)
    uint64_t  logsig;
    // ── dal formato v7: indici su disco (P1.6) ──
    // B+tree di sola lettura (src/index/bptree.c) scritti al checkpoint dall'indice in memoria di una colonna.
    // Valido solo se la tabella ha ancora la radice tree_tabroot e la colonna lo stesso tipo e collation: la
    // prima scrittura sulla tabella azzera ntrees (registrato nel log prima della riga)
    int       ntrees;
    uint16_t  tree_col[SV_MAX_TREES];
    uint8_t   tree_type[SV_MAX_TREES];
    uint8_t   tree_ci[SV_MAX_TREES];
    uint32_t  tree_root[SV_MAX_TREES];
    uint32_t  tree_tabroot[SV_MAX_TREES];
    int64_t   tree_max[SV_MAX_TREES];      // massimo intero della colonna quando l'albero è stato scritto (AUTO_INCREMENT)
    uint8_t   tree_hasmax[SV_MAX_TREES];
} TableSchema;

// -- definizione vista --
typedef struct {
    char name[SV_MAX_NAME_LEN];
    char definition[SV_MAX_SQL_LEN]; // Il SELECT che definisce la vista
} ViewSchema;

// ── Definizione procedura/funzione ──────────────────────────────
typedef struct {
    char name[SV_MAX_NAME_LEN];
    bool is_function;             // true = FUNCTION, false = PROCEDURE
    char body[SV_MAX_SQL_LEN];    // Corpo della procedura
    char return_type[64];         // Solo per FUNCTION
} RoutineSchema;

// ── Definizione trigger ──────────────────────────────────────────
typedef struct {
    char name[SV_MAX_NAME_LEN];
    char table_name[SV_MAX_NAME_LEN];
    bool before;              // true = BEFORE, false = AFTER
    char event[16];           // "INSERT", "UPDATE", "DELETE"
    char body[SV_MAX_SQL_LEN];
} TriggerSchema;

// ── Definizione evento (P4.1: CREATE EVENT, il pianificatore di MySQL) ──
// Tempi in secondi Unix; si mostrano nell'ora locale, come NOW()
typedef struct {
    char    name[SV_MAX_NAME_LEN];
    char    definer[SV_MAX_NAME_LEN];  // l'utente che l'ha creato: il corpo gira coi suoi permessi ("" = root)
    char    body[SV_MAX_SQL_LEN];      // l'istruzione dopo DO (anche BEGIN ... END)
    int64_t execute_at;                // AT (una volta sola); 0 per EVERY
    char    interval[32];              // EVERY: quantità come scritta ("1", "1:30")
    char    unit[16];                  // EVERY: SECOND, MINUTE, ..., HOUR_MINUTE, ...
    int64_t starts, ends;              // EVERY: STARTS (sempre), ENDS (0 = nessuna fine)
    uint8_t status;                    // 1 ENABLED, 0 DISABLED, 2 SLAVESIDE_DISABLED
    uint8_t preserve;                  // ON COMPLETION PRESERVE
    char    comment[256];
    int64_t created, altered;
    int64_t last_executed;             // solo in memoria (non salvato): l'ultima esecuzione da quando il motore è partito
} EventSchema;

// -- database --
// Liste dinamiche (P1.11: prima array fissi di 256 tabelle e 64 viste / routine / trigger, 27 MB per database e
// 1,7 GB per il catalogo intero). Ogni tabella è un'allocazione a sé: il puntatore resta valido quando se ne
// aggiungono o tolgono altre (tables[i] è il puntatore).
typedef struct {
    char             name[SV_MAX_NAME_LEN];
    TableSchema**    tables;
    int              num_tables, cap_tables;
    ViewSchema*      views;
    int              num_views, cap_views;
    RoutineSchema*   routines;
    int              num_routines, cap_routines;
    TriggerSchema*   triggers;
    int              num_triggers, cap_triggers;
    EventSchema*     events;
    int              num_events, cap_events;
    uint64_t         logsig;     // solo in memoria (catalog_delta): elenco delle tabelle, viste, routine, trigger
} Database;

// -- catalogo globale --
typedef struct {
    Database*   databases;
    int         num_databases, cap_databases;
    int         current_db;      // Indice del database corrente (-1 = nessuno)
    uint32_t    next_page_id;    // Prossima page_id libera (globale)
    uint64_t    logsig;          // solo in memoria (catalog_delta): elenco dei database
} Catalog;

// -- API --

Catalog* catalog_create(void);
Catalog* catalog_load(const char* path);
// perché l'ultimo catalog_load ha restituito NULL (file danneggiato, di una versione più nuova, memoria)
const char* catalog_load_error(void);
int catalog_save(Catalog* c, const char* path);
void catalog_free(Catalog* c);

// Database
Database* catalog_get_db(Catalog* c, const char* name);
int catalog_add_db(Catalog* c, const char* name);
int catalog_drop_db(Catalog* c, const char* name);
int catalog_use_db(Catalog* c, const char* name);
Database* catalog_current_db(Catalog* c);
// USE information_schema (P4.5): current_db = CATALOG_DB_INFOSCHEMA. catalog_current_db dà NULL (nessun database di
// tabelle: le scritture falliscono), le SELECT senza prefisso vanno sulle tabelle virtuali
#define CATALOG_DB_INFOSCHEMA (-3)
// schemi di sistema virtuali (P4.5): 1 information_schema, 2 performance_schema, 3 sys, 4 mysql (0 = un database vero).
// Da database corrente hanno l'indice CATALOG_DB_SYS(id): information_schema è CATALOG_DB_INFOSCHEMA
#define CATALOG_DB_SYS(id) (-2 - (id))
int catalog_sys_schema(const char* name);
const char* catalog_sys_schema_name(int id);
static inline int catalog_sys_of_index(int idx) { return idx <= -3 && idx >= -6 ? -2 - idx : 0; }
int  catalog_current_index(Catalog* c);         // indice del database corrente di questo thread (-1, o CATALOG_DB_SYS(id))
// database corrente solo per questo thread (letture in parallelo); -2 = torna a quello del catalogo
void catalog_set_thread_db(int index);
int  catalog_get_thread_db(void);

// Tabelle
TableSchema* catalog_get_table(Catalog* c, const char* db, const char* table);
int catalog_add_table(Catalog* c, const char* db, TableSchema* schema);
int catalog_drop_table(Catalog* c, const char* db, const char* table);

// Viste
ViewSchema* catalog_get_view(Catalog* c, const char* db, const char* name);
int catalog_add_view(Catalog* c, const char* db, ViewSchema* schema);
int catalog_drop_view(Catalog* c, const char* db, const char* name);

// Indici
int catalog_add_index(Catalog* c, const char* db, const char* table, Index* idx);

// Colonne
int catalog_get_col_index(TableSchema* t, const char* col_name);

// ── tabelle di lavoro e copie (P1.11) ──
// schema_new: struttura e cap colonne in un solo blocco azzerato (free() la libera tutta)
TableSchema* schema_new(int cap);
// come schema_new con ni indici e nk vincoli nel blocco (schema_new: nessuno; una tabella di lavoro non cresce oltre)
TableSchema* schema_new_aux(int cap, int ni, int nk);
// copia profonda in un blocco nuovo con spazio per extra colonne in più
TableSchema* schema_dup(const TableSchema* src, int extra);
// dst prende tutti i campi di src, colonne comprese, tenendo la sua memoria per le colonne (cresce se è del
// catalogo). false se dst ha le colonne nel suo blocco e non bastano
bool schema_assign(TableSchema* dst, const TableSchema* src);
// una colonna in più (azzerata) in fondo; NULL se non c'è spazio (blocco fisso pieno o memoria)
Column* schema_add_column(TableSchema* ts);
// un indice / un vincolo in più (azzerato) in fondo; NULL oltre SV_MAX_INDEXES / SV_MAX_CONSTRAINTS o senza memoria
Index* schema_add_index(TableSchema* ts);
Constraint* schema_add_constraint(TableSchema* ts);
// libera la memoria delle colonne di una tabella del catalogo (non la struttura)
void schema_release(TableSchema* ts);

// ── modifiche del catalogo nel log (P1.11) ──
// Un DDL non riscrive più tutto il catalogo con due fsync: catalog_delta confronta ogni oggetto con l'impronta
// dell'ultima versione registrata e restituisce (malloc'd, *n byte) solo ciò che è cambiato — l'elenco dei
// database, per ogni database cambiato l'elenco delle sue tabelle con viste / routine / trigger, ogni tabella
// cambiata per intero — da scrivere nel log come un record. NULL con *n = 0: niente di cambiato; NULL con
// *n = 1: memoria esaurita (il chiamante salva il catalogo intero). catalog_mark_logged: tutte le impronte
// aggiornate senza produrre niente (dopo il caricamento o un salvataggio completo).
// catalog_apply_delta rifà un record sul catalogo in memoria (recupero dopo una caduta); false = record non valido
uint8_t* catalog_delta(Catalog* c, size_t* n);
void     catalog_mark_logged(Catalog* c);
bool     catalog_apply_delta(Catalog* c, const uint8_t* b, size_t n);

// ── oggetti nuovi in un database (le liste crescono) ──
RoutineSchema* catalog_new_routine(Database* d);     // azzerata in fondo alla lista, NULL senza memoria
TriggerSchema* catalog_new_trigger(Database* d);
EventSchema*   catalog_new_event(Database* d);

#endif 