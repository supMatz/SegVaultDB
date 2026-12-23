#include "common.h"
#include "sv_alloc.h"
#include "sv_strbuf.h"
#include "executor.h"
#include "u8case.h"
#include "../platform_lock.h"
#include "../table/overflow.h"
#include "../table/binesc.h"
#include "sqljson.h"
#include "regex.h"
#include "stats.h"
#include "decimal.h"
#include "../bridge/auth.h"
#include "../bridge/locks.h"
#include "platform_compat.h"
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <stdatomic.h>
#include <math.h>
#include <stdint.h>
int new_root_page(ExecCtx* ctx, uint32_t* pid);     // radice nuova registrata nel log (P1.11)
#include <strings.h>
#include <limits.h>
#include <errno.h>
#include "exec_int.h"

QueryResult* result_error_msg(const char* msg) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    r->success = false;
    sv_strlcpy(r->error, sizeof(r->error), msg);
    return r;
}

QueryResult* result_ok_msg(int affected) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    r->success = true;
    r->rows_affected = affected;
    return r;
}


bool known_type(const char* t) {
    static const char* const T[] = { "INT", "INTEGER", "SMALLINT", "TINYINT", "BIGINT", "FLOAT", "DOUBLE", "REAL",
        "NUMERIC", "DECIMAL", "TIMESTAMP", "VARCHAR", "CHAR", "TEXT", "BOOL", "BOOLEAN", "DATE", "DATETIME", "BLOB" };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) if (!strcasecmp(t, T[i])) return true;
    return false;
}

DataType parse_type(const char* type_name) {
    if (strcasecmp(type_name, "INT") == 0 || strcasecmp(type_name, "INTEGER") == 0 ||
        strcasecmp(type_name, "SMALLINT") == 0 || strcasecmp(type_name, "TINYINT") == 0) return SV_TYPE_INT;
    if (strcasecmp(type_name, "BIGINT") == 0) return SV_TYPE_BIGINT;
    if (strcasecmp(type_name, "FLOAT") == 0 || strcasecmp(type_name, "DOUBLE") == 0 ||
        strcasecmp(type_name, "REAL") == 0) return SV_TYPE_FLOAT;
    if (strcasecmp(type_name, "NUMERIC") == 0) return SV_TYPE_DECIMAL;
    if (strcasecmp(type_name, "TIMESTAMP") == 0) return SV_TYPE_DATETIME;
    if (strcasecmp(type_name, "VARCHAR") == 0) return SV_TYPE_VARCHAR;
    if (strcasecmp(type_name, "CHAR") == 0) return SV_TYPE_CHAR;
    if (strcasecmp(type_name, "TEXT") == 0) return SV_TYPE_TEXT;
    if (strcasecmp(type_name, "BOOL") == 0 || strcasecmp(type_name, "BOOLEAN") == 0) return SV_TYPE_BOOL;
    if (strcasecmp(type_name, "DATE") == 0) return SV_TYPE_DATE;
    if (strcasecmp(type_name, "DATETIME") == 0) return SV_TYPE_DATETIME;
    if (strcasecmp(type_name, "BLOB") == 0) return SV_TYPE_BLOB;
    if (strcasecmp(type_name, "DECIMAL") == 0) return SV_TYPE_DECIMAL;
    return SV_TYPE_VARCHAR;
}

// LIKE con % (qualsiasi sequenza) e _ (un carattere), senza distinzione maiuscole/minuscole;
// esc (0 = nessuno): il carattere che lo segue nel pattern vale per sé (ESCAPE '!': '100!%').
// Iterativo: a un errore si torna solo all'ultimo % (basta: % prende qualunque sequenza), tempo O(|s|·|p|).
// Prima una ricorsione per ogni %: '%a%a%a…%b' su 40 'a' non finiva mai, 50 000 % facevano traboccare lo stack
bool like_match_cs(const char* s, const char* p, char esc, bool cs) {
    const char *star_p = NULL, *star_s = NULL;
    for (;;) {
        if (*p == '%') {
            while (*p == '%') p++;
            if (!*p) return true;
            star_p = p;
            star_s = s;
            continue;
        }
        if (!*s) break;
        bool lit = esc && *p == esc && p[1];
        const char* pc = lit ? p + 1 : p;
        if (*p && !lit && *p == '_') { s += u8_char_len(s); p++; continue; }   // un carattere, non un byte
        int np, ns;
        uint32_t cp = u8_get(pc, &np), cs_ = u8_get(s, &ns);
        if (*p && (cs ? cp == cs_ : u8_ci_cp(cp) == u8_ci_cp(cs_))) {   // 'À' = 'a' come le collation _ci; cs: BINARY / _bin
            s += ns;
            p = pc + np;
            continue;
        }
        if (!star_p) return false;
        p = star_p;
        star_s += u8_char_len(star_s);
        s = star_s;
    }
    while (*p == '%') p++;
    return !*p;
}

bool like_match_esc(const char* s, const char* p, char esc) { return like_match_cs(s, p, esc, false); }
// LIKE: come MySQL e PostgreSQL, \\ protegge % e _ (like_match_cs con esc = '\\')

QueryResult* unknown_column_error(const char* col, const char* clause) {
    char msg[200];
    snprintf(msg, sizeof(msg), "Unknown column '%.64s' in %s", col, clause);
    return result_error_msg(msg);
}

// nome non ammesso per un oggetto nuovo (sv_name_ok); il nome non viene ripetuto (può avere caratteri di controllo)
QueryResult* bad_name_error(const char* what) {
    char msg[200];
    snprintf(msg, sizeof(msg), "Invalid %s name: it cannot be empty or contain a backtick (`) or a control character", what);
    return result_error_msg(msg);
}

// ---- Executors ----
static QueryResult* exec_create_db(ExecCtx* ctx, ASTNode* n) {
    if (!sv_name_ok(n->create_db.db_name)) return bad_name_error("database");
    if (catalog_add_db(ctx->catalog, n->create_db.db_name) != SV_OK)
        return result_error_msg("Failed to create database (may already exist)");
    return result_ok_msg(0);
}

void executor_drop_db_sequences(const char* db);
static QueryResult* exec_drop_db(ExecCtx* ctx, ASTNode* n) {
    executor_invalidate_indexes();
    if (catalog_drop_db(ctx->catalog, n->drop_db.db_name) != SV_OK)
        return result_error_msg("Database not found");
    executor_drop_db_sequences(n->drop_db.db_name);
    return result_ok_msg(0);
}

const char* add_constraint(ExecCtx* ctx, Database* db, TableSchema* ts, ConstraintDef* d, char* msg, size_t mn);

// DEFAULT CURRENT_TIMESTAMP / NOW() / LOCALTIMESTAMP / CURRENT_DATE: valore calcolato a ogni INSERT
bool is_default_expr(const ASTExpr* e) { return e && e->type == EXPR_FUNC && !strcmp(e->func, "__DEFAULT"); }

bool default_is_now(const char* d) {
    return !strcasecmp(d, "CURRENT_TIMESTAMP") || !strcasecmp(d, "NOW") || !strcasecmp(d, "LOCALTIMESTAMP") ||
           !strcasecmp(d, "LOCALTIME") || !strcasecmp(d, "CURRENT_DATE") || !strcasecmp(d, "CURDATE") ||
           !strcasecmp(d, "UTC_TIMESTAMP");
}

// ora attuale come testo per una colonna DATE / DATETIME (UTC_TIMESTAMP: in UTC)
void col_now_text(const char* fn, DataType t, char* out, size_t n) {
    time_t now = time(NULL);
    struct tm tmv = {0};
#ifdef _WIN32
    if (fn && !strcasecmp(fn, "UTC_TIMESTAMP")) gmtime_s(&tmv, &now); else localtime_s(&tmv, &now);
#else
    if (fn && !strcasecmp(fn, "UTC_TIMESTAMP")) gmtime_r(&now, &tmv); else localtime_r(&now, &tmv);
#endif
    strftime(out, n, t == SV_TYPE_DATE ? "%Y-%m-%d" : "%Y-%m-%d %H:%M:%S", &tmv);
}

// numero decimale arrotondato a scale cifre (metà lontano da zero, come MySQL), senza passare dal double
bool decimal_round(const char* in, int scale, char* out, size_t n) {
    // (scala dalla definizione della colonna: DECIMAL(10, 200) riempiva fp[80] oltre la fine; MySQL arriva a 30)
    if (scale < 0 || scale > 60) return false;
    while (isspace((unsigned char)*in)) in++;
    bool neg = *in == '-';
    if (*in == '-' || *in == '+') in++;
    char ip[80], fp[80];
    size_t il = 0, fl = 0;
    while (isdigit((unsigned char)*in) && il < sizeof(ip) - 2) ip[il++] = *in++;
    if (*in == '.') { in++; while (isdigit((unsigned char)*in) && fl < sizeof(fp) - 2) fp[fl++] = *in++; }
    while (isspace((unsigned char)*in)) in++;
    if (*in || (il == 0 && fl == 0)) return false;                 // esponenti e altro: lasciati come sono
    if (il == 0) ip[il++] = '0';
    while (fl < (size_t)scale) fp[fl++] = '0';
    bool up = fl > (size_t)scale && fp[scale] >= '5';
    char digits[170];
    size_t dl = 0;
    for (size_t i = 0; i < il; i++) digits[dl++] = ip[i];
    for (int i = 0; i < scale; i++) digits[dl++] = fp[i];
    for (size_t i = dl; up && i-- > 0; ) {                         // riporto
        if (digits[i] == '9') { digits[i] = '0'; if (i == 0) { memmove(digits + 1, digits, dl++); digits[0] = '1'; il++; up = false; } }
        else { digits[i]++; up = false; }
    }
    size_t lead = 0;                                               // zeri iniziali inutili
    while (lead + 1 < dl - (size_t)scale && digits[lead] == '0') lead++;
    bool zero = true;
    for (size_t i = lead; i < dl; i++) if (digits[i] != '0') zero = false;
    size_t o = 0;
    if (neg && !zero && o + 1 < n) out[o++] = '-';
    for (size_t i = lead; i < dl - (size_t)scale && o + 1 < n; i++) out[o++] = digits[i];
    if (scale > 0 && o + 1 < n) out[o++] = '.';
    for (size_t i = dl - (size_t)scale; i < dl && o + 1 < n; i++) out[o++] = digits[i];
    out[o] = '\0';
    return true;
}

// valore di una colonna da un testo, con le regole della colonna (DECIMAL(p, s): s decimali)
void column_set_from_text(Value* v, const Column* c, const char* text) {
    char buf[200];
    if (text && c->type == SV_TYPE_DECIMAL && c->decimal_prec > 0 && decimal_round(text, c->decimal_prec - 1, buf, sizeof(buf))) text = buf;
    value_set_from_text(v, c->type, text);
}
static const Constraint* referenced_by(Database* db, const TableSchema* ts, const TableSchema** child);

static QueryResult* exec_create_table_impl(ExecCtx* ctx, ASTNode* n);
const char* gen_compute(ExecCtx* ctx, TableSchema* ts, Tuple* t, char* msg, size_t mn);
bool has_generated(const TableSchema* ts);
static QueryResult* exec_create_table_as(ExecCtx* ctx, ASTNode* n);
static QueryResult* exec_create_table_like(ExecCtx* ctx, ASTNode* n);
QueryResult* exec_insert(ExecCtx* ctx, ASTNode* n);

// CREATE [TEMPORARY] TABLE: una tabella TEMPORARY creata in una routine sparisce alla fine della CALL
// più esterna (fuori dalle routine è una tabella normale, da eliminare con DROP)
static QueryResult* exec_create_index(ExecCtx* ctx, ASTNode* n);

// KEY con parti (espressione) in CREATE TABLE: passano da CREATE INDEX, che aggiunge le colonne nascoste.
// NULL se tutto bene, altrimenti l'errore (la tabella va tolta da chi chiama)
static QueryResult* create_func_keys(ExecCtx* ctx, ASTNode* n) {
    int auto_n = 0;
    for (int k = 0; k < n->create_table.num_keys; k++) {
        TableKeyDef* kd = &n->create_table.keys[k];
        bool func = false;
        for (int c = 0; c < kd->ncols; c++) func |= kd->cols[c][0] == FUNC_KEY_MARK;
        if (!func) continue;
        ASTNode ci;
        memset(&ci, 0, sizeof ci);
        ci.type = NODE_CREATE_INDEX;
        sv_strlcpy(ci.create_index.table_name, sizeof ci.create_index.table_name, n->create_table.table_name);
        if (kd->name[0]) sv_strlcpy(ci.create_index.index_name, sizeof ci.create_index.index_name, kd->name);
        else if (auto_n++) snprintf(ci.create_index.index_name, sizeof ci.create_index.index_name, "functional_index_%d", auto_n);
        else sv_strlcpy(ci.create_index.index_name, sizeof ci.create_index.index_name, "functional_index");
        ci.create_index.cols = kd->cols;
        ci.create_index.ncols = kd->ncols;
        ci.create_index.fulltext = kd->fulltext;
        ci.create_index.invisible = kd->invisible;
        QueryResult* r = exec_create_index(ctx, &ci);                 // shortcut: usa il db corrente, come tutto CREATE TABLE qui
        if (!r || !r->success) return r ? r : result_error_msg("Out of memory");
        db_result_free(r);
    }
    return NULL;
}

static QueryResult* exec_create_table(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    bool temp = n->create_table.temporary && ctx->routine;
    if (temp && rt_is_temp(db->name, n->create_table.table_name) && catalog_get_table(ctx->catalog, db->name, n->create_table.table_name)) {
        ASTNode* dn = sv_calloc(1, sizeof(ASTNode));
        if (!dn) return result_error_msg("Out of memory");
        dn->type = NODE_DROP_TABLE;
        sv_strlcpy(dn->drop_table.table_name, sizeof(dn->drop_table.table_name), n->create_table.table_name);
        db_result_free(exec_drop_table(ctx, dn));
        free(dn);
    }
    QueryResult* r = n->create_table.as_select ? exec_create_table_as(ctx, n)
                   : n->create_table.like_table[0] ? exec_create_table_like(ctx, n)
                   : exec_create_table_impl(ctx, n);
    if (temp && r && r->success) rt_temp_created(db->name, n->create_table.table_name);
    if (r && r->success && n->create_table.partitioned)
        executor_warning(1478, "Partitioning is ignored: table '%s' is stored unpartitioned", n->create_table.table_name);
    return r;
}

// CREATE TABLE t AS SELECT ...: colonne con i nomi e i tipi del risultato, poi le righe
static QueryResult* exec_create_table_as(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    char msg[300];
    if (catalog_get_table(ctx->catalog, db->name, n->create_table.table_name) || catalog_get_view(ctx->catalog, db->name, n->create_table.table_name)) {
        if (n->if_exists) return result_ok_msg(0);
        snprintf(msg, sizeof(msg), "Table or view '%.64s' already exists", n->create_table.table_name);
        return result_error_msg(msg);
    }
    ASTNode* q = n->create_table.as_select;
    QueryResult* r = run_select(ctx, q, 0, false);
    if (!r || !r->success) return r ? r : result_error_msg("Out of memory");
    ASTNode* cn = sv_calloc(1, sizeof(ASTNode));
    if (!cn) { db_result_free(r); return result_error_msg("Out of memory"); }
    cn->type = NODE_CREATE_TABLE;
    sv_strlcpy(cn->create_table.table_name, sizeof(cn->create_table.table_name), n->create_table.table_name);
    for (int i = 0; i < r->num_cols && i < SV_MAX_COLUMNS; i++) {
        ColumnDef* d = ast_create_new_col(cn);
        if (!d) break;
        cn->create_table.num_columns++;
        const char* nm = r->col_names[i] ? r->col_names[i] : "";
        const char* dot = strrchr(nm, '.');                      // "t.col" -> "col"
        sv_strlcpy(d->name, sizeof(d->name), dot && dot[1] ? dot + 1 : nm[0] ? nm : "col");
        const char* ty = r->col_types && r->col_types[i] && r->col_types[i][0] ? r->col_types[i] : "TEXT";
        // testi senza lunghezza nota: TEXT; tipi sconosciuti (JSON, ...): TEXT
        if (!strcasecmp(ty, "VARCHAR") || !strcasecmp(ty, "CHAR") || !known_type(ty)) ty = "TEXT";
        sv_strlcpy(d->type, sizeof(d->type), ty);
        d->nullable = true;
    }
    db_result_free(r);
    QueryResult* cr = exec_create_table_impl(ctx, cn);
    free(cn->create_table.columns);
    free(cn);
    if (!cr || !cr->success) return cr;
    db_result_free(cr);
    ASTNode* ins = sv_calloc(1, sizeof(ASTNode));
    if (!ins) return result_error_msg("Out of memory");
    ins->type = NODE_INSERT;
    sv_strlcpy(ins->insert_stmt.table_name, sizeof(ins->insert_stmt.table_name), n->create_table.table_name);
    ins->insert_stmt.select = q;
    QueryResult* ir = exec_insert(ctx, ins);
    ins->insert_stmt.select = NULL;
    free(ins);
    if (!ir || !ir->success) {                                   // niente tabella a metà
        ASTNode* dn = sv_calloc(1, sizeof(ASTNode));
        if (dn) {
            dn->type = NODE_DROP_TABLE;
            sv_strlcpy(dn->drop_table.table_name, sizeof(dn->drop_table.table_name), n->create_table.table_name);
            db_result_free(exec_drop_table(ctx, dn));
            free(dn);
        }
    }
    return ir;
}

// CREATE TABLE t LIKE s: la stessa struttura (colonne, chiavi, indici, CHECK), senza righe né chiavi esterne
static QueryResult* exec_create_table_like(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    char msg[300];
    if (!executor_priv_ok(ctx, db->name, n->create_table.like_table, AUTH_SELECT, msg, sizeof(msg))) return result_error_msg(msg);
    if (!catalog_get_table(ctx->catalog, db->name, n->create_table.like_table)) {
        snprintf(msg, sizeof(msg), "Table '%.64s' not found", n->create_table.like_table);
        return result_error_msg(msg);
    }
    char* sql = executor_create_statement(ctx->catalog, db->name, n->create_table.like_table, false);
    if (!sql) return result_error_msg("Out of memory");
    char* paren = strchr(sql, '(');
    size_t need = strlen(sql) + 200;
    char* text = paren ? sv_malloc(need) : NULL;
    if (!text) { free(sql); return result_error_msg("Out of memory"); }
    snprintf(text, need, "CREATE TABLE %s`%s` %s", n->if_exists ? "IF NOT EXISTS " : "", n->create_table.table_name, paren);
    free(sql);
    TokenList* tk = lexer_tokenize(text);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r;
    if (!pr || !pr->success || pr->count != 1) r = result_error_msg(pr ? pr->error : "Out of memory");
    else r = exec_create_table(ctx, pr->statements[0]);
    parse_result_free(pr);
    lexer_free(tk);
    free(text);
    return r;
}

static QueryResult* exec_create_table_impl(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");

    char msg[300];
    if (n->create_table.num_columns == 0) return result_error_msg("A table needs at least one column");
    if (n->create_table.num_columns > SV_MAX_COLUMNS) return result_error_msg("Too many columns (max 1024)");
    int pks = 0, pk_col = -1;
    for (int i = 0; i < n->create_table.num_columns; i++) {
        ColumnDef* cd = &n->create_table.columns[i];
        if (!known_type(cd->type)) {
            snprintf(msg, sizeof(msg), "Unknown type '%.32s' for column '%.64s'", cd->type, cd->name);
            return result_error_msg(msg);
        }
        if (cd->primary_key) { pks++; pk_col = i; }
        for (int k = 0; k < i; k++)
            if (!strcasecmp(n->create_table.columns[k].name, cd->name)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is defined twice", cd->name);
                return result_error_msg(msg);
            }
    }
    // una sola chiave primaria: di colonna o di tabella (CONSTRAINT nome PRIMARY KEY sulla colonna
    // arriva in entrambe le forme, ed è la stessa)
    int table_pks = 0;
    bool same_as_inline = false;
    for (int i = 0; i < n->create_table.num_cons; i++) {
        ConstraintDef* d = &n->create_table.cons[i];
        if (d->kind != CONS_PRIMARY) continue;
        table_pks++;
        if (pk_col >= 0 && d->ncols == 1 && !strcasecmp(d->cols[0], n->create_table.columns[pk_col].name)) same_as_inline = true;
    }
    bool table_pk = table_pks > 0;
    if (pks > 1 || table_pks > 1 || (pks == 1 && table_pk && !same_as_inline))
        return result_error_msg("A table can have only one PRIMARY KEY");
    if (catalog_get_table(ctx->catalog, db->name, n->create_table.table_name) ||
        catalog_get_view(ctx->catalog, db->name, n->create_table.table_name)) {
        snprintf(msg, sizeof(msg), "Table or view '%.64s' already exists", n->create_table.table_name);
        return result_error_msg(msg);
    }

    TableSchema* ts = schema_new_aux(n->create_table.num_columns, 0, SV_MAX_CONSTRAINTS);   // i vincoli si aggiungono qui
    if (!ts) return result_error_msg("Out of memory");
    sv_strlcpy(ts->name, sizeof(ts->name), n->create_table.table_name);

    for (int i = 0; i < n->create_table.num_columns && i < SV_MAX_COLUMNS; i++) {
        ColumnDef* cd = &n->create_table.columns[i];
        Column* col = &ts->columns[ts->num_columns++];
        memset(col, 0, sizeof(Column));
        sv_strlcpy(col->name, sizeof(col->name), cd->name);
        col->type = parse_type(cd->type);
        col->size = cd->size;
        col->nullable = cd->nullable;
        col->auto_increment = cd->auto_increment;
        sv_strlcpy(col->sqltype, sizeof(col->sqltype), cd->sqltype);
        col->flags = cd->flags;
        if (cd->comment[0] && cd->comment[0] != '\x01') sv_strlcpy(col->comment, sizeof(col->comment), cd->comment);
        // DECIMAL(p, s): s decimali (decimal_prec = s + 1; 0 = come scritto, tabelle di prima)
        if (col->type == SV_TYPE_DECIMAL) col->decimal_prec = cd->has_scale ? cd->scale + 1 : cd->size > 0 ? 1 : 0;
        if (cd->default_val[0])
            sv_strlcpy(col->default_val, sizeof(col->default_val), cd->default_val);
        col->has_default = cd->has_default && strcasecmp(cd->default_val, "NULL");       // anche DEFAULT ''
        if (col->has_default && !default_is_now(cd->default_val) &&
            check_value(col, cd->default_val, msg, sizeof(msg))) {
            free(ts);
            return result_error_msg(msg);
        }
        // ENUM('a','b'): un CHECK con i valori ammessi
        if (cd->comment[0] == '\x01') {
            ConstraintDef* d = ast_cons_add(n);                  // (prima, a lista piena, l'ENUM restava senza controllo)
            if (!d) { free(ts); snprintf(msg, sizeof(msg), "Too many constraints (max %d, ENUM columns count as one each)", SV_MAX_CONS_DEFS); return result_error_msg(msg); }
            d->kind = CONS_CHECK;
            snprintf(d->name, sizeof(d->name), "%.50s_chk_enum", cd->name);
            snprintf(d->check, sizeof(d->check), "`%.64s` IN %.420s", cd->name, cd->comment + 1);
        }
    }
    if (n->create_table.collation[0]) sv_strlcpy(ts->collation, sizeof(ts->collation), n->create_table.collation);
    if (n->create_table.comment[0]) sv_strlcpy(ts->comment, sizeof(ts->comment), n->create_table.comment);
    if (n->create_table.auto_increment > 0) ts->auto_increment = (uint64_t)n->create_table.auto_increment;

    // vincoli: prima la chiave primaria (le chiavi esterne verso la tabella stessa la usano)
    const char* fail = NULL;
    if (pks == 1 && !table_pk) {
        ConstraintDef d;
        memset(&d, 0, sizeof(d));
        d.kind = CONS_PRIMARY;
        d.ncols = 1;
        sv_strlcpy(d.cols[0], sizeof(d.cols[0]), n->create_table.columns[pk_col].name);
        snprintf(d.name, sizeof(d.name), "pk_%.58s", ts->name);
        fail = add_constraint(ctx, db, ts, &d, msg, sizeof(msg));
    }
    for (int pass = 0; pass < 2 && !fail; pass++)
        for (int i = 0; i < n->create_table.num_cons && !fail; i++) {
            ConstraintDef* d = &n->create_table.cons[i];
            if ((d->kind == CONS_PRIMARY) != (pass == 0)) continue;
            if (d->kind == CONS_PRIMARY && !d->name[0]) snprintf(d->name, sizeof(d->name), "pk_%.58s", ts->name);
            fail = add_constraint(ctx, db, ts, d, msg, sizeof(msg));
        }
    if (fail) {
        if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail);
        free(ts);
        return result_error_msg(msg);
    }

    if (has_generated(ts)) {                                     // colonne calcolate: espressioni valide sulle colonne
        Tuple* probe = tuple_create(ts->num_columns);
        for (int i = 0; probe && i < probe->num_values; i++) probe->values[i].is_null = true;
        const char* gf = probe ? gen_compute(ctx, ts, probe, msg, sizeof(msg)) : "Out of memory";
        if (probe) tuple_free(probe);
        if (gf && strstr(gf, "cannot be NULL")) gf = NULL;    // su una riga vuota il valore può mancare
        if (gf) { if (gf != msg) sv_strlcpy(msg, sizeof(msg), gf); free(ts); return result_error_msg(msg); }
    }
    for (int k = 0; k < n->create_table.num_keys; k++)
        if (!sv_name_ok_opt(n->create_table.keys[k].name)) { free(ts); return bad_name_error("index"); }
    int rc = catalog_add_table(ctx->catalog, db->name, ts);
    free(ts);
    if (rc == SV_BAD_NAME) return bad_name_error("table, column or constraint");
    if (rc != SV_OK) return result_error_msg("Failed to create table");

    TableSchema* saved = catalog_get_table(ctx->catalog, db->name, n->create_table.table_name);
    if (saved) {
        uint32_t pid;
        if (new_root_page(ctx, &pid) == SV_OK) {
            saved->root_page_id = pid;
            saved->num_pages = 1;
        }
        // KEY / INDEX / FULLTEXT di MySQL: indici (si cerca con la prima colonna)
        for (int k = 0; k < n->create_table.num_keys && saved->num_indexes < SV_MAX_INDEXES; k++) {
            const TableKeyDef* kd = &n->create_table.keys[k];
            bool func = false;
            for (int c = 0; c < kd->ncols; c++) func |= kd->cols[c][0] == FUNC_KEY_MARK;
            if (func) continue;                                       // le chiavi funzionali vanno dopo, con CREATE INDEX
            bool ok = kd->ncols > 0;
            for (int c = 0; c < kd->ncols && ok; c++) ok = catalog_get_col_index(saved, kd->cols[c]) >= 0;
            if (!ok) {
                snprintf(msg, sizeof(msg), "Unknown column in KEY '%.64s'", kd->name);
                catalog_drop_table(ctx->catalog, db->name, saved->name);
                return result_error_msg(msg);
            }
            Index* ix = schema_add_index(saved);
            if (!ix) { catalog_drop_table(ctx->catalog, db->name, saved->name); return result_error_msg("Out of memory"); }
            if (kd->name[0]) sv_strlcpy(ix->name, sizeof(ix->name), kd->name);
            else snprintf(ix->name, sizeof(ix->name), "%s", kd->cols[0]);
            for (int j = 0; j < saved->num_indexes - 1; j++)             // nomi automatici distinti (col, col_2, ...)
                if (!strcasecmp(saved->indexes[j].name, ix->name)) { snprintf(ix->name, sizeof(ix->name), "%.57s_%d", kd->cols[0], (k + 2) % 100000); break; }
            sv_strlcpy(ix->col_name, sizeof(ix->col_name), kd->cols[0]);
            snprintf(ix->type, sizeof(ix->type), "%s", kd->fulltext == 2 ? "SPATIAL" : "BTREE");
            ix->ncols = (uint8_t)kd->ncols;
            ix->fulltext = kd->fulltext; ix->invisible = kd->invisible;
            for (int c = 0; c < kd->ncols; c++) sv_strlcpy(ix->cols[c], sizeof(ix->cols[c]), kd->cols[c]);
        }
        QueryResult* fr = create_func_keys(ctx, n);
        if (fr) { catalog_drop_table(ctx->catalog, db->name, n->create_table.table_name); return fr; }
    }
    return result_ok_msg(0);
}

// pagina radice nuova di una tabella, registrata nel log (LOG_LINK con pagina precedente 0): dopo una caduta il
// recupero la ricrea vuota anche se non era mai arrivata su disco (P1.11: il DDL non scrive più tutte le pagine)
int new_root_page(ExecCtx* ctx, uint32_t* pid) {
    if (bp_new_page(ctx->bp, pid) != SV_OK) return SV_FULL;
    if (ctx->bp->on_link) ctx->bp->on_link(ctx->bp->on_link_ctx, 0, *pid, *pid);
    bp_unpin(ctx->bp, *pid, true);
    return SV_OK;
}

static void (*g_drop_hook)(uint32_t root);
void executor_set_drop_hook(void (*hook)(uint32_t root)) { g_drop_hook = hook; }

QueryResult* exec_drop_table(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* dts = catalog_get_table(ctx->catalog, db->name, n->drop_table.table_name);
    const TableSchema* child = NULL;
    const Constraint* ref = dts ? referenced_by(db, dts, &child) : NULL;
    if (ref) {
        char msg[300];
        snprintf(msg, sizeof(msg), "Cannot drop table '%.64s': it is referenced by the foreign key '%.64s' of table '%.64s'",
                 dts->name, ref->name, child->name);
        return result_error_msg(msg);
    }
    mi_invalidate_table(db->name, n->drop_table.table_name);
    int npages = 0;
    uint32_t droot = dts ? dts->root_page_id : 0;
    if (dts && g_drop_hook) heap_cache_forget(ctx->bp, droot);
    else if (dts) {                              // le pagine della tabella diventano spazio abbandonato (VACUUM automatico)
        heap_cache_forget(ctx->bp, dts->root_page_id);
        for (uint32_t pid = dts->root_page_id, guard = 0; pid && guard < (1u << 24); guard++) {
            Page* pg = bp_fetch(ctx->bp, pid);
            if (!pg) break;
            uint32_t nx = page_next(pg);
            bp_unpin(ctx->bp, pid, false);
            npages++;
            pid = nx;
        }
    }
    if (catalog_drop_table(ctx->catalog, db->name, n->drop_table.table_name) != SV_OK)
        return result_error_msg("Table not found");
    if (droot && g_drop_hook) g_drop_hook(droot);    // il motore libera le pagine quando il DROP è su disco (P1.5)
    else atomic_fetch_add(&g_sv_abandoned_pages, npages);
    return result_ok_msg(0);
}

// ── controllo dei valori, binder, log delle modifiche, chiavi ──
int utf8_len(const char* s) {
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

// due cifre in s, -1 se non lo sono (sscanf qui era il 10% di LOAD DATA, MO1)
static int dig2(const char* s) {
    return isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]) ? (s[0] - '0') * 10 + s[1] - '0' : -1;
}

static bool valid_date(const char* s, const char** rest) {
    int y, m, d;
    if (dig2(s) < 0 || dig2(s + 2) < 0 || s[4] != '-' || (m = dig2(s + 5)) < 0 || s[7] != '-' || (d = dig2(s + 8)) < 0)
        return false;
    y = dig2(s) * 100 + dig2(s + 2);
    if (y == 0 && m == 0 && d == 0) { if (rest) *rest = s + 10; return true; }   // data zero di MySQL (0000-00-00)
    static const int DAYS[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12 || d < 1) return false;
    int md = DAYS[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
    if (d > md) return false;
    if (rest) *rest = s + 10;
    return true;
}

// NULL se il testo è un valore valido per la colonna, altrimenti scrive il motivo in msg
// fine di un orario: niente, o i decimali dei secondi (".123", fino a 6 cifre: datetime(3) di MySQL)
static bool frac_secs_ok(const char* p) {
    if (!*p) return true;
    if (*p != '.') return false;
    int d = 0;
    for (p++; *p >= '0' && *p <= '9'; p++) d++;
    return !*p && d >= 1 && d <= 6;
}

// intervallo dei tipi interi più stretti di INT, dal tipo dichiarato (TINYINT / SMALLINT / MEDIUMINT si conservano
// come INT): prima TINYINT accettava 200 e SMALLINT 100000. false = nessun limite oltre quello di INT
static bool narrow_int_bounds(const Column* c, long long* lo, long long* hi) {
    static const struct { const char* name; long long lo, hi, uhi; } T[] = {
        { "tinyint", -128, 127, 255 }, { "smallint", -32768, 32767, 65535 }, { "mediumint", -8388608, 8388607, 16777215 } };
    int c0 = tolower((unsigned char)c->sqltype[0]);   // per riga e colonna INT nei bulk load (R5): "int" esce subito
    if (c0 != 't' && c0 != 's' && c0 != 'm') return false;
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        size_t l = strlen(T[i].name);
        if (strncasecmp(c->sqltype, T[i].name, l) || isalnum((unsigned char)c->sqltype[l])) continue;
        bool un = (c->flags & COLF_UNSIGNED) != 0;
        *lo = un ? 0 : T[i].lo;
        *hi = un ? T[i].uhi : T[i].hi;
        return true;
    }
    return false;
}

// valore che MySQL salva senza una modalità strict al posto di uno che check_value rifiuta (P4.5): numero iniziale del
// testo (0 se non ce n'è) portato entro i limiti del tipo, testo troncato ai caratteri della colonna, data non valida a
// zero. malloc'd; NULL = nessuna correzione (resta l'errore). *warn riceve il codice d'avviso MySQL da mostrare in
// SHOW WARNINGS (1264 fuori intervallo, 1265 troncato, 1292 data non valida, 1366 intero non valido), 0 se nessuno.
char* coerce_value(const Column* c, const char* v, int* warn) {
    char buf[128];
    const char* p = v;
    while (isspace((unsigned char)*p)) p++;
    char* end = NULL;
    double d = strtod(p, &end);
    bool numeric = end != p && d == d;
    if (!numeric) d = 0;
    int code = 1265;
    switch (c->type) {
        case SV_TYPE_INT: case SV_TYPE_BIGINT: {
            long long lo = c->type == SV_TYPE_INT ? INT_MIN : LLONG_MIN, hi = c->type == SV_TYPE_INT ? INT_MAX : LLONG_MAX;
            if (c->flags & COLF_UNSIGNED) lo = 0;
            long long nlo, nhi;
            if (c->type == SV_TYPE_INT && narrow_int_bounds(c, &nlo, &nhi)) { lo = nlo; hi = nhi; }
            d = round(d);
            if (c->type == SV_TYPE_BIGINT && (c->flags & COLF_UNSIGNED) && d >= 9223372036854775807.0) {
                snprintf(buf, sizeof(buf), "%llu", d >= 18446744073709551615.0 ? 18446744073709551615ULL : (unsigned long long)d);
                code = d >= 18446744073709551615.0 ? 1264 : 1265;
                break;
            }
            code = !numeric ? 1366 : (d < (double)lo || d > (double)hi) ? 1264 : 1265;
            long long x = d <= (double)lo ? lo : d >= (double)hi ? hi : (long long)d;
            snprintf(buf, sizeof(buf), "%lld", x);
            break;
        }
        case SV_TYPE_FLOAT: snprintf(buf, sizeof(buf), "%.17g", d); code = numeric ? 1265 : 1366; break;
        case SV_TYPE_DECIMAL: {
            int s = c->decimal_prec > 0 ? c->decimal_prec - 1 : 0, ip = c->size > 0 ? c->size - s : 30;
            bool clamped = false;
            if (ip > 0 && ip < 30) {
                double lim = pow(10.0, ip) - pow(10.0, -s);
                if (d > lim) { d = lim; clamped = true; }
                if (d < -lim) { d = -lim; clamped = true; }
            }
            code = !numeric ? 1366 : clamped ? 1264 : 1265;
            snprintf(buf, sizeof(buf), "%.*f", s, d);
            break;
        }
        case SV_TYPE_BOOL: snprintf(buf, sizeof(buf), "%d", d != 0); code = numeric ? 1265 : 1366; break;
        case SV_TYPE_VARCHAR: case SV_TYPE_CHAR: {
            if (c->size <= 0) return NULL;
            size_t k = 0;
            int chars = 0;
            while (v[k] && chars < c->size) { k++; while (((unsigned char)v[k] & 0xC0) == 0x80) k++; chars++; }
            char* out = malloc(k + 1);
            if (out) { memcpy(out, v, k); out[k] = '\0'; }
            if (warn) *warn = 1265;
            return out;
        }
        case SV_TYPE_DATE: snprintf(buf, sizeof(buf), "0000-00-00"); code = 1292; break;
        case SV_TYPE_DATETIME: snprintf(buf, sizeof(buf), "0000-00-00 00:00:00"); code = 1292; break;
        default: return NULL;
    }
    if (warn) *warn = code;
    return strdup(buf);
}

const char* check_value(const Column* c, const char* v, char* msg, size_t n) {
    const char* p = v;
    while (isspace((unsigned char)*p)) p++;
    switch (c->type) {
        case SV_TYPE_INT: case SV_TYPE_BIGINT: {
            char* end = NULL;
            errno = 0;
            long long x = strtoll(p, &end, 10);
            bool range = errno == ERANGE;
            // BIGINT UNSIGNED: fino a 2^64 - 1 (P1.9; il valore si conserva nei 64 bit, letto senza segno)
            if (range && x > 0 && c->type == SV_TYPE_BIGINT && (c->flags & COLF_UNSIGNED) && *p != '-') {
                char* e2 = NULL;
                errno = 0;
                (void)strtoull(p, &e2, 10);
                while (e2 && isspace((unsigned char)*e2)) e2++;
                if (errno != ERANGE && e2 && !*e2) return NULL;
            }
            if (end != p && (*end == '.' || *end == 'e' || *end == 'E')) {   // 3.0 va bene, 3.5 no
                double d = strtod(p, &end);
                if (d != (double)(long long)d) { snprintf(msg, n, "Column '%s' expects an integer, got '%.40s'", c->name, v); return msg; }
                x = (long long)d;
            }
            while (end && isspace((unsigned char)*end)) end++;
            if (end == p || !end || *end) { snprintf(msg, n, "Column '%s' expects an integer, got '%.40s'", c->name, v); return msg; }
            if (range || (c->type == SV_TYPE_INT && (x < INT_MIN || x > INT_MAX)) || (x < 0 && (c->flags & COLF_UNSIGNED))) {
                snprintf(msg, n, "Value %.40s is out of range for column '%s' (%s)", v, c->name, datatype_name(c->type));
                return msg;
            }
            long long lo, hi;
            if (c->type == SV_TYPE_INT && narrow_int_bounds(c, &lo, &hi) && (x < lo || x > hi)) {
                snprintf(msg, n, "Value %.40s is out of range for column '%s' (%s)", v, c->name, c->sqltype);
                return msg;
            }
            return NULL;
        }
        case SV_TYPE_FLOAT: case SV_TYPE_DECIMAL: {
            char* end = NULL;
            double d = strtod(p, &end);
            while (end && isspace((unsigned char)*end)) end++;
            if (end == p || !end || *end || d != d) { snprintf(msg, n, "Column '%s' expects a number, got '%.40s'", c->name, v); return msg; }
            // DECIMAL(p, s): al più p - s cifre intere dopo l'arrotondamento a s decimali (prima DECIMAL(4,1) prendeva
            // 999.95 e salvava 1000.0, oltre la precisione dichiarata)
            if (c->type == SV_TYPE_DECIMAL && c->size > 0 && c->decimal_prec > 0 && c->size >= c->decimal_prec - 1) {
                int s = c->decimal_prec - 1, ip = c->size - s;
                static const double P10[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12,
                                              1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
                // pow era il 2% di LOAD DATA (MO1); le potenze fino a 1e22 sono esatte in double
                double lim = (ip <= 22 ? P10[ip] : pow(10.0, ip)) - (s <= 22 ? 0.5 / P10[s] : 0.5 * pow(10.0, -s));
                if (ip < 300 && fabs(d) >= lim) {
                    snprintf(msg, n, "Value %.40s is out of range for column '%s' (%s)", v, c->name, c->sqltype);
                    return msg;
                }
            }
            return NULL;
        }
        case SV_TYPE_BOOL:
            if (!strcmp(p, "0") || !strcmp(p, "1") || !strcasecmp(p, "true") || !strcasecmp(p, "false")) return NULL;
            snprintf(msg, n, "Column '%s' expects TRUE, FALSE, 1 or 0, got '%.40s'", c->name, v);
            return msg;
        case SV_TYPE_VARCHAR: case SV_TYPE_CHAR:
            if (c->type == SV_TYPE_CHAR && c->size > 0 && utf8_len(v) > c->size) {   // CHAR: gli spazi finali non contano
                size_t l = strlen(v);
                while (l > 0 && v[l - 1] == ' ') l--;
                int chars = 0;
                for (size_t i = 0; i < l; i++) if (((unsigned char)v[i] & 0xC0) != 0x80) chars++;
                if (chars <= c->size) return NULL;
            }
            if (c->size > 0 && utf8_len(v) > c->size) {
                snprintf(msg, n, "Value too long for column '%s' (%d characters, maximum %d)", c->name, utf8_len(v), c->size);
                return msg;
            }
            return NULL;
        case SV_TYPE_DATE: {
            const char* rest = NULL;
            if (valid_date(p, &rest) && !*rest) return NULL;
            snprintf(msg, n, "Column '%s' expects a valid date YYYY-MM-DD, got '%.40s'", c->name, v);
            return msg;
        }
        case SV_TYPE_DATETIME: {
            const char* rest = NULL;
            int hh = 0, mm = 0, ss = 0, k = 0;
            if (valid_date(p, &rest) && rest[0] == ' ' && (hh = dig2(rest + 1)) >= 0 && rest[3] == ':' &&
                (mm = dig2(rest + 4)) >= 0 && rest[6] == ':' && (ss = dig2(rest + 7)) >= 0 && frac_secs_ok(rest + 9))
                return hh < 24 && mm < 60 && ss < 60 ? NULL : (snprintf(msg, n, "Column '%s' expects a date-time YYYY-MM-DD HH:MM:SS, got '%.40s'", c->name, v), msg);
            if (valid_date(p, &rest) &&
                (!*rest || ((sscanf(rest, " %2d:%2d:%2d%n", &hh, &mm, &ss, &k) == 3 ||
                             (ss = 0, sscanf(rest, " %2d:%2d%n", &hh, &mm, &k) == 2)) && frac_secs_ok(rest + k) &&
                            hh >= 0 && hh < 24 && mm >= 0 && mm < 60 && ss >= 0 && ss < 60)))
                return NULL;
            snprintf(msg, n, "Column '%s' expects a date-time YYYY-MM-DD HH:MM:SS, got '%.40s'", c->name, v);
            return msg;
        }
        case SV_TYPE_TEXT: {
            int dim = vec_column_dim(c), got = dim ? vec_parse(p, NULL, 0) : 0;   // MO4: VECTOR(N), al più N numeri
            if (got < 0) { snprintf(msg, n, "Column '%s' expects a vector like [1,2,3], got '%.40s'", c->name, v); return msg; }
            if (got > dim) { snprintf(msg, n, "Column '%s' holds vectors of at most %d dimensions, got %d", c->name, dim, got); return msg; }
            return NULL;
        }
        default:
            return NULL;
    }
}


// ═════════════════════════════════════════════════════════════════
//  Valori calcolati
// ═════════════════════════════════════════════════════════════════


// righe scritte da INSERT / UPDATE / DELETE ... RETURNING (solo quelle dello statement, non dei trigger)
typedef struct { bool on; int depth; char table[SV_MAX_NAME_LEN]; Tuple** v; int n, cap; } RetCapture;
// descrizione di una SELECT (PREPARE del protocollo MySQL): colonne senza leggere righe né valutare funzioni
_Thread_local bool g_describe;
void executor_set_describe(bool on) { g_describe = on; }
static _Thread_local RetCapture g_cap;
Tuple* tuple_clone(const Tuple* t, const TableSchema* ts);
void cap_add(const ExecCtx* ctx, const TableSchema* ts, const Tuple* t) {
    if (!g_cap.on || ctx->trig_depth != g_cap.depth || strcasecmp(ts->name, g_cap.table) || !t) return;
    if (g_cap.n == g_cap.cap) {
        int nc = g_cap.cap ? g_cap.cap * 2 : 16;
        Tuple** nv = sv_realloc(g_cap.v, sizeof(Tuple*) * (size_t)nc);
        if (!nv) return;
        g_cap.v = nv; g_cap.cap = nc;
    }
    Tuple* c = tuple_clone(t, ts);
    if (c) g_cap.v[g_cap.n++] = c;
}
_Thread_local int64_t g_last_insert_id;
// ═════════════════════════════════════════════════════════════════
//  Sorgenti di righe (FROM / JOIN): tabelle o viste
// ═════════════════════════════════════════════════════════════════


// i riferimenti di un filtro di lettura (già valutato sulla riga prima di copiarla) non tengono la colonna. Si
// scende solo in left / right / args: un riferimento in un'altra parte dell'albero resta contato (si copia)
void need_minus(uint8_t* need, int s, const struct ASTExpr* e) {
    if (!e || e->type == EXPR_SUBQUERY) return;
    if (e->type == EXPR_COLUMN && e->bound > 0 && e->outer == 0 && BOUND_SRC(e->bound) == s) {
        int c = BOUND_COL(e->bound);
        if (need[c] > 0 && need[c] < 255) need[c]--;
        return;
    }
    need_minus(need, s, e->left);
    need_minus(need, s, e->right);
    for (int i = 0; i < e->nargs; i++) need_minus(need, s, e->args[i]);
}

void source_free(Source* s) {
    if (s->bscan) heap_scan_close(s->bscan);
    free(s->bhf);
    for (int i = 0; i < s->npool; i++) tuple_free(s->pool[i]);
    free(s->pool);
    if (s->lat_plan) plan_free(s->lat_plan);
    free(s->lat_bind);
    for (int i = 0; !s->arena_rows && i < s->n; i++) {
        if (i && !(i & 4095) && g_yield_hook) g_yield_hook();   // (memoria propria dello statement: le letture possono entrare)
        tuple_free(s->rows[i]);
    }
    arena_free(&s->arena);
    free(s->rows);
    free(s->rids);
    free(s->own_ts);
    memset(s, 0, sizeof(*s));
}

bool source_push(Source* s, Tuple* t, RID rid, int* cap) {
    if (s->n >= *cap) {
        int nc = *cap ? *cap * 2 : 64;
        Tuple** nr = sv_realloc(s->rows, sizeof(Tuple*) * (size_t)nc);
        if (!nr) return false;
        s->rows = nr;
        RID* nd = sv_realloc(s->rids, sizeof(RID) * (size_t)nc);
        if (!nd) return false;
        s->rids = nd;
        *cap = nc;
    }
    s->rows[s->n] = t;
    s->rids[s->n] = rid;
    s->n++;
    return true;
}

// ═════════════════════════════════════════════════════════════════
//  Contesto di valutazione
// ═════════════════════════════════════════════════════════════════



void bind_error(BindCtx* b, const char* msg) {
    if (!b->err[0]) sv_strlcpy(b->err, sizeof(b->err), msg);
}

typedef struct { const char* name; int min_args, max_args; } FuncDef;
static const FuncDef FUNCS[] = {
    { "UPPER", 1, 1 }, { "UCASE", 1, 1 }, { "LOWER", 1, 1 }, { "LCASE", 1, 1 },
    { "LENGTH", 1, 1 }, { "CHAR_LENGTH", 1, 1 }, { "CHARACTER_LENGTH", 1, 1 },
    { "TRIM", 1, 1 }, { "LTRIM", 1, 1 }, { "RTRIM", 1, 1 },
    { "CONCAT", 1, 65535 }, { "CONCAT_WS", 2, 65535 }, { "SUBSTRING", 2, 3 }, { "SUBSTR", 2, 3 },
    { "LEFT", 2, 2 }, { "RIGHT", 2, 2 }, { "REPLACE", 3, 3 }, { "INSERT", 4, 4 }, { "REVERSE", 1, 1 },
    { "ABS", 1, 1 }, { "ROUND", 1, 2 }, { "FLOOR", 1, 1 }, { "CEIL", 1, 1 }, { "CEILING", 1, 1 },
    { "MOD", 2, 2 }, { "POWER", 2, 2 }, { "POW", 2, 2 }, { "SQRT", 1, 1 }, { "SIGN", 1, 1 },
    { "COALESCE", 1, 65535 }, { "IFNULL", 2, 2 }, { "NULLIF", 2, 2 }, { "IF", 3, 3 },
    { "NOW", 0, 0 }, { "CURRENT_TIMESTAMP", 0, 0 }, { "CURDATE", 0, 0 }, { "CURRENT_DATE", 0, 0 },
    { "YEAR", 1, 1 }, { "MONTH", 1, 1 }, { "DAY", 1, 1 },
    { "JSON_EXTRACT", 2, 2 }, { "JSON_UNQUOTE", 1, 1 }, { "JSON_VALID", 1, 1 }, { "JSON_TYPE", 1, 1 },
    { "JSON_LENGTH", 1, 2 }, { "JSON_OBJECT", 0, 65535 }, { "JSON_ARRAY", 0, 65535 },
    { "MATCH_AGAINST", 3, 18 },
    { "DATABASE", 0, 0 }, { "SCHEMA", 0, 0 }, { "VERSION", 0, 0 }, { "LAST_INSERT_ID", 0, 1 },
    // MySQL
    { "LOCATE", 2, 3 }, { "INSTR", 2, 2 }, { "LPAD", 3, 3 }, { "RPAD", 3, 3 }, { "REPEAT", 2, 2 }, { "SPACE", 1, 1 },
    { "FIELD", 2, 65535 }, { "FIND_IN_SET", 2, 2 }, { "ELT", 2, 65535 }, { "SUBSTRING_INDEX", 3, 3 }, { "ASCII", 1, 1 }, { "ORD", 1, 1 },
    { "CHAR", 1, 65535 }, { "HEX", 1, 1 },
    { "ST_GEOMFROMTEXT", 1, 3 }, { "ST_GEOMETRYFROMTEXT", 1, 3 }, { "ST_POINTFROMTEXT", 1, 3 }, { "ST_LINEFROMTEXT", 1, 3 }, { "ST_LINESTRINGFROMTEXT", 1, 3 }, { "ST_POLYFROMTEXT", 1, 3 }, { "ST_POLYGONFROMTEXT", 1, 3 }, { "ST_MPOINTFROMTEXT", 1, 3 }, { "ST_MULTIPOINTFROMTEXT", 1, 3 }, { "ST_MLINEFROMTEXT", 1, 3 }, { "ST_MULTILINESTRINGFROMTEXT", 1, 3 }, { "ST_MPOLYFROMTEXT", 1, 3 }, { "ST_MULTIPOLYGONFROMTEXT", 1, 3 }, { "ST_GEOMCOLLFROMTEXT", 1, 3 }, { "ST_GEOMETRYCOLLECTIONFROMTEXT", 1, 3 }, { "ST_GEOMCOLLFROMTXT", 1, 3 }, { "GEOMFROMTEXT", 1, 3 }, { "POINTFROMTEXT", 1, 3 }, { "POLYGONFROMTEXT", 1, 3 }, { "LINESTRINGFROMTEXT", 1, 3 }, { "ST_GEOMFROMWKB", 1, 3 }, { "ST_GEOMETRYFROMWKB", 1, 3 }, { "ST_POINTFROMWKB", 1, 3 }, { "ST_LINEFROMWKB", 1, 3 }, { "ST_POLYFROMWKB", 1, 3 }, { "GEOMFROMWKB", 1, 3 }, { "POINT", 2, 2 }, { "ST_ASTEXT", 1, 3 }, { "ST_ASWKT", 1, 3 }, { "ASTEXT", 1, 3 }, { "ASWKT", 1, 3 }, { "ST_ASBINARY", 1, 3 }, { "ST_ASWKB", 1, 3 }, { "ASBINARY", 1, 3 }, { "ASWKB", 1, 3 }, { "ST_ASGEOJSON", 1, 3 }, { "ST_X", 1, 1 }, { "ST_Y", 1, 1 }, { "ST_LATITUDE", 1, 1 }, { "ST_LONGITUDE", 1, 1 }, { "X", 1, 1 }, { "Y", 1, 1 }, { "ST_SRID", 1, 2 }, { "SRID", 1, 2 }, { "ST_GEOMETRYTYPE", 1, 1 }, { "GEOMETRYTYPE", 1, 1 }, { "ST_DISTANCE", 2, 3 }, { "ST_DISTANCE_SPHERE", 2, 3 }, { "MBRCONTAINS", 2, 2 }, { "MBRWITHIN", 2, 2 }, { "MBRINTERSECTS", 2, 2 }, { "MBRDISJOINT", 2, 2 }, { "MBRCOVERS", 2, 2 }, { "MBRCOVEREDBY", 2, 2 }, { "MBREQUALS", 2, 2 }, { "MBROVERLAPS", 2, 2 }, { "MBRTOUCHES", 2, 2 }, { "ST_CONTAINS", 2, 2 }, { "ST_WITHIN", 2, 2 }, { "ST_INTERSECTS", 2, 2 }, { "ST_DISJOINT", 2, 2 }, { "ST_EQUALS", 2, 2 }, { "ST_AREA", 1, 2 }, { "ST_LENGTH", 1, 2 }, { "AREA", 1, 2 }, { "GLENGTH", 1, 2 }, { "UNHEX", 1, 1 }, { "MD5", 1, 1 }, { "SHA1", 1, 1 }, { "SHA", 1, 1 }, { "SHA2", 2, 2 },
    { "TO_BASE64", 1, 1 }, { "FROM_BASE64", 1, 1 }, { "QUOTE", 1, 1 }, { "STRCMP", 2, 2 }, { "FORMAT", 2, 3 },
    { "BIT_LENGTH", 1, 1 }, { "OCTET_LENGTH", 1, 1 }, { "CHARSET", 1, 1 }, { "COLLATION", 1, 1 },
    { "REGEXP_LIKE", 2, 3 }, { "REGEXP_REPLACE", 3, 6 }, { "REGEXP_SUBSTR", 2, 5 }, { "REGEXP_INSTR", 2, 6 }, { "TRIM_EX", 3, 3 },
    { "BIN", 1, 1 }, { "OCT", 1, 1 }, { "CRC32", 1, 1 }, { "INET_ATON", 1, 1 }, { "INET_NTOA", 1, 1 },
    { "RAND", 0, 1 }, { "PI", 0, 0 }, { "EXP", 1, 1 }, { "LN", 1, 1 }, { "LOG", 1, 2 }, { "LOG10", 1, 1 }, { "LOG2", 1, 1 },
    { "TRUNCATE", 2, 2 }, { "GREATEST", 2, 65535 }, { "LEAST", 2, 65535 }, { "RADIANS", 1, 1 }, { "DEGREES", 1, 1 },
    { "SIN", 1, 1 }, { "COS", 1, 1 }, { "TAN", 1, 1 }, { "COT", 1, 1 }, { "ASIN", 1, 1 }, { "ACOS", 1, 1 }, { "ATAN", 1, 2 },
    { "ATAN2", 2, 2 }, { "INTDIV", 2, 2 },
    { "DATE_FORMAT", 2, 2 }, { "TIME_FORMAT", 2, 2 }, { "STR_TO_DATE", 2, 2 }, { "UNIX_TIMESTAMP", 0, 1 }, { "FROM_UNIXTIME", 1, 2 },
    { "DATE", 1, 1 }, { "TIME", 1, 1 }, { "HOUR", 1, 1 }, { "MINUTE", 1, 1 }, { "SECOND", 1, 1 }, { "MICROSECOND", 1, 1 },
    { "DAYOFWEEK", 1, 1 }, { "DAYOFMONTH", 1, 1 }, { "DAYOFYEAR", 1, 1 }, { "WEEKDAY", 1, 1 }, { "WEEK", 1, 2 },
    { "WEEKOFYEAR", 1, 1 }, { "YEARWEEK", 1, 2 }, { "QUARTER", 1, 1 }, { "MONTHNAME", 1, 1 }, { "DAYNAME", 1, 1 },
    { "LAST_DAY", 1, 1 }, { "DATEDIFF", 2, 2 }, { "TIMEDIFF", 2, 2 }, { "TIMESTAMPDIFF", 3, 3 }, { "DATE_ADD", 2, 2 },
    { "DATE_SUB", 2, 2 }, { "ADDDATE", 2, 2 }, { "SUBDATE", 2, 2 }, { "__INTERVAL", 2, 2 }, { "EXTRACT", 2, 2 },
    { "MAKEDATE", 2, 2 }, { "MAKETIME", 3, 3 }, { "TO_DAYS", 1, 1 }, { "FROM_DAYS", 1, 1 }, { "TO_SECONDS", 1, 1 },
    { "SEC_TO_TIME", 1, 1 }, { "TIME_TO_SEC", 1, 1 }, { "CONVERT_TZ", 3, 3 }, { "CAST", 2, 2 },
    { "UTC_TIMESTAMP", 0, 0 }, { "UTC_DATE", 0, 0 }, { "UTC_TIME", 0, 0 }, { "CURTIME", 0, 0 }, { "CURRENT_TIME", 0, 0 },
    { "SYSDATE", 0, 0 }, { "LOCALTIME", 0, 0 }, { "LOCALTIMESTAMP", 0, 0 },
    { "FOUND_ROWS", 0, 0 }, { "ROW_COUNT", 0, 0 }, { "CONNECTION_ID", 0, 0 }, { "USER", 0, 0 }, { "CURRENT_USER", 0, 0 },
    { "SESSION_USER", 0, 0 }, { "SYSTEM_USER", 0, 0 }, { "UUID", 0, 0 }, { "UUID_SHORT", 0, 0 }, { "SLEEP", 1, 1 },
    { "GET_LOCK", 2, 2 }, { "RELEASE_LOCK", 1, 1 }, { "IS_FREE_LOCK", 1, 1 }, { "IS_USED_LOCK", 1, 1 }, { "RELEASE_ALL_LOCKS", 0, 0 },
    { "ANY_VALUE", 1, 1 }, { "ISNULL", 1, 1 }, { "VALUES", 1, 1 },
    // operatori e variabili (dal parser)
    { "__UVAR", 1, 1 }, { "__SYSVAR", 1, 1 }, { "__UASSIGN", 2, 2 }, { "__BITNOT", 1, 1 }, { "__COLLATE", 2, 2 }, { "__TNORM", 2, 2 }, { "__DEFAULT", 0, 0 }, { "__BITAND", 2, 2 },
    { "__BITOR", 2, 2 }, { "__BITXOR", 2, 2 }, { "__SHL", 2, 2 }, { "__SHR", 2, 2 }, { "__NSEQ", 2, 2 }, { "__XOR", 2, 2 },
    { "__PIPES", 2, 2 }, { "__ISTRUE", 1, 1 }, { "__ISFALSE", 1, 1 },
    // JSON (modifica e ricerca), testo, date
    { "JSON_SET", 3, 65535 }, { "JSON_INSERT", 3, 65535 }, { "JSON_REPLACE", 3, 65535 }, { "JSON_REMOVE", 2, 65535 },
    { "JSON_ARRAY_APPEND", 3, 65535 }, { "JSON_KEYS", 1, 2 }, { "JSON_CONTAINS", 2, 3 }, { "JSON_CONTAINS_PATH", 3, 65535 },
    { "JSON_SEARCH", 3, 3 }, { "JSON_PRETTY", 1, 1 }, { "JSON_DEPTH", 1, 1 }, { "JSON_MERGE_PATCH", 2, 65535 },
    { "JSON_MERGE_PRESERVE", 2, 65535 }, { "JSON_MERGE", 2, 65535 }, { "JSON_ARRAY_INSERT", 3, 65535 },
    { "JSON_QUOTE", 1, 1 }, { "JSON_STORAGE_SIZE", 1, 1 },
    { "INITCAP", 1, 1 }, { "SPLIT_PART", 3, 3 }, { "TRANSLATE", 3, 3 }, { "CHR", 1, 1 }, { "CONV", 3, 3 },
    { "SOUNDEX", 1, 1 }, { "OVERLAY", 3, 4 }, { "DATE_TRUNC", 2, 2 }, { "DATE_PART", 2, 2 }, { "STARTS_WITH", 2, 2 },
    { "REGEXP_COUNT", 2, 2 }, { "MAKE_SET", 2, 65 }, { "EXPORT_SET", 3, 5 },
    { "NEXTVAL", 1, 1 }, { "CURRVAL", 1, 1 }, { "SETVAL", 2, 3 }, { "LASTVAL", 0, 0 },
    { "UUID_TO_BIN", 1, 2 }, { "BIN_TO_UUID", 1, 2 }, { "IS_UUID", 1, 1 }, { "INET6_ATON", 1, 1 }, { "INET6_NTOA", 1, 1 },
    { "IS_IPV4", 1, 1 }, { "IS_IPV6", 1, 1 }, { "AES_ENCRYPT", 2, 3 }, { "AES_DECRYPT", 2, 3 }, { "BIT_COUNT", 1, 1 },
    { "PERIOD_ADD", 2, 2 }, { "PERIOD_DIFF", 2, 2 }, { "FORMAT_BYTES", 1, 1 }, { "FORMAT_PICO_TIME", 1, 1 },
    { "GET_FORMAT", 2, 2 }, { "NAME_CONST", 2, 2 }, { "COERCIBILITY", 1, 1 }, { "VALIDATE_PASSWORD_STRENGTH", 1, 1 },
    { "PASSWORD", 1, 1 }, { "LOAD_FILE", 1, 1 }, { "JSON_VALUE", 2, 2 }, { "JSON_OVERLAPS", 2, 2 },
    { "RANDOM_BYTES", 1, 1 }, { "BENCHMARK", 2, 2 },
    { "STRING_TO_VECTOR", 1, 1 }, { "TO_VECTOR", 1, 1 }, { "VEC_FROMTEXT", 1, 1 }, { "VECTOR_TO_STRING", 1, 1 },
    { "FROM_VECTOR", 1, 1 }, { "VEC_TOTEXT", 1, 1 }, { "VECTOR_DIM", 1, 1 }, { "DISTANCE", 3, 3 }, { "VECTOR_DISTANCE", 3, 3 },
    { "VEC_DISTANCE_EUCLIDEAN", 2, 2 }, { "VEC_DISTANCE_COSINE", 2, 2 },
};

static const FuncDef* find_func(const char* name) {
    for (size_t i = 0; i < sizeof(FUNCS) / sizeof(FUNCS[0]); i++)
        if (!strcmp(FUNCS[i].name, name)) return &FUNCS[i];
    return NULL;
}

// P1.14: funzione predefinita che dà lo stesso valore per gli stessi argomenti per tutto lo statement e non cambia niente
// (si può valutare più volte sulla stessa riga). Le funzioni dell'utente no: non si sa cosa fanno
bool func_is_pure(const char* name) {
    static const char* const impure[] = { "RAND", "UUID", "UUID_SHORT", "SLEEP", "SYSDATE", "GET_LOCK", "RELEASE_LOCK",
        "IS_FREE_LOCK", "IS_USED_LOCK", "RELEASE_ALL_LOCKS", "LAST_INSERT_ID", "NEXTVAL", "SETVAL", "RANDOM_BYTES", "BENCHMARK", "LOAD_FILE", "__UVAR", "__UASSIGN" };
    if (!name || !find_func(name)) return false;
    for (size_t i = 0; i < sizeof(impure) / sizeof(impure[0]); i++) if (!strcmp(impure[i], name)) return false;
    return true;
}

// cerca la colonna nelle sorgenti visibili; 0 = non trovata, -1 = ambigua
static int find_column(BindCtx* b, const char* qual, const char* col, int* out_src, int* out_col) {
    int found = 0;
    for (int s = 0; s < b->nsrc; s++) {
        Source* src = &b->src[s];
        // con un alias la tabella si chiama solo con l'alias (come in SQL standard): così in
        // una subquery correlata "esame.corso" indica la query esterna se dentro c'è "esame e2"
        if (qual[0] && !name_eq(qual, src->name)) continue;
        for (int c = 0; c < src->ts->num_columns; c++) {
            if (!name_eq(src->ts->columns[c].name, col)) continue;
            if (found && !qual[0] && b->plan) {
                // colonna di NATURAL JOIN / USING: le due copie sono la stessa colonna
                int l = plan_using_left(b->plan, s, c);
                if (l == BOUND_MAKE(*out_src, *out_col)) {
                    if (plan_join_type(b->plan, s) == JOIN_RIGHT) { *out_src = s; *out_col = c; }   // il lato che non manca
                    continue;
                }
            }
            if (found) return -1;
            found = 1;
            *out_src = s;
            *out_col = c;
        }
    }
    return found;
}

static bool qualifier_exists(BindCtx* b, const char* qual) {
    for (; b; b = b->outer)
        for (int s = 0; s < b->nsrc; s++)
            if (!strcasecmp(qual, b->src[s].name)) return true;
    return false;
}


void bind_expr(ASTExpr* e, BindCtx* b) {
    if (!e || b->err[0]) return;
    char msg[256];
    switch (e->type) {
        case EXPR_COLUMN: {
            e->bound = 0;
            e->outer = 0;
            e->rt_const = false;
            int s = 0, c = 0;
            // in HAVING un alias della SELECT vale prima di una colonna con lo stesso nome (MySQL; Connector/J
            // getTables fa `CASE … END AS TABLE_TYPE … HAVING TABLE_TYPE IN (…)`)
            if (b->clause && !strcmp(b->clause, "HAVING") && !b->in_agg && !e->table_name[0])
                for (int k = 0; k < b->nsel; k++)
                    if (b->sel[k]->alias[0] && !b->sel[k]->alias_auto && !strcasecmp(b->sel[k]->alias, e->col_name)) { e->bound = -(k + 1); return; }
            int r = find_column(b, e->table_name, e->col_name, &s, &c);
            int rk, rc;
            if (r == 1 && !e->table_name[0] && b->plan && plan_joined_copy(b->plan, s, c, &rk, &rc) == JOIN_FULL) {
                // colonna di USING / NATURAL in un FULL JOIN: vale COALESCE(sinistra, destra)
                ASTExpr* l = sv_calloc(1, sizeof(ASTExpr));
                ASTExpr* rr = sv_calloc(1, sizeof(ASTExpr));
                ASTExpr** args = sv_calloc(2, sizeof(ASTExpr*));
                if (!l || !rr || !args) { free(l); free(rr); free(args); bind_error(b, "Out of memory"); return; }
                l->type = rr->type = EXPR_COLUMN;
                sv_strlcpy(l->col_name, sizeof(l->col_name), e->col_name);
                sv_strlcpy(rr->col_name, sizeof(rr->col_name), e->col_name);
                sv_strlcpy(l->table_name, sizeof(l->table_name), b->src[s].name);
                sv_strlcpy(rr->table_name, sizeof(rr->table_name), b->src[rk].name);
                l->bound = BOUND_MAKE(s, c);
                rr->bound = BOUND_MAKE(rk, rc);
                src_need(&b->src[s], c);
                src_need(&b->src[rk], rc);
                args[0] = l; args[1] = rr;
                e->type = EXPR_FUNC;
                snprintf(e->func, sizeof(e->func), "COALESCE");
                e->args = args; e->nargs = 2; e->depth = 2;
                return;
            }
            if (r == 1) { e->bound = BOUND_MAKE(s, c); src_need(&b->src[s], c); return; }
            if (r == 0) {
                // colonna di una query esterna: la subquery è correlata
                int level = 1;
                for (BindCtx* o = b->outer; o && r == 0; o = o->outer, level++) {
                    r = find_column(o, e->table_name, e->col_name, &s, &c);
                    if (r == 1) {
                        e->bound = BOUND_MAKE(s, c);
                        e->outer = level;
                        src_need(&o->src[s], c);
                        // variabile della routine nella query principale di un'istruzione (ripianificata a ogni
                        // esecuzione): una costante, così vale per gli indici. Nelle subquery (piani tenuti
                        // nell'AST e riusati nei cicli) resta un riferimento correlato
                        if (o->rt_scope && level == 1 && b->depth == 0) { e->rt_const = true; return; }
                        BindCtx* m = b;
                        for (int k = 0; k < level && m; k++, m = m->outer) if (m->plan) plan_mark_correlated(m->plan);
                        return;
                    }
                }
            }
            if (r < 0) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is ambiguous: qualify it with the table name", e->col_name);
                bind_error(b, msg);
                return;
            }
            // DEFAULT come valore di INSERT ... VALUES e di UPDATE ... SET col = DEFAULT (una colonna vera chiamata
            // `default` resta una colonna: qui si arriva solo se non c'è)
            if (!e->table_name[0] && !strcasecmp(e->col_name, "DEFAULT") && b->clause &&
                (!strcmp(b->clause, "VALUES") || !strcmp(b->clause, "SET"))) {
                e->type = EXPR_FUNC;
                snprintf(e->func, sizeof(e->func), "__DEFAULT");
                e->col_name[0] = '\0';
                return;
            }
            // alias della SELECT (HAVING, ORDER BY, GROUP BY)
            if (!e->table_name[0])
                for (int k = 0; k < b->nsel; k++)
                    if (b->sel[k]->alias[0] && !b->sel[k]->alias_auto && !strcasecmp(b->sel[k]->alias, e->col_name)) { e->bound = -(k + 1); return; }
            if (e->table_name[0] && !qualifier_exists(b, e->table_name))
                snprintf(msg, sizeof(msg), "Unknown table '%.64s' in %s", e->table_name, b->clause);
            else
                snprintf(msg, sizeof(msg), "Unknown column '%.64s' in %s", e->col_name, b->clause);
            bind_error(b, msg);
            return;
        }
        case EXPR_AGG:
            if (b->mode != BIND_AGG_OK) {
                snprintf(msg, sizeof(msg), "Aggregate functions are not allowed in %s", b->clause);
                bind_error(b, msg);
                return;
            }
            if (b->in_agg) { bind_error(b, "Aggregate functions cannot be nested"); return; }
            b->saw_agg = true;
            b->in_agg = true;
            for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
            b->in_agg = false;
            return;
        case EXPR_FUNC: {
            const FuncDef* f = find_func(e->func);
            if (!f && !strcmp(e->func, "__ROW")) {               // riga a sinistra di IN (SELECT ...): il parser la ammette solo lì
                for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
                return;
            }
            if (!f) {
                // funzione definita dall'utente (CREATE FUNCTION) nel database corrente
                Database* udb = b->x ? catalog_current_db(b->x->catalog) : NULL;
                bool udf = false;
                for (int i = 0; udb && i < udb->num_routines && !udf; i++)
                    udf = udb->routines[i].is_function && !strcasecmp(udb->routines[i].name, e->func);
                if (udf) {
                    e->subkind = SUBK_UDF;
                    for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
                    return;
                }
                snprintf(msg, sizeof(msg), "Unknown function '%.32s'", e->func);
                bind_error(b, msg);
                return;
            }
            if (e->nargs < f->min_args || e->nargs > f->max_args) {
                snprintf(msg, sizeof(msg), "Wrong number of arguments for %.32s", e->func);
                bind_error(b, msg);
                return;
            }
            for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
            return;
        }
        case EXPR_STAR:
            bind_error(b, "* is only allowed in the SELECT list and in COUNT(*)");
            return;
        case EXPR_SUBQUERY: {
            bind_expr(e->left, b);
            if (b->err[0]) return;
            if (!b->x) { bind_error(b, "Subqueries are not allowed here"); return; }
            SubQuery* q = e->subq;
            if (!q->plan) {
                char perr[300] = "";
                BindCtx* save_outer = b;
                SelectPlan* sp = plan_prepare(b->x, q->node, b->depth + 1, save_outer, b->ctes, perr, sizeof(perr));
                if (!sp) { bind_error(b, perr); return; }
                q->plan = sp;
                q->plan_free = plan_free_void;
            }
            bool row = e->left && e->left->type == EXPR_FUNC && !strcmp(e->left->func, "__ROW");
            int want = row ? e->left->nargs : 1;
            if (e->subkind != SUBQ_EXISTS && plan_width((SelectPlan*)q->plan) != want) {
                if (row) snprintf(msg, sizeof(msg), "Operand should contain %d column(s)", want);
                else snprintf(msg, sizeof(msg), "The subquery in %s must return exactly one column", b->clause);
                bind_error(b, msg);
            }
            return;
        }
        case EXPR_CASE:
            bind_expr(e->left, b);
            for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
            bind_expr(e->right, b);
            return;
        case EXPR_WINDOW: {
            static const struct { const char* n; int lo, hi; } WF[] = {
                { "ROW_NUMBER", 0, 0 }, { "RANK", 0, 0 }, { "DENSE_RANK", 0, 0 }, { "NTILE", 1, 1 },
                { "LAG", 1, 3 }, { "LEAD", 1, 3 }, { "FIRST_VALUE", 1, 1 }, { "LAST_VALUE", 1, 1 },
                { "PERCENT_RANK", 0, 0 }, { "CUME_DIST", 0, 0 }, { "NTH_VALUE", 2, 2 },
                { "COUNT", 0, 1 }, { "SUM", 1, 1 }, { "AVG", 1, 1 }, { "MIN", 1, 1 }, { "MAX", 1, 1 },
            };
            int k = -1;
            for (size_t i = 0; i < sizeof(WF) / sizeof(WF[0]); i++) if (!strcmp(WF[i].n, e->func)) k = (int)i;
            if (k < 0) { snprintf(msg, sizeof(msg), "'%.32s' cannot be used with OVER", e->func); bind_error(b, msg); return; }
            if (e->nargs < WF[k].lo || e->nargs > WF[k].hi) { snprintf(msg, sizeof(msg), "Wrong number of arguments for %.32s", e->func); bind_error(b, msg); return; }
            if (b->mode != BIND_AGG_OK || !b->plan || (strcmp(b->clause, "SELECT") && strcmp(b->clause, "ORDER BY"))) {
                snprintf(msg, sizeof(msg), "Window functions (OVER) are not allowed in %s", b->clause);
                bind_error(b, msg);
                return;
            }
            if (b->in_agg) { bind_error(b, "Window functions cannot be inside an aggregate"); return; }
            if (e->win->frame == FRAME_RANGE && e->win->nord != 1 &&
                (e->win->fs == FB_PREC || e->win->fs == FB_FOLL || e->win->fe == FB_PREC || e->win->fe == FB_FOLL)) {
                bind_error(b, "A RANGE frame with n PRECEDING / FOLLOWING needs exactly one ORDER BY expression");
                return;
            }
            for (int i = 0; i < e->nargs; i++) bind_expr(e->args[i], b);
            for (int i = 0; i < e->win->npart; i++) bind_expr(e->win->part[i], b);
            for (int i = 0; i < e->win->nord; i++) bind_expr(e->win->ord[i], b);
            if (!b->err[0] && !plan_add_window(b->plan, e)) bind_error(b, "Too many window functions in one query (max 64)");
            return;
        }
        default:
            bind_expr(e->left, b);
            bind_expr(e->right, b);
            if (e->type == EXPR_BINARY && e->op <= OP_GE && !b->err[0]) {   // = <> < > <= >=
                temporal_literal(e->left, e->right, b);
                temporal_literal(e->right, e->left, b);
                temporal_operand(e, b);
            }
            return;
    }
}

bool expr_has_agg(const ASTExpr* e) {
    if (!e) return false;
    if (e->type == EXPR_AGG) return true;
    for (int i = 0; i < e->nargs; i++) if (expr_has_agg(e->args[i])) return true;
    return expr_has_agg(e->left) || expr_has_agg(e->right);
}



// ═════════════════════════════════════════════════════════════════
//  INSERT / UPDATE / DELETE
//  Prima si valida tutto (tipi, NOT NULL, chiave primaria anche fra le righe dello stesso
//  statement), poi si scrive: uno statement che fallisce non lascia modifiche a metà.
// ═════════════════════════════════════════════════════════════════

Tuple* tuple_clone(const Tuple* t, const TableSchema* ts) {
    Tuple* c = tuple_create(t->num_values);
    if (!c) return NULL;
    for (int i = 0; i < t->num_values; i++) {
        const Value* v = &t->values[i];
        if (v->is_null) { c->values[i].is_null = true; continue; }
        DataType ty = i < ts->num_columns ? ts->columns[i].type : SV_TYPE_VARCHAR;
        switch (ty) {
            case SV_TYPE_INT: case SV_TYPE_BIGINT: case SV_TYPE_FLOAT: case SV_TYPE_BOOL:
                c->values[i] = *v;
                c->values[i].owns_str = false;
                break;
            default:
                c->values[i].str_val = sv_strdup(v->str_val ? v->str_val : "");
                if (!c->values[i].str_val) { tuple_free(c); return NULL; }
                c->values[i].owns_str = true;
                break;
        }
    }
    return c;
}

// testo di un valore calcolato da salvare (NULL per i NULL)
const char* ev_store_text(const EvalVal* v) { return v->null ? NULL : ev_s(v); }

// Protezione: scritto e letto solo con il motore in esclusiva (le letture parallele non scrivono).
static bool g_fk_checks = true;
void executor_set_fk_checks(bool on) { g_fk_checks = on; }
bool executor_fk_checks(void) { return g_fk_checks; }

// impostato una volta da db_init, poi solo letto
static ExecChangeHook g_change_hook;
void executor_set_change_hook(ExecChangeHook hook) { g_change_hook = hook; }
static ExecRowHook g_row_hook;
void executor_set_row_hook(ExecRowHook hook) { g_row_hook = hook; }
static void row_notify(ExecCtx* ctx, uint8_t type, const Tuple* newt, const Tuple* oldt, const TableSchema* ts) {
    if (!g_row_hook) return;
    Database* db = catalog_current_db(ctx->catalog);
    g_row_hook(db ? db->name : "", ts, type, newt, oldt);
}

// true: la riga di prima (old) è passata al registro delle modifiche, che la libererà
static bool change_notify(ExecCtx* ctx, uint8_t type, RID rid, RID nrid, uint8_t* old, size_t ol, TableSchema* ts) {
    uint64_t tx = ctx->tx_id ? ctx->tx_id : ctx->stmt_tx;
    if (!g_change_hook || !tx) return false;
    Database* db = catalog_current_db(ctx->catalog);
    return g_change_hook(tx, db ? db->name : "", ts->name, type, rid, nrid, old, ol);
}

// ser / serl: la riga nuova già serializzata (heap_insert_keep), presa in carico; NULL = serializzarla qui
void wal_log_ser(ExecCtx* ctx, uint8_t type, RID rid, const Tuple* newt, const Tuple* oldt, TableSchema* ts,
                        uint8_t* ser, size_t serl) {
    trees_on_write(ctx, ts);                       // gli alberi su disco della tabella non valgono più (P1.6)
    if (!ctx->wal) { free(ser); return; }
    owner_announce(ctx, ts->root_page_id, rid.page_id);
    row_notify(ctx, type, newt, oldt, ts);
    size_t nl = serl, ol = 0;
    uint8_t* ns = ser ? ser : newt ? tuple_serialize((Tuple*)newt, ts, &nl) : NULL;
    uint8_t* os = oldt ? tuple_serialize((Tuple*)oldt, ts, &ol) : NULL;
    int64_t lsn;
    if (wal_write_at(ctx->wal, type, ctx->tx_id, rid.page_id, (SVRID){rid.page_id, rid.slot_id},
                     ns, (uint32_t)nl, os, (uint32_t)ol, &lsn) == SV_OK)
        bp_note_lsn(ctx->bp, rid.page_id, lsn);                     // LSN della pagina (redo, doppia scrittura)
    free(ns);
    if (!change_notify(ctx, type, rid, rid, os, ol, ts)) free(os);   // (la riga di prima passa al registro, senza copia)
}
static void wal_log(ExecCtx* ctx, uint8_t type, RID rid, const Tuple* newt, const Tuple* oldt, TableSchema* ts) {
    wal_log_ser(ctx, type, rid, newt, oldt, ts, NULL, 0);
}

static void wal_log_move(ExecCtx* ctx, RID old_rid, RID new_rid, const Tuple* newt, const Tuple* oldt, TableSchema* ts) {
    trees_on_write(ctx, ts);
    if (!ctx->wal) return;
    owner_announce(ctx, ts->root_page_id, old_rid.page_id);
    owner_announce(ctx, ts->root_page_id, new_rid.page_id);
    row_notify(ctx, LOG_UPDATE_MOVE, newt, oldt, ts);
    size_t nl = 0, ol = 0;
    uint8_t* ns = tuple_serialize((Tuple*)newt, ts, &nl);
    uint8_t* os = tuple_serialize((Tuple*)oldt, ts, &ol);
    uint8_t* data = ns ? sv_malloc(nl + 6) : NULL;
    if (data) {
        memcpy(data, &new_rid.page_id, 4);
        memcpy(data + 4, &new_rid.slot_id, 2);
        memcpy(data + 6, ns, nl);
        int64_t lsn;
        if (wal_write_at(ctx->wal, LOG_UPDATE_MOVE, ctx->tx_id, old_rid.page_id, (SVRID){old_rid.page_id, old_rid.slot_id},
                         data, (uint32_t)(nl + 6), os, (uint32_t)ol, &lsn) == SV_OK) {
            bp_note_lsn(ctx->bp, old_rid.page_id, lsn);
            bp_note_lsn(ctx->bp, new_rid.page_id, lsn);
        }
    }
    free(data);
    free(ns);
    if (!change_notify(ctx, LOG_UPDATE_MOVE, old_rid, new_rid, os, ol, ts)) free(os);
}

// ═════════════════════════════════════════════════════════════════
//  Vincoli di integrità
//  - chiavi (PRIMARY KEY e UNIQUE, anche composte): nessuna coppia di righe con la stessa
//    chiave; le chiavi con un NULL non si confrontano (UNIQUE ammette più NULL)
//  - CHECK: la condizione non deve essere FALSA (vera o sconosciuta va bene, come in SQL)
//  - FOREIGN KEY: ogni chiave esterna senza NULL deve esistere nella tabella riferita;
//    cancellare o modificare una riga riferita applica l'azione del vincolo:
//    NO ACTION / RESTRICT (errore), CASCADE, SET NULL, SET DEFAULT
//  Le modifiche di uno statement (comprese quelle a cascata) vengono prima calcolate tutte
//  e controllate, poi scritte: uno statement che viola un vincolo non lascia modifiche.
// ═════════════════════════════════════════════════════════════════


// chiavi della tabella: la chiave primaria (vincolo o colonna del formato precedente) e le UNIQUE
int table_keys(const TableSchema* ts, KeyDef* out, int max) {
    int k = 0;
    bool have_pk = false;
    for (int i = 0; i < ts->num_constraints && k < max; i++) {
        const Constraint* c = &ts->constraints[i];
        if (c->kind != CONS_PRIMARY && c->kind != CONS_UNIQUE) continue;
        KeyDef* d = &out[k++];
        d->n = c->ncols;
        for (int j = 0; j < c->ncols; j++) d->cols[j] = c->cols[j];
        d->primary = c->kind == CONS_PRIMARY;
        d->name = c->name;
        if (d->primary) have_pk = true;
    }
    if (!have_pk && k < max)
        for (int i = 0; i < ts->num_columns; i++)
            if (ts->columns[i].primary_key) {
                KeyDef* d = &out[k++];
                d->n = 1; d->cols[0] = i; d->primary = true; d->name = ts->columns[i].name;
                break;
            }
    return k;
}

static void key_cols_text(const TableSchema* ts, const int* cols, int n, char* buf, size_t cap) {
    size_t len = 0;
    buf[0] = '\0';
    for (int k = 0; k < n && len + 4 < cap; k++)
        len += (size_t)snprintf(buf + len, cap - len, "%s%s", k ? ", " : "", ts->columns[cols[k]].name);
}

// "Duplicate entry '5' for primary key 'id'" / "... for unique key (a, b)"
static void dup_message(const TableSchema* ts, const KeyDef* k, const char* key, char* msg, size_t n) {
    char shown[200], cols[200];
    snprintf(shown, sizeof(shown), "%.190s", key);
    for (char* p = shown; *p; p++) if (*p == '\x1f') *p = '-';
    key_cols_text(ts, k->cols, k->n, cols, sizeof(cols));
    if (k->n == 1) snprintf(msg, n, "Duplicate entry '%.100s' for %s '%.64s'", shown, k->primary ? "primary key" : "unique key", cols);
    else           snprintf(msg, n, "Duplicate entry '%.100s' for %s (%.120s)", shown, k->primary ? "primary key" : "unique key", cols);
}

// posizioni nella tabella riferita delle colonne di una chiave esterna; false se non esistono
static bool fk_ref_cols(const Constraint* f, const TableSchema* parent, int* out) {
    for (int k = 0; k < f->ncols; k++) {
        out[k] = catalog_get_col_index((TableSchema*)parent, f->ref_cols[k]);
        if (out[k] < 0) return false;
    }
    return true;
}

// ── CHECK ──

typedef struct {
    ASTExpr*          e[SV_MAX_CONSTRAINTS];
    const Constraint* c[SV_MAX_CONSTRAINTS];
    int               n;
    Source            src;
    const TableSchema* ts;
} Checks;

static void checks_free(Checks* ck) {
    for (int i = 0; i < ck->n; i++) ast_expr_free(ck->e[i]);
    ck->n = 0;
}

static ASTExpr* compile_check(const char* text, Source* src, char* msg, size_t n) {
    TokenList* tk = lexer_tokenize(text);
    if (!tk) { snprintf(msg, n, "Out of memory"); return NULL; }
    char perr[256] = "";
    ASTExpr* e = parser_parse_expr(tk, perr, sizeof(perr));
    lexer_free(tk);
    if (!e) { snprintf(msg, n, "Invalid CHECK condition: %.200s", perr); return NULL; }
    BindCtx b;
    memset(&b, 0, sizeof(b));
    b.src = src; b.nsrc = 1; b.mode = BIND_ROW; b.clause = "CHECK";
    bind_expr(e, &b);
    if (b.err[0]) { snprintf(msg, n, "%.250s", b.err); ast_expr_free(e); return NULL; }
    return e;
}

static const char* checks_prepare(Checks* ck, TableSchema* ts, char* msg, size_t n) {
    memset(ck, 0, sizeof(*ck));
    ck->ts = ts;
    sv_strlcpy(ck->src.name, sizeof(ck->src.name), ts->name);
    sv_strlcpy(ck->src.table, sizeof(ck->src.table), ts->name);
    ck->src.ts = ts;
    for (int i = 0; i < ts->num_constraints; i++) {
        const Constraint* c = &ts->constraints[i];
        if (c->kind != CONS_CHECK) continue;
        ASTExpr* e = compile_check(c->check, &ck->src, msg, n);
        if (!e) { checks_free(ck); return msg; }
        ck->e[ck->n] = e;
        ck->c[ck->n++] = c;
    }
    return NULL;
}

static const char* checks_eval(Checks* ck, Tuple* t, char* msg, size_t n) {
    if (!ck->n) return NULL;
    Tuple* cur[1] = { t };
    EvalCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.src = &ck->src; ec.nsrc = 1; ec.cur = cur;
    for (int i = 0; i < ck->n; i++) {
        EvalVal v;
        eval_expr(ck->e[i], &ec, &v);
        if (ec.err[0]) { snprintf(msg, n, "%.250s", ec.err); return msg; }
        if (ev_truth(&v) == 0) {
            snprintf(msg, n, "CHECK constraint '%.64s' is violated: %.180s", ck->c[i]->name, ck->c[i]->check);
            return msg;
        }
    }
    return NULL;
}

// ── insieme delle modifiche di uno statement ──


static void row_ref(const TableSchema* ts, RID r, char* buf, size_t n) {
    snprintf(buf, n, "%p:%u:%u", (const void*)ts, r.page_id, (unsigned)r.slot_id);
}

static int cs_find(ChangeSet* cs, const TableSchema* ts, RID r) {
    char k[64];
    row_ref(ts, r, k, sizeof(k));
    SMSlot* sl = sm_slot(&cs->idx, k, false);
    return sl ? sl->val : -1;
}

int cs_add(ChangeSet* cs, TableSchema* ts, RID r, Tuple* old, Tuple* nt, bool owns_old, bool direct) {
    if (cs->n >= cs->cap) {
        int nc = cs->cap ? cs->cap * 2 : 64;
        Change* nv = sv_realloc(cs->v, sizeof(Change) * (size_t)nc);
        if (!nv) return -1;
        cs->v = nv;
        cs->cap = nc;
    }
    char k[64];
    row_ref(ts, r, k, sizeof(k));
    SMSlot* sl = sm_slot(&cs->idx, k, true);
    if (!sl) return -1;
    sl->val = cs->n;
    cs->v[cs->n] = (Change){ ts, r, old, nt, owns_old, direct };
    return cs->n++;
}

void cs_free(ChangeSet* cs) {
    for (int i = 0; i < cs->n; i++) {
        if (i && !(i & 4095) && g_yield_hook && cs->x && !cs->x->trig_depth) g_yield_hook();   // (modifiche già scritte)
        if (cs->v[i].nt) tuple_free(cs->v[i].nt);
        if (cs->v[i].owns_old) tuple_free(cs->v[i].old);
    }
    free(cs->v);
    sm_free(&cs->idx);
    memset(cs, 0, sizeof(*cs));
}

void value_copy(Value* dst, const Value* src, DataType t) {
    if (dst->owns_str) free(dst->str_val);
    *dst = *src;
    dst->owns_str = false;
    if (src->is_null) { dst->str_val = NULL; return; }
    if (t != SV_TYPE_INT && t != SV_TYPE_BIGINT && t != SV_TYPE_FLOAT && t != SV_TYPE_BOOL) {
        dst->str_val = sv_strdup(src->str_val ? src->str_val : "");
        dst->owns_str = dst->str_val != NULL;
    }
}

// propaga le cancellazioni e le modifiche delle chiavi riferite (azioni delle FOREIGN KEY)
const char* cs_cascade(ChangeSet* cs, char* msg, size_t mn) {
    if (!g_fk_checks) return NULL;                 // come MySQL: con FOREIGN_KEY_CHECKS = 0 niente azioni né RESTRICT
    Database* db = cs->db;
    typedef struct { TableSchema* child; RID rid; const Constraint* f; const TableSchema* parent; } Restrict;
    Restrict* rs = NULL;
    int nrs = 0, caprs = 0;
    const char* fail = NULL;
    bool again = true;
    for (int pass = 0; again && !fail; pass++) {
        if (pass >= 32) { fail = "Cascading foreign key actions do not converge"; break; }
        again = false;
        nrs = 0;
        for (int i = 0; i < cs->n && !fail; i++) {
            TableSchema* T = cs->v[i].ts;
            for (int ti = 0; ti < db->num_tables && !fail; ti++) {
                TableSchema* C = db->tables[ti];
                for (int fi = 0; fi < C->num_constraints && !fail; fi++) {
                    const Constraint* f = &C->constraints[fi];
                    if (f->kind != CONS_FOREIGN || strcasecmp(f->ref_table, T->name)) continue;
                    int pcols[SV_MAX_KEY_COLS];
                    if (!fk_ref_cols(f, T, pcols)) continue;
                    char okey[KEY_BUF], nkey[KEY_BUF];
                    if (!tuple_key(T, cs->v[i].old, pcols, f->ncols, okey, sizeof(okey))) continue;
                    bool is_del = cs->v[i].nt == NULL;
                    if (!is_del && tuple_key(T, cs->v[i].nt, pcols, f->ncols, nkey, sizeof(nkey)) && !strcmp(okey, nkey)) continue;
                    int fcols[SV_MAX_KEY_COLS] = {0};
                    for (int k = 0; k < f->ncols; k++) fcols[k] = f->cols[k];
                    MemIndex* cix = mi_get_cols(cs->x, db->name, C, fcols, f->ncols);
                    if (!cix) { fail = "Out of memory (foreign key index)"; break; }
                    const RidList* l = mi_lookup(cix, okey);
                    int nl = l ? l->n : 0;
                    RID* rids = nl ? sv_malloc(sizeof(RID) * (size_t)nl) : NULL;
                    if (nl && !rids) { fail = "Out of memory"; break; }
                    if (nl) memcpy(rids, l->r, sizeof(RID) * (size_t)nl);
                    int action = is_del ? f->on_delete : f->on_update;
                    for (int q = 0; q < nl && !fail; q++) {
                        int ex = cs_find(cs, C, rids[q]);
                        if (ex >= 0 && cs->v[ex].nt == NULL) continue;          // riga già cancellata
                        if (action == FK_NO_ACTION || action == FK_RESTRICT) {
                            if (nrs >= caprs) {
                                int nc = caprs ? caprs * 2 : 16;
                                Restrict* nr = sv_realloc(rs, sizeof(Restrict) * (size_t)nc);
                                if (!nr) { fail = "Out of memory"; break; }
                                rs = nr;
                                caprs = nc;
                            }
                            rs[nrs++] = (Restrict){ C, rids[q], f, T };
                            continue;
                        }
                        if (action == FK_CASCADE && is_del) {                 // ON DELETE CASCADE
                            if (ex >= 0) { tuple_free(cs->v[ex].nt); cs->v[ex].nt = NULL; if (ex <= i) again = true; continue; }
                            HeapFile* hf = heap_open(cs->x->bp, C->root_page_id, C->num_pages);
                            Tuple* child = hf ? heap_get(hf, rids[q], C) : NULL;
                            free(hf);
                            if (!child) continue;
                            if (cs_add(cs, C, rids[q], child, NULL, true, false) < 0) { tuple_free(child); fail = "Out of memory"; }
                            continue;
                        }
                        // CASCADE (modifica), SET NULL, SET DEFAULT: nuova versione della riga figlia
                        Tuple* target;
                        if (ex >= 0) {
                            target = cs->v[ex].nt;
                            if (ex <= i) again = true;
                        } else {
                            HeapFile* hf = heap_open(cs->x->bp, C->root_page_id, C->num_pages);
                            Tuple* child = hf ? heap_get(hf, rids[q], C) : NULL;
                            free(hf);
                            if (!child) continue;
                            target = tuple_clone(child, C);
                            if (!target || cs_add(cs, C, rids[q], child, target, true, false) < 0) {
                                tuple_free(child); tuple_free(target); fail = "Out of memory"; break;
                            }
                        }
                        for (int k = 0; k < f->ncols; k++) {
                            int cc = f->cols[k];
                            DataType ty = C->columns[cc].type;
                            if (action == FK_CASCADE) value_copy(&target->values[cc], &cs->v[i].nt->values[pcols[k]], ty);
                            else if (action == FK_SET_NULL) value_set_from_text(&target->values[cc], ty, NULL);
                            else {
                                const char* dv = C->columns[cc].default_val;
                                value_set_from_text(&target->values[cc], ty, (dv[0] && strcasecmp(dv, "NULL")) ? dv : NULL);
                            }
                        }
                    }
                    free(rids);
                }
            }
        }
    }
    // NO ACTION / RESTRICT: la riga che riferisce deve sparire nello stesso statement
    for (int i = 0; !fail && i < nrs; i++) {
        int ex = cs_find(cs, rs[i].child, rs[i].rid);
        if (ex >= 0 && cs->v[ex].nt == NULL) continue;
        snprintf(msg, mn, "Cannot delete or change the row of '%.64s': it is referenced by table '%.64s' "
                 "(foreign key '%.64s')", rs[i].parent->name, rs[i].child->name, rs[i].f->name);
        fail = msg;
    }
    free(rs);
    return fail;
}

// esiste (alla fine dello statement) una riga di P con quella chiave sulle colonne pcols?
static int key_exists_final(ChangeSet* cs, TableSchema* P, const int* pcols, int n, const char* key) {
    MemIndex* ix = mi_get_cols(cs->x, cs->db->name, P, pcols, n);
    if (!ix) return -1;
    const RidList* l = mi_lookup(ix, key);
    for (int i = 0; l && i < l->n; i++) {
        int ex = cs_find(cs, P, l->r[i]);
        if (ex < 0) return 1;                                   // riga non toccata
        if (cs->v[ex].nt) {                                     // modificata: conta la nuova chiave
            char k2[KEY_BUF];
            if (tuple_key(P, cs->v[ex].nt, pcols, n, k2, sizeof(k2)) && !strcmp(k2, key)) return 1;
        }
    }
    for (int i = 0; i < cs->n; i++) {                           // righe modificate che assumono la chiave
        if (cs->v[i].ts != P || !cs->v[i].nt) continue;
        char k2[KEY_BUF];
        if (tuple_key(P, cs->v[i].nt, pcols, n, k2, sizeof(k2)) && !strcmp(k2, key)) return 1;
    }
    return 0;
}

static void fk_message(const TableSchema* C, const Constraint* f, const char* key, char* msg, size_t n) {
    char shown[200], cols[200];
    snprintf(shown, sizeof(shown), "%.190s", key);
    for (char* p = shown; *p; p++) if (*p == '\x1f') *p = ',';
    int fc[SV_MAX_KEY_COLS] = {0};
    for (int k = 0; k < f->ncols; k++) fc[k] = f->cols[k];
    key_cols_text(C, fc, f->ncols, cols, sizeof(cols));
    snprintf(msg, n, "Foreign key '%.40s' is violated: no row of '%.40s' has (%.60s) = (%.60s)", f->name, f->ref_table, cols, shown);
}

// controlla le righe modificate (NOT NULL, CHECK, chiavi, chiavi esterne)
// le righe grandi vanno in pagine di overflow (overflow.h) fino a OV_MAX_ROW: controllo prima di
// scrivere, così lo statement fallisce senza lasciare modifiche a metà
#define SV_MAX_ROW_BYTES OV_MAX_ROW
static const char* row_fits(const TableSchema* ts, Tuple* t, char* msg, size_t mn, int row) {
    bool strict = sql_mode_strict();               // senza strict (P4.5) i valori fuori dai limiti si portano ai limiti
    bool too_long = false;
    size_t sz = tuple_serialized_size(t, ts, &too_long);
    if (too_long) { snprintf(msg, mn, "A text value in table '%.64s' is longer than %d MB", ts->name, (int)(SV_MAX_TEXT_BYTES >> 20)); return msg; }
    if (sz > SV_MAX_ROW_BYTES) {
        snprintf(msg, mn, "Row too large for table '%.64s' (%llu bytes, at most %d MB per row)", ts->name, (unsigned long long)sz, (int)(SV_MAX_ROW_BYTES >> 20));
        return msg;
    }
    for (int c = 0; c < ts->num_columns && c < t->num_values; c++) {          // UNSIGNED: niente negativi
        const Column* col = &ts->columns[c];
        Value* v = &t->values[c];
        long long lo, hi;                                // TINYINT / SMALLINT / MEDIUMINT: su ogni percorso di scrittura
        if (!v->is_null && col->type == SV_TYPE_INT && narrow_int_bounds(col, &lo, &hi) && (v->int_val < lo || v->int_val > hi)) {
            if (!strict) {
                executor_warning(1264, "Out of range value for column '%.64s' at row %d", col->name, executor_warning_row(row));
                v->int_val = (int32_t)(v->int_val < lo ? lo : hi); continue;
            }
            snprintf(msg, mn, "Value %lld is out of range for column '%.64s' (%.40s)", (long long)v->int_val, col->name, col->sqltype);
            return msg;                                  // (prima INSERT ... VALUES (200) entrava in un TINYINT)
        }
        // INT UNSIGNED si conserva come BIGINT: 0 .. 2^32 - 1 (prima 4294967296 entrava, e -5 restava)
        bool int_unsigned = !v->is_null && col->type == SV_TYPE_BIGINT && (col->flags & COLF_UNSIGNED) &&
            ((!strncasecmp(col->sqltype, "int", 3) && !isalnum((unsigned char)col->sqltype[3])) ||
             (!strncasecmp(col->sqltype, "integer", 7) && !isalnum((unsigned char)col->sqltype[7])) ||
             (!strncasecmp(col->sqltype, "mediumint", 9) && !isalnum((unsigned char)col->sqltype[9])));
        if (int_unsigned && v->bigint_val < 0) {
            if (!strict) {
                executor_warning(1264, "Out of range value for column '%.64s' at row %d", col->name, executor_warning_row(row));
                v->bigint_val = 0; continue;
            }
            snprintf(msg, mn, "Value %lld is out of range for column '%.64s' (%.40s)", (long long)v->bigint_val, col->name, col->sqltype);
            return msg;
        }
        if (int_unsigned && (uint64_t)v->bigint_val > 4294967295ULL) {
            if (!strict) {
                executor_warning(1264, "Out of range value for column '%.64s' at row %d", col->name, executor_warning_row(row));
                v->bigint_val = (int64_t)((uint64_t)v->bigint_val > (1ULL << 63) ? 0 : 4294967295ULL); continue;
            }
            snprintf(msg, mn, "Value %llu is out of range for column '%.64s' (%.40s)", (unsigned long long)(uint64_t)v->bigint_val, col->name, col->sqltype);
            return msg;
        }
        if (!(col->flags & COLF_UNSIGNED) || v->is_null) continue;
        // BIGINT UNSIGNED: i 64 bit sono il valore senza segno (oltre 2^63 i bit sono "negativi"); il testo
        // negativo è già stato rifiutato da check_value
        if (col->type == SV_TYPE_BIGINT) continue;
        double x = col->type == SV_TYPE_INT ? v->int_val :
                   col->type == SV_TYPE_FLOAT ? v->float_val : col->type == SV_TYPE_DECIMAL && v->str_val ? strtod(v->str_val, NULL) : 0;
        if (x < 0 && !strict && col->type == SV_TYPE_INT) {
            executor_warning(1264, "Out of range value for column '%.64s' at row %d", col->name, executor_warning_row(row));
            v->int_val = 0; continue;
        }
        if (x < 0 && !strict && col->type == SV_TYPE_FLOAT) {
            executor_warning(1264, "Out of range value for column '%.64s' at row %d", col->name, executor_warning_row(row));
            v->float_val = 0; continue;
        }
        if (x < 0) { snprintf(msg, mn, "Value %g is out of range for column '%.64s' (UNSIGNED)", x, col->name); return msg; }
    }
    return NULL;
}

const char* cs_validate(ChangeSet* cs, char* msg, size_t mn) {
    Database* db = cs->db;
    const TableSchema* seen[64];                     // tabelle già controllate (oltre 64: ricontrollate, stesso esito)
    int nseen = 0;
    for (int i = 0; i < cs->n; i++) {
        TableSchema* T = cs->v[i].ts;
        bool done = false;
        for (int k = 0; k < nseen; k++) if (seen[k] == T) done = true;
        if (done) continue;
        if (nseen < 64) seen[nseen++] = T;
        Checks ck;
        if (checks_prepare(&ck, T, msg, mn)) return msg;
        KeyDef keys[SV_MAX_CONSTRAINTS + 1];
        int nk = table_keys(T, keys, SV_MAX_CONSTRAINTS + 1);
        StrMap finals[SV_MAX_CONSTRAINTS + 1];
        memset(finals, 0, sizeof(finals));
        const char* fail = NULL;
        for (int j = i; j < cs->n && !fail; j++) {
            if (j > i && !((j - i) & 255) && g_yield_hook && !cs->x->trig_depth) g_yield_hook();   // (controlli: niente scritto)
            Change* ch = &cs->v[j];
            if (ch->ts != T || !ch->nt) continue;
            fail = row_fits(T, ch->nt, msg, mn, 1);
            for (int c = 0; c < T->num_columns && !fail; c++)
                if (ch->nt->values[c].is_null && (!T->columns[c].nullable || T->columns[c].primary_key)) {
                    snprintf(msg, mn, "Column '%.64s' cannot be NULL", T->columns[c].name);
                    fail = msg;
                }
            if (!fail) fail = checks_eval(&ck, ch->nt, msg, mn);
            // chiavi: due righe finali con la stessa chiave
            for (int k = 0; k < nk && !fail; k++) {
                char nkey[KEY_BUF], okey[KEY_BUF];
                if (!tuple_key(T, ch->nt, keys[k].cols, keys[k].n, nkey, sizeof(nkey))) {
                    if (keys[k].primary) { snprintf(msg, mn, "Primary key column cannot be NULL"); fail = msg; }
                    continue;
                }
                SMSlot* sl = sm_slot(&finals[k], nkey, true);
                if (!sl) { fail = "Out of memory"; break; }
                if (sl->val >= 0) { dup_message(T, &keys[k], nkey, msg, mn); fail = msg; break; }
                sl->val = j;
                bool same = tuple_key(T, ch->old, keys[k].cols, keys[k].n, okey, sizeof(okey)) && !strcmp(okey, nkey);
                if (same) continue;
                MemIndex* ix = mi_get_cols(cs->x, db->name, T, keys[k].cols, keys[k].n);
                if (!ix) { fail = "Out of memory (key index)"; break; }
                const RidList* l = mi_lookup(ix, nkey);
                for (int q = 0; l && q < l->n; q++)
                    if (cs_find(cs, T, l->r[q]) < 0) { dup_message(T, &keys[k], nkey, msg, mn); fail = msg; break; }
            }
            // chiavi esterne della riga modificata (SET FOREIGN_KEY_CHECKS = 0: non controllate, come MySQL)
            for (int fi = 0; g_fk_checks && fi < T->num_constraints && !fail; fi++) {
                const Constraint* f = &T->constraints[fi];
                if (f->kind != CONS_FOREIGN) continue;
                int fc[SV_MAX_KEY_COLS] = {0};
                for (int k = 0; k < f->ncols; k++) fc[k] = f->cols[k];
                char nkey[KEY_BUF], okey[KEY_BUF];
                if (!tuple_key(T, ch->nt, fc, f->ncols, nkey, sizeof(nkey))) continue;     // con un NULL: non controllata
                if (tuple_key(T, ch->old, fc, f->ncols, okey, sizeof(okey)) && !strcmp(okey, nkey)) continue;
                TableSchema* P = catalog_get_table(cs->x->catalog, db->name, f->ref_table);
                int pcols[SV_MAX_KEY_COLS];
                if (!P || !fk_ref_cols(f, P, pcols)) { snprintf(msg, mn, "Table '%.64s' of foreign key '%.64s' not found", f->ref_table, f->name); fail = msg; break; }
                int ok = key_exists_final(cs, P, pcols, f->ncols, nkey);
                if (ok < 0) { fail = "Out of memory"; break; }
                if (!ok) { fk_message(T, f, nkey, msg, mn); fail = msg; }
            }
        }
        for (int k = 0; k < nk; k++) sm_free(&finals[k]);
        checks_free(&ck);
        if (fail) return fail;
    }
    return NULL;
}

// scrive le modifiche (WAL, pagine, indici)
// P1.17 fase 2: punto in cui uno statement di scrittura può cedere il motore alle letture in attesa (db_api)
void (*g_yield_hook)(void);
void executor_set_yield_hook(void (*fn)(void)) { g_yield_hook = fn; }

int cs_apply(ChangeSet* cs, char* msg, size_t mn, const char** fail) {
    int direct = 0;
    *fail = NULL;
    // corsia (P1.23): una sola riga aggiornata, prima di toccare qualcosa
    if (g_lane && (cs->n > 1 || (cs->n == 1 && !cs->v[0].nt))) { g_lane_bail = true; *fail = "lane"; return 0; }
    for (int i = 0; i < cs->n; i++) {
        if (i && !(i & 63) && g_yield_hook && !cs->x->trig_depth) g_yield_hook();   // (fra una modifica e l'altra)
        Change* ch = &cs->v[i];
        TableSchema* T = ch->ts;
        HeapFile* hf = heap_open(cs->x->bp, T->root_page_id, T->num_pages);
        if (!hf) { *fail = "Failed to open the table"; break; }
        if (!ch->nt) {
            wal_log(cs->x, LOG_DELETE, ch->rid, NULL, ch->old, T);
            if (heap_delete(hf, ch->rid) != SV_OK) { mi_invalidate_table(cs->db->name, T->name); free(hf); continue; }
            mi_on_delete(cs->db->name, T, ch->old, ch->rid);
            if (T->num_rows > 0) T->num_rows--;
        } else {
            RID nrid = ch->rid;
            if (heap_update(hf, ch->rid, ch->nt, T, &nrid) != SV_OK) {
                if (g_lane_bail) { *fail = "lane"; free(hf); break; }    // niente toccato: si rifà in esclusiva
                mi_invalidate_table(cs->db->name, T->name);
                snprintf(msg, mn, "Failed to update row %d of %d (the previous rows were updated)", i + 1, cs->n);
                *fail = msg;
                free(hf);
                break;
            }
            // stesso slot (UPDATE sul posto, P1.5): LOG_UPDATE; altrimenti un solo record con le due posizioni
            // (undo e redo lavorano per posizione; un record solo è atomico anche dopo un crash)
            if (nrid.page_id == ch->rid.page_id && nrid.slot_id == ch->rid.slot_id) wal_log(cs->x, LOG_UPDATE, nrid, ch->nt, ch->old, T);
            else wal_log_move(cs->x, ch->rid, nrid, ch->nt, ch->old, T);
            mi_on_update(cs->db->name, T, ch->old, ch->nt, ch->rid, nrid);
            T->num_pages = hf->num_pages;
        }
        free(hf);
        if (ch->direct) direct++;
    }
    return direct;
}

// righe nuove di un INSERT: CHECK, chiavi, chiavi esterne
// ultimo conflitto di chiave di un INSERT (per INSERT IGNORE / REPLACE / ON DUPLICATE KEY UPDATE):
// colonne della chiave e valori della riga proposta (testo; NULL = SQL NULL)
_Thread_local DupConflict g_dup;

void dup_clear(void) {
    for (int i = 0; i < g_dup.ncols; i++) { free(g_dup.text[i]); g_dup.text[i] = NULL; }
    g_dup.ncols = 0;
    g_dup.set = false;
}

static void dup_record(const TableSchema* ts, const Tuple* row, const int* cols, int n) {
    dup_clear();
    g_dup.set = true;
    g_dup.nkey = n;
    for (int k = 0; k < n; k++) g_dup.keycols[k] = cols[k];
    g_dup.ncols = ts->num_columns;
    for (int c = 0; c < ts->num_columns; c++) {
        if (row->values[c].is_null) continue;
        EvalVal ev;
        ev_from_col(&ev, &row->values[c], &ts->columns[c]);   // BIGINT UNSIGNED oltre 2^63: il valore senza segno
        g_dup.text[c] = sv_strdup(ev_s(&ev));
    }
}

// chiave di una sola colonna intera, senza NULL, in ordine crescente e tutta oltre il massimo dell'indice (il carico
// tipico): nessun doppione possibile, niente ricerca riga per riga (C3). max_int non scende mai: è sempre un limite
static bool keys_all_new(const MemIndex* ix, const TableSchema* ts, Tuple** rows, int nrows) {
    if (ix->ncols != 1 || (!ix->has_max && (ix->base_root || ix->nlists))) return false;
    int ci = ix->cols[0];
    DataType ty = ts->columns[ci].type;
    if (ty != SV_TYPE_INT && ty != SV_TYPE_BIGINT) return false;
    bool has = ix->has_max;
    int64_t last = ix->max_int;
    for (int r = 0; r < nrows; r++) {
        if (ci >= rows[r]->num_values || rows[r]->values[ci].is_null) return false;
        int64_t x = ty == SV_TYPE_INT ? rows[r]->values[ci].int_val : rows[r]->values[ci].bigint_val;
        if (has && x <= last) return false;
        last = x;
        has = true;
    }
    return true;
}

const char* validate_inserts(ExecCtx* ctx, Database* db, TableSchema* ts, Tuple** rows, int nrows, char* msg, size_t mn) {
    Checks ck;
    if (checks_prepare(&ck, ts, msg, mn)) return msg;
    const char* fail = NULL;
    for (int r = 0; r < nrows && !fail; r++) fail = row_fits(ts, rows[r], msg, mn, r + 1);
    for (int r = 0; r < nrows && !fail; r++) fail = checks_eval(&ck, rows[r], msg, mn);
    checks_free(&ck);
    if (fail) return fail;

    KeyDef keys[SV_MAX_CONSTRAINTS + 1];
    int nk = table_keys(ts, keys, SV_MAX_CONSTRAINTS + 1);
    for (int k = 0; k < nk && !fail; k++) {
        MemIndex* ix = mi_get_cols(ctx, db->name, ts, keys[k].cols, keys[k].n);
        if (!ix) return "Out of memory (key index)";
        if (keys_all_new(ix, ts, rows, nrows)) continue;
        // chiavi del lotto nell'arena e mappa già grande quanto il lotto: prima una strdup per riga e 5 crescite (R5)
        StrMap batch = { .borrowed = true };
        Arena bk = {0};
        if (nrows > 1) {
            size_t cap = 64;
            while (cap * 7 <= (size_t)nrows * 10) cap *= 2;
            batch.s = sv_calloc(cap, sizeof(SMSlot));
            if (batch.s) batch.cap = cap; else fail = "Out of memory";
        }
        for (int r = 0; r < nrows && !fail; r++) {
            if (r && !(r & 4095) && g_yield_hook && !ctx->trig_depth) g_yield_hook();   // (controlli: niente scritto)
            char key[KEY_BUF];
            if (!tuple_key(ts, rows[r], keys[k].cols, keys[k].n, key, sizeof(key))) {
                if (keys[k].primary) { snprintf(msg, mn, "Primary key column cannot be NULL"); fail = msg; }
                continue;
            }
            const RidList* l = mi_lookup(ix, key);
            // una riga sola (INSERT di una riga, LOAD DATA): nessun doppione nel lotto, niente mappa (era il 7% di MO1)
            SMSlot* sl = nrows > 1 ? sm_slot(&batch, key, false) : &(SMSlot){ NULL, -1 };
            if (!sl && nrows > 1) {
                size_t kl = strlen(key) + 1;
                char* kc = arena_alloc(&bk, kl);
                sl = kc ? sm_slot(&batch, memcpy(kc, key, kl), true) : NULL;
            }
            if (!sl) { fail = "Out of memory"; break; }
            if ((l && l->n > 0) || sl->val >= 0) {
                dup_message(ts, &keys[k], key, msg, mn);
                dup_record(ts, rows[r], keys[k].cols, keys[k].n);
                fail = msg;
                break;
            }
            sl->val = r;
        }
        sm_free(&batch);
        arena_free(&bk);
    }
    for (int fi = 0; g_fk_checks && fi < ts->num_constraints && !fail; fi++) {   // FOREIGN_KEY_CHECKS = 0: niente
        const Constraint* f = &ts->constraints[fi];
        if (f->kind != CONS_FOREIGN) continue;
        TableSchema* P = catalog_get_table(ctx->catalog, db->name, f->ref_table);
        int pcols[SV_MAX_KEY_COLS], fc[SV_MAX_KEY_COLS];
        if (!P || !fk_ref_cols(f, P, pcols)) { snprintf(msg, mn, "Table '%.64s' of foreign key '%.64s' not found", f->ref_table, f->name); return msg; }
        for (int k = 0; k < f->ncols; k++) fc[k] = f->cols[k];
        MemIndex* pix = mi_get_cols(ctx, db->name, P, pcols, f->ncols);
        if (!pix) return "Out of memory (foreign key index)";
        StrMap own = {0};                    // tabella che riferisce sé stessa: chiavi delle righe nuove
        if (P == ts)
            for (int r = 0; r < nrows; r++) {
                char key[KEY_BUF];
                if (tuple_key(ts, rows[r], pcols, f->ncols, key, sizeof(key)) && !sm_slot(&own, key, true)) { fail = "Out of memory"; break; }
            }
        for (int r = 0; r < nrows && !fail; r++) {
            char key[KEY_BUF];
            if (!tuple_key(ts, rows[r], fc, f->ncols, key, sizeof(key))) continue;     // con un NULL: non controllata
            const RidList* l = mi_lookup(pix, key);
            if ((l && l->n > 0) || (P == ts && sm_slot(&own, key, false))) continue;
            fk_message(ts, f, key, msg, mn);
            fail = msg;
        }
        sm_free(&own);
    }
    return fail;
}

// ── definizione dei vincoli (CREATE TABLE, ALTER TABLE ADD CONSTRAINT) ──

static bool types_compatible(DataType a, DataType b) {
    if (a == b) return true;
    if (is_int_type(a) && is_int_type(b)) return true;
    bool ta = a == SV_TYPE_VARCHAR || a == SV_TYPE_CHAR || a == SV_TYPE_TEXT;
    bool tb = b == SV_TYPE_VARCHAR || b == SV_TYPE_CHAR || b == SV_TYPE_TEXT;
    return ta && tb;
}

static bool cons_name_used(const TableSchema* ts, const char* name) {
    for (int i = 0; i < ts->num_constraints; i++) if (!strcasecmp(ts->constraints[i].name, name)) return true;
    return false;
}

// colonne -> posizioni (con controllo di esistenza e duplicati)
static const char* resolve_cols(const TableSchema* ts, char names[][SV_MAX_NAME_LEN], int n, uint8_t* out, char* msg, size_t mn) {
    if (n < 1) return "A key needs at least one column";
    for (int k = 0; k < n; k++) {
        int ci = catalog_get_col_index((TableSchema*)ts, names[k]);
        if (ci < 0) { snprintf(msg, mn, "Unknown column '%.64s' in the constraint", names[k]); return msg; }
        for (int j = 0; j < k; j++) if (out[j] == ci) { snprintf(msg, mn, "Column '%.64s' is listed twice in the constraint", names[k]); return msg; }
        if (ci > 255) {                  // le posizioni dei vincoli sono byte (catalogo v6): mai troncate
            snprintf(msg, mn, "Column '%.64s' is column %d: keys and constraints can use only the first 256 columns of a table", names[k], ci + 1);
            return msg;
        }
        out[k] = (uint8_t)ci;
    }
    return NULL;
}

// aggiunge a ts il vincolo d (parent: la tabella riferita, o ts stessa se si riferisce a sé)
const char* add_constraint(ExecCtx* ctx, Database* db, TableSchema* ts, ConstraintDef* d, char* msg, size_t mn) {
    if (ts->num_constraints >= SV_MAX_CONSTRAINTS) return "Too many constraints on the table (max 64)";
    if (!sv_name_ok_opt(d->name)) return "Invalid constraint name: it cannot contain a backtick (`) or a control character";
    Constraint c;
    memset(&c, 0, sizeof(c));
    c.kind = (uint8_t)d->kind;
    const char* prefix = d->kind == CONS_PRIMARY ? "pk" : d->kind == CONS_UNIQUE ? "uq" : d->kind == CONS_FOREIGN ? "fk" : "chk";
    if (d->name[0]) sv_strlcpy(c.name, sizeof(c.name), d->name);
    else for (int k = 1; ; k++) {
        snprintf(c.name, sizeof(c.name), "%s_%.40s_%d", prefix, ts->name, k);
        if (!cons_name_used(ts, c.name)) break;
    }
    if (cons_name_used(ts, c.name)) { snprintf(msg, mn, "A constraint named '%.64s' already exists", c.name); return msg; }

    if (d->kind == CONS_CHECK) {
        Source src;
        memset(&src, 0, sizeof(src));
        sv_strlcpy(src.name, sizeof(src.name), ts->name);
        sv_strlcpy(src.table, sizeof(src.table), ts->name);
        src.ts = ts;
        ASTExpr* e = compile_check(d->check, &src, msg, mn);
        if (!e) return msg;
        bool agg = expr_has_agg(e);
        ast_expr_free(e);
        if (agg) return "Aggregate functions are not allowed in CHECK";
        sv_strlcpy(c.check, sizeof(c.check), d->check);
    } else {
        if (resolve_cols(ts, d->cols, d->ncols, c.cols, msg, mn)) return msg;
        c.ncols = (uint8_t)d->ncols;
    }
    if (d->kind == CONS_PRIMARY) {
        KeyDef keys[SV_MAX_CONSTRAINTS + 1];
        int nk = table_keys(ts, keys, SV_MAX_CONSTRAINTS + 1);
        for (int k = 0; k < nk; k++) if (keys[k].primary) return "A table can have only one PRIMARY KEY";
    }
    if (d->kind == CONS_FOREIGN) {
        bool self = !strcasecmp(d->ref_table, ts->name);
        TableSchema* P = self ? ts : catalog_get_table(ctx->catalog, db->name, d->ref_table);
        if (!P && (g_fk_checks || d->nref != d->ncols)) { snprintf(msg, mn, "Referenced table '%.64s' not found", d->ref_table); return msg; }
        if (!P) {
            // SET FOREIGN_KEY_CHECKS = 0 (dump di MySQL): la tabella riferita viene creata più avanti; il
            // vincolo resta per nome e vale quando c'è (come in MySQL)
            sv_strlcpy(c.ref_table, sizeof(c.ref_table), d->ref_table);
            for (int k = 0; k < d->ncols; k++) sv_strlcpy(c.ref_cols[k], sizeof(c.ref_cols[k]), d->ref_cols[k]);
            c.on_delete = (uint8_t)d->on_delete;
            c.on_update = (uint8_t)d->on_update;
        } else {
        sv_strlcpy(c.ref_table, sizeof(c.ref_table), P->name);
        int pc[SV_MAX_KEY_COLS];
        int np = d->nref;
        if (np == 0) {                                          // REFERENCES t: la chiave primaria di t
            KeyDef keys[SV_MAX_CONSTRAINTS + 1];
            int nk = table_keys(P, keys, SV_MAX_CONSTRAINTS + 1);
            for (int k = 0; k < nk && !np; k++) if (keys[k].primary) { np = keys[k].n; memcpy(pc, keys[k].cols, sizeof(int) * (size_t)np); }
            if (!np) { snprintf(msg, mn, "Table '%.64s' has no primary key: list the referenced columns", P->name); return msg; }
        } else {
            for (int k = 0; k < np; k++) {
                pc[k] = catalog_get_col_index(P, d->ref_cols[k]);
                if (pc[k] < 0) { snprintf(msg, mn, "Unknown column '%.64s' in table '%.64s'", d->ref_cols[k], P->name); return msg; }
            }
        }
        if (np != d->ncols) { snprintf(msg, mn, "Foreign key '%.64s' has %d column(s) but references %d", c.name, d->ncols, np); return msg; }
        // le colonne riferite devono formare una chiave (PRIMARY KEY o UNIQUE) della tabella riferita
        KeyDef keys[SV_MAX_CONSTRAINTS + 1];
        int nk = table_keys(P, keys, SV_MAX_CONSTRAINTS + 1);
        bool is_key = false;
        for (int k = 0; k < nk && !is_key; k++) {
            if (keys[k].n != np) continue;
            bool all = true;
            for (int a = 0; a < np && all; a++) {
                bool in = false;
                for (int b = 0; b < np; b++) if (keys[k].cols[b] == pc[a]) in = true;
                all = in;
            }
            is_key = all;
        }
        if (!is_key) { snprintf(msg, mn, "The columns referenced by '%.64s' must be the PRIMARY KEY or a UNIQUE key of '%.64s'", c.name, P->name); return msg; }
        for (int k = 0; k < np; k++) {
            sv_strlcpy(c.ref_cols[k], sizeof(c.ref_cols[k]), P->columns[pc[k]].name);
            if (!types_compatible(ts->columns[c.cols[k]].type, P->columns[pc[k]].type)) {
                snprintf(msg, mn, "Column '%.64s' (%s) cannot reference '%.64s.%.64s' (%s): different types", ts->columns[c.cols[k]].name,
                         datatype_name(ts->columns[c.cols[k]].type), P->name, P->columns[pc[k]].name, datatype_name(P->columns[pc[k]].type));
                return msg;
            }
        }
        c.on_delete = (uint8_t)d->on_delete;
        c.on_update = (uint8_t)d->on_update;
        for (int k = 0; k < c.ncols; k++)
            if ((c.on_delete == FK_SET_NULL || c.on_update == FK_SET_NULL) && !ts->columns[c.cols[k]].nullable) {
                snprintf(msg, mn, "SET NULL is impossible: column '%.64s' is NOT NULL", ts->columns[c.cols[k]].name);
                return msg;
            }
        }
    }

    // i dati esistenti devono già rispettare il vincolo (ALTER TABLE ADD CONSTRAINT); con
    // FOREIGN_KEY_CHECKS = 0 le chiavi esterne non si verificano (come in MySQL)
    if ((ts->num_rows > 0 || ts->root_page_id) && !(d->kind == CONS_FOREIGN && !g_fk_checks)) {
        HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
        HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
        StrMap seen = {0};
        Checks ck;
        memset(&ck, 0, sizeof(ck));
        const char* fail = NULL;
        TableSchema* P = d->kind == CONS_FOREIGN ? catalog_get_table(ctx->catalog, db->name, c.ref_table) : NULL;
        int pcols[SV_MAX_KEY_COLS], cc[SV_MAX_KEY_COLS];
        for (int k = 0; k < c.ncols; k++) cc[k] = c.cols[k];
        MemIndex* pix = NULL;
        if (P && fk_ref_cols(&c, P, pcols)) pix = mi_get_cols(ctx, db->name, P, pcols, c.ncols);
        if (d->kind == CONS_CHECK) {
            ck.ts = ts;
            sv_strlcpy(ck.src.name, sizeof(ck.src.name), ts->name);
            sv_strlcpy(ck.src.table, sizeof(ck.src.table), ts->name);
            ck.src.ts = ts;
            ck.e[0] = compile_check(c.check, &ck.src, msg, mn);
            ck.c[0] = &c;
            ck.n = ck.e[0] ? 1 : 0;
            if (!ck.n) fail = msg;
        }
        Tuple* t;
        RID rid;
        while (!fail && scan && (t = heap_scan_next(scan, &rid)) != NULL) {
            char key[KEY_BUF];
            if (d->kind == CONS_CHECK) fail = checks_eval(&ck, t, msg, mn);
            else if (d->kind == CONS_FOREIGN) {
                if (tuple_key(ts, t, cc, c.ncols, key, sizeof(key)) && (!pix || !mi_lookup(pix, key) || !mi_lookup(pix, key)->n)) {
                    snprintf(msg, mn, "Existing rows violate the foreign key '%.64s' (for example %.100s)", c.name, key);
                    fail = msg;
                }
            } else {
                if (!tuple_key(ts, t, cc, c.ncols, key, sizeof(key))) {
                    if (d->kind == CONS_PRIMARY) fail = "Existing rows have NULL in the primary key columns";
                } else {
                    SMSlot* sl = sm_slot(&seen, key, true);
                    if (!sl) fail = "Out of memory";
                    else if (sl->val >= 0) { snprintf(msg, mn, "Existing rows have duplicate values for the new key (%.100s)", key); fail = msg; }
                    else sl->val = 1;
                }
            }
            tuple_free(t);
        }
        if (scan) heap_scan_close(scan);
        free(hf);
        sm_free(&seen);
        checks_free(&ck);
        if (fail) return fail;
    }

    Constraint* slot = schema_add_constraint(ts);
    if (!slot) return "Too many constraints on the table (max 64) or out of memory";
    *slot = c;
    if (d->kind == CONS_PRIMARY)
        for (int k = 0; k < c.ncols; k++) { ts->columns[c.cols[k]].primary_key = true; ts->columns[c.cols[k]].nullable = false; }
    if (d->kind == CONS_UNIQUE && c.ncols == 1) ts->columns[c.cols[0]].unique = true;
    mi_invalidate_table(db->name, ts->name);
    return NULL;
}

// la tabella ts è riferita da una chiave esterna di un'altra tabella? (nome del vincolo)
static const Constraint* referenced_by(Database* db, const TableSchema* ts, const TableSchema** child) {
    for (int i = 0; i < db->num_tables; i++) {
        const TableSchema* C = db->tables[i];
        if (C == ts) continue;
        for (int k = 0; k < C->num_constraints; k++)
            if (C->constraints[k].kind == CONS_FOREIGN && !strcasecmp(C->constraints[k].ref_table, ts->name)) {
                if (child) *child = C;
                return &C->constraints[k];
            }
    }
    return NULL;
}

// ── USE, indici, viste, TRUNCATE, EXPLAIN ──
static QueryResult* exec_use(ExecCtx* ctx, ASTNode* n) {
    if (catalog_use_db(ctx->catalog, n->use_stmt.db_name) != SV_OK)
        return result_error_msg("Database not found");
    return result_ok_msg(0);
}

static QueryResult* exec_create_index(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");

    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->create_index.table_name);
    if (!ts) return result_error_msg("Table not found");

    char cols[SV_MAX_KEY_COLS][SV_MAX_NAME_LEN];                  // copia: le parti (espressione) prendono il nome della colonna nascosta
    int nc = n->create_index.ncols > 0 ? n->create_index.ncols : 1;
    for (int k = 0; k < nc; k++)
        sv_strlcpy(cols[k], sizeof(cols[k]), n->create_index.ncols > 0 ? n->create_index.cols[k] : n->create_index.col_name);
    for (int k = 0; k < nc; k++)
        if (cols[k][0] != FUNC_KEY_MARK && catalog_get_col_index(ts, cols[k]) < 0) return unknown_column_error(cols[k], "CREATE INDEX");
    for (int i = 0; i < ts->num_indexes; i++)
        if (!strcasecmp(ts->indexes[i].name, n->create_index.index_name))
            return result_error_msg("An index with this name already exists on the table");
    if (ts->num_indexes >= SV_MAX_INDEXES) return result_error_msg("Too many indexes on this table (max 64)");
    if (!sv_name_ok_opt(n->create_index.index_name)) return bad_name_error("index");
    char msg[300];
    const char* fail = func_index_columns(ctx, db->name, ts->name, n->create_index.index_name, n->create_index.fulltext, cols, nc, msg, sizeof msg);
    if (fail) return result_error_msg(fail);

    Index idx;
    memset(&idx, 0, sizeof(idx));
    sv_strlcpy(idx.name, sizeof(idx.name), n->create_index.index_name);
    sv_strlcpy(idx.col_name, sizeof(idx.col_name), cols[0]);
    snprintf(idx.type, sizeof(idx.type), "%s", n->create_index.fulltext == 2 ? "SPATIAL" : "BTREE");
    idx.fulltext = n->create_index.fulltext; idx.invisible = n->create_index.invisible;
    if (nc > 1) {                                                  // tutte le colonne, come KEY in CREATE TABLE
        idx.ncols = (uint8_t)nc;
        for (int k = 0; k < nc; k++) sv_strlcpy(idx.cols[k], sizeof(idx.cols[k]), cols[k]);
    }

    if (catalog_add_index(ctx->catalog, db->name, n->create_index.table_name, &idx) != SV_OK)
        return result_error_msg("Failed to create index");

    mi_index_changed(db->name, ts->name);    // un indice in memoria nuovo si costruisce al primo utilizzo

    return result_ok_msg(0);
}

static QueryResult* exec_drop_index(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->drop_index.table_name);
    if (!ts) return result_error_msg("Table not found");
    for (int i = 0; i < ts->num_indexes; i++) {
        if (strcasecmp(ts->indexes[i].name, n->drop_index.index_name) == 0) {
            Index gone = ts->indexes[i];
            mi_index_changed(db->name, ts->name);
            memmove(&ts->indexes[i], &ts->indexes[i+1], (ts->num_indexes - i - 1) * sizeof(Index));
            ts->num_indexes--;
            func_index_drop_hidden(ctx, db->name, ts->name, &gone);   // le colonne nascoste di un indice funzionale
            return result_ok_msg(0);
        }
    }
    // indice creato con CREATE UNIQUE INDEX: è un vincolo UNIQUE con quel nome
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_UNIQUE && !strcasecmp(ts->constraints[k].name, n->drop_index.index_name)) {
            ASTNode alt;
            memset(&alt, 0, sizeof(alt));
            alt.type = NODE_ALTER_TABLE;
            sv_strlcpy(alt.alter_table.table_name, sizeof(alt.alter_table.table_name), ts->name);
            sv_strlcpy(alt.alter_table.drop_constraint, sizeof(alt.alter_table.drop_constraint), n->drop_index.index_name);
            return exec_alter_table(ctx, &alt);
        }
    return result_error_msg("Index not found");
}

// la definizione di una vista funziona? (piano della SELECT, senza eseguirla); NULL o il messaggio
static const char* view_check(ExecCtx* ctx, const char* def, char* msg, size_t mn) {
    TokenList* tk = lexer_tokenize(def);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    const char* fail = NULL;
    if (!pr || !pr->success || pr->count != 1 || pr->statements[0]->type != NODE_SELECT) {
        snprintf(msg, mn, "Invalid view: %.250s", pr && !pr->success ? pr->error : "not a single SELECT");
        fail = msg;
    } else {
        QueryResult* r = run_select_ex(ctx, pr->statements[0], 0, true, false);
        if (!r || !r->success) { snprintf(msg, mn, "Invalid view: %.250s", r ? r->error : "out of memory"); fail = msg; }
        db_result_free(r);
    }
    if (pr) parse_result_free(pr);
    if (tk) lexer_free(tk);
    return fail;
}

// CREATE [OR REPLACE] VIEW / ALTER VIEW. Una vista sostituita resta al suo posto nel catalogo
static QueryResult* exec_create_view(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    const char* name = n->create_view.view_name;
    char msg[400];
    if (!sv_name_ok(name)) return bad_name_error("view");
    if (catalog_get_table(ctx->catalog, db->name, name)) {
        snprintf(msg, sizeof(msg), "Table '%.64s' already exists", name);
        return result_error_msg(msg);
    }
    ViewSchema* old = catalog_get_view(ctx->catalog, db->name, name);
    if (old && !n->create_view.replace && !n->create_view.alter) {
        snprintf(msg, sizeof(msg), "View '%.64s' already exists (use CREATE OR REPLACE VIEW)", name);
        return result_error_msg(msg);
    }
    if (!old && n->create_view.alter) { snprintf(msg, sizeof(msg), "View '%.64s' not found", name); return result_error_msg(msg); }
    // durante il controllo la vista non esiste: una definizione che la usa (anche passando da
    // un'altra vista) viene rifiutata invece di creare un ciclo
    char saved[SV_MAX_NAME_LEN];
    if (old) { memcpy(saved, old->name, sizeof(saved)); old->name[0] = '\0'; }
    const char* fail = view_check(ctx, n->create_view.definition, msg, sizeof(msg));
    if (old) memcpy(old->name, saved, sizeof(saved));
    if (fail) return result_error_msg(fail);
    if (old) {
        sv_strlcpy(old->definition, sizeof(old->definition), n->create_view.definition);
        return result_ok_msg(0);
    }
    ViewSchema* vs = sv_calloc(1, sizeof(ViewSchema));
    if (!vs) return result_error_msg("Out of memory");
    sv_strlcpy(vs->name, sizeof(vs->name), name);
    sv_strlcpy(vs->definition, sizeof(vs->definition), n->create_view.definition);
    int rc = catalog_add_view(ctx->catalog, db->name, vs);
    free(vs);
    if (rc != SV_OK) return result_error_msg("Failed to create view (too many views?)");
    return result_ok_msg(0);
}

static QueryResult* exec_drop_view(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    if (catalog_drop_view(ctx->catalog, db->name, n->drop_view.view_name) != SV_OK)
        return result_error_msg("View not found");
    return result_ok_msg(0);
}

static QueryResult* exec_truncate(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->delete_stmt.table_name);
    if (!ts) return result_error_msg("Table not found");
    const TableSchema* child = NULL;
    const Constraint* ref = referenced_by(db, ts, &child);
    if (ref) {
        char msg[300];
        snprintf(msg, sizeof(msg), "Cannot truncate '%.64s': it is referenced by the foreign key '%.64s' of table '%.64s' (use DELETE)",
                 ts->name, ref->name, child->name);
        return result_error_msg(msg);
    }
    // P1.11: una pagina radice nuova e vuota (nel log), la catena vecchia liberata come quella di un DROP TABLE
    // quando il record del catalogo è su disco. Prima: ogni riga cancellata senza record nel log (dopo una caduta
    // tornavano) e un passaggio su tutta la tabella
    uint32_t root, old_root = ts->root_page_id;
    if (new_root_page(ctx, &root) != SV_OK) return result_error_msg("Cannot allocate a page");
    int affected = ts->num_rows > (uint64_t)INT32_MAX ? INT32_MAX : (int)ts->num_rows;
    ts->root_page_id = root;
    ts->num_pages = 1;
    ts->num_rows = 0;
    mi_invalidate_table(db->name, ts->name);
    heap_cache_forget(ctx->bp, old_root);
    if (old_root && g_drop_hook) g_drop_hook(old_root);
    return result_ok_msg(affected);
}

// EXPLAIN FORMAT=JSON: la tabella del piano come {"query_plan": [ {step, depth, operation, details, estimated_rows,
// actual_rows}, ... ]} in una sola riga (depth = rientro: i passi di una subquery o di un ramo sono più a destra)
static void js_str(char** b, size_t* l, size_t* cap, const char* s) {
    size_t need = *l + strlen(s) * 6 + 8;
    if (need > *cap) { *cap = need * 2; *b = sv_realloc(*b, *cap); }
    char* o = *b + *l;
    *o++ = '"';
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p == '"' || *p == '\\') { *o++ = '\\'; *o++ = (char)*p; }
        else if (*p < 0x20) o += sprintf(o, "\\u%04x", *p);
        else *o++ = (char)*p;
    }
    *o++ = '"';
    *l = (size_t)(o - *b);
    (*b)[*l] = '\0';
}
static void js_raw(char** b, size_t* l, size_t* cap, const char* s) {
    size_t n = strlen(s);
    if (*l + n + 1 > *cap) { *cap = (*l + n + 1) * 2; *b = sv_realloc(*b, *cap); }
    memcpy(*b + *l, s, n + 1);
    *l += n;
}

static QueryResult* explain_json(QueryResult* t) {
    if (!t || !t->success) return t;
    size_t l = 0, cap = 1024;
    char* b = sv_malloc(cap);
    b[0] = '\0';
    js_raw(&b, &l, &cap, "{\"query_plan\": [");
    for (int i = 0; i < t->num_rows; i++) {
        const Row* r = &t->rows[i];
        const char* op = r->cells[1].value ? r->cells[1].value : "";
        int depth = 0;
        while (op[0] == ' ') { op++; depth++; }
        char num[96];
        snprintf(num, sizeof(num), "%s{\"step\": %s, \"depth\": %d, \"operation\": ", i ? ", " : "", r->cells[0].value, depth / 4);
        js_raw(&b, &l, &cap, num);
        js_str(&b, &l, &cap, op);
        js_raw(&b, &l, &cap, ", \"details\": ");
        js_str(&b, &l, &cap, r->cells[2].value ? r->cells[2].value : "");
        snprintf(num, sizeof(num), ", \"estimated_rows\": %s", r->cells[3].is_null ? "null" : r->cells[3].value);
        js_raw(&b, &l, &cap, num);
        if (t->num_cols > 4) {
            snprintf(num, sizeof(num), ", \"actual_rows\": %s", r->cells[4].is_null ? "null" : r->cells[4].value);
            js_raw(&b, &l, &cap, num);
        }
        js_raw(&b, &l, &cap, "}");
    }
    js_raw(&b, &l, &cap, "]}");
    QueryResult* out = sv_calloc(1, sizeof(QueryResult));
    out->success = true;
    out->num_cols = 1;
    out->col_names = sv_calloc(1, sizeof(char*));
    out->col_types = sv_calloc(1, sizeof(char*));
    out->col_names[0] = sv_strdup("EXPLAIN");
    out->col_types[0] = sv_strdup("JSON");
    out->rows = sv_calloc(1, sizeof(Row));
    const char* vals[1] = { b };
    static const CellType ty[1] = { CELL_TYPE_STRING };
    if (db_row_set(&out->rows[0], 1, vals, ty)) out->num_rows = 1;
    free(b);
    db_result_free(t);
    return out;
}

static QueryResult* exec_explain(ExecCtx* ctx, ASTNode* n) {
    ASTNode* stmt = (ASTNode*)n->explain.stmt;
    if (!stmt || stmt->type != NODE_SELECT) return result_error_msg("EXPLAIN works with SELECT statements");
    ctx->timed = n->explain.analyze;
    QueryResult* r = run_select_ex(ctx, stmt, 0, true, n->explain.analyze);
    ctx->timed = false;
    return n->explain.json ? explain_json(r) : r;
}

// IF EXISTS / IF NOT EXISTS: l'oggetto manca (DROP) o c'è già (CREATE) -> nulla da fare
static bool if_exists_noop(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    const char* dbn = db ? db->name : "";
    switch (n->type) {
        case NODE_DROP_DB:      return !catalog_get_db(ctx->catalog, n->drop_db.db_name);
        case NODE_CREATE_DB:    return catalog_get_db(ctx->catalog, n->create_db.db_name) != NULL;
        case NODE_DROP_TABLE:   return db && !catalog_get_table(ctx->catalog, dbn, n->drop_table.table_name);
        case NODE_CREATE_TABLE: return db && catalog_get_table(ctx->catalog, dbn, n->create_table.table_name);
        case NODE_DROP_VIEW:    return db && !catalog_get_view(ctx->catalog, dbn, n->drop_view.view_name);
        case NODE_CREATE_VIEW:  return db && catalog_get_view(ctx->catalog, dbn, n->create_view.view_name);
        case NODE_DROP_PROCEDURE: return db && !find_procedure(db, n->drop_trigger.name);
        case NODE_CREATE_PROCEDURE: {
            if (!db) return false;
            for (int i = 0; i < db->num_routines; i++) if (!strcasecmp(db->routines[i].name, n->create_trigger.name)) return true;
            return false;
        }
        case NODE_DROP_TRIGGER: case NODE_CREATE_TRIGGER: {
            if (!db) return false;
            const char* nm = n->type == NODE_DROP_TRIGGER ? n->drop_trigger.name : n->create_trigger.name;
            bool found = false;
            for (int i = 0; i < db->num_triggers; i++) if (!strcasecmp(db->triggers[i].name, nm)) found = true;
            return n->type == NODE_DROP_TRIGGER ? !found : found;
        }
        case NODE_DROP_INDEX: case NODE_CREATE_INDEX: {
            if (!db) return false;
            const char* tn = n->type == NODE_DROP_INDEX ? n->drop_index.table_name : n->create_index.table_name;
            const char* in = n->type == NODE_DROP_INDEX ? n->drop_index.index_name : n->create_index.index_name;
            TableSchema* ts = catalog_get_table(ctx->catalog, dbn, tn);
            bool found = false;
            for (int i = 0; ts && i < ts->num_indexes; i++) if (!strcasecmp(ts->indexes[i].name, in)) found = true;
            return n->type == NODE_DROP_INDEX ? !found : found;
        }
        default: return false;
    }
}

static QueryResult* executor_run_impl(ExecCtx* ctx, ASTNode* stmt);

// i testi calcolati restano validi per tutto lo statement (anche dentro i trigger, che
// rientrano qui): l'arena si libera solo all'uscita dal livello più esterno


// ── variabili di sessione, MERGE, RETURNING, dispatch ──
// SET @a = espr, @b := espr (variabili di sessione)
QueryResult* executor_set_session_vars(ExecCtx* ctx, ASTNode* stmt) {
    for (int k = 0; k < stmt->set_n; k++) {
        BindCtx b;
        memset(&b, 0, sizeof(b));
        b.mode = BIND_ROW; b.clause = "SET"; b.x = ctx; b.outer = ctx->trig_bind;
        bind_expr(stmt->set_exprs[k], &b);
        if (b.err[0]) return result_error_msg(b.err);
        EvalCtx ec;
        memset(&ec, 0, sizeof(ec));
        ec.x = ctx; ec.outer = ctx->trig_eval;
        EvalVal v;
        eval_expr(stmt->set_exprs[k], &ec, &v);
        if (ec.err[0]) return result_error_msg(ec.err);
        if (!strcmp(stmt->set_names[k], "@@sql_mode")) { sql_mode_set(v.null ? NULL : ev_s(&v)); continue; }   // (NULL = DEFAULT)
        uservar_set(stmt->set_names[k], &v);
    }
    return result_ok_msg(0);
}

static QueryResult* executor_run_impl(ExecCtx* ctx, ASTNode* stmt);
static QueryResult* exec_merge(ExecCtx* ctx, ASTNode* n);

// testo SQL di un solo statement, eseguito qui (MERGE)
static QueryResult* run_sql_text(ExecCtx* ctx, const char* sql) {
    TokenList* tk = lexer_tokenize(sql);
    ParseResult* pr = tk ? parser_parse(tk) : NULL;
    QueryResult* r;
    if (!pr || !pr->success || pr->count != 1) {
        char m[400];
        snprintf(m, sizeof(m), "MERGE: %.300s", pr ? pr->error : "out of memory");
        r = result_error_msg(m);
    } else r = executor_run(ctx, pr->statements[0]);
    parse_result_free(pr);
    lexer_free(tk);
    return r;
}

// valore come letterale SQL (apici e backslash raddoppiati)
void sql_literal(TextBuf* tb, const Cell* c) {
    if (c->is_null) { tb_put(tb, "NULL", 4); return; }
    tb_put(tb, "'", 1);
    for (const char* p = c->value ? c->value : ""; *p; p++) {
        if (*p == '\'' || *p == '\\') tb_put(tb, p, 1);
        tb_put(tb, p, 1);
    }
    tb_put(tb, "'", 1);
}

// MERGE INTO t USING s ON cond WHEN ...: le righe di s senza corrispondenza si calcolano prima (sul contenuto
// iniziale di t), poi UPDATE / DELETE delle righe con corrispondenza, poi gli INSERT
static QueryResult* exec_merge(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    const char* T = n->merge.target;
    const char* ta = n->merge.talias;
    size_t cap = SV_MAX_SQL_LEN;
    char* q = sv_malloc(cap);
    if (!q) return result_error_msg("Out of memory");
    long long affected = 0;
    QueryResult* fail = NULL;
    // 1. righe nuove (NOT MATCHED): valori calcolati adesso
    QueryResult** ins = sv_calloc((size_t)n->merge.nwhen + 1, sizeof(QueryResult*));   // una per clausola WHEN
    if (!ins) { free(q); return result_error_msg("Out of memory"); }
    for (int w = 0; w < n->merge.nwhen && !fail; w++) {
        MergeWhen* c = &n->merge.when[w];
        if (c->kind != 2) continue;
        TextBuf tb = {0};
        tb_put(&tb, "SELECT ", 7);
        for (int k = 0; k < c->n; k++) { if (k) tb_put(&tb, ", ", 2); tb_put(&tb, c->vals[k], strlen(c->vals[k])); }
        snprintf(q, cap, " FROM %s WHERE NOT EXISTS (SELECT 1 FROM `%s` AS `%s` WHERE %s)%s%s%s",
                 n->merge.source, T, ta, n->merge.on, c->cond ? " AND (" : "", c->cond ? c->cond : "", c->cond ? ")" : "");
        tb_put(&tb, q, strlen(q));
        if (tb.oom || !tb.p) { free(tb.p); fail = result_error_msg("Out of memory"); break; }
        ins[w] = run_sql_text(ctx, tb.p);
        free(tb.p);
        if (!ins[w] || !ins[w]->success) { fail = ins[w]; ins[w] = NULL; }
    }
    // 2. righe con corrispondenza: la prima clausola WHEN MATCHED che vale
    TextBuf prev = {0};                                   // condizioni delle clausole precedenti
    for (int w = 0; w < n->merge.nwhen && !fail; w++) {
        MergeWhen* c = &n->merge.when[w];
        if (c->kind == 2) continue;
        char extra[SV_MAX_SQL_LEN / 4];
        snprintf(extra, sizeof(extra), "%s%s%s%s%s%s", c->cond ? " AND (" : "", c->cond ? c->cond : "", c->cond ? ")" : "",
                 prev.p ? " AND NOT (" : "", prev.p ? prev.p : "", prev.p ? ")" : "");
        TextBuf tb = {0};
        if (c->kind == 1) {
            snprintf(q, cap, "DELETE FROM `%s` AS `%s` WHERE EXISTS (SELECT 1 FROM %s WHERE (%s)%s)", T, ta, n->merge.source, n->merge.on, extra);
            tb_put(&tb, q, strlen(q));
        } else {
            snprintf(q, cap, "UPDATE `%s` AS `%s` SET ", T, ta);
            tb_put(&tb, q, strlen(q));
            for (int k = 0; k < c->n; k++) {
                snprintf(q, cap, "%s`%s` = (SELECT %s FROM %s WHERE (%s)%s LIMIT 1)", k ? ", " : "", c->cols[k], c->vals[k],
                         n->merge.source, n->merge.on, extra);
                tb_put(&tb, q, strlen(q));
            }
            snprintf(q, cap, " WHERE EXISTS (SELECT 1 FROM %s WHERE (%s)%s)", n->merge.source, n->merge.on, extra);
            tb_put(&tb, q, strlen(q));
        }
        if (tb.oom || !tb.p) { free(tb.p); fail = result_error_msg("Out of memory"); break; }
        QueryResult* r = run_sql_text(ctx, tb.p);
        free(tb.p);
        if (!r || !r->success) { fail = r; break; }
        affected += r->rows_affected;
        db_result_free(r);
        // le clausole dopo valgono solo per le righe che questa non ha preso
        char one[SV_MAX_SQL_LEN / 4];
        snprintf(one, sizeof(one), "EXISTS (SELECT 1 FROM %s WHERE (%s)%s%s%s)", n->merge.source, n->merge.on,
                 c->cond ? " AND (" : "", c->cond ? c->cond : "", c->cond ? ")" : "");
        if (prev.p) tb_put(&prev, " OR ", 4);
        tb_put(&prev, one, strlen(one));
    }
    free(prev.p);
    // 3. INSERT delle righe senza corrispondenza
    for (int w = 0; w < n->merge.nwhen && !fail; w++) {
        MergeWhen* c = &n->merge.when[w];
        if (c->kind != 2 || !ins[w] || ins[w]->num_rows == 0) continue;
        TextBuf tb = {0};
        snprintf(q, cap, "INSERT INTO `%s` ", T);
        tb_put(&tb, q, strlen(q));
        if (c->has_cols) {
            tb_put(&tb, "(", 1);
            for (int k = 0; k < c->ncols; k++) { if (k) tb_put(&tb, ", ", 2); tb_put(&tb, "`", 1); tb_put(&tb, c->cols[k], strlen(c->cols[k])); tb_put(&tb, "`", 1); }
            tb_put(&tb, ") ", 2);
        }
        tb_put(&tb, "VALUES ", 7);
        for (int r = 0; r < ins[w]->num_rows; r++) {
            tb_put(&tb, r ? ", (" : "(", r ? 3 : 1);
            for (int k = 0; k < ins[w]->num_cols; k++) { if (k) tb_put(&tb, ", ", 2); sql_literal(&tb, &ins[w]->rows[r].cells[k]); }
            tb_put(&tb, ")", 1);
        }
        if (tb.oom || !tb.p) { free(tb.p); fail = result_error_msg("Out of memory"); break; }
        QueryResult* r = run_sql_text(ctx, tb.p);
        free(tb.p);
        if (!r || !r->success) { fail = r; break; }
        affected += r->rows_affected;
        db_result_free(r);
    }
    for (int w = 0; w < n->merge.nwhen; w++) db_result_free(ins[w]);
    free(ins);
    free(q);
    if (fail) return fail;
    return result_ok_msg((int)affected);
}

// INSERT / UPDATE / DELETE ... RETURNING: lo statement, poi le espressioni sulle righe scritte (nuove; vecchie per DELETE)
static QueryResult* exec_returning(ExecCtx* ctx, ASTNode* stmt) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    const char* tname = stmt->type == NODE_INSERT ? stmt->insert_stmt.table_name
                      : stmt->type == NODE_UPDATE ? stmt->update_stmt.table_name : stmt->delete_stmt.table_name;
    if (stmt->type == NODE_UPDATE && stmt->update_stmt.multi_from) return result_error_msg("RETURNING is not supported with UPDATE ... ORDER BY / LIMIT or joins");
    if (stmt->type == NODE_DELETE && stmt->delete_stmt.multi_from) return result_error_msg("RETURNING is not supported with DELETE ... ORDER BY / LIMIT or joins");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, tname);
    if (!ts) return executor_run_impl(ctx, stmt);              // il messaggio d'errore giusto
    {   // le colonne del risultato (* = tutte): oltre SV_MAX_COLUMNS erano tagliate senza errore; si controlla prima
        // di scrivere, così lo statement non gira
        long tot = 0;
        for (int k = 0; k < stmt->nret; k++) tot += stmt->returning[k]->type == EXPR_STAR ? ts->num_columns : 1;
        if (tot > SV_MAX_COLUMNS) {
            char m[80];
            snprintf(m, sizeof(m), "Too many RETURNING columns (max %d)", SV_MAX_COLUMNS);
            return result_error_msg(m);
        }
    }
    RetCapture saved = g_cap;
    memset(&g_cap, 0, sizeof(g_cap));
    g_cap.on = true;
    g_cap.depth = ctx->trig_depth;
    sv_strlcpy(g_cap.table, sizeof(g_cap.table), ts->name);
    int nret = stmt->nret;
    stmt->nret = 0;                                             // lo statement normale
    QueryResult* r = executor_run_impl(ctx, stmt);
    stmt->nret = nret;
    RetCapture cap = g_cap;
    g_cap = saved;
    QueryResult* out = NULL;
    if (r && r->success) {
        ts = catalog_get_table(ctx->catalog, db->name, tname);
        Source s;
        memset(&s, 0, sizeof(s));
        sv_strlcpy(s.name, sizeof(s.name), ts->name);
        sv_strlcpy(s.table, sizeof(s.table), ts->name);
        s.ts = ts;
        BindCtx b;
        memset(&b, 0, sizeof(b));
        b.src = &s; b.nsrc = 1; b.mode = BIND_ROW; b.x = ctx; b.outer = ctx->trig_bind; b.clause = "RETURNING";
        // colonne: * diventa tutte le colonne della tabella. Gli array per colonna stanno nell'heap: sullo stack
        // erano 168 KB (CR-M1)
        struct RetCols {
            ASTExpr* cols[SV_MAX_COLUMNS];
            char names[SV_MAX_COLUMNS][SV_MAX_ALIAS_LEN];
            ASTExpr* owned[SV_MAX_COLUMNS];
            const char* np[SV_MAX_COLUMNS];
            bool all_int[SV_MAX_COLUMNS], all_num[SV_MAX_COLUMNS];
            char* vals[SV_MAX_COLUMNS];
        }* rc = sv_calloc(1, sizeof(struct RetCols));
        ASTExpr** cols = rc->cols;
        char (*names)[SV_MAX_ALIAS_LEN] = rc->names;
        ASTExpr** owned = rc->owned;
        int nc = 0;
        int nown = 0;
        for (int k = 0; k < nret && nc < SV_MAX_COLUMNS; k++) {
            ASTExpr* e = stmt->returning[k];
            if (e->type == EXPR_STAR) {
                for (int ci = 0; ci < ts->num_columns && nc < SV_MAX_COLUMNS; ci++) {
                    if (ts->columns[ci].flags & COLF_HIDDEN) continue;
                    ASTExpr* c = sv_calloc(1, sizeof(ASTExpr));
                    if (!c) break;
                    c->type = EXPR_COLUMN;
                    sv_strlcpy(c->col_name, sizeof(c->col_name), ts->columns[ci].name);
                    owned[nown++] = c;
                    sv_strlcpy(names[nc], sizeof(names[nc]), ts->columns[ci].name);
                    cols[nc++] = c;
                }
                continue;
            }
            if (e->alias[0]) sv_strlcpy(names[nc], sizeof(names[nc]), e->alias);
            else if (e->type == EXPR_COLUMN) sv_strlcpy(names[nc], sizeof(names[nc]), e->col_name);
            else ast_expr_format(e, names[nc], sizeof(names[nc]));
            cols[nc++] = e;
        }
        for (int k = 0; k < nc; k++) bind_expr(cols[k], &b);
        if (b.err[0]) out = result_error_msg(b.err);
        else {
            const char** np = rc->np;
            for (int k = 0; k < nc; k++) np[k] = names[k];
            out = text_result(nc, np);
            EvalCtx ec;
            memset(&ec, 0, sizeof(ec));
            Tuple* cur[1];
            ec.src = &s; ec.nsrc = 1; ec.cur = cur; ec.x = ctx; ec.outer = ctx->trig_eval;
            int cap_rows = 0;
            bool* all_int = rc->all_int;
            bool* all_num = rc->all_num;
            for (int k = 0; k < nc; k++) all_int[k] = all_num[k] = true;
            for (int i = 0; out && i < cap.n; i++) {
                cur[0] = cap.v[i];
                char** vals = rc->vals;
                memset(vals, 0, sizeof(rc->vals));
                for (int k = 0; k < nc; k++) {
                    EvalVal v;
                    eval_expr(cols[k], &ec, &v);
                    if (!v.null && !v.is_int) all_int[k] = false;
                    if (!v.null && !v.is_num) all_num[k] = false;
                    vals[k] = v.null ? NULL : sv_strdup(ev_s(&v));
                }
                if (ec.err[0]) { for (int k = 0; k < nc; k++) free(vals[k]); db_result_free(out); out = result_error_msg(ec.err); break; }
                text_row(out, &cap_rows, (const char* const*)vals);
                for (int k = 0; k < nc; k++) free(vals[k]);
            }
            for (int k = 0; out && out->success && k < nc; k++) {      // tipi: delle colonne, o dai valori
                const char* ty = cols[k]->type == EXPR_COLUMN && cols[k]->bound > 0 && cols[k]->outer == 0
                                 ? datatype_name(ts->columns[BOUND_COL(cols[k]->bound)].type)
                                 : cap.n && all_int[k] ? "BIGINT" : cap.n && all_num[k] ? "FLOAT" : "VARCHAR";
                free(out->col_types[k]);
                out->col_types[k] = sv_strdup(ty);
            }
            if (out && out->success) out->rows_affected = r->rows_affected;
        }
        for (int k = 0; k < nown; k++) ast_expr_free(owned[k]);
        free(rc);
        db_result_free(r);
    } else out = r;
    for (int i = 0; i < cap.n; i++) tuple_free(cap.v[i]);
    free(cap.v);
    return out;
}

QueryResult* executor_run(ExecCtx* ctx, ASTNode* stmt) {
    if (g_run_depth == 0) heap_damage_clear();
    sv_scan_abort(NULL);
    g_stmt_gen++;
    g_run_depth++;
    g_select_total = -1;
    QueryResult* r = stmt->nret > 0 ? exec_returning(ctx, stmt) : executor_run_impl(ctx, stmt);
    bool show_warnings = stmt->type == NODE_SHOW &&
                         (!strcmp(stmt->select_stmt.table_name, "WARNINGS") || !strcmp(stmt->select_stmt.table_name, "ERRORS"));
    if (--g_run_depth == 0) {
        if (!show_warnings) executor_warnings_finish();   // (P4.5) SHOW WARNINGS legge quelle dello statement prima
        arena_free(text_arena());
        eval_ft_release();
        char dm[200];
        if (heap_damage(dm, sizeof(dm)) && (!r || r->success)) {   // pagina danneggiata: mai un risultato parziale
            if (r) db_result_free(r);
            r = result_error_msg(dm);
        }
        const char* why = sv_scan_abort_why();          // scansione fermata da un errore certo: il suo messaggio
        if (why && r && !r->success && !strncmp(r->error, "Query cancelled", 15)) sv_strlcpy(r->error, sizeof(r->error), why);
        sv_scan_abort(NULL);                            // finito lo statement: le altre scansioni del thread ripartono
        // FOUND_ROWS() e ROW_COUNT() riguardano lo statement di primo livello (come in MySQL)
        if (r && r->success && stmt->type == NODE_SELECT)
            g_found_rows = stmt->select_stmt.calc_found && g_select_total >= 0 ? g_select_total
                         : r->streamed ? r->streamed_rows : r->num_rows;     // (P1.17: righe mandate a blocchi: num_rows è 0)
        if (r && r->success) {
            bool dml = stmt->type == NODE_INSERT || stmt->type == NODE_UPDATE || stmt->type == NODE_DELETE ||
                       stmt->type == NODE_LOAD_DATA;
            g_row_count = dml ? r->rows_affected : stmt->type == NODE_SELECT ? -1 : 0;
        }
    }
    return r;
}

static QueryResult* executor_run_impl(ExecCtx* ctx, ASTNode* stmt) {
    if (!ctx || !stmt) return result_error_msg("Invalid executor context");
    if (stmt->if_exists && if_exists_noop(ctx, stmt)) return result_ok_msg(0);

    switch (stmt->type) {
        case NODE_CREATE_DB:    return exec_create_db(ctx, stmt);
        case NODE_DROP_DB:      return exec_drop_db(ctx, stmt);
        case NODE_CREATE_TABLE: return exec_create_table(ctx, stmt);
        case NODE_DROP_TABLE: {
            // in una routine si eliminano solo le tabelle TEMPORARY che le routine hanno creato
            Database* cdb = catalog_current_db(ctx->catalog);
            if (ctx->routine) {                  // ogni tabella della lista, non solo la prima
                for (int k = -1; k < stmt->drop_table.nmore; k++) {
                    const char* tn = k < 0 ? stmt->drop_table.table_name : stmt->drop_table.more[k];
                    if (cdb && rt_is_temp(cdb->name, tn)) continue;
                    if (stmt->if_exists && cdb && !catalog_get_table(ctx->catalog, cdb->name, tn)) continue;
                    return result_error_msg("Only TEMPORARY tables created by the routine can be dropped inside a routine");
                }
                if (stmt->if_exists && cdb && !catalog_get_table(ctx->catalog, cdb->name, stmt->drop_table.table_name) &&
                    stmt->drop_table.nmore == 0) return result_ok_msg(0);
            }
            if (stmt->drop_table.nmore == 0) return exec_drop_table(ctx, stmt);
            // DROP TABLE a, b, c: una dopo l'altra (con IF EXISTS quelle che mancano si saltano)
            QueryResult* r = exec_drop_table(ctx, stmt);
            for (int k = 0; k < stmt->drop_table.nmore && r && r->success; k++) {
                db_result_free(r);
                ASTNode* dn = sv_calloc(1, sizeof(ASTNode));
                if (!dn) return result_error_msg("Out of memory");
                dn->type = NODE_DROP_TABLE;
                dn->if_exists = stmt->if_exists;
                sv_strlcpy(dn->drop_table.table_name, sizeof(dn->drop_table.table_name), stmt->drop_table.more[k]);
                if (stmt->if_exists && cdb && !catalog_get_table(ctx->catalog, cdb->name, dn->drop_table.table_name)) r = result_ok_msg(0);
                else r = exec_drop_table(ctx, dn);
                free(dn);
            }
            return r;
        }
        case NODE_ALTER_TABLE: {
            // ALTER TABLE t op1, op2, ...: in ordine, fino al primo errore
            QueryResult* r = stmt->alter_table.noop ? result_ok_msg(0) : exec_alter_table(ctx, stmt);
            long long affected = r && r->success ? r->rows_affected : 0;
            for (ASTNode* c = stmt->chain; c && r && r->success; c = c->chain) {
                db_result_free(r);
                r = c->type == NODE_ALTER_TABLE && c->alter_table.noop ? result_ok_msg(0)
                  : c->type == NODE_ALTER_TABLE ? exec_alter_table(ctx, c) : executor_run_impl(ctx, c);
                if (r && r->success) affected += r->rows_affected;
            }
            if (r && r->success && stmt->chain) r->rows_affected = affected;
            return r;
        }
        case NODE_INSERT: {
            if (stmt->insert_stmt.mode != INS_NORMAL || stmt->insert_stmt.num_dup > 0) return exec_insert_mysql(ctx, stmt);
            QueryResult* r = exec_insert(ctx, stmt);
            dup_clear();           // il conflitto registrato serve solo a exec_insert_mysql: niente resti nel thread
            return r;
        }
        case NODE_LOAD_DATA: return exec_load_data(ctx, stmt);
        case NODE_SELECT:       return stmt->select_stmt.num_into ? exec_select_into(ctx, stmt) : run_select(ctx, stmt, 0, false);
        case NODE_UPDATE:       return stmt->update_stmt.multi_from ? exec_dml_multi(ctx, stmt) : exec_update(ctx, stmt);
        case NODE_DELETE:       return stmt->delete_stmt.multi_from ? exec_dml_multi(ctx, stmt) : exec_delete(ctx, stmt);
        case NODE_USE:          return exec_use(ctx, stmt);
        case NODE_SHOW:         return exec_show(ctx, stmt);
        case NODE_DESCRIBE:     return exec_describe(ctx, stmt);
        case NODE_CREATE_INDEX: return exec_create_index(ctx, stmt);
        case NODE_DROP_INDEX:   return exec_drop_index(ctx, stmt);
        case NODE_CREATE_VIEW:  return exec_create_view(ctx, stmt);
        case NODE_DROP_VIEW:    return exec_drop_view(ctx, stmt);
        case NODE_EXPLAIN:      return exec_explain(ctx, stmt);
        case NODE_TRUNCATE:     return exec_truncate(ctx, stmt);
        case NODE_BEGIN:
        case NODE_COMMIT:
        case NODE_ROLLBACK:
            return result_ok_msg(0);
        case NODE_SAVEPOINT:    return result_ok_msg(0);
        case NODE_ROLLBACK_TO:  return result_ok_msg(0);
        case NODE_CREATE_TRIGGER: return exec_create_trigger(ctx, stmt);
        case NODE_CREATE_PROCEDURE: return exec_create_procedure(ctx, stmt);
        case NODE_DROP_PROCEDURE: return exec_drop_procedure(ctx, stmt);
        case NODE_CALL: return exec_call(ctx, stmt);
        case NODE_EVENT: return exec_event(ctx, stmt);
        case NODE_MERGE: return exec_merge(ctx, stmt);
        case NODE_SEQUENCE: return exec_sequence(ctx, stmt);
        case NODE_CHECKPOINT:   return result_ok_msg(0);
        case NODE_VACUUM:       return result_ok_msg(0);
        case NODE_DROP_TRIGGER: return exec_drop_trigger(ctx, stmt);
        default:
            return result_error_msg("Unsupported statement type");
    }
}
