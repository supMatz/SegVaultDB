#include "table_design.h"
#include "sql_quote.h"
#include "../bridge/db_api.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char* const TYPES[] = { "INT", "BIGINT", "FLOAT", "DECIMAL", "VARCHAR", "CHAR", "TEXT", "BOOL", "DATE", "DATETIME", "BLOB" };
#define NTYPES ((int)(sizeof(TYPES) / sizeof(TYPES[0])))
enum { T_INT, T_BIGINT, T_FLOAT, T_DECIMAL, T_VARCHAR, T_CHAR, T_TEXT, T_BOOL, T_DATE, T_DATETIME, T_BLOB };

const char* const* design_types(int* n) { *n = NTYPES; return TYPES; }
bool design_type_sized(int type) { return type == T_VARCHAR || type == T_CHAR; }

int design_type_index(const char* name) {
    char t[32];
    size_t k = 0;
    while (name[k] && name[k] != '(' && k < sizeof(t) - 1) { t[k] = (char)toupper((unsigned char)name[k]); k++; }
    t[k] = '\0';
    if (!strcmp(t, "INTEGER")) return T_INT;
    if (!strcmp(t, "DOUBLE")) return T_FLOAT;
    if (!strcmp(t, "BOOLEAN")) return T_BOOL;
    for (int i = 0; i < NTYPES; i++) if (!strcmp(t, TYPES[i])) return i;
    return -1;
}

bool design_load(DesignTable* t, const char* db, const char* table) {
    memset(t, 0, sizeof(*t));
    int n = 0;
    ColumnInfo* cols = db_list_columns(db, table, &n);
    if (!cols) return false;
    snprintf(t->name, sizeof(t->name), "%s", table);
    for (int i = 0; i < n && i < DESIGN_MAX_COLS; i++) {
        DesignCol* c = &t->cols[t->ncols++];
        c->orig = i;
        snprintf(c->name, sizeof(c->name), "%s", cols[i].name);
        c->type = design_type_index(cols[i].type);
        if (c->type < 0) c->type = T_TEXT;
        const char* par = strchr(cols[i].type, '(');
        if (par) { snprintf(c->size, sizeof(c->size), "%s", par + 1); c->size[strcspn(c->size, ")")] = '\0'; }
        snprintf(c->def, sizeof(c->def), "%s", cols[i].default_val);
        c->pk = cols[i].primary_key;
        c->notnull = !cols[i].nullable && !cols[i].primary_key;
        c->unique = cols[i].unique;
        snprintf(c->unique_name, sizeof(c->unique_name), "%s", cols[i].unique_name);
        c->autoinc = cols[i].auto_increment;
        c->index = cols[i].indexed;
        snprintf(c->index_name, sizeof(c->index_name), "%s", cols[i].index_name);
    }
    db_columns_free(cols, n);
    return true;
}

void design_new(DesignTable* t) {
    memset(t, 0, sizeof(*t));
    DesignCol* c = &t->cols[t->ncols++];
    c->orig = -1;
    snprintf(c->name, sizeof(c->name), "id");
    c->type = T_INT;
    c->pk = c->autoinc = true;
}

void design_add_column(DesignTable* t) {
    if (t->ncols >= DESIGN_MAX_COLS) return;
    DesignCol* c = &t->cols[t->ncols++];
    memset(c, 0, sizeof(*c));
    c->orig = -1;
    c->type = T_VARCHAR;
    snprintf(c->size, sizeof(c->size), "100");
}

// ── SQL ─────────────────────────────────────────────────────────

typedef SvStrBuf DBuf;                                       // buffer comune (CR-B2)
#define db_add svsb_puts
#define db_ident sql_ident_sb

static bool valid_name(const char* s) {
    if (!s[0] || strlen(s) > 63 || isdigit((unsigned char)s[0])) return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_') return false;
    return true;
}

static bool is_number(const char* s) {
    char* end;
    if (!*s) return false;
    strtod(s, &end);
    return *end == '\0' && !strpbrk(s, "xXnNiI");
}

// tipo SQL della colonna ("VARCHAR(40)")
static void type_sql(const DesignCol* c, char* out, size_t n) {
    if (design_type_sized(c->type)) snprintf(out, n, "%s(%s)", TYPES[c->type], c->size);
    else snprintf(out, n, "%s", TYPES[c->type]);
}

// DEFAULT come letterale SQL secondo il tipo (testo tra apici, numeri e booleani così come sono)
static void default_sql(DBuf* b, const DesignCol* c) {
    const char* v = c->def;
    if (!strcasecmp(v, "NULL")) { db_add(b, "NULL"); return; }
    bool numeric = c->type == T_INT || c->type == T_BIGINT || c->type == T_FLOAT || c->type == T_DECIMAL;
    if (numeric && is_number(v)) { db_add(b, v); return; }
    if (c->type == T_BOOL && (!strcasecmp(v, "true") || !strcasecmp(v, "false") || !strcmp(v, "1") || !strcmp(v, "0"))) {
        db_add(b, !strcasecmp(v, "true") || !strcmp(v, "1") ? "TRUE" : "FALSE");
        return;
    }
    db_add(b, "'");
    for (const char* s = v; *s; s++) {
        char one[3] = { *s, 0, 0 };
        if (*s == '\'') { one[1] = '\''; }
        else if (*s == '\\') { one[1] = '\\'; }
        db_add(b, one);
    }
    db_add(b, "'");
}

// definizione di colonna per CREATE TABLE / ADD COLUMN (la chiave primaria composta va a parte)
static void column_sql(DBuf* b, const DesignCol* c, bool inline_pk) {
    char t[48];
    type_sql(c, t, sizeof(t));
    db_ident(b, c->name);
    db_add(b, " ");
    db_add(b, t);
    if (inline_pk && c->pk) db_add(b, " PRIMARY KEY");
    if (c->autoinc) db_add(b, " AUTO_INCREMENT");
    if (c->notnull && !c->pk) db_add(b, " NOT NULL");
    if (c->unique && !c->pk) db_add(b, " UNIQUE");
    if (c->def[0] && !c->autoinc) { db_add(b, " DEFAULT "); default_sql(b, c); }
}

static bool validate(const DesignTable* t, char* err, size_t errn) {
    if (!valid_name(t->name)) { snprintf(err, errn, "Table name: letters, digits and _ (not starting with a digit)"); return false; }
    if (t->ncols == 0) { snprintf(err, errn, "A table needs at least one column"); return false; }
    int npk = 0;
    for (int i = 0; i < t->ncols; i++) {
        const DesignCol* c = &t->cols[i];
        if (!valid_name(c->name)) {
            if (c->name[0]) snprintf(err, errn, "Column '%.60s': use letters, digits and _ only", c->name);
            else snprintf(err, errn, "Column %d has no name", i + 1);
            return false;
        }
        for (int k = 0; k < i; k++)
            if (!strcasecmp(t->cols[k].name, c->name)) { snprintf(err, errn, "Column '%.60s' appears twice", c->name); return false; }
        if (design_type_sized(c->type) && (atoi(c->size) <= 0 || !is_number(c->size))) {
            snprintf(err, errn, "Column '%.60s': %s needs a length (e.g. 100)", c->name, TYPES[c->type]);
            return false;
        }
        if (c->autoinc && c->type != T_INT && c->type != T_BIGINT) {
            snprintf(err, errn, "Column '%.60s': AUTO_INCREMENT needs INT or BIGINT", c->name);
            return false;
        }
        if (c->autoinc && !c->pk) { snprintf(err, errn, "Column '%.60s': AUTO_INCREMENT must be the primary key", c->name); return false; }
        if (c->pk) npk++;
    }
    for (int i = 0; i < t->ncols; i++)
        if (t->cols[i].autoinc && npk > 1) { snprintf(err, errn, "AUTO_INCREMENT needs a single-column primary key"); return false; }
    return true;
}

// CREATE INDEX per la colonna (nome ix_<tabella>_<colonna>)
static void index_sql(DBuf* b, const char* table, const char* col) {
    char in[80];
    snprintf(in, sizeof(in), "ix_%.30s_%.30s", table, col);
    db_add(b, "CREATE INDEX "); db_ident(b, in); db_add(b, " ON "); db_ident(b, table);
    db_add(b, " ("); db_ident(b, col); db_add(b, ")");
}

static char* create_sql(const DesignTable* t) {
    DBuf b = {0};
    int npk = 0;
    for (int i = 0; i < t->ncols; i++) npk += t->cols[i].pk;
    db_add(&b, "CREATE TABLE ");
    db_ident(&b, t->name);
    db_add(&b, " (\n");
    for (int i = 0; i < t->ncols; i++) {
        db_add(&b, "    ");
        column_sql(&b, &t->cols[i], npk == 1);
        if (i + 1 < t->ncols || npk > 1) db_add(&b, ",");
        db_add(&b, "\n");
    }
    if (npk > 1) {
        db_add(&b, "    PRIMARY KEY (");
        int k = 0;
        for (int i = 0; i < t->ncols; i++) if (t->cols[i].pk) { if (k++) db_add(&b, ", "); db_ident(&b, t->cols[i].name); }
        db_add(&b, ")\n");
    }
    db_add(&b, ")");
    for (int i = 0; i < t->ncols; i++)
        if (t->cols[i].index && !t->cols[i].pk) { db_add(&b, ";\n"); index_sql(&b, t->name, t->cols[i].name); }
    if (b.oom) { free(b.p); return NULL; }
    return b.p;
}

static void stmt_begin(DBuf* b, const char* table) {
    if (b->n) db_add(b, ";\n");
    db_add(b, "ALTER TABLE ");
    db_ident(b, table);
    db_add(b, " ");
}

char* design_sql(const DesignTable* orig, const DesignTable* cur, char* err, size_t errn) {
    if (!validate(cur, err, errn)) return NULL;
    if (!orig) return create_sql(cur);

    // tabella esistente: chiave primaria e AUTO_INCREMENT non si cambiano qui
    for (int i = 0; i < cur->ncols; i++) {
        const DesignCol* c = &cur->cols[i];
        bool was_pk = c->orig >= 0 && orig->cols[c->orig].pk, was_ai = c->orig >= 0 && orig->cols[c->orig].autoinc;
        if (c->pk != was_pk || c->autoinc != was_ai) {
            snprintf(err, errn, "The primary key and AUTO_INCREMENT of an existing table cannot be changed here "
                                "(column '%.60s')", c->name);
            return NULL;
        }
    }
    const char* tn = orig->name;          // i comandi usano il nome attuale; RENAME TO per ultimo
    DBuf b = {0};
    char t[48];
    // 1. modifiche che dipendono dai dati e possono fallire (tipo, NOT NULL, UNIQUE): per prime, così un
    //    errore lascia la tabella com'era (il DDL del motore non si annulla con ROLLBACK)
    for (int i = 0; i < cur->ncols; i++) {
        const DesignCol* c = &cur->cols[i];
        if (c->orig < 0) continue;
        const DesignCol* o = &orig->cols[c->orig];
        if (c->type != o->type || (design_type_sized(c->type) && strcmp(c->size, o->size))) {
            type_sql(c, t, sizeof(t));
            stmt_begin(&b, tn); db_add(&b, "ALTER COLUMN "); db_ident(&b, o->name); db_add(&b, " TYPE "); db_add(&b, t);
        }
        if (c->notnull && !o->notnull && !c->pk) {
            stmt_begin(&b, tn); db_add(&b, "ALTER COLUMN "); db_ident(&b, o->name); db_add(&b, " SET NOT NULL");
        }
        if (c->unique && !o->unique && !c->pk) {
            char cn[80];
            snprintf(cn, sizeof(cn), "uq_%.30s_%.30s", tn, c->name);
            stmt_begin(&b, tn); db_add(&b, "ADD CONSTRAINT "); db_ident(&b, cn);
            db_add(&b, " UNIQUE ("); db_ident(&b, o->name); db_add(&b, ")");
        }
    }
    // 2. colonne eliminate
    for (int i = 0; i < orig->ncols; i++) {
        bool kept = false;
        for (int k = 0; k < cur->ncols && !kept; k++) kept = cur->cols[k].orig == i;
        if (kept) continue;
        if (orig->cols[i].pk) { free(b.p); snprintf(err, errn, "Column '%.60s' is part of the primary key and cannot be removed here", orig->cols[i].name); return NULL; }
        if (orig->cols[i].unique && orig->cols[i].unique_name[0]) {
            stmt_begin(&b, tn); db_add(&b, "DROP CONSTRAINT "); db_ident(&b, orig->cols[i].unique_name);
        }
        stmt_begin(&b, tn); db_add(&b, "DROP COLUMN "); db_ident(&b, orig->cols[i].name);
    }
    // 3. il resto delle colonne esistenti: indici e UNIQUE e NOT NULL tolti, DEFAULT, nome
    for (int i = 0; i < cur->ncols; i++) {
        const DesignCol* c = &cur->cols[i];
        if (c->orig < 0) continue;
        const DesignCol* o = &orig->cols[c->orig];
        if (!c->index && o->index && o->index_name[0]) {
            if (b.n) db_add(&b, ";\n");
            db_add(&b, "DROP INDEX "); db_ident(&b, o->index_name); db_add(&b, " ON "); db_ident(&b, tn);
        }
        if (!c->unique && o->unique && !c->pk) {
            if (!o->unique_name[0]) {
                free(b.p);
                snprintf(err, errn, "The UNIQUE of column '%.60s' has no constraint name: remove it with ALTER TABLE", c->name);
                return NULL;
            }
            stmt_begin(&b, tn); db_add(&b, "DROP CONSTRAINT "); db_ident(&b, o->unique_name);
        }
        if (!c->notnull && o->notnull && !c->pk) {
            stmt_begin(&b, tn); db_add(&b, "ALTER COLUMN "); db_ident(&b, o->name); db_add(&b, " DROP NOT NULL");
        }
        if (strcmp(c->def, o->def) && !c->autoinc) {
            stmt_begin(&b, tn); db_add(&b, "ALTER COLUMN "); db_ident(&b, o->name);
            if (c->def[0]) { db_add(&b, " SET DEFAULT "); default_sql(&b, c); }
            else db_add(&b, " DROP DEFAULT");
        }
        if (strcmp(c->name, o->name)) {
            stmt_begin(&b, tn); db_add(&b, "RENAME COLUMN "); db_ident(&b, o->name); db_add(&b, " TO "); db_ident(&b, c->name);
        }
    }
    // 4. colonne nuove
    for (int i = 0; i < cur->ncols; i++) {
        const DesignCol* c = &cur->cols[i];
        if (c->orig >= 0) continue;
        if (c->pk || c->autoinc) { free(b.p); snprintf(err, errn, "A new column cannot be part of the primary key of an existing table ('%.60s')", c->name); return NULL; }
        stmt_begin(&b, tn); db_add(&b, "ADD COLUMN "); column_sql(&b, c, false);
    }
    // indici nuovi (con i nomi di colonna finali, prima della rinomina della tabella)
    for (int i = 0; i < cur->ncols; i++) {
        const DesignCol* c = &cur->cols[i];
        bool had = c->orig >= 0 && orig->cols[c->orig].index;
        if (!c->index || had || c->pk) continue;
        if (b.n) db_add(&b, ";\n");
        index_sql(&b, tn, c->name);
    }
    // 5. nome della tabella
    if (strcmp(cur->name, orig->name)) { stmt_begin(&b, tn); db_add(&b, "RENAME TO "); db_ident(&b, cur->name); }
    if (b.oom) { free(b.p); snprintf(err, errn, "Out of memory"); return NULL; }
    if (!b.p) { snprintf(err, errn, "No changes"); return NULL; }
    return b.p;
}

// ── diff tra schemi (AP2) ──

static bool name_in(const NameList* l, const char* n) {
    for (int i = 0; l && i < l->count; i++) if (!strcasecmp(l->names[i], n)) return true;
    return false;
}

// testo in un commento "-- ...": a capo lo chiuderebbe e il resto diventerebbe SQL
static void comment_text(SvStrBuf* b, const char* s) {
    for (; *s; s++) svsb_putc(b, *s == '\n' || *s == '\r' ? ' ' : *s);
}

// CREATE TABLE come lo scrive SHOW CREATE TABLE (con chiavi esterne e indici), seguito da ";\n"
static bool show_create(SvStrBuf* b, const char* db, const char* table) {
    SvStrBuf q = {0};
    svsb_puts(&q, "SHOW CREATE TABLE "); sql_ident_sb(&q, db); svsb_puts(&q, "."); sql_ident_sb(&q, table);
    QueryResult* r = q.p && !q.oom ? db_execute(q.p) : NULL;
    free(q.p);
    bool ok = r && r->success && r->num_rows > 0 && r->num_cols > 1 && !r->rows[0].cells[1].is_null;
    if (ok) { svsb_puts(b, r->rows[0].cells[1].value); svsb_puts(b, ";\n"); }
    db_result_free(r);
    return ok;
}

char* design_schema_sql(const char* db, size_t max) {
    NameList* l = db_list_tables(db);
    if (!l) return NULL;
    SvStrBuf b = {0};
    for (int i = 0; i < l->count && b.n < max; i++) show_create(&b, db, l->names[i]);
    db_namelist_free(l);
    if (b.oom) { free(b.p); return NULL; }
    return b.p ? b.p : strdup("");
}

// i tipi come li dà il catalogo: il designer ne conosce solo alcuni (gli altri diventano TEXT)
static void raw_type(const ColumnInfo* c, int n, const char* name, char* out, size_t on) {
    out[0] = '\0';
    for (int i = 0; i < n; i++) if (!strcasecmp(c[i].name, name)) { snprintf(out, on, "%s", c[i].type); return; }
}

// shortcut: niente rinomine (una colonna rinominata è tolta e aggiunta), chiavi esterne di tabelle già
// presenti, viste, trigger e routine; tabelle nuove nell'ordine del catalogo (di solito quello giusto per
// le chiavi esterne). Da fare se qualcuno migra schemi con questi oggetti.
char* design_diff_sql(const char* src, const char* dst, char* err, size_t errn) {
    NameList* ts = db_list_tables(src);
    NameList* td = db_list_tables(dst);
    if (!ts || !td) {
        snprintf(err, errn, "Database '%.60s' not found", ts ? dst : src);
        db_namelist_free(ts); db_namelist_free(td);
        return NULL;
    }
    DesignTable* o = malloc(sizeof(*o));
    DesignTable* c = malloc(sizeof(*c));
    SvStrBuf b = {0};
    int changes = 0;
    svsb_puts(&b, "-- Migration: makes the schema of "); comment_text(&b, dst);
    svsb_puts(&b, " like "); comment_text(&b, src); svsb_puts(&b, " (review it before running it)\nUSE ");
    sql_ident_sb(&b, dst);
    svsb_puts(&b, ";\n");
    for (int i = 0; o && c && i < ts->count; i++) {
        const char* t = ts->names[i];
        if (!name_in(td, t)) {
            if (!show_create(&b, src, t)) { svsb_puts(&b, "-- "); comment_text(&b, t); svsb_puts(&b, ": cannot read CREATE TABLE\n"); }
            changes++;
            continue;
        }
        if (!design_load(c, src, t) || !design_load(o, dst, t)) continue;
        int ns = 0, nd = 0;
        ColumnInfo* cs = db_list_columns(src, t, &ns);
        ColumnInfo* cd = db_list_columns(dst, t, &nd);
        SvStrBuf types = {0};
        for (int k = 0; k < c->ncols; k++) {
            DesignCol* col = &c->cols[k];
            col->orig = -1;
            for (int j = 0; j < o->ncols; j++) if (!strcasecmp(o->cols[j].name, col->name)) { col->orig = j; break; }
            if (col->orig < 0) continue;
            snprintf(col->name, sizeof(col->name), "%s", o->cols[col->orig].name);   // stesse lettere: niente RENAME
            char a[64], d[64];
            raw_type(cs, ns, col->name, a, sizeof(a));
            raw_type(cd, nd, col->name, d, sizeof(d));
            if (strcasecmp(a, d)) {
                if (types.n) svsb_puts(&types, ";\n");
                svsb_puts(&types, "ALTER TABLE "); sql_ident_sb(&types, t); svsb_puts(&types, " ALTER COLUMN ");
                sql_ident_sb(&types, col->name); svsb_puts(&types, " TYPE "); svsb_puts(&types, a);
            }
            col->type = o->cols[col->orig].type;               // il tipo l'ha già confrontato chi sta sopra
            snprintf(col->size, sizeof(col->size), "%s", o->cols[col->orig].size);
        }
        if (cs) db_columns_free(cs, ns);
        if (cd) db_columns_free(cd, nd);
        snprintf(c->name, sizeof(c->name), "%s", o->name);
        char e[300];
        char* alter = design_sql(o, c, e, sizeof(e));
        if (types.p) { svsb_puts(&b, types.p); svsb_puts(&b, ";\n"); changes++; }
        if (alter) { svsb_puts(&b, alter); svsb_puts(&b, ";\n"); changes++; }
        else if (strcmp(e, "No changes")) {
            svsb_puts(&b, "-- "); comment_text(&b, t); svsb_puts(&b, ": "); comment_text(&b, e); svsb_puts(&b, "\n");
            changes++;
        }
        free(alter);
        free(types.p);
    }
    bool header = false;
    for (int i = td->count - 1; i >= 0; i--) {               // al contrario: le figlie prima dei genitori
        if (name_in(ts, td->names[i])) continue;
        if (!header) { svsb_puts(&b, "-- Only in "); comment_text(&b, dst); svsb_puts(&b, ": dropping deletes their data\n"); header = true; }
        svsb_puts(&b, "DROP TABLE "); sql_ident_sb(&b, td->names[i]); svsb_puts(&b, ";\n");
        changes++;
    }
    bool oom = !o || !c || b.oom;
    free(o); free(c);
    db_namelist_free(ts); db_namelist_free(td);
    if (oom || !changes) {
        snprintf(err, errn, oom ? "Out of memory" : "No differences: %.60s and %.60s have the same tables and columns", src, dst);
        free(b.p);
        return NULL;
    }
    return b.p;
}
