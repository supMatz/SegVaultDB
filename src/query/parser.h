#ifndef PARSER_H
#define PARSER_H

#include "../../include/common.h"
#include "lexer.h"
#include "../catalog/schema.h"

typedef enum {
    NODE_SELECT, NODE_INSERT, NODE_UPDATE, NODE_DELETE,
    NODE_CREATE_DB, NODE_CREATE_TABLE, NODE_CREATE_INDEX, NODE_CREATE_VIEW,
    NODE_DROP_DB, NODE_DROP_TABLE, NODE_DROP_VIEW, NODE_DROP_INDEX,
    NODE_ALTER_TABLE, NODE_USE, NODE_SHOW, NODE_DESCRIBE,
    NODE_EXPLAIN, NODE_BEGIN, NODE_COMMIT, NODE_ROLLBACK,
    NODE_TRUNCATE, NODE_SAVEPOINT, NODE_ROLLBACK_TO,
    NODE_CREATE_TRIGGER, NODE_DROP_TRIGGER,
    NODE_CREATE_PROCEDURE, NODE_DROP_PROCEDURE, NODE_CALL,   // usano create_trigger / drop_trigger / call
    NODE_CHECKPOINT,
    NODE_BACKUP,
    NODE_TABLE_MAINT,  // CHECK / ANALYZE / OPTIMIZE / REPAIR TABLE t [, ...]       // BACKUP [DATABASE] TO 'cartella'
    NODE_VACUUM,       // recupera le pagine di overflow non più usate
    NODE_MERGE,        // MERGE INTO t USING s ON ... WHEN [NOT] MATCHED THEN ...
    NODE_SEQUENCE,     // CREATE / ALTER / DROP SEQUENCE
    NODE_SET,          // SET @x = ..., SET NAMES ..., SET FOREIGN_KEY_CHECKS = 0, ... (variabili di MySQL)
    NODE_EVENT,        // P4.1: CREATE / ALTER / DROP EVENT (event.op)
    NODE_LOAD_DATA,    // P4.6: LOAD DATA [LOCAL] INFILE ... INTO TABLE (CSV/TSV, come MySQL)
    NODE_RESTORE,      // P4.4: RESTORE [DATABASE] FROM 'cartella' [TO 'YYYY-MM-DD HH:MM:SS'] (usa backup)
    NODE_PURGE_LOGS,   // P4.31: PURGE {BINARY|MASTER} LOGS TO 'file' | BEFORE espr, RESET MASTER (usa purge)
} StmtType;

typedef enum { JOIN_INNER, JOIN_LEFT, JOIN_RIGHT, JOIN_CROSS, JOIN_FULL } JoinType;

// clausola WHEN di MERGE (testi SQL)
typedef struct {
    int    kind;                // 0 UPDATE, 1 DELETE, 2 INSERT
    bool   matched;
    char*  cond;                // AND ... (NULL = nessuna)
    char (*cols)[SV_MAX_NAME_LEN];           // UPDATE SET / INSERT (colonne): liste dinamiche (P3.12: 32, e 2,3 KB per clausola)
    char** vals;
    int    n, ncols, cap;
    bool   has_cols;
} MergeWhen;

typedef enum { EXPR_COLUMN, EXPR_INT, EXPR_FLOAT, EXPR_STRING, EXPR_STAR,
               EXPR_BINARY, EXPR_UNARY, EXPR_NULL,
               EXPR_AGG,    // aggregato: func = COUNT/SUM/AVG/MIN/MAX; args[0] = argomento, col_name "*" per COUNT(*)
               EXPR_FUNC,   // funzione scalare: func = nome (UPPER, LENGTH, COALESCE, ...), args = argomenti
               EXPR_SUBQUERY, // subquery: subq; subkind = SUBQ_*; left = operando di IN / ANY / ALL
               EXPR_CASE,   // CASE [left] WHEN args[0] THEN args[1] ... [ELSE right] END
               EXPR_WINDOW  // funzione finestra: func(args) OVER (win)
} ExprType;

// estremi del frame: ROWS / RANGE BETWEEN inizio AND fine
enum { FB_UNB_PREC, FB_PREC, FB_CURRENT, FB_FOLL, FB_UNB_FOLL };
enum { FRAME_NONE, FRAME_ROWS, FRAME_RANGE };

// OVER ( [PARTITION BY ...] [ORDER BY ...] [ROWS | RANGE frame] )
typedef struct WindowSpec {
    struct ASTExpr** part;         // PARTITION BY (heap; P3.12: erano 8)
    int             npart, cap_part;
    struct ASTExpr** ord;          // ORDER BY (heap, con desc; P3.12: erano 8)
    bool*           desc;
    int             nord, cap_ord;
    int             frame;         // FRAME_*
    int             fs, fe;        // FB_* di inizio e fine
    int64_t         fs_off, fe_off;// n di "n PRECEDING / n FOLLOWING"
    int             slot;          // posizione fra le funzioni finestra della query (executor)
    char            ref[SV_MAX_NAME_LEN];       // OVER nome: finestra definita nella clausola WINDOW (risolta dal parser)
    bool            range_time;    // RANGE INTERVAL n unità PRECEDING: fs_off / fe_off in secondi
} WindowSpec;

// tipi di subquery
//   SUBQ_SCALAR  (SELECT ...)            un valore (NULL se nessuna riga, errore se più righe)
//   SUBQ_EXISTS  EXISTS (SELECT ...)
//   SUBQ_ANY     left op ANY (SELECT ...)   (x IN (SELECT ...) = x = ANY (...))
//   SUBQ_ALL     left op ALL (SELECT ...)   (x NOT IN (SELECT ...) = x <> ALL (...))
enum { SUBQ_SCALAR, SUBQ_EXISTS, SUBQ_ANY, SUBQ_ALL };

struct ASTNode;
// subquery condivisa: le copie di un'espressione (BETWEEN, IN) puntano alla stessa
typedef struct SubQuery {
    struct ASTNode* node;            // la SELECT
    int    refs;
    void*  plan;                     // piano preparato dall'executor (libero con plan_free)
    void (*plan_free)(void*);
} SubQuery;

typedef enum { OP_EQ, OP_NEQ, OP_LT, OP_GT, OP_LE, OP_GE,
               OP_AND, OP_OR, OP_NOT, OP_PLUS, OP_MINUS, OP_MUL, OP_DIV,
               OP_IS_NULL, OP_IS_NOT_NULL, OP_LIKE, OP_NOT_LIKE,
               OP_NEG,      // meno unario (EXPR_UNARY)
               OP_MOD,      // a % b
               OP_ESCAPE    // a LIKE (p ESCAPE e): pattern e carattere di escape, solo come destra di LIKE
} OpType;

typedef struct ASTExpr {
    ExprType type;
    OpType   op;
    union {
        int64_t  int_val;
        double   float_val;
        char*    str_val;     // EXPR_STRING: testo allocato (liberato con il nodo)
    };
    struct ASTExpr* left;
    struct ASTExpr* right;
    struct ASTExpr** args;    // EXPR_FUNC / EXPR_AGG: argomenti
    int      nargs;
    bool     agg_distinct;    // COUNT(DISTINCT x)
    int16_t  agg_slot;        // EXPR_AGG: posizione + 1 negli aggregati calcolati durante la scansione (executor, P1.14)
    int16_t  fmine;           // EXPR_FUNC: cache dell'executor (0 = da calcolare, k > 0 = g_my_funcs[k - 1], -1 = fuori da
                              // eval_mysql): prima 115 strcmp per riga per ogni funzione fuori elenco (CR-M2)
    bool     alias_auto;      // alias = nome della colonna come MySQL (testo scritto), non scritto con AS: ORDER BY /
                              // GROUP BY / HAVING non lo usano per risolvere i nomi
    bool     slab;            // letterale di VALUES dentro un ExprSlab del nodo INSERT: ast_expr_free non lo libera
    // risoluzione fatta dall'executor prima di eseguire (EXPR_COLUMN):
    //   > 0  BOUND_MAKE(sorgente, colonna)      < 0  alias della SELECT numero -(bound + 1)
    int      bound;
    int      outer;           // EXPR_COLUMN: 0 = colonna di questa query, k = della query esterna di k livelli
    bool     rt_const;        // EXPR_COLUMN: variabile di una routine / NEW / OLD: costante per tutta la query
    int      depth;           // profondità dell'albero (limitata: valutazione e liberazione sono ricorsive)
    SubQuery* subq;           // EXPR_SUBQUERY
    int      subkind;         // EXPR_SUBQUERY: SUBQ_*
    WindowSpec* win;          // EXPR_WINDOW
    int      param;           // > 0: segnaposto '?' numero param (1 = il primo nel testo) di un prepared
                              // statement; il nodo è un letterale (EXPR_NULL finché non riceve un valore)
    // le stringhe in fondo (B2): un letterale di VALUES azzera solo i campi prima di col_name e il primo byte di queste
    char     col_name[SV_MAX_NAME_LEN];
    char     table_name[SV_MAX_NAME_LEN];
    char     func[32];        // EXPR_AGG / EXPR_FUNC: nome della funzione (maiuscolo)
    char     alias[SV_MAX_ALIAS_LEN];       // SELECT ... AS alias
} ASTExpr;

// blocchi dei letterali di VALUES (R5): una calloc ogni tanti valori invece di una a valore, liberati con il nodo
typedef struct ExprSlab { struct ExprSlab* next; int used, cap; ASTExpr e[]; } ExprSlab;

// libera un'espressione e tutti i suoi figli
void ast_expr_free(ASTExpr* e);
// copia profonda (NULL se e è NULL o manca memoria)
ASTExpr* ast_expr_clone(const ASTExpr* e);
// testo SQL dell'espressione (intestazioni delle colonne calcolate, EXPLAIN)
void ast_expr_format(const ASTExpr* e, char* out, size_t n);
// testo del frame di una funzione finestra ("ROWS BETWEEN 2 PRECEDING AND CURRENT ROW")
void frame_text(const WindowSpec* w, char* buf, size_t n);

enum { ALT_NONE, ALT_TYPE, ALT_SET_DEFAULT, ALT_DROP_DEFAULT, ALT_SET_NOT_NULL, ALT_DROP_NOT_NULL };

typedef struct {
    char     name[SV_MAX_NAME_LEN];
    char     type[32];
    int      size;
    bool     nullable;
    bool     primary_key;
    bool     auto_increment;
    char     default_val[128];
    bool     has_default;            // DEFAULT presente (anche DEFAULT '')
    // dialetto MySQL
    int      scale;                  // DECIMAL(p, s): s (se has_scale)
    bool     has_scale;
    char     sqltype[48];            // tipo come scritto, in minuscolo ("bigint(20) unsigned")
    uint8_t  flags;                  // COLF_* (schema.h)
    char     comment[256];
} ColumnDef;

// KEY / INDEX / FULLTEXT KEY di CREATE TABLE (UNIQUE KEY diventa un vincolo)
typedef struct {
    char     name[SV_MAX_NAME_LEN];
    int      ncols;
    char     cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];
    uint8_t  fulltext;               // 1 FULLTEXT, 2 SPATIAL
    bool     invisible;              // INVISIBLE (MySQL 8): il planner non lo usa
} TableKeyDef;
#define SV_MAX_KEY_DEFS SV_MAX_INDEXES       // KEY / INDEX in CREATE TABLE (lista dinamica, P3.12)

// vincolo di CREATE TABLE / ALTER TABLE ADD CONSTRAINT (di colonna o di tabella)
typedef struct {
    char     name[SV_MAX_NAME_LEN];               // CONSTRAINT nome ("" = generato)
    int      kind;                   // CONS_PRIMARY, CONS_UNIQUE, CONS_FOREIGN, CONS_CHECK (schema.h)
    int      ncols;
    char     cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];
    char     ref_table[SV_MAX_NAME_LEN];
    int      nref;
    char     ref_cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];        // vuoto: la chiave primaria della tabella riferita
    int      on_delete, on_update;   // FkAction
    char     check[512];             // testo della condizione
} ConstraintDef;

#define SV_MAX_CONS_DEFS SV_MAX_CONSTRAINTS  // vincoli in CREATE TABLE (lista dinamica, P3.12)

// funzione-tabella in FROM: JSON_TABLE(doc, 'percorso' COLUMNS (...)), GENERATE_SERIES(da, a [, passo])
enum { TFC_PATH, TFC_ORDINALITY, TFC_EXISTS, TFC_NESTED };
enum { TFE_NULL, TFE_DEFAULT, TFE_ERROR };     // ON EMPTY / ON ERROR
typedef struct {
    char      name[SV_MAX_NAME_LEN];
    int       kind;            // TFC_*
    ColumnDef def;
    char      path[256];
    int       out;             // indice della colonna prodotta (non per TFC_NESTED)
    int       nend;            // TFC_NESTED: le sue colonne sono le voci fino a nend (esclusa)
    int       on_empty, on_error;            // TFE_*
    char      def_empty[256], def_error[256];
} TFCol;
typedef struct TableFunc {
    char      func[32];        // JSON_TABLE, GENERATE_SERIES
    ASTExpr*  args[4];
    int       nargs;
    TFCol*    cols;            // JSON_TABLE: COLUMNS (...), con le NESTED PATH appiattite
    int       ncols;
    int       nout;            // colonne prodotte
    char    (*colnames)[SV_MAX_NAME_LEN];   // alias(colonne) (heap; P3.12: erano 8)
    int       ncolnames, cap_colnames;
} TableFunc;

typedef struct {
    ASTExpr*   condition;      // ON (NULL = prodotto cartesiano)
    JoinType   type;
    char       table_name[SV_MAX_NAME_LEN];
    char       alias[SV_MAX_NAME_LEN];      // "" = nessun alias
    struct ASTNode* sub;       // JOIN (SELECT ...) alias: tabella derivata
    bool       natural;        // NATURAL JOIN: uguaglianza sulle colonne con lo stesso nome
    char     (*using_cols)[SV_MAX_NAME_LEN];    // JOIN ... USING (colonne) (heap; P3.12: erano 8)
    int        nusing, cap_using;
    bool       using_built;    // condizione ON già costruita da NATURAL / USING
    bool       lateral;        // LATERAL (subquery) / CROSS APPLY / OUTER APPLY: ricalcolata per ogni riga a sinistra
    TableFunc* tf;             // JOIN JSON_TABLE(...) / GENERATE_SERIES(...) (sempre laterale)
    char       table_db[SV_MAX_NAME_LEN];   // JOIN db.tabella ("" = il database corrente)
} ASTJoin;

// WITH nome AS (SELECT ...)
typedef struct {
    char            name[SV_MAX_NAME_LEN];
    struct ASTNode* node;
    char          (*cols)[SV_MAX_NAME_LEN];     // WITH nome (colonne) AS ... (heap; P3.12: erano 16)
    int             ncols, cap_cols;
    bool            recursive;     // WITH RECURSIVE
    void*           work;          // durante il calcolo ricorsivo: righe dell'iterazione precedente
} ASTCte;

// operatori insiemistici fra SELECT
enum { SETOP_NONE, SETOP_UNION, SETOP_INTERSECT, SETOP_EXCEPT };

#define SV_MAX_STMT_DBS 64         // database diversi in uno statement (P3.12: erano 8)
#define SV_MAX_JOINS   60          // come MySQL: 61 tabelle in una SELECT
#define SV_MAX_DML_TABLES (SV_MAX_JOINS + 1)   // tabelle di un DELETE / UPDATE multi-tabella
// ORDER BY / GROUP BY: liste dinamiche (P3.12: erano 8 e 16); il tetto ferma solo testi assurdi
#define SV_MAX_ORDER   4096
#define SV_MAX_GROUP   4096
#define SV_MAX_GROUP_SETS 32        // ROLLUP / CUBE / GROUPING SETS: insiemi a bit su 32 espressioni
// colonne in UPDATE ... SET / ON DUPLICATE KEY UPDATE / ON CONFLICT DO UPDATE: liste dinamiche (P3.12: erano 64
// con 1024 colonne per tabella); il tetto ferma solo un testo assurdo (una colonna può comparire più volte)
#define SV_MAX_SETS    (4 * SV_MAX_COLUMNS)
enum { INS_NORMAL, INS_IGNORE, INS_REPLACE };

typedef struct ASTNode {
    StmtType type;
    char*    src_text;         // testo dello statement (solo non DML: il binlog scrive le DDL come QUERY), heap
    bool     if_exists;        // DROP ... IF EXISTS / CREATE ... IF NOT EXISTS
    bool     tx_chain;         // COMMIT / ROLLBACK AND CHAIN: subito una nuova transazione
    bool     discard;          // DO expr: si valuta come SELECT, il risultato si butta
    char     qual_db[SV_MAX_NAME_LEN];      // database dei nomi qualificati (shop.prodotto); "" = quello corrente
    bool     qual_mixed;       // anche tabelle senza database: valide solo se il corrente è qual_db
    // tutti i database nominati (shop.prodotto JOIN uni.esame): i permessi si controllano su ognuno
    char   (*qual_dbs)[SV_MAX_NAME_LEN];         // database nominati dallo statement (heap, NULL se nessuno; permessi)
    int      nqual_dbs;
    int      set_fk_checks;    // NODE_SET: FOREIGN_KEY_CHECKS = 0 / 1 (-1 = non nominato)
    int      set_evsched;      // NODE_SET: event_scheduler = OFF 0 / ON 1 (-1 = non nominato, -2 = valore sbagliato)
    int      set_walarch;      // NODE_SET: wal_archive = OFF 0 / ON 1 (-1 = non nominato, -2 = valore sbagliato), P4.4
    int      set_logbin;       // NODE_SET: log_bin = OFF 0 / ON 1 (-1 / -2 come sopra), P4.4 fase 3
    long     set_walarch_mb;   // NODE_SET: wal_archive_max_mb = MB (-1 = non nominato, -2 = valore sbagliato), P4.4
    int      set_sync;         // NODE_SET: synchronous = OFF 0 / NORMAL 1 / FULL 2 (-1 = non nominato, -2 = valore sbagliato)
    long     set_cache_mb;     // NODE_SET: cache_size = MB (-1 = non nominato, -2 = valore sbagliato)
    // NODE_SET: livello di isolamento (SET [GLOBAL | SESSION] TRANSACTION ISOLATION LEVEL x, transaction_isolation = 'x'):
    // 0 READ UNCOMMITTED, 1 READ COMMITTED, 2 REPEATABLE READ, 3 SERIALIZABLE (-1 = non nominato, -2 = valore sbagliato);
    // set_iso_scope: 0 = solo la prossima transazione, 1 = sessione, 2 = globale (le sessioni nuove)
    int      set_iso;
    int      set_iso_scope;
    char     set_iso_bad[64];  // il valore sbagliato, per il messaggio
    // ALTER TABLE t op1, op2, ...: le operazioni dopo la prima (ALTER, CREATE / DROP INDEX), eseguite in ordine
    struct ASTNode* chain;
    // INSERT / UPDATE / DELETE ... RETURNING espr [AS nome], ... | * (PostgreSQL)
    struct ASTExpr** returning;
    int      nret;
    // NODE_SET: assegnazioni di variabili di sessione (SET @a = 1, @b := 2)
    char   (*set_names)[SV_MAX_NAME_LEN];
    struct ASTExpr** set_exprs;
    int      set_n;
    union {
        struct {
            ASTExpr**  columns;          // num_cols espressioni (lista dinamica dal P1.11, prima 64 al massimo)
            int        num_cols, cap_cols;
            char       table_name[SV_MAX_NAME_LEN];
            char       table_alias[SV_MAX_NAME_LEN];  // "" = nessun alias
            char       show_like[128];   // SHOW TABLES / DATABASES LIKE 'p'
            bool       has_show_like;
            ASTExpr*   where;
            ASTExpr**  order_exprs;    // num_order (cap_order allocate, come order_desc / order_nulls)
            bool*      order_desc;
            char*      order_nulls;    // 0 = come MySQL (NULL primi in ASC), 'F' = NULLS FIRST, 'L' = NULLS LAST
            int        num_order, cap_order;
            int        limit;
            int        offset;
            bool       has_limit;      // LIMIT presente (LIMIT 0 = nessuna riga)
            bool       distinct;
            bool       calc_found;     // SQL_CALC_FOUND_ROWS: FOUND_ROWS() = righe senza LIMIT
            // SELECT ... INTO v1, @v2: i valori dell'unica riga vanno nelle variabili (routine o sessione)
            char     (*into)[SV_MAX_NAME_LEN];          // SELECT … INTO variabili (heap; P3.12: erano 16)
            int        num_into, cap_into;
            ASTExpr**  group_exprs;    // num_group (cap_group allocate)
            int        num_group, cap_group;
            ASTExpr*   having;
            ASTJoin*   joins;          // lista dinamica (P3.12: erano 8; il piano ne accetta MAX_SOURCES - 1 = 60)
            int        num_joins, cap_joins;
            struct ASTNode* from_sub;  // FROM (SELECT ...) alias: tabella derivata
            TableFunc* from_tf;        // FROM JSON_TABLE(...) / GENERATE_SERIES(...) alias
            char       table_db[SV_MAX_NAME_LEN];   // FROM db.tabella: il database della prima sorgente ("" = corrente)
            // SELECT ... UNION [ALL] / INTERSECT / EXCEPT SELECT ...: catena dei rami.
            // Con set_next != NULL, ORDER BY e LIMIT di questo nodo valgono per l'intero risultato.
            struct ASTNode* set_next;
            int        set_op;         // operatore fra questo ramo e set_next (SETOP_*)
            bool       set_all;        // UNION ALL
            ASTCte*    ctes;           // WITH (solo sul primo ramo)
            int        num_ctes;
        } select_stmt;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            char**     columns;        // lista dinamica (P1.11)
            int        num_cols, cap_cols;
            ASTExpr**  values;         // num_rows * num_values espressioni (riga per riga)
            int        num_values;     // valori per riga
            int        num_rows;
            struct ASTNode* select;    // INSERT INTO t [(colonne)] SELECT ...
            int        mode;           // INS_* (INSERT IGNORE, REPLACE)
            char     (*dup_cols)[SV_MAX_NAME_LEN];  // ON DUPLICATE KEY UPDATE col = espr, ... (num_dup, cap_dup allocate)
            ASTExpr**  dup_exprs;
            int        num_dup, cap_dup;
            char       row_alias[SV_MAX_NAME_LEN];  // VALUES (...) AS nuovo: nuovo.col = il valore proposto
            ExprSlab*  slab;           // dove stanno i letterali di values
        } insert_stmt;
        // P4.6: LOAD DATA [LOCAL] INFILE 'file' [REPLACE | IGNORE] INTO TABLE t [FIELDS ...] [LINES ...]
        //        [IGNORE n LINES] [(colonne)] [SET colonna = espressione, ...]
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            char*      path;            // il file (malloc)
            bool       local;           // LOCAL: sul protocollo MySQL il file arriva dal client; nel motore il percorso è del server
            int        mode;            // INS_NORMAL / INS_IGNORE / INS_REPLACE
            char*      fields_term;     // FIELDS TERMINATED BY (default "\t")
            char*      fields_encl;     // [OPTIONALLY] ENCLOSED BY (NULL = nessuno)
            char*      fields_esc;      // ESCAPED BY (default "\\"; "" = nessuna sequenza di escape)
            char*      lines_term;      // LINES TERMINATED BY (default "\n")
            char*      lines_start;     // LINES STARTING BY (default "")
            long long  ignore_lines;    // IGNORE n LINES
            char*      charset;         // CHARACTER SET (accettato; i byte si leggono come sono)
            char     (*columns)[SV_MAX_NAME_LEN];    // colonne del file, nell'ordine dei campi (NULL = tutte, nell'ordine della tabella)
            int        num_cols, cap_cols;
            ASTExpr**  set_exprs;       // SET colonna = espressione (senza colonne del file), dopo i campi
            char     (*set_cols)[SV_MAX_NAME_LEN];
            int        num_sets, cap_sets;
        } load_stmt;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            char     (*set_cols)[SV_MAX_NAME_LEN];  // num_sets colonne (cap_sets allocate, come set_exprs / set_tables / set_texts)
            ASTExpr**  set_exprs;
            int        num_sets, cap_sets;
            ASTExpr*   where;
            // MySQL: UPDATE con più tabelle (JOIN), alias, ORDER BY / LIMIT: tutto come testo SQL
            char*      multi_from;            // "t1 a JOIN t2 b ON ..." (NULL = forma semplice)
            char*      multi_where;           // condizione (NULL = nessuna)
            char*      order_limit;           // "ORDER BY ... LIMIT n" (NULL = nessuno)
            char     (*set_tables)[SV_MAX_NAME_LEN];       // a.col: "a" ("" = non qualificata)
            char**     set_texts;                // testo dell'espressione (multi-tabella / ORDER BY)
        } update_stmt;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            ASTExpr*   where;
            // MySQL: DELETE a, b FROM ..., DELETE FROM t AS x ..., ORDER BY / LIMIT
            char*      multi_from;
            char*      multi_where;
            char*      order_limit;
            char     (*targets)[SV_MAX_NAME_LEN];        // tabelle (o alias) da cui si cancella (heap; P3.12: erano 8)
            int        num_targets, cap_targets;
        } delete_stmt;
        struct {
            char       db_name[SV_MAX_NAME_LEN];
        } create_db;
        struct {
            char       db_name[SV_MAX_NAME_LEN];
        } drop_db;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            ColumnDef* columns;               // lista dinamica (P1.11: fino a SV_MAX_COLUMNS colonne)
            int        num_columns, cap_columns;
            ConstraintDef* cons;              // num_cons (ast_cons_add): prima 16 dentro ogni ASTNode (27 KB)
            int        num_cons, cap_cons;
            TableKeyDef* keys;                // num_keys (ast_key_add)
            int        num_keys, cap_keys;
            char       comment[256];          // COMMENT = '...'
            char       collation[40];         // [DEFAULT] COLLATE x / CHARSET x
            long long  auto_increment;        // AUTO_INCREMENT = n
            bool       temporary;             // CREATE TEMPORARY TABLE
            bool       partitioned;           // PARTITION BY ... letto e ignorato (P4.25): avviso alla creazione
            struct ASTNode* as_select;        // CREATE TABLE t AS SELECT ...
            char       like_table[SV_MAX_NAME_LEN];        // CREATE TABLE t LIKE s
        } create_table;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            char       new_name[SV_MAX_NAME_LEN];          // RENAME TO
            ConstraintDef* add;               // ADD [CONSTRAINT nome] vincolo (heap: 7 KB, solo con has_add)
            bool       has_add;
            char       drop_constraint[SV_MAX_NAME_LEN];   // DROP CONSTRAINT nome
            int        drop_kind;             // 0 = qualunque vincolo (DROP CONSTRAINT); CONS_CHECK / CONS_FOREIGN per
                                              // DROP CHECK / DROP FOREIGN KEY (AUD-7: prima toglievano qualunque vincolo)
            struct ASTNode* add_column;       // ADD [COLUMN] definizione (nodo CREATE TABLE con una colonna)
            char       add_after[SV_MAX_NAME_LEN];         // ... AFTER colonna (MySQL): la colonna nuova va dopo quella
            bool       add_first;             // ... FIRST: la colonna nuova va per prima
            char       drop_column[SV_MAX_NAME_LEN];       // DROP [COLUMN] nome
            char       rename_from[SV_MAX_NAME_LEN];       // RENAME COLUMN vecchio TO nuovo
            char       rename_to[SV_MAX_NAME_LEN];
            // ALTER [COLUMN] nome TYPE t | SET DEFAULT v | DROP DEFAULT | SET NOT NULL | DROP NOT NULL
            // (MODIFY [COLUMN] nome tipo: come TYPE)
            char       alter_col[SV_MAX_NAME_LEN];
            int        alter_kind;            // ALT_*
            ColumnDef  alter_def;             // tipo e dimensione (TYPE) o valore (SET DEFAULT)
            int8_t     modify_nn;             // MODIFY / CHANGE: 1 NOT NULL, -1 NULL, 0 non detto (applicati con il tipo,
            bool       modify_def;            // nella stessa riscrittura: AUD-9) e DEFAULT in alter_def.default_val
            bool       modify_full;           // MODIFY / CHANGE di MySQL: COMMENT di alter_def (vuoto = tolto); AFTER /
                                              // FIRST in add_after / add_first spostano la colonna
            bool       noop;                  // l'operazione è nel nodo next (ADD INDEX / DROP INDEX)
            bool       table_opts;            // opzioni di tabella di MySQL (ENGINE, CHARSET, COLLATE, ...): applicate
            bool       opt_has_comment;       // COMMENT = '...' e AUTO_INCREMENT = n (opt_auto_inc >= 0), le altre accettate
            char       opt_comment[256];
            long long  opt_auto_inc;
            char       opt_collation[40];     // [DEFAULT] CHARSET x / COLLATE y (P3.13): collation nuova della tabella
            bool       opt_convert;           // CONVERT TO CHARACTER SET x [COLLATE y]: anche tutte le colonne di testo
            char       index_from[SV_MAX_NAME_LEN];        // RENAME {INDEX | KEY} a TO b / ALTER INDEX a [IN]VISIBLE
            char       index_to[SV_MAX_NAME_LEN];
            int8_t     index_vis;             // ALTER INDEX: 1 VISIBLE, 2 INVISIBLE
        } alter_table;
        struct {
            char       table_name[SV_MAX_NAME_LEN];
            bool       temporary;             // DROP TEMPORARY TABLE
            char     (*more)[SV_MAX_NAME_LEN];             // DROP TABLE a, b, c: le tabelle dopo la prima (heap)
            int        nmore, cap_more;
        } drop_table;
        struct {
            char       index_name[SV_MAX_NAME_LEN];
            char       table_name[SV_MAX_NAME_LEN];
            char       col_name[SV_MAX_NAME_LEN];              // la prima colonna (quella con cui si cerca)
            char     (*cols)[SV_MAX_NAME_LEN];             // ncols colonne (heap; AUD-5: prima al più 8, le altre perse)
            int        ncols;
            uint8_t    fulltext;              // 1 FULLTEXT, 2 SPATIAL
            bool       invisible;
        } create_index;
        struct {
            char       index_name[SV_MAX_NAME_LEN];
            char       table_name[SV_MAX_NAME_LEN];
        } drop_index;
        struct {
            char       view_name[SV_MAX_NAME_LEN];
            char*      definition;     // malloc'd (fino a SV_MAX_SQL_LEN): prima 64 KB dentro ogni ASTNode
            bool       replace;        // CREATE OR REPLACE VIEW
            bool       alter;          // ALTER VIEW: la vista deve esistere
        } create_view;
        struct {
            char       view_name[SV_MAX_NAME_LEN];
        } drop_view;
        struct {
            char       db_name[SV_MAX_NAME_LEN];
        } use_stmt;
        struct {
            char       name[SV_MAX_NAME_LEN];
        } savepoint;
        struct {
            char       name[SV_MAX_NAME_LEN];
        } rollback_to;
        struct {
            char       name[SV_MAX_NAME_LEN];
            char       table_name[SV_MAX_NAME_LEN];
            bool       before;
            char       event[16];
            char*      body;           // malloc'd (fino a SV_MAX_SQL_LEN; anche il testo delle routine)
        } create_trigger;
        struct {
            char       name[SV_MAX_NAME_LEN];
            bool       is_function;     // DROP FUNCTION (NODE_DROP_PROCEDURE)
        } drop_trigger;
        // CREATE SEQUENCE s [START WITH n] [INCREMENT BY k] [MINVALUE m] [MAXVALUE x] [CYCLE], ALTER ... RESTART, DROP
        struct {
            char       name[SV_MAX_NAME_LEN];
            int        op;                  // 0 CREATE, 1 DROP, 2 ALTER
            long long  start, inc, minv, maxv, restart_with;
            bool       has_start, has_inc, has_min, has_max, cycle, has_cycle, restart, has_restart_with;
        } seq;
        // MERGE: le parti come testo SQL (eseguite come INSERT / UPDATE / DELETE)
        struct {
            char       target[SV_MAX_NAME_LEN], talias[SV_MAX_NAME_LEN], salias[SV_MAX_NAME_LEN];
            char*      source;              // tabella o (subquery), con " AS alias[(colonne)]"
            char*      on;
            MergeWhen* when;                // clausole WHEN (P3.12: erano 8 dentro il nodo, 18 KB)
            int        nwhen, cap_when;
        } merge;
        struct {
            char       name[SV_MAX_NAME_LEN];
            ASTExpr**  args;                // heap (P3.12: erano 32 dentro il nodo)
            int        nargs, cap_args;
        } call;
        struct {
            char       path[512];
            char       until[64];      // RESTORE ... TO 'istante' (vuoto = fino all'ultimo stato del backup)
        } backup;
        struct {
            char       to[64];         // PURGE ... TO 'binlog.000003' ("" = non detto)
            void*      before;         // PURGE ... BEFORE espr: ASTNode* di una SELECT che dà l'istante (NULL = non detto)
            bool       reset;          // RESET MASTER: tutti i file via, si riparte da binlog.000001
        } purge;
        struct {
            int        op;             // 0 CREATE, 1 ALTER, 2 DROP
            char       name[SV_MAX_NAME_LEN];
            char       rename[SV_MAX_NAME_LEN];     // ALTER EVENT ... RENAME TO nome ("" = no)
            bool       has_schedule;
            struct ASTExpr* at;        // ON SCHEDULE AT espressione (una volta)
            struct ASTExpr* every;     // ON SCHEDULE EVERY quantità unità [STARTS ...] [ENDS ...]
            char       unit[16];
            struct ASTExpr* starts;
            struct ASTExpr* ends;
            int        preserve;       // -1 = non detto, 0 = NOT PRESERVE, 1 = PRESERVE
            int        status;         // -1 = non detto, 0 DISABLE, 1 ENABLE, 2 DISABLE ON SLAVE
            char*      comment;        // NULL = non detto
            char*      body;           // l'istruzione dopo DO (NULL = non detta: ALTER)
            char       definer[SV_MAX_NAME_LEN];    // messo da db_api: l'utente della sessione ("" = root)
        } event;
        struct {
            char       op[12];         // CHECK, ANALYZE, OPTIMIZE, REPAIR
            char     (*tables)[SV_MAX_NAME_LEN];   // heap
            int        ntables, cap_tables;
        } maint;
        struct {
            void*      stmt;           // ASTNode* della SELECT da spiegare
            bool       analyze;        // EXPLAIN ANALYZE: esegue la query e mostra le righe reali
            bool       json;           // EXPLAIN FORMAT=JSON: una riga con il piano in JSON (vista del piano della GUI)
        } explain;
    };
} ASTNode;

typedef struct {
    ASTNode** statements;
    int       count;
    int       capacity;
    bool      success;
    char      error[256];
    int       error_line, error_col;   // punto dell'errore nello statement (1-based), 0 se non noto
} ParseResult;

ParseResult* parser_parse(TokenList* tokens);
// prepared statement analizzati una volta (P2.2): fra begin ed end il parser accetta i '?' e ricorda ogni
// nodo che li rappresenta (anche le copie fatte durante l'analisi); end restituisce l'elenco (da liberare con
// free, i nodi appartengono all'albero). Fuori da begin / end un '?' è un errore di sintassi.
void parser_params_begin(void);
int  parser_params_end(ASTExpr*** nodes);
// una sola espressione (vincoli CHECK salvati nel catalogo); NULL con il messaggio in err
ASTExpr*    parser_parse_expr(TokenList* tokens, char* err, size_t errn);
void        ast_node_free(ASTNode* n);
void        parse_result_free(ParseResult* r);

// ── trigger ──
// Testo salvato nel catalogo (dopo "ON tabella"):
//   [OF colonna {, colonna}] [FOR EACH ROW | FOR EACH STATEMENT] [WHEN (condizione)] corpo
//   corpo := BEGIN istruzione; {istruzione;} END | istruzione
//   istruzione := INSERT | UPDATE | DELETE | SELECT
//              | SET NEW.colonna = espressione          (solo BEFORE ... FOR EACH ROW)
//              | SIGNAL [SQLSTATE '45000'] [SET MESSAGE_TEXT =] 'messaggio'   (annulla lo statement)
//              | IF condizione THEN istruzioni {ELSEIF condizione THEN istruzioni} [ELSE istruzioni] END IF
// Procedure e funzioni (linguaggio delle stored routine di MySQL / SQL/PSM) aggiungono:
//   [etichetta:] BEGIN ... END [etichetta]          blocco annidato
//   DECLARE v1 [, v2] tipo [DEFAULT espr]          variabili locali
//   DECLARE c CURSOR FOR select                     cursori: OPEN c / FETCH c INTO v, ... / CLOSE c
//   DECLARE {CONTINUE | EXIT} HANDLER FOR {NOT FOUND | SQLEXCEPTION | SQLWARNING | SQLSTATE 'x' | n} istruzione
//   DECLARE nome CONDITION FOR ...                  (accettata)
//   SET v = espr [, @x = espr, NEW.c = espr]       assegnazioni
//   SELECT ... INTO v1, v2 ...                      (nel nodo SELECT)
//   RETURN espr                                     (funzioni)
//   [e:] WHILE c DO ... END WHILE [e]  |  [e:] REPEAT ... UNTIL c END REPEAT [e]  |  [e:] LOOP ... END LOOP [e]
//   LEAVE e  |  ITERATE e
//   CASE [x] WHEN v THEN ... [ELSE ...] END CASE    (diventa una catena di IF)
typedef enum { TS_SQL, TS_SET, TS_SIGNAL, TS_IF,
               TS_DECLARE, TS_ASSIGN, TS_RETURN, TS_BLOCK, TS_WHILE, TS_REPEAT, TS_LOOP, TS_LEAVE, TS_ITERATE,
               TS_HANDLER, TS_CURSOR, TS_OPEN, TS_FETCH, TS_CLOSE, TS_NOOP, TS_DYN, TS_DIAG } TrigStmtKind;

typedef struct TrigStmt {
    TrigStmtKind      kind;
    ASTNode*          sql;          // TS_SQL; TS_CURSOR: la SELECT
    char              col[SV_MAX_NAME_LEN];      // TS_SET: colonna di NEW
    ASTExpr*          expr;         // TS_DYN: testo di PREPARE / EXECUTE / DEALLOCATE (stringa); TS_SET / TS_RETURN / DEFAULT di TS_DECLARE: valore; TS_SIGNAL: messaggio (NULL = RESIGNAL)
    ASTExpr*          cond;         // TS_IF / TS_WHILE / TS_REPEAT (UNTIL)
    struct TrigStmt** then_v;       // TS_IF: THEN; blocchi e cicli: corpo; TS_HANDLER: l'istruzione
    int               nthen;
    struct TrigStmt** else_v;       // ELSEIF diventa un IF dentro l'ELSE
    int               nelse;
    char              label[SV_MAX_NAME_LEN];    // etichetta di blocco / ciclo; LEAVE / ITERATE: destinazione; cursore
    char            (*names)[SV_MAX_NAME_LEN];   // TS_DECLARE: variabili; TS_ASSIGN / TS_FETCH: destinazioni
    int               nnames;
    struct ASTExpr**  exprs;        // TS_ASSIGN: un valore per destinazione
    ColumnDef*        vdef;         // TS_DECLARE: tipo
    bool              exit_handler; // TS_HANDLER: EXIT (altrimenti CONTINUE)
    char            (*conds)[16];   // TS_HANDLER: "NOTFOUND", "SQLEXCEPTION", "SQLWARNING", SQLSTATE o numero; TS_DIAG: voce per destinazione (cond = numero della CONDITION, NULL = informazioni dell'istruzione)
    int               nconds;
} TrigStmt;

typedef struct {
    bool       success;
    char       error[256];
    char     (*of_cols)[SV_MAX_NAME_LEN];       // UPDATE OF colonne (heap; P3.12: erano 8)
    int        n_of, cap_of;
    bool       for_each_row;        // false = FOR EACH STATEMENT
    ASTExpr*   when;
    TrigStmt** v;
    int        n;
} TrigProgram;

// parametro di una routine: IN / OUT / INOUT nome tipo
enum { PARAM_IN, PARAM_OUT, PARAM_INOUT };
typedef struct {
    char      name[SV_MAX_NAME_LEN];
    int       mode;
    ColumnDef def;
} RoutineParam;

// definizione completa (testo salvato nel catalogo: "(parametri) [RETURNS tipo] caratteristiche corpo")
typedef struct {
    bool         success;
    char         error[256];
    RoutineParam* params;           // heap (P3.12: erano 32, ~9 KB fissi)
    int          nparams, cap_params;
    bool         is_function;
    ColumnDef    ret;               // RETURNS
    TrigProgram* prog;
} RoutineDef;

RoutineDef* parser_parse_routine(TokenList* tokens, bool is_function);
void        routine_def_free(RoutineDef* d);

TrigProgram* parser_parse_trigger(TokenList* tokens);
// corpo di una procedura dal token start: BEGIN ... END oppure una sola istruzione
TrigProgram* parser_parse_procedure(TokenList* tokens, int start);
void         trig_program_free(TrigProgram* p);

// liste dinamiche dei nodi (P1.11): false senza memoria o oltre SV_MAX_COLUMNS
bool ast_select_push(ASTNode* n, ASTExpr* e);
bool ast_insert_push_col(ASTNode* n, char* name);
ColumnDef* ast_create_new_col(ASTNode* n);          // azzerata in fondo, NULL se non c'è posto

// un vincolo / un indice in più (azzerato) in un nodo CREATE TABLE; NULL oltre SV_MAX_CONS_DEFS / SV_MAX_KEY_DEFS o
// senza memoria
ConstraintDef* ast_cons_add(ASTNode* n);
TableKeyDef*   ast_key_add(ASTNode* n);

#endif
