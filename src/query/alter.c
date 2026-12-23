/*
SCOPO: ALTER TABLE ... ADD / DROP / MODIFY / CHANGE / RENAME COLUMN e la riscrittura della tabella.
       Diviso da executor.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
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
#include "exec_int.h"

// ── ALTER TABLE ... COLUMN ──

void value_copy(Value* dst, const Value* src, DataType t);

// testo SQL con gli identificatori 'from' sostituiti da 'to' (CHECK, corpi dei trigger)
static bool rename_ident_in_text(const char* text, const char* from, const char* to, char* out, size_t cap) {
    TokenList* tk = lexer_tokenize(text);
    if (!tk) return false;
    size_t len = 0;
    out[0] = '\0';
    bool ok = true;
    for (int i = 0; i < tk->count && ok; i++) {
        const Token* t = &tk->tokens[i];
        if (t->type == TOK_EOF) break;
        char piece[1100];
        if (t->type == TOK_STRING) {
            size_t k = 0;
            piece[k++] = '\'';
            for (const char* q = t->text; *q && k < sizeof(piece) - 3; q++) { if (*q == '\'' || *q == '\\') piece[k++] = *q; piece[k++] = *q; }
            piece[k++] = '\'';
            piece[k] = '\0';
        } else if (t->type == TOK_IDENTIFIER && !strcasecmp(t->text, from)) {
            sv_strlcpy(piece, sizeof(piece), to);
        } else {
            sv_strlcpy(piece, sizeof(piece), t->text);
        }
        bool tight = t->type == TOK_DOT || t->type == TOK_RPAREN || t->type == TOK_COMMA || t->type == TOK_SEMICOLON ||
                     (i > 0 && (tk->tokens[i - 1].type == TOK_DOT || tk->tokens[i - 1].type == TOK_LPAREN));
        size_t pl = strlen(piece);
        if (len + pl + 2 >= cap) { ok = false; break; }
        if (len && !tight) out[len++] = ' ';
        memcpy(out + len, piece, pl + 1);
        len += pl;
    }
    lexer_free(tk);
    return ok;
}

static bool ident_in_text(const char* text, const char* name) {
    TokenList* tk = lexer_tokenize(text);
    bool found = false;
    for (int i = 0; tk && i < tk->count && !found; i++)
        if (tk->tokens[i].type == TOK_IDENTIFIER && !strcasecmp(tk->tokens[i].text, name)) found = true;
    lexer_free(tk);
    return found;
}

// copia le righe in una nuova catena di pagine con lo schema ns (map[i] = colonna vecchia, -1 = nuova
// con il valore def). La tabella vecchia non viene toccata: se qualcosa va storto (anche un
// arresto anomalo) il catalogo punta ancora alle pagine di prima.
// conv >= 0: la colonna conv cambia tipo e ogni valore passa dal testo (con i controlli del nuovo tipo);
// cmsg riceve l'errore di conversione
// chiavi PRIMARY / UNIQUE ricontrollate durante un cambio di tipo (definite dopo StrMap e tuple_key)

// tabella che rewrite_rows sta copiando (P7): le letture semplici possono entrare durante le cessioni. Scritta e
// letta col motore in esclusiva / in lettura; le letture non cedono mentre l'ALTER tiene g_stmt_rw (non sicuro)
static const char* g_copy_db;
static const char* g_copy_table;
bool executor_alter_copying(const char* db, const char* table) {
    return g_copy_db && db && table && !strcasecmp(db, g_copy_db) && !strcasecmp(table, g_copy_table);
}

// mr (se non NULL): riceve gli indici in memoria della tabella rifatti sulle righe nuove (P7), o NULL
static const char* rewrite_rows(ExecCtx* ctx, TableSchema* ts, TableSchema* ns, const int* map, const char* def,
                                int conv, char* cmsg, size_t cmsgn, uint32_t* out_root, uint32_t* out_pages,
                                const char* db, MiRebuild** mr) {
    uint32_t root;
    if (new_root_page(ctx, &root) != SV_OK) return "Cannot allocate a page";
    HeapFile* nh = heap_open(ctx->bp, root, 1);
    HeapFile* oh = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
    HeapScan* scan = oh ? heap_scan_open(oh, ts) : NULL;
    const char* fail = (!nh || !scan) ? "Cannot read the table" : NULL;
    Tuple* t;
    RID rid;
    // colonna convertita (cambio di tipo): i vincoli PRIMARY / UNIQUE che la contengono si ricontrollano sulle righe
    // nuove, perché la conversione può rendere uguali valori diversi ('007' e '7' in INT, 'a' e 'a ' in CHAR). Prima
    // l'ALTER riusciva e lasciava doppioni nella chiave primaria (AUD-1)
    KeyChecks* kc = conv >= 0 && !fail ? keychecks_new(ns, conv) : NULL;
    if (conv >= 0 && !fail && !kc) fail = "Out of memory";
    MiRebuild* rb = mr && db && !fail ? mi_rebuild_begin(ctx, db, ts, ns, map) : NULL;   // gli indici si cercano per nome del database
    if (db) { g_copy_db = db; g_copy_table = ts->name; }
    for (uint32_t r = 0; !fail && (t = heap_scan_next(scan, &rid)) != NULL; r++) {
        if (r && !(r & 4095) && g_yield_hook && !ctx->trig_depth) g_yield_hook();   // (righe nuove fuori dal catalogo) (P7)
        Tuple* nt = tuple_create(ns->num_columns);
        if (!nt) { tuple_free(t); fail = "Out of memory"; break; }
        for (int i = 0; i < ns->num_columns && !fail; i++) {
            if (i == conv && t->values[map[i]].is_null && !ns->columns[i].nullable) {   // MODIFY ... NOT NULL (AUD-9)
                snprintf(cmsg, cmsgn, "Cannot change the type of '%.64s': it contains NULL and the new definition is NOT NULL",
                         ns->columns[i].name);
                fail = cmsg;
            } else if (i == conv && !t->values[map[i]].is_null) {
                char txt[4096], why[200];
                value_to_string(&t->values[map[i]], ts->columns[map[i]].type, txt, sizeof(txt));
                if (check_value(&ns->columns[i], txt, why, sizeof(why))) {
                    snprintf(cmsg, cmsgn, "Cannot change the type of '%.64s': %s", ns->columns[i].name, why);
                    fail = cmsg;
                } else column_set_from_text(&nt->values[i], &ns->columns[i], txt);
            }
            else if (map[i] >= 0) value_copy(&nt->values[i], &t->values[map[i]], ns->columns[i].type);
            else column_set_from_text(&nt->values[i], &ns->columns[i], def);
        }
        if (!fail && has_generated(ns)) fail = gen_compute(ctx, ns, nt, cmsg, cmsgn);   // colonne calcolate
        if (!fail && kc) fail = keychecks_add(kc, ns, nt, conv, cmsg, cmsgn);
        if (fail) { tuple_free(nt); tuple_free(t); break; }
        RID nr;
        if (heap_insert(nh, nt, ns, &nr) != SV_OK) fail = "Cannot write the new rows (disk full?)";
        else if (rb) mi_rebuild_add(&rb, ns, nt, nr);
        tuple_free(nt);
        tuple_free(t);
    }
    g_copy_db = g_copy_table = NULL;
    keychecks_free(kc);
    if (scan) heap_scan_close(scan);
    if (nh) { *out_root = nh->root_page_id; *out_pages = nh->num_pages; }
    free(nh);
    free(oh);
    if (fail) { heap_cache_forget(ctx->bp, root); mi_rebuild_free(rb); rb = NULL; }
    if (mr) *mr = rb;
    return fail;
}

// VACUUM FULL (P1.5): le righe della tabella in pagine nuove (compatte, nelle pagine libere più basse); la tabella
// vecchia resta com'è finché il chiamante non salva il catalogo con la radice nuova
const char* executor_rebuild_table(ExecCtx* ctx, TableSchema* ts, uint32_t* out_root, uint32_t* out_pages) {
    int* map = sv_malloc(sizeof(int) * (size_t)(ts->num_columns > 0 ? ts->num_columns : 1));
    if (!map) return "Out of memory";
    for (int i = 0; i < ts->num_columns; i++) map[i] = i;
    char msg[300] = "";
    const char* f = rewrite_rows(ctx, ts, ts, map, "", -1, msg, sizeof(msg), out_root, out_pages, NULL, NULL);
    free(map);
    return f;
}

// la colonna ci fa parte di una chiave esterna (della tabella o di un'altra che la riferisce)?
static const char* col_in_fk(Database* db, const TableSchema* ts, int ci, char* msg, size_t n) {
    for (int k = 0; k < ts->num_constraints; k++) {
        const Constraint* c = &ts->constraints[k];
        if (c->kind != CONS_FOREIGN) continue;
        for (int q = 0; q < c->ncols; q++)
            if (c->cols[q] == ci) { snprintf(msg, n, "Column '%.64s' is part of foreign key '%.64s': drop it first", ts->columns[ci].name, c->name); return msg; }
    }
    for (int i = 0; i < db->num_tables; i++)
        for (int k = 0; k < db->tables[i]->num_constraints; k++) {
            const Constraint* c = &db->tables[i]->constraints[k];
            if (c->kind != CONS_FOREIGN || strcasecmp(c->ref_table, ts->name)) continue;
            for (int q = 0; q < c->ncols; q++)
                if (!strcasecmp(c->ref_cols[q], ts->columns[ci].name)) {
                    snprintf(msg, n, "Column '%.64s' is referenced by foreign key '%.64s' of table '%.64s': drop it first",
                             ts->columns[ci].name, c->name, db->tables[i]->name);
                    return msg;
                }
        }
    return NULL;
}

// ALTER TABLE t ALTER COLUMN c TYPE ... | SET / DROP DEFAULT | SET / DROP NOT NULL
static QueryResult* alter_column_attr(ExecCtx* ctx, Database* db, TableSchema* ts, ASTNode* n) {
    char msg[300];
    const char* name = n->alter_table.alter_col;
    int ci = catalog_get_col_index(ts, name);
    if (ci < 0) { snprintf(msg, sizeof(msg), "Unknown column '%.64s'", name); return result_error_msg(msg); }
    Column* col = &ts->columns[ci];
    const ColumnDef* d = &n->alter_table.alter_def;
    bool in_pk = col->primary_key;
    for (int k = 0; k < ts->num_constraints; k++)
        if (ts->constraints[k].kind == CONS_PRIMARY)
            for (int q = 0; q < ts->constraints[k].ncols; q++) if (ts->constraints[k].cols[q] == ci) in_pk = true;
    switch (n->alter_table.alter_kind) {
        case ALT_SET_DEFAULT: {
            const char* v = d->default_val;
            if (v[0] && strcasecmp(v, "NULL")) {
                if (check_value(col, v, msg, sizeof(msg))) return result_error_msg(msg);
            } else if (!col->nullable) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is NOT NULL: its DEFAULT cannot be NULL", name);
                return result_error_msg(msg);
            }
            if (!v[0] && !col->nullable) {}                       // DEFAULT '' va bene anche per NOT NULL
            sv_strlcpy(col->default_val, sizeof(col->default_val), strcasecmp(v, "NULL") ? v : "");
            col->has_default = strcasecmp(v, "NULL") != 0;
            return result_ok_msg(0);
        }
        case ALT_DROP_DEFAULT:
            col->default_val[0] = '\0';
            col->has_default = false;
            return result_ok_msg(0);
        case ALT_DROP_NOT_NULL:
            if (in_pk) { snprintf(msg, sizeof(msg), "Column '%.64s' is part of the primary key: it cannot be NULL", name); return result_error_msg(msg); }
            col->nullable = true;
            return result_ok_msg(0);
        case ALT_SET_NOT_NULL: {
            // le righe esistenti devono già rispettare il vincolo
            HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
            HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
            if (!scan) { free(hf); return result_error_msg("Cannot read the table"); }
            long nulls = 0;
            Tuple* t;
            RID rid;
            while ((t = heap_scan_next(scan, &rid)) != NULL) {
                if (ci < t->num_values && t->values[ci].is_null) nulls++;
                tuple_free(t);
            }
            heap_scan_close(scan);
            free(hf);
            if (nulls) {
                snprintf(msg, sizeof(msg), "Column '%.64s' contains NULL in %ld row%s: update them before SET NOT NULL", name, nulls, nulls == 1 ? "" : "s");
                return result_error_msg(msg);
            }
            col->nullable = false;
            return result_ok_msg(0);
        }
        default: break;
    }
    // TYPE: le righe vengono riscritte con il valore convertito
    if (ctx->tx_id) return result_error_msg("ALTER TABLE ... ALTER COLUMN ... TYPE is not allowed inside a transaction: COMMIT first");
    if (!known_type(d->type)) { snprintf(msg, sizeof(msg), "Unknown type '%.32s'", d->type); return result_error_msg(msg); }
    if (col_in_fk(db, ts, ci, msg, sizeof(msg))) return result_error_msg(msg);
    Column nc = *col;
    nc.type = parse_type(d->type);
    nc.size = d->size;
    // tutto il tipo nuovo, come in CREATE TABLE (AUD-2): prima restavano sqltype, UNSIGNED e scala della colonna
    // vecchia (DECIMAL(10,2) -> (10,4) teneva 2 decimali, TINYINT restava un INT senza limiti, INT(11) -> BIGINT
    // veniva scritto INT(11) da SHOW CREATE TABLE e dal dump)
    sv_strlcpy(nc.sqltype, sizeof(nc.sqltype), d->sqltype);
    nc.flags = (uint8_t)((col->flags & ~COLF_UNSIGNED) | (d->flags & COLF_UNSIGNED));
    // COLLATE / CHARACTER SET di MODIFY / CHANGE (P3.13; prima ignorato): la definizione intera, come in MySQL, quindi
    // senza COLLATE la colonna torna alla collation della tabella. Se il cambio rende uguali valori di una chiave
    // UNIQUE ('x' e 'X' passando a _ci) la riscrittura lo trova e l'ALTER fallisce (keychecks)
    if (n->alter_table.modify_full) {
        nc.flags &= (uint8_t)~(COLF_CI | COLF_BIN);
        if (nc.type == SV_TYPE_VARCHAR || nc.type == SV_TYPE_CHAR || nc.type == SV_TYPE_TEXT)
            nc.flags |= (uint8_t)(d->flags & (COLF_CI | COLF_BIN));
    }
    nc.decimal_prec = nc.type == SV_TYPE_DECIMAL ? (d->has_scale ? d->scale + 1 : d->size > 0 ? 1 : 0) : 0;
    // NOT NULL / NULL / DEFAULT di MODIFY / CHANGE nello stesso passo (AUD-9): tutto o niente
    if (n->alter_table.modify_nn == 1) nc.nullable = false;
    else if (n->alter_table.modify_nn == -1 && !nc.primary_key) nc.nullable = true;
    if (n->alter_table.modify_def) {
        sv_strlcpy(nc.default_val, sizeof(nc.default_val), d->default_val);
        nc.has_default = strcasecmp(d->default_val, "NULL") != 0;
    }
    if (n->alter_table.modify_full && !(nc.flags & COLF_GENERATED))       // (le calcolate tengono lì l'espressione)
        sv_strlcpy(nc.comment, sizeof(nc.comment), d->comment);
    // AFTER x / FIRST: posizione nuova della colonna (stessa riscrittura delle righe)
    int pos = ci;
    if (n->alter_table.add_first) pos = 0;
    else if (n->alter_table.add_after[0]) {
        int ai = catalog_get_col_index(ts, n->alter_table.add_after);
        if (ai < 0 || ai == ci) { snprintf(msg, sizeof(msg), "Unknown column '%.64s' in AFTER", n->alter_table.add_after); return result_error_msg(msg); }
        pos = ai < ci ? ai + 1 : ai;                              // (togliendo la colonna, quelle dopo scalano di uno)
    }
    // AUTO_INCREMENT di MODIFY / CHANGE (MySQL: la definizione intera, senza l'attributo si toglie): intera, una sola per
    // tabella, una chiave (PRIMARY KEY o UNIQUE di una colonna)
    if (n->alter_table.modify_full) {
        if (d->auto_increment && !col->auto_increment) {
            bool key = in_pk || col->primary_key;
            for (int k = 0; !key && k < ts->num_constraints; k++)
                if (ts->constraints[k].kind == CONS_UNIQUE && ts->constraints[k].ncols == 1 && ts->constraints[k].cols[0] == ci) key = true;
            for (int i = 0; i < ts->num_columns; i++)
                if (i != ci && ts->columns[i].auto_increment) { snprintf(msg, sizeof(msg), "Column '%.64s' is already AUTO_INCREMENT: a table has only one", ts->columns[i].name); return result_error_msg(msg); }
            if (!key) { snprintf(msg, sizeof(msg), "AUTO_INCREMENT column '%.64s' must be a key: add PRIMARY KEY or UNIQUE first", name); return result_error_msg(msg); }
        }
        nc.auto_increment = d->auto_increment;
    }
    if (nc.auto_increment && nc.type != SV_TYPE_INT && nc.type != SV_TYPE_BIGINT) {
        snprintf(msg, sizeof(msg), "Column '%.64s' is AUTO_INCREMENT: it must stay an integer", name);
        return result_error_msg(msg);
    }
    if (nc.default_val[0] && strcasecmp(nc.default_val, "NULL") && !default_is_now(nc.default_val) && check_value(&nc, nc.default_val, msg, sizeof(msg))) {
        char m2[400];
        snprintf(m2, sizeof(m2), "DEFAULT does not fit the new type (%s): change it first", msg);
        return result_error_msg(m2);
    }
    TableSchema* ns = schema_dup(ts, 0);
    int* map = sv_malloc(sizeof(int) * SV_MAX_COLUMNS);
    if (!ns || !map) { free(ns); free(map); return result_error_msg("Out of memory"); }
    // ordine nuovo: la colonna tolta da ci e messa in pos; map[nuova] = vecchia, old2new per le colonne dei vincoli
    int old2new[SV_MAX_COLUMNS];
    for (int i = 0, k = 0; i < ts->num_columns; i++) {
        if (k == pos) k++;
        if (i == ci) continue;
        map[k] = i;
        old2new[i] = k++;
    }
    map[pos] = ci;
    old2new[ci] = pos;
    for (int i = 0; i < ts->num_columns; i++) ns->columns[i] = map[i] == ci ? nc : ts->columns[map[i]];
    for (int k = 0; k < ns->num_constraints; k++)
        for (int q = 0; q < ns->constraints[k].ncols; q++) ns->constraints[k].cols[q] = old2new[ns->constraints[k].cols[q]];
    uint32_t root = 0, pages = 0, old_root = ts->root_page_id;
    MiRebuild* mr = NULL;
    const char* fail = rewrite_rows(ctx, ts, ns, map, NULL, pos, msg, sizeof(msg), &root, &pages, db->name, &mr);
    if (!fail) {
        ns->root_page_id = root;
        ns->num_pages = pages;
        schema_assign(ts, ns);
        mi_invalidate_table(db->name, ts->name);
        mi_rebuild_publish(mr);
        heap_cache_forget(ctx->bp, old_root);
        bp_flush_all(ctx->bp);                                     // le righe nuove su disco prima del catalogo
    }
    free(ns);
    free(map);
    if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    return result_ok_msg(0);
}

static QueryResult* alter_column(ExecCtx* ctx, Database* db, TableSchema* ts, ASTNode* n) {
    char msg[300];
    if (ctx->tx_id && (n->alter_table.add_column || n->alter_table.drop_column[0]))
        return result_error_msg("ALTER TABLE ... ADD / DROP COLUMN is not allowed inside a transaction: COMMIT first");

    // RENAME COLUMN: solo il catalogo (e i testi che usano il nome)
    if (n->alter_table.rename_from[0]) {
        const char* from = n->alter_table.rename_from, *to = n->alter_table.rename_to;
        if (!sv_name_ok(to)) return bad_name_error("column");
        int ci = catalog_get_col_index(ts, from);
        if (ci < 0) { snprintf(msg, sizeof(msg), "Unknown column '%.64s'", from); return result_error_msg(msg); }
        if (strcasecmp(from, to) && catalog_get_col_index(ts, to) >= 0) { snprintf(msg, sizeof(msg), "Column '%.64s' already exists", to); return result_error_msg(msg); }
        char* buf = sv_malloc(SV_MAX_SQL_LEN);
        if (!buf) return result_error_msg("Out of memory");
        for (int k = 0; k < ts->num_constraints; k++)
            if (ts->constraints[k].kind == CONS_CHECK && rename_ident_in_text(ts->constraints[k].check, from, to, buf, SV_CHECK_LEN))
                sv_strlcpy(ts->constraints[k].check, sizeof(ts->constraints[k].check), buf);
        for (int i = 0; i < db->num_tables; i++)
            for (int k = 0; k < db->tables[i]->num_constraints; k++) {
                Constraint* c = &db->tables[i]->constraints[k];
                if (c->kind != CONS_FOREIGN || strcasecmp(c->ref_table, ts->name)) continue;
                for (int q = 0; q < c->ncols; q++) if (!strcasecmp(c->ref_cols[q], from)) sv_strlcpy(c->ref_cols[q], sizeof(c->ref_cols[q]), to);
            }
        for (int i = 0; i < db->num_triggers; i++)
            if (!strcasecmp(db->triggers[i].table_name, ts->name) && rename_ident_in_text(db->triggers[i].body, from, to, buf, SV_MAX_SQL_LEN))
                sv_strlcpy(db->triggers[i].body, sizeof(db->triggers[i].body), buf);
        for (int i = 0; i < ts->num_columns; i++)                // espressioni delle colonne calcolate
            if ((ts->columns[i].flags & COLF_GENERATED) && rename_ident_in_text(ts->columns[i].comment, from, to, buf, SV_MAX_SQL_LEN))
                sv_strlcpy(ts->columns[i].comment, sizeof(ts->columns[i].comment), buf);
        free(buf);
        for (int i = 0; i < ts->num_indexes; i++)
            if (!strcasecmp(ts->indexes[i].col_name, from)) sv_strlcpy(ts->indexes[i].col_name, sizeof(ts->indexes[i].col_name), to);
        sv_strlcpy(ts->columns[ci].name, sizeof(ts->columns[ci].name), to);
        mi_invalidate_table(db->name, ts->name);
        return result_ok_msg(0);
    }

    TableSchema* ns = schema_dup(ts, 1);                      // spazio per una colonna aggiunta
    TableSchema* backup = schema_dup(ts, 0);
    int* map = sv_malloc(sizeof(int) * SV_MAX_COLUMNS);
    if (!ns || !backup || !map) { free(ns); free(backup); free(map); return result_error_msg("Out of memory"); }
    const char* def = NULL;
    const char* fail = NULL;
    ASTNode* add = n->alter_table.add_column;
    int dropped = -1;
    if (add) {
        ColumnDef* cd = &add->create_table.columns[0];
        if (add->create_table.num_columns != 1) fail = "Expected one column definition";
        else if (!sv_name_ok(cd->name)) fail = "Invalid column name: it cannot be empty or contain a backtick (`) or a control character";
        else if (!known_type(cd->type)) { snprintf(msg, sizeof(msg), "Unknown type '%.32s'", cd->type); fail = msg; }
        else if (catalog_get_col_index(ts, cd->name) >= 0) { snprintf(msg, sizeof(msg), "Column '%.64s' already exists", cd->name); fail = msg; }
        else if (ts->num_columns >= SV_MAX_COLUMNS) fail = "Too many columns (max 1024)";
        else if (cd->primary_key || cd->auto_increment) fail = "Add the column first, then ALTER TABLE ... ADD CONSTRAINT ... PRIMARY KEY";
        if (!fail) {
            Column* col = &ns->columns[ns->num_columns];
            memset(col, 0, sizeof(*col));
            sv_strlcpy(col->name, sizeof(col->name), cd->name);
            col->type = parse_type(cd->type);
            col->size = cd->size;
            col->nullable = cd->nullable;
            sv_strlcpy(col->default_val, sizeof(col->default_val), cd->default_val);
            col->has_default = cd->has_default && strcasecmp(cd->default_val, "NULL");
            col->sqltype[0] = '\0';
            sv_strlcpy(col->sqltype, sizeof(col->sqltype), cd->sqltype);
            col->flags = cd->flags;
            if (cd->comment[0] && cd->comment[0] != '\x01') sv_strlcpy(col->comment, sizeof(col->comment), cd->comment);
            if (col->type == SV_TYPE_DECIMAL) col->decimal_prec = cd->has_scale ? cd->scale + 1 : cd->size > 0 ? 1 : 0;
            if (col->has_default && !default_is_now(cd->default_val)) {
                def = col->default_val;
                if (check_value(col, def, msg, sizeof(msg))) fail = msg;
            }
            if (!fail && (col->flags & COLF_GENERATED)) {        // espressione controllata su una riga vuota
                Tuple* probe = tuple_create(ns->num_columns + 1);
                for (int i = 0; probe && i < probe->num_values; i++) probe->values[i].is_null = true;
                ns->num_columns++;
                const char* gf = probe ? gen_compute(ctx, ns, probe, msg, sizeof(msg)) : "Out of memory";
                ns->num_columns--;
                if (probe) tuple_free(probe);
                if (gf && strstr(gf, "cannot be NULL")) gf = NULL;   // su una riga vuota il valore può mancare
                if (gf) fail = gf;
            }
            // DEFAULT CURRENT_TIMESTAMP: le righe esistenti prendono l'ora attuale (prima era un errore). Una colonna NOT
            // NULL senza alcun default resta un errore, come nello standard e in PostgreSQL (MySQL userebbe 0 o ''):
            // è la regola che insegna examples/03_vincoli.sql
            static _Thread_local char implicit_def[40];
            if (!fail && !def && col->has_default && default_is_now(cd->default_val)) {
                col_now_text(cd->default_val, col->type, implicit_def, sizeof(implicit_def));
                def = implicit_def;
            }
            if (!fail && !col->nullable && !def && ts->num_rows > 0 && !(col->flags & COLF_GENERATED)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is NOT NULL: give it a DEFAULT for the existing rows", cd->name);
                fail = msg;
            }
            for (int i = 0; i < ts->num_columns; i++) map[i] = i;
            map[ns->num_columns] = -1;
            ns->num_columns++;
            // AFTER colonna / FIRST (CR-B10): la colonna nuova, preparata in fondo, va al suo posto; mappa delle righe e
            // colonne dei vincoli spostate di uno (indici, trigger e colonne calcolate usano i nomi)
            int pos = ns->num_columns - 1;
            if (n->alter_table.add_first) pos = 0;
            else if (n->alter_table.add_after[0]) {
                int ai = catalog_get_col_index(ts, n->alter_table.add_after);
                if (ai < 0) { snprintf(msg, sizeof(msg), "Unknown column '%.64s' in AFTER", n->alter_table.add_after); fail = msg; }
                else pos = ai + 1;
            }
            if (!fail && pos < ns->num_columns - 1) {
                Column nc = ns->columns[ns->num_columns - 1];
                bool def_here = def == ns->columns[ns->num_columns - 1].default_val;   // (def punta dentro la colonna)
                for (int i = ns->num_columns - 1; i > pos; i--) { ns->columns[i] = ns->columns[i - 1]; map[i] = map[i - 1]; }
                ns->columns[pos] = nc;
                map[pos] = -1;
                if (def_here) def = ns->columns[pos].default_val;
                for (int k = 0; k < ns->num_constraints; k++)
                    for (int q = 0; q < ns->constraints[k].ncols; q++)
                        if (ns->constraints[k].cols[q] >= pos) ns->constraints[k].cols[q]++;
            }
        }
    } else {
        const char* name = n->alter_table.drop_column;
        dropped = catalog_get_col_index(ts, name);
        if (dropped < 0) { snprintf(msg, sizeof(msg), "Unknown column '%.64s'", name); fail = msg; }
        else if (ts->num_columns == 1) fail = "A table needs at least one column: use DROP TABLE";
        for (int k = 0; !fail && k < ts->num_constraints; k++) {
            const Constraint* c = &ts->constraints[k];
            bool uses = c->kind == CONS_CHECK ? ident_in_text(c->check, name) : false;
            for (int q = 0; q < c->ncols; q++) if (c->cols[q] == dropped) uses = true;
            if (uses) { snprintf(msg, sizeof(msg), "Column '%.64s' is used by constraint '%.64s': drop the constraint first", name, c->name); fail = msg; }
        }
        for (int i = 0; !fail && i < db->num_tables; i++)
            for (int k = 0; !fail && k < db->tables[i]->num_constraints; k++) {
                const Constraint* c = &db->tables[i]->constraints[k];
                if (c->kind != CONS_FOREIGN || strcasecmp(c->ref_table, ts->name)) continue;
                for (int q = 0; q < c->ncols; q++)
                    if (!strcasecmp(c->ref_cols[q], name)) {
                        snprintf(msg, sizeof(msg), "Column '%.64s' is referenced by foreign key '%.64s' of table '%.64s'", name, c->name, db->tables[i]->name);
                        fail = msg;
                    }
            }
        for (int i = 0; !fail && i < ts->num_columns; i++)
            if (i != dropped && (ts->columns[i].flags & COLF_GENERATED) && ident_in_text(ts->columns[i].comment, name)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is used by generated column '%.64s'", name, ts->columns[i].name);
                fail = msg;
            }
        for (int i = 0; !fail && i < db->num_triggers; i++)
            if (!strcasecmp(db->triggers[i].table_name, ts->name) && ident_in_text(db->triggers[i].body, name)) {
                snprintf(msg, sizeof(msg), "Column '%.64s' is used by trigger '%.64s': drop the trigger first", name, db->triggers[i].name);
                fail = msg;
            }
        if (!fail) {
            for (int i = 0, k = 0; i < ts->num_columns; i++) {
                if (i == dropped) continue;
                ns->columns[k] = ts->columns[i];
                map[k++] = i;
            }
            ns->num_columns--;
            for (int k = 0; k < ns->num_constraints; k++)
                for (int q = 0; q < ns->constraints[k].ncols; q++)
                    if (ns->constraints[k].cols[q] > dropped) ns->constraints[k].cols[q]--;
            int w = 0;                                              // gli indici sulla colonna spariscono con lei
            for (int i = 0; i < ns->num_indexes; i++)
                if (strcasecmp(ns->indexes[i].col_name, name)) ns->indexes[w++] = ns->indexes[i];
            ns->num_indexes = w;
        }
    }
    uint32_t root = 0, pages = 0;
    MiRebuild* mr = NULL;
    if (!fail) fail = rewrite_rows(ctx, ts, ns, map, def, -1, msg, sizeof(msg), &root, &pages, db->name, &mr);
    if (!fail) {
        uint32_t old_root = ts->root_page_id;
        ns->root_page_id = root;
        ns->num_pages = pages;
        if (!schema_assign(ts, ns)) fail = "Out of memory";
        mi_invalidate_table(db->name, ts->name);
        // vincoli scritti con la nuova colonna (controllano le righe esistenti)
        for (int i = 0; add && !fail && i < add->create_table.num_cons; i++)
            fail = add_constraint(ctx, db, ts, &add->create_table.cons[i], msg, sizeof(msg));
        if (fail) {
            heap_cache_forget(ctx->bp, root);
            schema_assign(ts, backup);                             // le pagine di prima sono intatte
            mi_invalidate_table(db->name, ts->name);
            mi_rebuild_free(mr);
        } else {
            mi_rebuild_publish(mr);
            heap_cache_forget(ctx->bp, old_root);
            bp_flush_all(ctx->bp);                                 // le righe nuove su disco prima del catalogo
        }
    }
    free(ns);
    free(backup);
    free(map);
    if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    return result_ok_msg(0);
}

static bool coll_is_ci(const char* coll) { size_t l = strlen(coll); return l > 3 && !strcasecmp(coll + l - 3, "_ci"); }

// ALTER TABLE t [DEFAULT] COLLATE y / CHARSET x (P3.13): come in MySQL cambia la collation predefinita, cioè quella
// delle colonne aggiunte dopo; le colonne di testo che seguivano la tabella tengono il loro comportamento (il flag
// COLF_CI / COLF_BIN lo fissa). CONVERT TO CHARACTER SET x [COLLATE y]: anche tutte le colonne di testo passano alla
// collation nuova; se così due valori di una chiave PRIMARY / UNIQUE diventano uguali ('x' e 'X' verso _ci) l'ALTER
// fallisce e niente cambia. Gli indici (in memoria) si ricostruiscono con i confronti nuovi
static const char* alter_table_collation(ExecCtx* ctx, Database* db, TableSchema* ts, const char* coll, bool convert,
                                         char* msg, size_t mn) {
    TableSchema* ns = schema_dup(ts, 0);
    if (!ns) return "Out of memory";
    sv_strlcpy(ns->collation, sizeof(ns->collation), coll);
    bool changed[SV_MAX_COLUMNS];
    bool any = false;
    for (int i = 0; i < ns->num_columns; i++) {
        Column* c = &ns->columns[i];
        changed[i] = false;
        if (c->type != SV_TYPE_VARCHAR && c->type != SV_TYPE_CHAR && c->type != SV_TYPE_TEXT) continue;
        bool was = col_is_ci(ts, i);
        if (convert) c->flags &= (uint8_t)~(COLF_CI | COLF_BIN);
        else if (!(c->flags & (COLF_CI | COLF_BIN)) && was != coll_is_ci(coll)) c->flags |= was ? COLF_CI : COLF_BIN;
        changed[i] = col_is_ci(ns, i) != was;
        any |= changed[i];
    }
    const char* fail = NULL;
    // chiavi PRIMARY / UNIQUE con una colonna che cambia confronti: ricontrollate sulle righe con lo schema nuovo
    for (int i = 0; any && !fail && i < ns->num_columns; i++) {
        if (!changed[i]) continue;
        KeyChecks* kc = keychecks_new(ns, i);
        if (!kc) { fail = "Out of memory"; break; }
        if (kc->n) {
            HeapFile* hf = heap_open(ctx->bp, ts->root_page_id, ts->num_pages);
            HeapScan* scan = hf ? heap_scan_open(hf, ts) : NULL;
            if (!scan) fail = "Cannot read the table";
            Tuple* t;
            RID rid;
            while (!fail && (t = heap_scan_next(scan, &rid)) != NULL) {
                fail = keychecks_add(kc, ns, t, i, msg, mn);
                tuple_free(t);
            }
            if (scan) heap_scan_close(scan);
            free(hf);
        }
        keychecks_free(kc);
        if (fail == msg && !strncmp(msg, "Cannot change the type", 22)) {   // (il messaggio dei cambi di tipo)
            char m2[340];
            snprintf(m2, sizeof(m2), "Cannot change the collation%.270s", msg + 22);
            sv_strlcpy(msg, mn, m2);
        }
    }
    if (!fail) {
        for (int i = 0; i < ns->num_columns; i++) ts->columns[i].flags = ns->columns[i].flags;
        sv_strlcpy(ts->collation, sizeof(ts->collation), coll);
        if (any) mi_invalidate_table(db->name, ts->name);
    }
    free(ns);
    return fail;
}

// RENAME {INDEX | KEY} a TO b, ALTER INDEX a {VISIBLE | INVISIBLE} (P4.26)
static QueryResult* alter_index(Database* db, TableSchema* ts, ASTNode* n) {
    const char* from = n->alter_table.index_from;
    const char* to = n->alter_table.index_to;
    Index* ix = NULL;
    Constraint* uc = NULL;
    for (int i = 0; i < ts->num_indexes && !ix; i++) if (!strcasecmp(ts->indexes[i].name, from)) ix = &ts->indexes[i];
    for (int k = 0; k < ts->num_constraints && !ix && !uc; k++)
        if ((ts->constraints[k].kind == CONS_UNIQUE || ts->constraints[k].kind == CONS_PRIMARY) && !strcasecmp(ts->constraints[k].name, from))
            uc = &ts->constraints[k];
    if (!ix && !uc && !strcasecmp(from, "PRIMARY") && n->alter_table.index_vis) return result_error_msg("A PRIMARY KEY cannot be invisible");
    if (!ix && !uc) return result_error_msg("Index not found");
    if (n->alter_table.index_vis) {
        // shortcut: UNIQUE e PRIMARY KEY restano sempre visibili (MySQL nasconde anche UNIQUE), finché serve a qualcuno
        if (!ix) return result_error_msg("A PRIMARY KEY or UNIQUE index cannot be invisible");
        ix->invisible = n->alter_table.index_vis == 2;
    } else {
        if (!sv_name_ok(to)) return bad_name_error("index");
        if (uc && uc->kind == CONS_PRIMARY) return result_error_msg("The PRIMARY KEY cannot be renamed");
        for (int i = 0; i < ts->num_indexes; i++)
            if (&ts->indexes[i] != ix && !strcasecmp(ts->indexes[i].name, to)) return result_error_msg("An index with the new name already exists");
        for (int k = 0; k < ts->num_constraints; k++)
            if (&ts->constraints[k] != uc && ts->constraints[k].name[0] && !strcasecmp(ts->constraints[k].name, to))
                return result_error_msg("An index with the new name already exists");
        if (ix) sv_strlcpy(ix->name, sizeof(ix->name), to);
        else sv_strlcpy(uc->name, sizeof(uc->name), to);
    }
    mi_index_changed(db->name, ts->name);              // gli indici spaziali: il planner li rilegge
    return result_ok_msg(0);
}

QueryResult* exec_alter_table(ExecCtx* ctx, ASTNode* n) {
    Database* db = catalog_current_db(ctx->catalog);
    if (!db) return result_error_msg("No database selected");
    TableSchema* ts = catalog_get_table(ctx->catalog, db->name, n->alter_table.table_name);
    if (!ts) return result_error_msg("Table not found");
    if (n->alter_table.add_column || n->alter_table.drop_column[0] || n->alter_table.rename_from[0])
        return alter_column(ctx, db, ts, n);
    if (n->alter_table.alter_kind) return alter_column_attr(ctx, db, ts, n);
    if (n->alter_table.index_from[0]) return alter_index(db, ts, n);
    if (n->alter_table.table_opts) {                     // COMMENT / AUTO_INCREMENT / COLLATE (le altre senza effetto)
        if (n->alter_table.opt_collation[0]) {
            char msg[300];
            const char* fail = alter_table_collation(ctx, db, ts, n->alter_table.opt_collation, n->alter_table.opt_convert, msg, sizeof(msg));
            if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
        }
        if (n->alter_table.opt_has_comment) sv_strlcpy(ts->comment, sizeof(ts->comment), n->alter_table.opt_comment);
        if (n->alter_table.opt_auto_inc >= 0) ts->auto_increment = (uint64_t)n->alter_table.opt_auto_inc;
        return result_ok_msg(0);
    }
    // RENAME TO
    if (n->alter_table.new_name[0]) {
        const char* nn = n->alter_table.new_name;
        if (!sv_name_ok(nn)) return bad_name_error("table");
        if (strcasecmp(nn, ts->name) &&
            (catalog_get_table(ctx->catalog, db->name, nn) || catalog_get_view(ctx->catalog, db->name, nn)))
            return result_error_msg("A table or view with the new name already exists");
        mi_invalidate_table(db->name, ts->name);
        for (int i = 0; i < db->num_tables; i++)                 // le chiavi esterne seguono il nuovo nome
            for (int k = 0; k < db->tables[i]->num_constraints; k++)
                if (db->tables[i]->constraints[k].kind == CONS_FOREIGN && !strcasecmp(db->tables[i]->constraints[k].ref_table, ts->name))
                    sv_strlcpy(db->tables[i]->constraints[k].ref_table, sizeof(db->tables[i]->constraints[k].ref_table), nn);
        sv_strlcpy(ts->name, sizeof(ts->name), nn);
    }
    char msg[300];
    if (n->alter_table.has_add) {
        const char* fail = add_constraint(ctx, db, ts, n->alter_table.add, msg, sizeof(msg));
        if (fail) { if (fail != msg) sv_strlcpy(msg, sizeof(msg), fail); return result_error_msg(msg); }
    }
    if (n->alter_table.drop_constraint[0]) {
        int k;
        for (k = 0; k < ts->num_constraints; k++) if (!strcasecmp(ts->constraints[k].name, n->alter_table.drop_constraint)) break;
        if (k == ts->num_constraints) {
            snprintf(msg, sizeof(msg), "Constraint '%.64s' not found in table '%.64s'", n->alter_table.drop_constraint, ts->name);
            return result_error_msg(msg);
        }
        Constraint* c = &ts->constraints[k];
        if (n->alter_table.drop_kind && c->kind != (ConstraintKind)n->alter_table.drop_kind) {   // DROP CHECK / FOREIGN KEY
            static const char* const KN[] = { "", "PRIMARY KEY", "UNIQUE", "FOREIGN KEY", "CHECK" };
            static const char* const HOW[] = { "", "DROP PRIMARY KEY", "DROP INDEX", "DROP FOREIGN KEY", "DROP CHECK" };
            int ck = c->kind >= CONS_PRIMARY && c->kind <= CONS_CHECK ? (int)c->kind : 0;
            snprintf(msg, sizeof(msg), "Constraint '%.64s' is a %s, not a %s: use %s or DROP CONSTRAINT", c->name, KN[ck],
                     n->alter_table.drop_kind == CONS_CHECK ? "CHECK" : "FOREIGN KEY", HOW[ck]);
            return result_error_msg(msg);
        }
        if (c->kind == CONS_PRIMARY || c->kind == CONS_UNIQUE) {
            // una chiave usata da una chiave esterna non si può togliere
            for (int i = 0; i < db->num_tables; i++)
                for (int f = 0; f < db->tables[i]->num_constraints; f++) {
                    const Constraint* fk = &db->tables[i]->constraints[f];
                    if (fk->kind != CONS_FOREIGN || strcasecmp(fk->ref_table, ts->name) || fk->ncols != c->ncols) continue;
                    bool same = true;
                    for (int a = 0; a < fk->ncols && same; a++) {
                        bool in = false;
                        for (int b = 0; b < c->ncols; b++) if (!strcasecmp(fk->ref_cols[a], ts->columns[c->cols[b]].name)) in = true;
                        same = in;
                    }
                    if (same && db->tables[i] != ts) {
                        snprintf(msg, sizeof(msg), "Cannot drop '%.64s': the foreign key '%.64s' of table '%.64s' uses it",
                                 c->name, fk->name, db->tables[i]->name);
                        return result_error_msg(msg);
                    }
                }
            for (int b = 0; b < c->ncols; b++) {
                if (c->kind == CONS_PRIMARY) ts->columns[c->cols[b]].primary_key = false;
                else if (c->ncols == 1) ts->columns[c->cols[b]].unique = false;
            }
        }
        memmove(c, c + 1, sizeof(Constraint) * (size_t)(ts->num_constraints - k - 1));
        ts->num_constraints--;
        mi_invalidate_table(db->name, ts->name);
    }
    return result_ok_msg(0);
}


