// information_schema: tabelle virtuali costruite dal catalogo (come in MySQL), filtro dei database e permessi delle tabelle
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"

// apre una sorgente: nome definito con WITH, tabella, vista o tabella derivata
// ═════════════════════════════════════════════════════════════════
//  information_schema: tabelle virtuali costruite dal catalogo (come in MySQL)
// ═════════════════════════════════════════════════════════════════

_Thread_local int g_infoschema;             // lo statement nomina uno schema di sistema (1 information_schema … 4 mysql)
static _Thread_local bool (*g_see_db)(const char* db);   // permessi dell'utente (NULL = vede tutto)

void executor_set_infoschema(int id) { g_infoschema = id; }
_Thread_local bool g_mysql_mode;
void executor_set_mysql_mode(bool on) { g_mysql_mode = on; }
bool executor_mysql_mode(void) { return g_mysql_mode; }
void executor_set_db_filter(bool (*see)(const char* db)) { g_see_db = see; }

typedef struct { Source* s; int cap; Tuple* t; int col; bool ok; } ISB;

// schema da "NOME:s,NOME:i,..." (s = testo, i = intero)
static TableSchema* is_schema(const char* name, const char* spec) {
    int cap = 1;
    for (const char* q = spec; *q; q++) cap += *q == ',';
    TableSchema* ts = schema_new(cap);
    if (!ts) return NULL;
    sv_strlcpy(ts->name, sizeof(ts->name), name);
    const char* p = spec;
    while (*p && ts->num_columns < ts->cap_columns) {
        const char* c = strchr(p, ':');
        if (!c) break;
        Column* col = &ts->columns[ts->num_columns++];
        snprintf(col->name, sizeof(col->name), "%.*s", (int)(c - p), p);
        col->type = c[1] == 'i' ? SV_TYPE_BIGINT : SV_TYPE_VARCHAR;
        col->nullable = true;
        p = c + 2;
        if (*p == ',') p++;
    }
    return ts;
}

static void isb_row(ISB* b) {
    b->t = tuple_create(b->s->ts->num_columns);
    b->col = 0;
    if (!b->t) b->ok = false;
}
static Value* isb_next(ISB* b) { return b->t && b->col < b->s->ts->num_columns ? &b->t->values[b->col++] : NULL; }
static void isb_s(ISB* b, const char* v) {
    Value* x = isb_next(b);
    if (!x) return;
    if (!v) { x->is_null = true; return; }
    x->str_val = sv_strdup(v);
    x->owns_str = x->str_val != NULL;
    if (!x->str_val) b->ok = false;
}
static void isb_i(ISB* b, long long v) { Value* x = isb_next(b); if (x) x->bigint_val = v; }
static void isb_null(ISB* b) { Value* x = isb_next(b); if (x) x->is_null = true; }
static void isb_end(ISB* b) {
    if (!b->t) return;
    while (b->col < b->s->ts->num_columns) isb_null(b);
    if (!source_push(b->s, b->t, (RID){0, 0}, &b->cap)) { tuple_free(b->t); b->ok = false; }
    b->t = NULL;
}

static bool is_see(const Database* d) { return !g_see_db || g_see_db(d->name); }

// tipo SQL come lo mostra MySQL ("bigint(20) unsigned", "varchar(255)", "decimal(10,2)")
static void is_coltype(const Column* c, char* out, size_t n) {
    if (c->sqltype[0]) { sv_strlcpy(out, n, c->sqltype); return; }
    switch (c->type) {
        case SV_TYPE_INT:      snprintf(out, n, "int"); break;
        case SV_TYPE_BIGINT:   snprintf(out, n, "bigint"); break;
        case SV_TYPE_FLOAT:    snprintf(out, n, "double"); break;
        case SV_TYPE_VARCHAR:  if (c->size > 0) snprintf(out, n, "varchar(%d)", c->size); else snprintf(out, n, "text"); break;
        case SV_TYPE_CHAR:     snprintf(out, n, "char(%d)", c->size > 0 ? c->size : 1); break;
        case SV_TYPE_TEXT:     snprintf(out, n, "text"); break;
        case SV_TYPE_BOOL:     snprintf(out, n, "tinyint(1)"); break;
        case SV_TYPE_DATE:     snprintf(out, n, "date"); break;
        case SV_TYPE_DATETIME: snprintf(out, n, "datetime"); break;
        case SV_TYPE_BLOB:     snprintf(out, n, "blob"); break;
        case SV_TYPE_DECIMAL:
            if (c->decimal_prec > 0) snprintf(out, n, "decimal(%d,%d)", c->size > 0 ? c->size : 10, c->decimal_prec - 1);
            else snprintf(out, n, "decimal(65,30)");
            break;
        default: snprintf(out, n, "text");
    }
}

// DATA_TYPE: il nome del tipo senza dimensioni né attributi
static void is_datatype(const Column* c, char* out, size_t n) {
    char t[64];
    is_coltype(c, t, sizeof(t));
    size_t l = strcspn(t, "( ");
    snprintf(out, n, "%.*s", (int)l, t);
}

bool is_text_col(const Column* c) {
    return c->type == SV_TYPE_VARCHAR || c->type == SV_TYPE_CHAR || c->type == SV_TYPE_TEXT;
}

static long long is_char_max(const Column* c) {
    if (c->type == SV_TYPE_VARCHAR || c->type == SV_TYPE_CHAR) return c->size > 0 ? c->size : 65535;
    if (c->type == SV_TYPE_TEXT) {
        const char* t = c->sqltype;
        if (!strncmp(t, "tinytext", 8)) return 255;
        if (!strncmp(t, "mediumtext", 10)) return 16777215;
        if (!strncmp(t, "longtext", 8) || !strncmp(t, "json", 4)) return 4294967295LL;
        return 65535;
    }
    return -1;
}

// PRI / UNI / MUL come la colonna Key di SHOW COLUMNS
static const char* is_colkey(const TableSchema* ts, int ci) {
    const char* name = ts->columns[ci].name;
    if (ts->columns[ci].primary_key) return "PRI";
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind == CONS_PRIMARY && c->ncols > 0 && c->cols[0] == ci) return "PRI";
    }
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind == CONS_UNIQUE && c->ncols == 1 && c->cols[0] == ci) return "UNI";
    }
    if (ts->columns[ci].unique) return "UNI";
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if ((c->kind == CONS_UNIQUE || c->kind == CONS_FOREIGN) && c->ncols > 0 && c->cols[0] == ci) return "MUL";
    }
    for (int i = 0; i < ts->num_indexes; i++) if (!strcasecmp(ts->indexes[i].col_name, name)) return "MUL";
    return "";
}

static const char* is_fk_rule(int a) {
    switch (a) {
        case FK_CASCADE: return "CASCADE";
        case FK_SET_NULL: return "SET NULL";
        case FK_SET_DEFAULT: return "SET DEFAULT";
        case FK_RESTRICT: return "RESTRICT";
        default: return "NO ACTION";
    }
}

// collation dichiarata; senza, i testi si confrontano byte per byte: utf8mb4_bin (prima information_schema diceva
// utf8mb4_general_ci, cioè senza maiuscole, ma i confronti le distinguevano)
static const char* is_collation(const TableSchema* ts) { return ts->collation[0] ? ts->collation : "utf8mb4_bin"; }

bool executor_priv_ok(const ExecCtx* x, const char* db, const char* table, unsigned priv, char* err, size_t errn) {
    if (!x || !x->user || !x->user[0] || x->priv_off > 0) return true;
    if (auth_privs(x->user, db, table) & priv) return true;
    snprintf(err, errn, "Access denied for user '%.63s': %s on %.63s.%.63s", x->user, auth_priv_name(priv), db ? db : "", table);
    return false;
}

// qualche permesso sulla tabella (DESCRIBE, SHOW CREATE, information_schema la mostrano)
bool priv_any(const ExecCtx* x, const char* db, const char* table) {
    return !x || !x->user || !x->user[0] || x->priv_off > 0 || auth_privs(x->user, db, table) != 0 || auth_col_any(x->user, db, table) != 0;
}

// P4.29: priv sulla tabella, o su ognuna delle colonne names (n = 0: tutte quelle visibili) con GRANT priv (col, ...)
bool executor_cols_ok(const ExecCtx* x, const char* db, const TableSchema* ts, unsigned priv, const char* const* names, int n,
                      char* err, size_t errn) {
    if (executor_priv_ok(x, db, ts->name, priv, err, errn)) return true;
    if (!(auth_col_any(x->user, db, ts->name) & priv)) return false;      // nemmeno una colonna: resta l'errore della tabella
    for (int c = 0; c < (n ? n : ts->num_columns); c++) {
        const char* col = n ? names[c] : ts->columns[c].name;
        if (!n && (ts->columns[c].flags & COLF_HIDDEN)) continue;
        if (!(auth_col_privs(x->user, db, ts->name, col) & priv)) {
            snprintf(err, errn, "Access denied for user '%.63s': %s on column '%.63s' of %.63s.%.63s", x->user, auth_priv_name(priv), col, db ? db : "", ts->name);
            return false;
        }
    }
    err[0] = 0;
    return true;
}

// tabelle di information_schema: nome e colonne (nome:tipo, s = testo, i = intero); l'indice è ti in infoschema_open
static const struct { const char* name; const char* spec; } IS_TABLES[] = {
    { "SCHEMATA", "CATALOG_NAME:s,SCHEMA_NAME:s,DEFAULT_CHARACTER_SET_NAME:s,DEFAULT_COLLATION_NAME:s,SQL_PATH:s,DEFAULT_ENCRYPTION:s" },
    { "TABLES", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,TABLE_TYPE:s,ENGINE:s,VERSION:i,ROW_FORMAT:s,TABLE_ROWS:i,"
                "AVG_ROW_LENGTH:i,DATA_LENGTH:i,MAX_DATA_LENGTH:i,INDEX_LENGTH:i,DATA_FREE:i,AUTO_INCREMENT:i,CREATE_TIME:s,"
                "UPDATE_TIME:s,CHECK_TIME:s,TABLE_COLLATION:s,CHECKSUM:i,CREATE_OPTIONS:s,TABLE_COMMENT:s" },
    { "COLUMNS", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,COLUMN_NAME:s,ORDINAL_POSITION:i,COLUMN_DEFAULT:s,IS_NULLABLE:s,"
                 "DATA_TYPE:s,CHARACTER_MAXIMUM_LENGTH:i,CHARACTER_OCTET_LENGTH:i,NUMERIC_PRECISION:i,NUMERIC_SCALE:i,"
                 "DATETIME_PRECISION:i,CHARACTER_SET_NAME:s,COLLATION_NAME:s,COLUMN_TYPE:s,COLUMN_KEY:s,EXTRA:s,PRIVILEGES:s,"
                 "COLUMN_COMMENT:s,GENERATION_EXPRESSION:s,SRS_ID:i" },
    { "STATISTICS", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,NON_UNIQUE:i,INDEX_SCHEMA:s,INDEX_NAME:s,SEQ_IN_INDEX:i,"
                    "COLUMN_NAME:s,COLLATION:s,CARDINALITY:i,SUB_PART:i,PACKED:s,NULLABLE:s,INDEX_TYPE:s,COMMENT:s,"
                    "INDEX_COMMENT:s,IS_VISIBLE:s,EXPRESSION:s" },
    { "TABLE_CONSTRAINTS", "CONSTRAINT_CATALOG:s,CONSTRAINT_SCHEMA:s,CONSTRAINT_NAME:s,TABLE_SCHEMA:s,TABLE_NAME:s,CONSTRAINT_TYPE:s,ENFORCED:s" },
    { "KEY_COLUMN_USAGE", "CONSTRAINT_CATALOG:s,CONSTRAINT_SCHEMA:s,CONSTRAINT_NAME:s,TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,"
                          "COLUMN_NAME:s,ORDINAL_POSITION:i,POSITION_IN_UNIQUE_CONSTRAINT:i,REFERENCED_TABLE_SCHEMA:s,"
                          "REFERENCED_TABLE_NAME:s,REFERENCED_COLUMN_NAME:s" },
    { "REFERENTIAL_CONSTRAINTS", "CONSTRAINT_CATALOG:s,CONSTRAINT_SCHEMA:s,CONSTRAINT_NAME:s,UNIQUE_CONSTRAINT_CATALOG:s,"
                                 "UNIQUE_CONSTRAINT_SCHEMA:s,UNIQUE_CONSTRAINT_NAME:s,MATCH_OPTION:s,UPDATE_RULE:s,DELETE_RULE:s,"
                                 "TABLE_NAME:s,REFERENCED_TABLE_NAME:s" },
    { "CHECK_CONSTRAINTS", "CONSTRAINT_CATALOG:s,CONSTRAINT_SCHEMA:s,CONSTRAINT_NAME:s,CHECK_CLAUSE:s" },
    { "VIEWS", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,VIEW_DEFINITION:s,CHECK_OPTION:s,IS_UPDATABLE:s,DEFINER:s,"
               "SECURITY_TYPE:s,CHARACTER_SET_CLIENT:s,COLLATION_CONNECTION:s" },
    { "TRIGGERS", "TRIGGER_CATALOG:s,TRIGGER_SCHEMA:s,TRIGGER_NAME:s,EVENT_MANIPULATION:s,EVENT_OBJECT_CATALOG:s,"
                  "EVENT_OBJECT_SCHEMA:s,EVENT_OBJECT_TABLE:s,ACTION_ORDER:i,ACTION_CONDITION:s,ACTION_STATEMENT:s,"
                  "ACTION_ORIENTATION:s,ACTION_TIMING:s,CREATED:s,SQL_MODE:s,DEFINER:s" },
    { "ROUTINES", "SPECIFIC_NAME:s,ROUTINE_CATALOG:s,ROUTINE_SCHEMA:s,ROUTINE_NAME:s,ROUTINE_TYPE:s,DATA_TYPE:s,DTD_IDENTIFIER:s,ROUTINE_BODY:s,"
                  "ROUTINE_DEFINITION:s,EXTERNAL_LANGUAGE:s,IS_DETERMINISTIC:s,SQL_DATA_ACCESS:s,SECURITY_TYPE:s,CREATED:s,"
                  "LAST_ALTERED:s,SQL_MODE:s,ROUTINE_COMMENT:s,DEFINER:s,SV_DEFINITION:s" },   // SV_: il testo dopo il nome (SHOW CREATE)
    { "ENGINES", "ENGINE:s,SUPPORT:s,COMMENT:s,TRANSACTIONS:s,XA:s,SAVEPOINTS:s" },
    { "CHARACTER_SETS", "CHARACTER_SET_NAME:s,DEFAULT_COLLATE_NAME:s,DESCRIPTION:s,MAXLEN:i" },
    { "COLLATIONS", "COLLATION_NAME:s,CHARACTER_SET_NAME:s,ID:i,IS_DEFAULT:s,IS_COMPILED:s,SORTLEN:i,PAD_ATTRIBUTE:s" },
    { "PROCESSLIST", "ID:i,USER:s,HOST:s,DB:s,COMMAND:s,TIME:i,STATE:s,INFO:s" },
    { "PLUGINS", "PLUGIN_NAME:s,PLUGIN_VERSION:s,PLUGIN_STATUS:s,PLUGIN_TYPE:s" },
    { "USER_PRIVILEGES", "GRANTEE:s,TABLE_CATALOG:s,PRIVILEGE_TYPE:s,IS_GRANTABLE:s" },
    { "PARAMETERS", "SPECIFIC_CATALOG:s,SPECIFIC_SCHEMA:s,SPECIFIC_NAME:s,ORDINAL_POSITION:i,PARAMETER_MODE:s,PARAMETER_NAME:s,DATA_TYPE:s,"
                    "CHARACTER_SET_NAME:s,COLLATION_NAME:s,DTD_IDENTIFIER:s,ROUTINE_TYPE:s" },
    { "EVENTS", "EVENT_CATALOG:s,EVENT_SCHEMA:s,EVENT_NAME:s,DEFINER:s,TIME_ZONE:s,EVENT_BODY:s,EVENT_DEFINITION:s,EVENT_TYPE:s,"
                "EXECUTE_AT:s,INTERVAL_VALUE:s,INTERVAL_FIELD:s,SQL_MODE:s,STARTS:s,ENDS:s,STATUS:s,ON_COMPLETION:s,CREATED:s,"
                "LAST_ALTERED:s,LAST_EXECUTED:s,EVENT_COMMENT:s,ORIGINATOR:i,CHARACTER_SET_CLIENT:s,COLLATION_CONNECTION:s,"
                "DATABASE_COLLATION:s" },
    { "PARTITIONS", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,PARTITION_NAME:s,TABLE_ROWS:i" },
    { "SESSION_VARIABLES", "VARIABLE_NAME:s,VARIABLE_VALUE:s" },
    { "SEQUENCES", "SEQUENCE_CATALOG:s,SEQUENCE_SCHEMA:s,SEQUENCE_NAME:s,DATA_TYPE:s,START_VALUE:i,MINIMUM_VALUE:i,MAXIMUM_VALUE:i,"
                   "INCREMENT:i,CYCLE_OPTION:s,CURRENT_VALUE:i" },
    { "GLOBAL_VARIABLES", "VARIABLE_NAME:s,VARIABLE_VALUE:s" },
    // P4.5: quelle che gli strumenti di amministrazione (DBeaver, HeidiSQL, Workbench, phpMyAdmin) si aspettano
    { "GLOBAL_STATUS", "VARIABLE_NAME:s,VARIABLE_VALUE:s" },
    { "SESSION_STATUS", "VARIABLE_NAME:s,VARIABLE_VALUE:s" },
    { "KEYWORDS", "WORD:s,RESERVED:i" },
    { "SCHEMA_PRIVILEGES", "GRANTEE:s,TABLE_CATALOG:s,TABLE_SCHEMA:s,PRIVILEGE_TYPE:s,IS_GRANTABLE:s" },
    { "TABLE_PRIVILEGES", "GRANTEE:s,TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,PRIVILEGE_TYPE:s,IS_GRANTABLE:s" },
    { "COLUMN_PRIVILEGES", "GRANTEE:s,TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,COLUMN_NAME:s,PRIVILEGE_TYPE:s,IS_GRANTABLE:s" },
    { "COLLATION_CHARACTER_SET_APPLICABILITY", "COLLATION_NAME:s,CHARACTER_SET_NAME:s" },
    { "FILES", "FILE_ID:i,FILE_NAME:s,FILE_TYPE:s,TABLESPACE_NAME:s,TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,ENGINE:s,STATUS:s,"
               "LOGFILE_GROUP_NAME:s,TOTAL_EXTENTS:i,EXTENT_SIZE:i,INITIAL_SIZE:i,MAXIMUM_SIZE:i,AUTOEXTEND_SIZE:i,DATA_FREE:i,EXTRA:s" },
    { "INNODB_TRX", "trx_id:s,trx_state:s,trx_started:s,trx_requested_lock_id:s,trx_wait_started:s,trx_weight:i,"
                    "trx_mysql_thread_id:i,trx_query:s,trx_isolation_level:s" },
    { "ST_GEOMETRY_COLUMNS", "TABLE_CATALOG:s,TABLE_SCHEMA:s,TABLE_NAME:s,COLUMN_NAME:s,SRS_NAME:s,SRS_ID:i,GEOMETRY_TYPE_NAME:s" },
    // istogrammi di MySQL 8 (ANALYZE TABLE ... UPDATE HISTOGRAM): SegVault non ne ha, la tabella è vuota. mysqldump 8
    // la interroga per ogni tabella e senza si fermava (P3.13). In fondo: gli indici delle tabelle sopra restano quelli
    { "COLUMN_STATISTICS", "SCHEMA_NAME:s,TABLE_NAME:s,COLUMN_NAME:s,HISTOGRAM:s" },
};

// righe di information_schema che vengono da un database (tabelle, colonne, indici, viste, routine, ...)
// righe di una tabella (TABLES, COLUMNS, STATISTICS, chiavi, vincoli, ...)
// una riga di COLUMNS: colonna di una tabella (tb) o di una vista (tb = tabella da cui viene, NULL se calcolata)
static void is_column_row(ISB* b, const char* sch, const char* tname, const TableSchema* tb, const Column* col, int pos,
                          const char* key) {
    char buf[128], buf2[64];
    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tname); isb_s(b, col->name); isb_i(b, pos);
    if ((col->default_val[0] || col->has_default) && strcasecmp(col->default_val, "NULL")) isb_s(b, col->default_val); else isb_null(b);
    isb_s(b, col->nullable && !col->primary_key ? "YES" : "NO");
    is_datatype(col, buf2, sizeof(buf2)); isb_s(b, buf2);
    long long cm = is_char_max(col);
    if (cm >= 0) { isb_i(b, cm); isb_i(b, cm * 4 > 4294967295LL ? 4294967295LL : cm * 4); } else { isb_null(b); isb_null(b); }
    if (col->type == SV_TYPE_INT) { isb_i(b, 10); isb_i(b, 0); }
    else if (col->type == SV_TYPE_BIGINT) { isb_i(b, 19); isb_i(b, 0); }
    else if (col->type == SV_TYPE_FLOAT) { isb_i(b, 22); isb_null(b); }
    else if (col->type == SV_TYPE_DECIMAL) { isb_i(b, col->size > 0 ? col->size : 65); isb_i(b, col->decimal_prec > 0 ? col->decimal_prec - 1 : 30); }
    else if (col->type == SV_TYPE_BOOL) { isb_i(b, 3); isb_i(b, 0); }
    else { isb_null(b); isb_null(b); }
    if (col->type == SV_TYPE_DATETIME) isb_i(b, 0); else isb_null(b);
    if (is_text_col(col) && tb) {
        char cs[32], cb[48];
        tab_charset(tb, cs, sizeof(cs));
        isb_s(b, cs);
        isb_s(b, col_collation(tb, col, cb, sizeof(cb)));
    } else if (is_text_col(col)) { isb_s(b, "utf8mb4"); isb_s(b, "utf8mb4_bin"); } else { isb_null(b); isb_null(b); }
    is_coltype(col, buf, sizeof(buf)); isb_s(b, buf);
    isb_s(b, key);
    bool gen = (col->flags & COLF_GENERATED) != 0;
    snprintf(buf, sizeof(buf), "%s%s%s%s", col->auto_increment ? "auto_increment" : "",
             default_is_now(col->default_val) ? "DEFAULT_GENERATED" : "",
             (col->flags & COLF_ON_UPDATE_NOW) ? (default_is_now(col->default_val) ? " on update CURRENT_TIMESTAMP" : "on update CURRENT_TIMESTAMP") : "",
             gen ? ((col->flags & COLF_VIRTUAL) ? "VIRTUAL GENERATED" : "STORED GENERATED") : "");
    isb_s(b, buf);
    isb_s(b, "select,insert,update,references"); isb_s(b, gen ? "" : col->comment); isb_s(b, gen ? col->comment : ""); isb_null(b);
    isb_end(b);
}

// colonne di una vista (COLUMNS, SHOW COLUMNS; P3.13: Adminer non apriva una vista senza): la definizione eseguita con
// LIMIT 1 nel database della vista; le colonne che vengono da una tabella ne prendono la definizione, le calcolate il
// tipo del risultato (dai valori della riga: senza righe TEXT). In una cache finché lo schema non cambia
// (db_schema_generation): eseguire la vista costa (anche con LIMIT si calcolano i GROUP BY). Vista guasta: nessuna
// colonna, la lettura non fallisce
typedef struct { char db[SV_MAX_NAME_LEN], name[SV_MAX_NAME_LEN]; uint64_t gen; int n; Column* cols; const TableSchema** from; } ViewCols;
#define VIEWCOLS_CACHE 32
static ViewCols g_vcols[VIEWCOLS_CACHE];               // globale: le letture possono andare in parallelo (spinlock)
static int g_vcols_next;
static atomic_flag g_vcols_lock = ATOMIC_FLAG_INIT;
static _Thread_local int g_vcols_depth;
static void vcols_lock(void) { while (atomic_flag_test_and_set_explicit(&g_vcols_lock, memory_order_acquire)) {} }
static void vcols_unlock(void) { atomic_flag_clear_explicit(&g_vcols_lock, memory_order_release); }
static void vcols_emit(ISB* b, const char* sch, const ViewCols* c) {
    for (int i = 0; i < c->n && b->ok; i++) is_column_row(b, sch, c->name, c->from[i], &c->cols[i], i + 1, "");
}
static void view_compute(ExecCtx* x, Database* db, const ViewSchema* v, ViewCols* c) {
    if (g_vcols_depth) return;                            // (una vista dentro il calcolo di un'altra: niente ricorsione)
    TokenList* tk = lexer_tokenize(v->definition);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r = NULL;
    if (pr && pr->success && pr->count == 1 && pr->statements[0]->type == NODE_SELECT) {
        ASTNode* st = pr->statements[0];
        st->select_stmt.has_limit = true;                 // (con set_next vale per l'intero risultato)
        st->select_stmt.limit = 1;                        // una riga: il tipo delle colonne calcolate viene dai valori
        // nel database della vista: quello del thread comanda su quello del catalogo (letture in parallelo)
        int saved_db = x->catalog->current_db, saved_tdb = catalog_get_thread_db();
        for (int d = 0; d < x->catalog->num_databases; d++)
            if (&x->catalog->databases[d] == db) { x->catalog->current_db = d; catalog_set_thread_db(d); }
        int saved_is = g_infoschema;
        g_infoschema = 0;
        g_vcols_depth++;
        x->priv_off++;                                    // il corpo: con i permessi controllati a CREATE VIEW
        r = run_select_ex(x, st, 0, false, false);
        x->priv_off--;
        g_vcols_depth--;
        g_infoschema = saved_is;
        x->catalog->current_db = saved_db;
        catalog_set_thread_db(saved_tdb);
    }
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    if (r && r->success && r->num_cols > 0) {
        c->cols = sv_calloc((size_t)r->num_cols, sizeof(Column));
        c->from = sv_calloc((size_t)r->num_cols, sizeof(TableSchema*));
        for (int i = 0; c->cols && c->from && i < r->num_cols; i++) {
            Column* col = &c->cols[i];
            const char* tn = r->col_tables ? r->col_tables[i] : NULL, *cn = r->col_columns ? r->col_columns[i] : NULL;
            TableSchema* t = tn && cn ? catalog_get_table(x->catalog, r->source_db[0] ? r->source_db : db->name, tn) : NULL;
            int ci = t ? catalog_get_col_index(t, cn) : -1;
            if (ci >= 0) {                                // colonna di una tabella: la sua definizione, senza chiavi
                *col = t->columns[ci];
                col->primary_key = false;
                col->nullable = t->columns[ci].nullable && !t->columns[ci].primary_key;
                col->auto_increment = false;
                col->flags &= (uint8_t)~(COLF_GENERATED | COLF_VIRTUAL);
                col->comment[0] = '\0';
                c->from[i] = t;
            } else {
                col->type = parse_type(r->col_types && r->col_types[i] && r->col_types[i][0] ? r->col_types[i] : "TEXT");
                col->nullable = true;
            }
            sv_strlcpy(col->name, sizeof(col->name), r->col_names[i]);
        }
        if (c->cols && c->from) c->n = r->num_cols;
        else { free(c->cols); free(c->from); c->cols = NULL; c->from = NULL; }
    }
    if (r) db_result_free(r);
}
static void is_view_column_rows(ExecCtx* x, ISB* b, Database* db, const ViewSchema* v, const char* sch) {
    uint64_t gen = db_schema_generation();
    vcols_lock();
    for (int i = 0; i < VIEWCOLS_CACHE; i++) {
        const ViewCols* c = &g_vcols[i];
        if (c->gen == gen && !strcmp(c->db, db->name) && !strcmp(c->name, v->name)) { vcols_emit(b, sch, c); vcols_unlock(); return; }
    }
    vcols_unlock();
    ViewCols nc;                                          // calcolata fuori dal lock (esegue la vista)
    memset(&nc, 0, sizeof(nc));
    sv_strlcpy(nc.db, sizeof(nc.db), db->name);
    sv_strlcpy(nc.name, sizeof(nc.name), v->name);
    nc.gen = gen;
    view_compute(x, db, v, &nc);
    vcols_emit(b, sch, &nc);
    if (g_vcols_depth) { free(nc.cols); free(nc.from); return; }
    vcols_lock();
    ViewCols* slot = &g_vcols[g_vcols_next];
    g_vcols_next = (g_vcols_next + 1) % VIEWCOLS_CACHE;
    free(slot->cols); free(slot->from);
    *slot = nc;
    vcols_unlock();
}

static void is_table_rows(ExecCtx* x, ISB* b, int ti, Database* db, const char* sch, TableSchema* tb) {
    Catalog* cat = x->catalog;
    do {   // un continue del ciclo delle tabelle esce di qui
        switch (ti) {
            case 1: {                                            // TABLES
                isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_s(b, "BASE TABLE");
                isb_s(b, "InnoDB"); isb_i(b, 10); isb_s(b, "Dynamic"); isb_i(b, (long long)tb->num_rows);
                isb_i(b, tb->num_rows ? (long long)tb->num_pages * SV_PAGE_SIZE / (long long)tb->num_rows : 0);
                isb_i(b, (long long)tb->num_pages * SV_PAGE_SIZE); isb_i(b, 0); isb_i(b, 0); isb_i(b, 0);
                long long ai = -1;
                for (int c = 0; c < tb->num_columns; c++)
                    if (tb->columns[c].auto_increment) {
                        MemIndex* ix = mi_get(x, db->name, tb, c);
                        ai = (ix && ix->has_max ? ix->max_int : 0) + 1;
                        if (tb->auto_increment > 0 && ai < (long long)tb->auto_increment) ai = (long long)tb->auto_increment;
                    }
                if (ai > 0) isb_i(b, ai); else isb_null(b);
                isb_null(b); isb_null(b); isb_null(b); isb_s(b, is_collation(tb)); isb_null(b); isb_s(b, "");
                isb_s(b, tb->comment);
                isb_end(b);
                break;
            }
            case 2:                                              // COLUMNS
                for (int c = 0; c < tb->num_columns; c++)
                    if (!(tb->columns[c].flags & COLF_HIDDEN)) is_column_row(b, sch, tb->name, tb, &tb->columns[c], c + 1, is_colkey(tb, c));
                break;
            case 3: {                                            // STATISTICS
                // chiave primaria e UNIQUE (vincoli), poi gli indici
                for (int k = 0; k < tb->num_constraints; k++) {
                    const Constraint* c = &tb->constraints[k];
                    if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE) continue;
                    for (int j = 0; j < c->ncols; j++) {
                        const Column* col = &tb->columns[c->cols[j]];
                        isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_i(b, 0); isb_s(b, sch);
                        isb_s(b, c->kind == CONS_PRIMARY ? "PRIMARY" : c->name); isb_i(b, j + 1); isb_s(b, col->name);
                        isb_s(b, "A"); isb_i(b, (long long)tb->num_rows); isb_null(b); isb_null(b);
                        isb_s(b, col->nullable && c->kind != CONS_PRIMARY ? "YES" : ""); isb_s(b, "BTREE");
                        isb_s(b, ""); isb_s(b, ""); isb_s(b, "YES"); isb_null(b);
                        isb_end(b);
                    }
                }
                for (int i = 0; i < tb->num_indexes; i++) {
                    const Index* ix = &tb->indexes[i];
                    int nc = ix->ncols > 0 ? ix->ncols : 1;
                    for (int j = 0; j < nc; j++) {
                        const char* cn = ix->ncols > 0 ? ix->cols[j] : ix->col_name;
                        int ci = catalog_get_col_index(tb, cn);
                        isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_i(b, ix->unique ? 0 : 1); isb_s(b, sch);
                        isb_s(b, ix->name); isb_i(b, j + 1); isb_s(b, cn); isb_s(b, ix->fulltext ? NULL : "A");
                        isb_i(b, (long long)tb->num_rows); isb_null(b); isb_null(b);
                        isb_s(b, ci >= 0 && tb->columns[ci].nullable ? "YES" : ""); isb_s(b, ix->fulltext == 2 ? "SPATIAL" : ix->fulltext ? "FULLTEXT" : "BTREE");
                        isb_s(b, ""); isb_s(b, ""); isb_s(b, ix->invisible ? "NO" : "YES"); isb_null(b);
                        isb_end(b);
                    }
                }
                break;
            }
            case 4:                                              // TABLE_CONSTRAINTS
                for (int k = 0; k < tb->num_constraints; k++) {
                    const Constraint* c = &tb->constraints[k];
                    const char* ty = c->kind == CONS_PRIMARY ? "PRIMARY KEY" : c->kind == CONS_UNIQUE ? "UNIQUE" :
                                     c->kind == CONS_FOREIGN ? "FOREIGN KEY" : "CHECK";
                    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, c->kind == CONS_PRIMARY ? "PRIMARY" : c->name);
                    isb_s(b, sch); isb_s(b, tb->name); isb_s(b, ty); isb_s(b, "YES"); isb_end(b);
                }
                break;
            case 5:                                              // KEY_COLUMN_USAGE
                for (int k = 0; k < tb->num_constraints; k++) {
                    const Constraint* c = &tb->constraints[k];
                    if (c->kind == CONS_CHECK) continue;
                    for (int j = 0; j < c->ncols; j++) {
                        isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, c->kind == CONS_PRIMARY ? "PRIMARY" : c->name);
                        isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_s(b, tb->columns[c->cols[j]].name); isb_i(b, j + 1);
                        if (c->kind == CONS_FOREIGN) {
                            isb_i(b, j + 1); isb_s(b, sch); isb_s(b, c->ref_table);
                            const char* rc = c->ref_cols[j];
                            if (!rc[0]) {                       // la chiave primaria della tabella riferita
                                TableSchema* rt = catalog_get_table(cat, sch, c->ref_table);
                                for (int q = 0; rt && q < rt->num_constraints && !rc[0]; q++)
                                    if (rt->constraints[q].kind == CONS_PRIMARY && j < rt->constraints[q].ncols) rc = rt->columns[rt->constraints[q].cols[j]].name;
                            }
                            isb_s(b, rc);
                        } else { isb_null(b); isb_null(b); isb_null(b); isb_null(b); }
                        isb_end(b);
                    }
                }
                break;
            case 6:                                              // REFERENTIAL_CONSTRAINTS
                for (int k = 0; k < tb->num_constraints; k++) {
                    const Constraint* c = &tb->constraints[k];
                    if (c->kind != CONS_FOREIGN) continue;
                    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, c->name); isb_s(b, "def"); isb_s(b, sch);
                    isb_s(b, "PRIMARY"); isb_s(b, "NONE"); isb_s(b, is_fk_rule(c->on_update)); isb_s(b, is_fk_rule(c->on_delete));
                    isb_s(b, tb->name); isb_s(b, c->ref_table); isb_end(b);
                }
                break;
            case 7:                                              // CHECK_CONSTRAINTS
                for (int k = 0; k < tb->num_constraints; k++) {
                    const Constraint* c = &tb->constraints[k];
                    if (c->kind != CONS_CHECK) continue;
                    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, c->name); isb_s(b, c->check); isb_end(b);
                }
                break;
            default:
                if (!strcmp(IS_TABLES[ti].name, "ST_GEOMETRY_COLUMNS"))         // colonne spaziali (P4.5)
                    for (int c = 0; c < tb->num_columns; c++) {
                        const char* st = tb->columns[c].sqltype;
                        static const char* const GT[] = { "geometrycollection", "multilinestring", "multipolygon", "multipoint",
                                                          "linestring", "polygon", "geometry", "point" };
                        const char* gt = NULL;
                        for (size_t k = 0; st && k < sizeof(GT) / sizeof(GT[0]) && !gt; k++)
                            if (!strncasecmp(st, GT[k], strlen(GT[k]))) gt = GT[k];
                        if (!gt) continue;
                        isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_s(b, tb->columns[c].name);
                        isb_null(b); isb_null(b); isb_s(b, gt); isb_end(b);
                    }
                break;
        }
    } while (0);
}

// righe degli oggetti di un database che non sono tabelle: viste, trigger, eventi, routine
// testo della routine "(parametri) [RETURNS tipo] caratteristiche corpo": dove inizia il corpo (ROUTINE_DEFINITION di
// MySQL) e le caratteristiche (DETERMINISTIC, accesso ai dati, SQL SECURITY, COMMENT)
typedef struct { size_t body; bool det; const char* access; const char* security; char comment[256]; } RoutineHead;
static bool rh_word(const char** p, const char* w) {
    size_t n = strlen(w);
    if (strncasecmp(*p, w, n) || isalnum((unsigned char)(*p)[n]) || (*p)[n] == '_') return false;
    *p += n;
    while (isspace((unsigned char)**p)) (*p)++;
    return true;
}
static void rh_skip_parens(const char** p) {
    int depth = 0;
    for (; **p; (*p)++) {
        char c = **p;
        if (c == '\'' || c == '"' || c == '`') { for ((*p)++; **p && **p != c; (*p)++) if (**p == '\\' && c != '`' && (*p)[1]) (*p)++; if (!**p) return; }
        else if (c == '(') depth++;
        else if (c == ')' && --depth == 0) { (*p)++; break; }
    }
    while (isspace((unsigned char)**p)) (*p)++;
}
static void routine_head(const RoutineSchema* rt, RoutineHead* h) {
    memset(h, 0, sizeof(*h));
    h->access = "CONTAINS SQL";
    h->security = "DEFINER";
    const char* s = rt->body, *p = s;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '(') rh_skip_parens(&p);
    if (rt->is_function && rh_word(&p, "RETURNS")) {
        while (*p && !isspace((unsigned char)*p) && *p != '(') p++;              // tipo
        while (isspace((unsigned char)*p)) p++;
        if (*p == '(') rh_skip_parens(&p);
        for (;;) {
            if (rh_word(&p, "UNSIGNED") || rh_word(&p, "SIGNED") || rh_word(&p, "ZEROFILL")) continue;
            if (rh_word(&p, "CHARACTER")) rh_word(&p, "SET");
            else if (!rh_word(&p, "CHARSET") && !rh_word(&p, "COLLATE")) break;
            while (*p && !isspace((unsigned char)*p)) p++;                       // il nome del set o della collation
            while (isspace((unsigned char)*p)) p++;
        }
    }
    for (;;) {
        const char* q = p;
        if (rh_word(&q, "DETERMINISTIC")) h->det = true;
        else if (rh_word(&q, "NOT") && rh_word(&q, "DETERMINISTIC")) h->det = false;
        else if ((q = p, rh_word(&q, "CONTAINS")) && rh_word(&q, "SQL")) h->access = "CONTAINS SQL";
        else if ((q = p, rh_word(&q, "NO")) && rh_word(&q, "SQL")) h->access = "NO SQL";
        else if ((q = p, rh_word(&q, "READS")) && rh_word(&q, "SQL") && rh_word(&q, "DATA")) h->access = "READS SQL DATA";
        else if ((q = p, rh_word(&q, "MODIFIES")) && rh_word(&q, "SQL") && rh_word(&q, "DATA")) h->access = "MODIFIES SQL DATA";
        else if ((q = p, rh_word(&q, "SQL")) && rh_word(&q, "SECURITY") && rh_word(&q, "DEFINER")) h->security = "DEFINER";
        else if ((q = p, rh_word(&q, "SQL")) && rh_word(&q, "SECURITY") && rh_word(&q, "INVOKER")) h->security = "INVOKER";
        else if ((q = p, rh_word(&q, "LANGUAGE")) && rh_word(&q, "SQL")) { }
        else if ((q = p, rh_word(&q, "COMMENT")) && (*q == '\'' || *q == '"')) {
            char c = *q++;
            size_t k = 0;
            for (; *q && !(*q == c && q[1] != c); q++) { if (*q == c || (*q == '\\' && q[1])) q++; if (k + 1 < sizeof(h->comment)) h->comment[k++] = *q; }
            h->comment[k] = '\0';
            if (*q == c) q++;
            while (isspace((unsigned char)*q)) q++;
        } else break;
        p = q;
    }
    h->body = (size_t)(p - s);
}

// tipo come lo scrive MySQL in DTD_IDENTIFIER ("DECIMAL(8, 2)" -> "decimal(8,2)", senza COLLATE / CHARACTER SET) e
// il tipo base (DATA_TYPE)
static void is_dtd(const char* t, size_t n, char* out, size_t on, char* base, size_t bn) {
    while (n && isspace((unsigned char)*t)) { t++; n--; }
    while (n && isspace((unsigned char)t[n - 1])) n--;
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < on; i++) {
        if (isspace((unsigned char)t[i]) && (k == 0 || out[k - 1] == ',' || out[k - 1] == '(' || out[k - 1] == ' ' ||
                                            (i + 1 < n && (t[i + 1] == ',' || t[i + 1] == ')' || t[i + 1] == '(')))) continue;
        out[k++] = (char)tolower((unsigned char)t[i]);
    }
    out[k] = '\0';
    static const char* const ATTR[] = { " collate", " charset", " character set" };
    for (size_t i = 0; i < sizeof(ATTR) / sizeof(ATTR[0]); i++) {   // solo il tipo: COLLATE / CHARACTER SET a parte
        char* c = strstr(out, ATTR[i]);
        if (c && (c[strlen(ATTR[i])] == ' ' || c[strlen(ATTR[i])] == '\0')) *c = '\0';
    }
    if (base) {
        size_t m = 0;
        while (out[m] && out[m] != '(' && out[m] != ' ' && m + 1 < bn) { base[m] = out[m]; m++; }
        base[m] = '\0';
    }
}

// PARAMETERS: i parametri dal testo della routine, "(IN n VARCHAR(40), ...) ...". Per una funzione la riga 0 è il
// tipo restituito (senza nome né modo), come in MySQL
static void is_param_row(ISB* b, const char* sch, const RoutineSchema* rt, int pos, const char* mode, const char* name,
                         const char* type, size_t tn) {
    char dtd[128], base[64];
    is_dtd(type, tn, dtd, sizeof(dtd), base, sizeof(base));
    bool text = strstr(base, "char") || strstr(base, "text") || !strcmp(base, "enum") || !strcmp(base, "set");
    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, rt->name); isb_i(b, pos);
    if (mode) isb_s(b, mode); else isb_null(b);
    if (name) isb_s(b, name); else isb_null(b);
    isb_s(b, base);
    if (text) { isb_s(b, "utf8mb4"); isb_s(b, "utf8mb4_bin"); } else { isb_null(b); isb_null(b); }
    isb_s(b, dtd); isb_s(b, rt->is_function ? "FUNCTION" : "PROCEDURE");
    isb_end(b);
}
static void is_routine_params(ISB* b, const char* sch, const RoutineSchema* rt) {
    if (rt->is_function) is_param_row(b, sch, rt, 0, NULL, NULL, rt->return_type, strlen(rt->return_type));
    const char* p = rt->body;
    while (isspace((unsigned char)*p)) p++;
    if (*p != '(') return;
    p++;
    for (int pos = 1; *p && b->ok; pos++) {
        while (isspace((unsigned char)*p)) p++;
        if (*p == ')' || !*p) break;
        const char* mode = NULL;
        static const char* const M[] = { "INOUT", "IN", "OUT" };
        for (int m = 0; m < 3 && !rt->is_function; m++) {
            size_t ml = strlen(M[m]);
            if (!strncasecmp(p, M[m], ml) && isspace((unsigned char)p[ml])) { mode = M[m]; p += ml; break; }
        }
        while (isspace((unsigned char)*p)) p++;
        char name[SV_MAX_NAME_LEN];
        size_t k = 0;
        if (*p == '`') {                                   // `nome con spazi` (`` = un backtick)
            for (p++; *p && !(*p == '`' && p[1] != '`'); p++) { if (*p == '`') p++; if (k + 1 < sizeof(name)) name[k++] = *p; }
            if (*p == '`') p++;
        } else while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')') { if (k + 1 < sizeof(name)) name[k++] = *p; p++; }
        name[k] = '\0';
        const char* ty = p;
        int depth = 0;
        for (; *p && (depth || (*p != ',' && *p != ')')); p++) {
            if (*p == '(') depth++;
            else if (*p == ')') depth--;
            else if (*p == '\'' || *p == '"') { char q = *p; for (p++; *p && *p != q; p++) if (*p == '\\' && p[1]) p++; if (!*p) break; }
        }
        is_param_row(b, sch, rt, pos, mode, name, ty, (size_t)(p - ty));
        if (*p == ',') p++;
    }
}

static void is_object_rows(ExecCtx* x, ISB* b, int ti, Database* db, const char* sch) {
    char buf[128];
    if (ti == 1)                                                 // TABLES: anche le viste
        for (int v = 0; v < db->num_views && b->ok; v++) {
            if (!priv_any(x, sch, db->views[v].name)) continue;
            isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, db->views[v].name); isb_s(b, "VIEW");
            isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b);
            isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b);
            isb_s(b, "VIEW"); isb_end(b);
        }
    if (ti == 2)                                                 // COLUMNS: anche quelle delle viste
        for (int v = 0; v < db->num_views && b->ok; v++) {
            if (!priv_any(x, sch, db->views[v].name)) continue;
            is_view_column_rows(x, b, db, &db->views[v], sch);
        }
    if (ti == 8)                                                 // VIEWS
        for (int v = 0; v < db->num_views && b->ok; v++) {
            if (!priv_any(x, sch, db->views[v].name)) continue;
            isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, db->views[v].name); isb_s(b, db->views[v].definition);
            isb_s(b, "NONE"); isb_s(b, "NO"); isb_s(b, "root@localhost"); isb_s(b, "DEFINER"); isb_s(b, "utf8mb4");
            isb_s(b, "utf8mb4_general_ci"); isb_end(b);
        }
    if (ti == 9)                                                 // TRIGGERS
        for (int g = 0; g < db->num_triggers && b->ok; g++) {
            const TriggerSchema* tg = &db->triggers[g];
            if (!priv_any(x, sch, tg->table_name)) continue;
            isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tg->name); isb_s(b, tg->event); isb_s(b, "def");
            // ACTION_STATEMENT come in MySQL: solo l'istruzione (il catalogo tiene anche "FOR EACH ROW" davanti)
            const char* act = tg->body;
            while (*act == ' ' || *act == '\t' || *act == '\n' || *act == '\r') act++;
            if (!strncasecmp(act, "FOR", 3) && isspace((unsigned char)act[3])) {
                const char* q = act + 3;
                while (isspace((unsigned char)*q)) q++;
                if (!strncasecmp(q, "EACH", 4) && isspace((unsigned char)q[4])) {
                    q += 4;
                    while (isspace((unsigned char)*q)) q++;
                    if (!strncasecmp(q, "ROW", 3) && (isspace((unsigned char)q[3]) || !q[3])) { act = q + 3; while (isspace((unsigned char)*act)) act++; }
                }
            }
            isb_s(b, sch); isb_s(b, tg->table_name); isb_i(b, g + 1); isb_null(b); isb_s(b, act); isb_s(b, "ROW");
            isb_s(b, tg->before ? "BEFORE" : "AFTER"); isb_null(b); isb_s(b, ""); isb_s(b, "root@localhost"); isb_end(b);
        }
    if (!strcmp(IS_TABLES[ti].name, "EVENTS"))                           // P4.1
        for (int e = 0; e < db->num_events && b->ok; e++) {
            const EventSchema* ev = &db->events[e];
            char dfn[140];
            if (ev->definer[0]) snprintf(dfn, sizeof(dfn), "%.63s@%%", ev->definer); else snprintf(dfn, sizeof(dfn), "root@localhost");
            isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, ev->name); isb_s(b, dfn); isb_s(b, "SYSTEM");
            isb_s(b, "SQL"); isb_s(b, ev->body); isb_s(b, ev->unit[0] ? "RECURRING" : "ONE TIME");
            const int64_t T6[6] = { ev->unit[0] ? 0 : ev->execute_at, 0, 0, 0, ev->unit[0] ? ev->starts : 0, ev->ends };
            for (int k = 0; k < 6; k++) {
                if (k == 1) { if (ev->unit[0]) isb_s(b, ev->interval); else isb_null(b); continue; }
                if (k == 2) { if (ev->unit[0]) isb_s(b, ev->unit); else isb_null(b); continue; }
                if (k == 3) { isb_s(b, ""); continue; }                       // SQL_MODE (dopo INTERVAL_FIELD)
                if (!T6[k]) { isb_null(b); continue; }
                time_t t = (time_t)T6[k];
                struct tm tm = {0};
#ifdef _WIN32
                localtime_s(&tm, &t);
#else
                localtime_r(&t, &tm);
#endif
                strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
                isb_s(b, buf);
            }
            isb_s(b, ev->status == 1 ? "ENABLED" : ev->status == 2 ? "SLAVESIDE_DISABLED" : "DISABLED");
            isb_s(b, ev->preserve ? "PRESERVE" : "NOT PRESERVE");
            const int64_t T3[3] = { ev->created, ev->altered, ev->last_executed };
            for (int k = 0; k < 3; k++) {
                if (!T3[k]) { isb_null(b); continue; }
                time_t t = (time_t)T3[k];
                struct tm tm = {0};
#ifdef _WIN32
                localtime_s(&tm, &t);
#else
                localtime_r(&t, &tm);
#endif
                strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
                isb_s(b, buf);
            }
            isb_s(b, ev->comment); isb_i(b, 1); isb_s(b, "utf8mb4"); isb_s(b, "utf8mb4_general_ci"); isb_s(b, "utf8mb4_general_ci");
            isb_end(b);
        }
    if (ti == 10)                                                // ROUTINES
        for (int r = 0; r < db->num_routines && b->ok; r++) {
            const RoutineSchema* rt = &db->routines[r];
            isb_row(b); isb_s(b, rt->name); isb_s(b, "def"); isb_s(b, sch); isb_s(b, rt->name);
            isb_s(b, rt->is_function ? "FUNCTION" : "PROCEDURE"); isb_s(b, rt->is_function ? rt->return_type : "");
            char dtd[128];
            if (rt->is_function) { is_dtd(rt->return_type, strlen(rt->return_type), dtd, sizeof(dtd), NULL, 0); isb_s(b, dtd); }
            else isb_null(b);
            RoutineHead h;
            routine_head(rt, &h);
            isb_s(b, "SQL"); isb_s(b, rt->body + h.body); isb_s(b, "SQL"); isb_s(b, h.det ? "YES" : "NO"); isb_s(b, h.access);
            isb_s(b, h.security); isb_null(b); isb_null(b); isb_s(b, ""); isb_s(b, h.comment); isb_s(b, "root@localhost");
            isb_s(b, rt->body); isb_end(b);
        }
}

static void is_db_rows(ExecCtx* x, ISB* b, int ti, Database* db) {
    do {   // un continue del ciclo dei database esce di qui
        if (!is_see(db)) continue;
        const char* sch = db->name;
        if (ti == 0) {                                               // SCHEMATA
            isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, "utf8mb4"); isb_s(b, "utf8mb4_general_ci"); isb_null(b); isb_s(b, "NO"); isb_end(b);
            continue;
        }
        for (int t = 0; t < db->num_tables && b->ok; t++) {
            TableSchema* tb = db->tables[t];
            if (!priv_any(x, sch, tb->name)) continue;              // solo le tabelle su cui l'utente ha permessi
            is_table_rows(x, b, ti, db, sch, tb);
        }
        is_object_rows(x, b, ti, db, sch);
        for (int r = 0; ti == 17 && r < db->num_routines && b->ok; r++) is_routine_params(b, sch, &db->routines[r]);
    } while (0);
}

// righe che non vengono dai database: motori, set di caratteri, collazioni, sequenze, variabili, stato, parole chiave
static void is_fixed_rows(ExecCtx* x, ISB* b, int ti) {
    Catalog* cat = x->catalog;
    if (ti == 11) {
        isb_row(b); isb_s(b, "InnoDB"); isb_s(b, "DEFAULT"); isb_s(b, "SegVault storage engine (transactions, row data in pages, WAL)");
        isb_s(b, "YES"); isb_s(b, "NO"); isb_s(b, "YES"); isb_end(b);
    }
    if (ti == 12) {
        static const char* const CS[][3] = { { "utf8mb4", "utf8mb4_general_ci", "UTF-8 Unicode" }, { "utf8mb3", "utf8mb3_general_ci", "UTF-8 Unicode" },
                                             { "latin1", "latin1_swedish_ci", "cp1252 West European" }, { "ascii", "ascii_general_ci", "US ASCII" },
                                             { "binary", "binary", "Binary pseudo charset" } };
        static const int ML[] = { 4, 3, 1, 1, 1 };
        for (int i = 0; i < 5; i++) { isb_row(b); isb_s(b, CS[i][0]); isb_s(b, CS[i][1]); isb_s(b, CS[i][2]); isb_i(b, ML[i]); isb_end(b); }
    }
    if (ti == 13) {
        static const char* const CO[][2] = { { "utf8mb4_general_ci", "utf8mb4" }, { "utf8mb4_unicode_ci", "utf8mb4" }, { "utf8mb4_unicode_520_ci", "utf8mb4" },
                                             { "utf8mb4_0900_ai_ci", "utf8mb4" }, { "utf8mb4_bin", "utf8mb4" }, { "utf8mb3_general_ci", "utf8mb3" },
                                             { "latin1_swedish_ci", "latin1" }, { "ascii_general_ci", "ascii" }, { "binary", "binary" } };
        static const int ID[] = { 45, 224, 246, 255, 46, 33, 8, 11, 63 };
        for (int i = 0; i < 9; i++) {
            isb_row(b); isb_s(b, CO[i][0]); isb_s(b, CO[i][1]); isb_i(b, ID[i]);
            isb_s(b, (i == 0 || i == 5 || i == 6 || i == 7 || i == 8) ? "Yes" : ""); isb_s(b, "Yes"); isb_i(b, 1); isb_s(b, "PAD SPACE"); isb_end(b);
        }
    }
    if (!strcmp(IS_TABLES[ti].name, "SEQUENCES"))
        for (int i = 0; i < g_nseq && b->ok; i++) {
            const Seq* q = &g_seq[i];
            if (g_see_db && !g_see_db(q->db)) continue;
            isb_row(b); isb_s(b, "def"); isb_s(b, q->db); isb_s(b, q->name); isb_s(b, "bigint"); isb_i(b, q->start);
            isb_i(b, q->minv); isb_i(b, q->maxv); isb_i(b, q->inc); isb_s(b, q->cycle ? "YES" : "NO");
            if (q->called) isb_i(b, q->value); else isb_null(b);
            isb_end(b);
        }
    if (!strcmp(IS_TABLES[ti].name, "SESSION_VARIABLES") || !strcmp(IS_TABLES[ti].name, "GLOBAL_VARIABLES"))
        for (int i = 0; SYSVARS[i][0] && b->ok; i++) {
            const char* v = SYSVARS[i][1];
            if (!strcmp(SYSVARS[i][0], "transaction_isolation") || !strcmp(SYSVARS[i][0], "tx_isolation"))
                v = db_isolation(!strcmp(IS_TABLES[ti].name, "GLOBAL_VARIABLES"));
            else if (!strcmp(SYSVARS[i][0], "sql_mode")) v = sql_mode_value();
            else if (!strcmp(SYSVARS[i][0], "server_uuid")) v = db_server_uuid();
            else if (!strcmp(SYSVARS[i][0], "log_bin")) v = db_log_bin_on() ? "1" : "0";
            else if (!strcmp(SYSVARS[i][0], "warning_count")) { static _Thread_local char w[24]; snprintf(w, sizeof w, "%d", executor_warning_count()); v = w; }
            isb_row(b); isb_s(b, SYSVARS[i][0]); isb_s(b, v); isb_end(b);
        }
    if (ti == 0) {                                               // SCHEMATA: anche information_schema stesso (P4.5)
        isb_row(b); isb_s(b, "def"); isb_s(b, "information_schema"); isb_s(b, "utf8mb3"); isb_s(b, "utf8mb3_general_ci");
        isb_null(b); isb_s(b, "NO"); isb_end(b);
        for (int id = 2; id <= 4; id++) {                         // performance_schema, sys, mysql (B4)
            const char* nm = catalog_sys_schema_name(id);
            if (catalog_get_db(x->catalog, nm) || (id != 2 && g_see_db && !g_see_db(nm))) continue;
            isb_row(b); isb_s(b, "def"); isb_s(b, nm); isb_s(b, "utf8mb4"); isb_s(b, "utf8mb4_0900_ai_ci"); isb_null(b); isb_s(b, "NO"); isb_end(b);
        }
    }
    if (ti == 1 || ti == 2)                                      // TABLES / COLUMNS di information_schema (P4.5)
        for (size_t i = 0; i < sizeof(IS_TABLES) / sizeof(IS_TABLES[0]) && b->ok; i++) {
            if (ti == 1) {
                isb_row(b); isb_s(b, "def"); isb_s(b, "information_schema"); isb_s(b, IS_TABLES[i].name); isb_s(b, "SYSTEM VIEW");
                isb_null(b); isb_i(b, 10); isb_null(b); isb_i(b, 0); isb_i(b, 0); isb_i(b, 0); isb_i(b, 0); isb_i(b, 0);
                isb_i(b, 0); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_null(b); isb_s(b, "");
                isb_s(b, ""); isb_end(b);
                continue;
            }
            int ord = 0;
            for (const char* p = IS_TABLES[i].spec; *p && b->ok;) {
                const char* colon = strchr(p, ':');
                if (!colon) break;
                char cn[64];
                snprintf(cn, sizeof(cn), "%.*s", (int)(colon - p), p);
                bool num = colon[1] == 'i';
                isb_row(b); isb_s(b, "def"); isb_s(b, "information_schema"); isb_s(b, IS_TABLES[i].name); isb_s(b, cn); isb_i(b, ++ord);
                isb_null(b); isb_s(b, "YES"); isb_s(b, num ? "bigint" : "varchar");
                if (num) { isb_null(b); isb_null(b); isb_i(b, 19); isb_i(b, 0); }
                else { isb_i(b, 256); isb_i(b, 1024); isb_null(b); isb_null(b); }
                isb_null(b);
                if (num) { isb_null(b); isb_null(b); } else { isb_s(b, "utf8mb3"); isb_s(b, "utf8mb3_general_ci"); }
                isb_s(b, num ? "bigint" : "varchar(256)"); isb_s(b, ""); isb_s(b, ""); isb_s(b, "select"); isb_s(b, ""); isb_s(b, "");
                isb_null(b); isb_end(b);
                const char* comma = strchr(colon, ',');
                if (!comma) break;
                p = comma + 1;
            }
        }
    if (!strcmp(IS_TABLES[ti].name, "GLOBAL_STATUS") || !strcmp(IS_TABLES[ti].name, "SESSION_STATUS")) {   // contatori del motore (P4.5)
        BufferStats st;
        bp_stats(x->bp, &st);
        unsigned long long waits = 0, deadlocks = 0;
        lk_stats(&waits, &deadlocks);
        int ntab = 0;
        for (int d = 0; d < cat->num_databases; d++) ntab += cat->databases[d].num_tables;
        char v[15][32];
        snprintf(v[0], 32, "%llu", (unsigned long long)st.requests);
        snprintf(v[1], 32, "%llu", (unsigned long long)st.misses);
        snprintf(v[2], 32, "%d", x->bp->capacity);
        snprintf(v[3], 32, "%d", x->bp->num_used);
        snprintf(v[4], 32, "%d", x->bp->capacity - x->bp->num_used);
        snprintf(v[5], 32, "%llu", (unsigned long long)st.dirty_writes);
        snprintf(v[6], 32, "%lld", x->wal ? (long long)wal_bytes(x->wal) : 0LL);
        snprintf(v[7], 32, "%llu", waits);
        snprintf(v[8], 32, "%llu", deadlocks);
        snprintf(v[9], 32, "%d", ntab);
        snprintf(v[10], 32, "%llu", x->wal ? (unsigned long long)x->wal->checkpoints : 0ULL);
        snprintf(v[11], 32, "%llu", (unsigned long long)st.evictions);
        snprintf(v[12], 32, "%d", SV_PAGE_SIZE);
        snprintf(v[13], 32, "%llu", x->wal ? (unsigned long long)x->wal->sequence : 0ULL);
        snprintf(v[14], 32, "%llu", (unsigned long long)st.new_pages);
        const char* const N[15] = { "Innodb_buffer_pool_read_requests", "Innodb_buffer_pool_reads", "Innodb_buffer_pool_pages_total",
                                    "Innodb_buffer_pool_pages_data", "Innodb_buffer_pool_pages_free", "Innodb_buffer_pool_pages_flushed",
                                    "Innodb_os_log_written", "Innodb_row_lock_waits", "Innodb_deadlocks", "Open_tables",
                                    "Innodb_checkpoints", "Innodb_buffer_pool_wait_free", "Innodb_page_size", "Innodb_log_writes",
                                    "Innodb_pages_created" };
        for (int i = 0; i < 15 && b->ok; i++) { isb_row(b); isb_s(b, N[i]); isb_s(b, v[i]); isb_end(b); }
    }
    if (!strcmp(IS_TABLES[ti].name, "KEYWORDS"))
        for (int i = 0; lexer_keyword_at(i) && b->ok; i++) { isb_row(b); isb_s(b, lexer_keyword_at(i)); isb_i(b, 1); isb_end(b); }
    if (!strcmp(IS_TABLES[ti].name, "COLLATION_CHARACTER_SET_APPLICABILITY")) {
        static const char* const CA[][2] = { { "utf8mb4_general_ci", "utf8mb4" }, { "utf8mb4_unicode_ci", "utf8mb4" }, { "utf8mb4_unicode_520_ci", "utf8mb4" },
                                             { "utf8mb4_0900_ai_ci", "utf8mb4" }, { "utf8mb4_bin", "utf8mb4" }, { "utf8mb3_general_ci", "utf8mb3" },
                                             { "latin1_swedish_ci", "latin1" }, { "ascii_general_ci", "ascii" }, { "binary", "binary" } };
        for (int i = 0; i < 9 && b->ok; i++) { isb_row(b); isb_s(b, CA[i][0]); isb_s(b, CA[i][1]); isb_end(b); }
    }
}

// USER_PRIVILEGES / SCHEMA_PRIVILEGES / TABLE_PRIVILEGES
static void is_priv_rows(ExecCtx* x, ISB* b, int ti) {
    // permessi (P4.5): GRANT su *.* -> USER_PRIVILEGES, su db.* -> SCHEMA_PRIVILEGES, su db.tabella -> TABLE_PRIVILEGES.
    // Un utente vede i suoi, un amministratore (e la GUI, senza utente) tutti; root senza utenti ha tutto
    int pk = !strcmp(IS_TABLES[ti].name, "USER_PRIVILEGES") ? 1 : !strcmp(IS_TABLES[ti].name, "SCHEMA_PRIVILEGES") ? 2 : !strcmp(IS_TABLES[ti].name, "TABLE_PRIVILEGES") ? 3 : 0;
    if (pk) {
        bool all = !x->user || !x->user[0] || auth_is_admin(x->user);
        if (pk == 1 && (!x->user || !x->user[0]))
            for (int k = 0; k < AUTH_NPRIVS && b->ok; k++) {
                isb_row(b); isb_s(b, "'root'@'localhost'"); isb_s(b, "def"); isb_s(b, auth_priv_name(1u << k)); isb_s(b, "YES"); isb_end(b);
            }
        for (int u = 0; u < auth_user_count() && b->ok; u++) {
            const char* un = auth_user_name(u);
            if (!un || (!all && strcasecmp(un, x->user))) continue;
            char grantee[160];
            snprintf(grantee, sizeof(grantee), "'%s'@'%%'", un);
            const char* gr = auth_is_admin(un) ? "YES" : "NO";
            int ng = auth_grant_count(un);
            for (int g = 0; g < ng && b->ok; g++) {
                char gdb[SV_MAX_NAME_LEN], gtb[SV_MAX_NAME_LEN];
                unsigned pv = 0;
                if (!auth_grant_at(un, g, gdb, gtb, &pv)) continue;
                int kind = !strcmp(gdb, "*") ? 1 : !strcmp(gtb, "*") ? 2 : 3;
                if (kind != pk) continue;
                for (int k = 0; k < AUTH_NPRIVS && b->ok; k++) {
                    if (!(pv & (1u << k))) continue;
                    isb_row(b); isb_s(b, grantee); isb_s(b, "def");
                    if (pk >= 2) isb_s(b, gdb);
                    if (pk == 3) isb_s(b, gtb);
                    isb_s(b, auth_priv_name(1u << k)); isb_s(b, gr); isb_end(b);
                }
            }
        }
    }
}

const char* infoschema_table_name(int i) {
    return i >= 0 && (size_t)i < sizeof(IS_TABLES) / sizeof(IS_TABLES[0]) ? IS_TABLES[i].name : NULL;
}

bool infoschema_open(ExecCtx* x, Source* s, const char* table, char* err, size_t errn) {
    Catalog* cat = x->catalog;
    char up[SV_MAX_NAME_LEN];
    sv_strlcpy(up, sizeof(up), table);
    for (char* q = up; *q; q++) *q = (char)toupper((unsigned char)*q);
    int ti = -1;
    for (size_t i = 0; i < sizeof(IS_TABLES) / sizeof(IS_TABLES[0]); i++) if (!strcmp(up, IS_TABLES[i].name)) ti = (int)i;
    if (ti < 0) { snprintf(err, errn, "Unknown table '%.64s' in information_schema", table); return false; }
    TableSchema* ts = is_schema(IS_TABLES[ti].name, IS_TABLES[ti].spec);
    if (!ts) { snprintf(err, errn, "Out of memory"); return false; }
    s->is_view = true;
    s->own_ts = s->ts = ts;
    ISB b = { s, 0, NULL, 0, true };

    for (int d = 0; d < cat->num_databases && b.ok; d++) is_db_rows(x, &b, ti, &cat->databases[d]);
    is_fixed_rows(x, &b, ti);
    is_priv_rows(x, &b, ti);
    if (!b.ok) { snprintf(err, errn, "Out of memory while reading information_schema"); return false; }
    ts->num_rows = (uint64_t)s->n;
    s->loaded = true;
    return true;
}

// ═════════════════════════════════════════════════════════════════
//  performance_schema, sys, mysql (P4.5): le poche tabelle che client e strumenti leggono davvero
// ═════════════════════════════════════════════════════════════════

// colonne X_priv di mysql.user / mysql.db, nell'ordine dei bit di auth (PRIV_NAMES)
static const char* const PRIV_COLS[] = { "Select_priv", "Insert_priv", "Update_priv", "Delete_priv", "Create_priv", "Drop_priv",
                                         "Alter_priv", "Execute_priv", "Alter_routine_priv", "Create_routine_priv",
                                         "Create_view_priv", "Show_view_priv", "Trigger_priv", "Index_priv", "References_priv",
                                         "Event_priv", "Lock_tables_priv", "Create_tmp_table_priv" };
_Static_assert(sizeof(PRIV_COLS) / sizeof(PRIV_COLS[0]) == AUTH_NPRIVS, "una colonna per permesso");

static const char* const PS_TABLES[] = { "global_status", "session_status", "global_variables", "session_variables", NULL };
static const char* const SYS_TABLES[] = { "schema_unused_indexes", NULL };
static const char* const MYSQL_TABLES[] = { "user", "db", "tables_priv", NULL };

const char* sysschema_table_name(int sch, int i) {
    if (sch == 1) return infoschema_table_name(i);
    const char* const* t = sch == 2 ? PS_TABLES : sch == 3 ? SYS_TABLES : sch == 4 ? MYSQL_TABLES : NULL;
    for (int k = 0; t && t[k]; k++) if (k == i) return t[k];
    return NULL;
}

// una riga di mysql.user (gdb NULL) o mysql.db: Host, [Db,] User, i permessi, Grant_priv, [account_locked]
static void my_priv_row(ISB* b, const char* user, const char* gdb, unsigned pv, bool admin, bool user_tab, bool locked) {
    isb_row(b); isb_s(b, "%");
    if (!user_tab) isb_s(b, gdb);
    isb_s(b, user);
    for (int k = 0; k < AUTH_NPRIVS; k++) isb_s(b, admin || (pv & (1u << k)) ? "Y" : "N");
    isb_s(b, admin ? "Y" : "N");
    if (user_tab) isb_s(b, locked ? "Y" : "N");
    isb_end(b);
}

static void my_rows(ISB* b, int ti) {
    if (!auth_user_count() && ti == 0) my_priv_row(b, "root", NULL, 0, true, true, false);   // nessun utente: root ha tutto
    for (int u = 0; u < auth_user_count() && b->ok; u++) {
        const char* un = auth_user_name(u);
        if (!un) continue;
        bool admin = auth_is_admin(un);
        unsigned global = 0;
        int ng = auth_grant_count(un);
        for (int g = 0; g < ng && b->ok; g++) {
            char gdb[SV_MAX_NAME_LEN], gtb[SV_MAX_NAME_LEN];
            unsigned pv = 0;
            if (!auth_grant_at(un, g, gdb, gtb, &pv)) continue;
            if (!strcmp(gdb, "*")) global |= pv;
            else if (ti == 1 && !strcmp(gtb, "*")) my_priv_row(b, un, gdb, pv, false, false, false);
            else if (ti == 2 && strcmp(gtb, "*")) {
                char set[400] = "";
                for (int k = 0; k < AUTH_NPRIVS; k++) {
                    if (!(pv & (1u << k))) continue;
                    const char* n = auth_priv_name(1u << k);         // "ALTER ROUTINE" -> "Alter routine", come il SET di MySQL
                    size_t at = strlen(set);
                    snprintf(set + at, sizeof(set) - at, "%s%s", at ? "," : "", n);
                    for (char* q = set + at + (at ? 2 : 1); q < set + sizeof(set) && *q; q++) *q = (char)tolower((unsigned char)*q);
                }
                isb_row(b); isb_s(b, "%"); isb_s(b, gdb); isb_s(b, un); isb_s(b, gtb); isb_s(b, "root@localhost");
                isb_null(b); isb_s(b, set); isb_s(b, ""); isb_end(b);
            }
        }
        if (ti == 0) my_priv_row(b, un, NULL, global, admin, true, auth_is_role(un));
    }
}

bool sysschema_open(ExecCtx* x, Source* s, int sch, const char* table, char* err, size_t errn) {
    if (sch == 1) return infoschema_open(x, s, table, err, errn);
    const char* const* names = sch == 2 ? PS_TABLES : sch == 3 ? SYS_TABLES : MYSQL_TABLES;
    int ti = -1;
    for (int i = 0; names[i]; i++) if (!strcasecmp(names[i], table)) ti = i;
    const char* sn = catalog_sys_schema_name(sch);
    if (ti < 0 || !sn) { snprintf(err, errn, "Table '%s.%.64s' doesn't exist", sn ? sn : "?", table); return false; }
    if (sch == 2) {                                       // le stesse righe delle tabelle di information_schema
        char up[32];
        sv_strlcpy(up, sizeof(up), names[ti]);
        for (char* q = up; *q; q++) *q = (char)toupper((unsigned char)*q);
        return infoschema_open(x, s, up, err, errn);
    }
    // mysql.*: solo chi ha SELECT su mysql (in pratica gli amministratori), come MySQL; nessuna password, mai
    if (sch == 4 && !executor_priv_ok(x, "mysql", names[ti], AUTH_SELECT, err, errn)) return false;
    char spec[1200] = "object_schema:s,object_name:s,index_name:s";   // sys.schema_unused_indexes: sempre vuota
    if (sch == 4 && ti == 2) sv_strlcpy(spec, sizeof(spec), "Host:s,Db:s,User:s,Table_name:s,Grantor:s,Timestamp:s,Table_priv:s,Column_priv:s");
    else if (sch == 4) {
        sv_strlcpy(spec, sizeof(spec), ti == 0 ? "Host:s,User:s" : "Host:s,Db:s,User:s");
        for (int k = 0; k < AUTH_NPRIVS; k++) { size_t at = strlen(spec); snprintf(spec + at, sizeof(spec) - at, ",%s:s", PRIV_COLS[k]); }
        size_t at = strlen(spec);
        snprintf(spec + at, sizeof(spec) - at, "%s", ti == 0 ? ",Grant_priv:s,account_locked:s" : ",Grant_priv:s");
    }
    TableSchema* ts = is_schema(names[ti], spec);
    if (!ts) { snprintf(err, errn, "Out of memory"); return false; }
    s->is_view = true;
    s->own_ts = s->ts = ts;
    ISB b = { s, 0, NULL, 0, true };
    if (sch == 4) my_rows(&b, ti);
    if (!b.ok) { snprintf(err, errn, "Out of memory while reading %s", sn); return false; }
    ts->num_rows = (uint64_t)s->n;
    s->loaded = true;
    return true;
}
