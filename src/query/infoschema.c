// information_schema: tabelle virtuali costruite dal catalogo (come in MySQL), filtro dei database e permessi delle tabelle
// Separato da executor.c (CR-M6); tipi e funzioni condivisi in exec_int.h
#include "exec_int.h"

// apre una sorgente: nome definito con WITH, tabella, vista o tabella derivata
// ═════════════════════════════════════════════════════════════════
//  information_schema: tabelle virtuali costruite dal catalogo (come in MySQL)
// ═════════════════════════════════════════════════════════════════

_Thread_local bool g_infoschema;            // lo statement nomina information_schema.x
static _Thread_local bool (*g_see_db)(const char* db);   // permessi dell'utente (NULL = vede tutto)

void executor_set_infoschema(bool on) { g_infoschema = on; }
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
static const char* is_col_collation(const TableSchema* ts, const Column* col) {   // COLLATE della colonna, se c'è
    bool tci = strlen(ts->collation) > 3 && !strcmp(ts->collation + strlen(ts->collation) - 3, "_ci");
    if ((col->flags & COLF_CI) && !tci) return "utf8mb4_general_ci";
    if ((col->flags & COLF_BIN) && tci) return "utf8mb4_bin";
    return is_collation(ts);
}

bool executor_priv_ok(const ExecCtx* x, const char* db, const char* table, unsigned priv, char* err, size_t errn) {
    if (!x || !x->user || !x->user[0] || x->priv_off > 0) return true;
    if (auth_privs(x->user, db, table) & priv) return true;
    snprintf(err, errn, "Access denied for user '%.63s': %s on %.63s.%.63s", x->user, auth_priv_name(priv), db ? db : "", table);
    return false;
}

// qualche permesso sulla tabella (DESCRIBE, SHOW CREATE, information_schema la mostrano)
bool priv_any(const ExecCtx* x, const char* db, const char* table) {
    return !x || !x->user || !x->user[0] || x->priv_off > 0 || auth_privs(x->user, db, table) != 0;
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
    { "ROUTINES", "SPECIFIC_NAME:s,ROUTINE_CATALOG:s,ROUTINE_SCHEMA:s,ROUTINE_NAME:s,ROUTINE_TYPE:s,DATA_TYPE:s,ROUTINE_BODY:s,"
                  "ROUTINE_DEFINITION:s,IS_DETERMINISTIC:s,SQL_DATA_ACCESS:s,SECURITY_TYPE:s,CREATED:s,LAST_ALTERED:s,"
                  "SQL_MODE:s,ROUTINE_COMMENT:s,DEFINER:s" },
    { "ENGINES", "ENGINE:s,SUPPORT:s,COMMENT:s,TRANSACTIONS:s,XA:s,SAVEPOINTS:s" },
    { "CHARACTER_SETS", "CHARACTER_SET_NAME:s,DEFAULT_COLLATE_NAME:s,DESCRIPTION:s,MAXLEN:i" },
    { "COLLATIONS", "COLLATION_NAME:s,CHARACTER_SET_NAME:s,ID:i,IS_DEFAULT:s,IS_COMPILED:s,SORTLEN:i,PAD_ATTRIBUTE:s" },
    { "PROCESSLIST", "ID:i,USER:s,HOST:s,DB:s,COMMAND:s,TIME:i,STATE:s,INFO:s" },
    { "PLUGINS", "PLUGIN_NAME:s,PLUGIN_VERSION:s,PLUGIN_STATUS:s,PLUGIN_TYPE:s" },
    { "USER_PRIVILEGES", "GRANTEE:s,TABLE_CATALOG:s,PRIVILEGE_TYPE:s,IS_GRANTABLE:s" },
    { "PARAMETERS", "SPECIFIC_CATALOG:s,SPECIFIC_SCHEMA:s,SPECIFIC_NAME:s,ORDINAL_POSITION:i,PARAMETER_MODE:s,PARAMETER_NAME:s,DATA_TYPE:s" },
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
static void is_table_rows(ExecCtx* x, ISB* b, int ti, Database* db, const char* sch, TableSchema* tb) {
    Catalog* cat = x->catalog;
    char buf[128], buf2[64];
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
                for (int c = 0; c < tb->num_columns; c++) {
                    const Column* col = &tb->columns[c];
                    isb_row(b); isb_s(b, "def"); isb_s(b, sch); isb_s(b, tb->name); isb_s(b, col->name); isb_i(b, c + 1);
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
                    if (is_text_col(col)) { isb_s(b, "utf8mb4"); isb_s(b, is_col_collation(tb, col)); } else { isb_null(b); isb_null(b); }
                    is_coltype(col, buf, sizeof(buf)); isb_s(b, buf);
                    isb_s(b, is_colkey(tb, c));
                    bool gen = (col->flags & COLF_GENERATED) != 0;
                    snprintf(buf, sizeof(buf), "%s%s%s%s", col->auto_increment ? "auto_increment" : "",
                             default_is_now(col->default_val) ? "DEFAULT_GENERATED" : "",
                             (col->flags & COLF_ON_UPDATE_NOW) ? (default_is_now(col->default_val) ? " on update CURRENT_TIMESTAMP" : "on update CURRENT_TIMESTAMP") : "",
                             gen ? "STORED GENERATED" : "");
                    isb_s(b, buf);
                    isb_s(b, "select,insert,update,references"); isb_s(b, gen ? "" : col->comment); isb_s(b, gen ? col->comment : ""); isb_null(b);
                    isb_end(b);
                }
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
                        isb_s(b, ci >= 0 && tb->columns[ci].nullable ? "YES" : ""); isb_s(b, ix->fulltext ? "FULLTEXT" : "BTREE");
                        isb_s(b, ""); isb_s(b, ""); isb_s(b, "YES"); isb_null(b);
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
                struct tm tm;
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
                struct tm tm;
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
            isb_s(b, "SQL"); isb_s(b, rt->body); isb_s(b, "NO"); isb_s(b, "CONTAINS SQL"); isb_s(b, "DEFINER");
            isb_null(b); isb_null(b); isb_s(b, ""); isb_s(b, ""); isb_s(b, "root@localhost"); isb_end(b);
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
            isb_row(b); isb_s(b, SYSVARS[i][0]); isb_s(b, v); isb_end(b);
        }
    if (ti == 0) {                                               // SCHEMATA: anche information_schema stesso (P4.5)
        isb_row(b); isb_s(b, "def"); isb_s(b, "information_schema"); isb_s(b, "utf8mb3"); isb_s(b, "utf8mb3_general_ci");
        isb_null(b); isb_s(b, "NO"); isb_end(b);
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
            for (int k = 0; k < 7 && b->ok; k++) {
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
                char gdb[64], gtb[64];
                unsigned pv = 0;
                if (!auth_grant_at(un, g, gdb, gtb, &pv)) continue;
                int kind = !strcmp(gdb, "*") ? 1 : !strcmp(gtb, "*") ? 2 : 3;
                if (kind != pk) continue;
                for (int k = 0; k < 7 && b->ok; k++) {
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
