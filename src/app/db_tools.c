#include "db_tools.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// ── risultati costruiti qui ─────────────────────────────────────

static QueryResult* new_result(int ncols, const char* const* names, const char* const* types) {
    QueryResult* r = calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    r->col_names = calloc((size_t)ncols, sizeof(char*));
    r->col_types = calloc((size_t)ncols, sizeof(char*));
    if (!r->col_names || !r->col_types) { free(r->col_names); free(r->col_types); free(r); return NULL; }
    r->num_cols = ncols;
    for (int i = 0; i < ncols; i++) {
        r->col_names[i] = strdup(names[i]);
        r->col_types[i] = strdup(types ? types[i] : "TEXT");
    }
    r->success = true;
    return r;
}

static bool add_row(QueryResult* r, int* cap, const char* const* vals, const CellType* types) {
    if (r->num_rows >= *cap) {
        int nc = *cap ? *cap * 2 : 32;
        Row* rows = realloc(r->rows, sizeof(Row) * (size_t)nc);
        if (!rows) return false;
        r->rows = rows;
        *cap = nc;
    }
    if (!db_row_set(&r->rows[r->num_rows], r->num_cols, vals, types)) return false;
    r->num_rows++;
    return true;
}

// ── ricerca ─────────────────────────────────────────────────────

// sottostringa senza distinzione tra maiuscole e minuscole (strcasestr non c'è su Windows)
static bool ci_contains(const char* hay, const char* needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (; *hay; hay++)
        if (!strncasecmp(hay, needle, n)) return true;
    return false;
}

// '%testo%' per LIKE ... ESCAPE '!': % _ e ! del testo valgono per sé, apici e backslash raddoppiati
static void like_literal(const char* needle, char* out, size_t n) {
    size_t k = 0;
    if (k + 2 < n) { out[k++] = '\''; out[k++] = '%'; }
    for (const char* s = needle; *s && k + 5 < n; s++) {
        char c = *s;
        if (c == '%' || c == '_' || c == '!') out[k++] = '!';
        else if (c == '\'' || c == '\\') out[k++] = c;
        out[k++] = c;
    }
    if (k + 3 <= n) { out[k++] = '%'; out[k++] = '\''; }
    out[k] = '\0';
}

char* dbt_search_select(const char* db, const char* table, const char* needle) {
    int n = 0;
    ColumnInfo* cols = db_list_columns(db, table, &n);
    if (!cols || n == 0) { db_columns_free(cols, n); return NULL; }
    char lit[600];
    like_literal(needle, lit, sizeof(lit));
    size_t cap = 64 + strlen(table) + (size_t)n * (strlen(lit) + 100), len = 0;
    char* s = malloc(cap);
    if (!s) { db_columns_free(cols, n); return NULL; }
    len += (size_t)snprintf(s + len, cap - len, "SELECT * FROM `%s` WHERE ", table);
    for (int i = 0; i < n; i++)
        len += (size_t)snprintf(s + len, cap - len, "%s`%s` LIKE %s ESCAPE '!'", i ? " OR " : "", cols[i].name, lit);
    db_columns_free(cols, n);
    return s;
}

// esecuzione degli statement: la GUI la fa passare dal suo thread di lavoro (ui_exec in window.c)
static QueryResult* (*g_dbt_exec)(const char*) = NULL;
void dbt_set_exec(QueryResult* (*fn)(const char* sql)) { g_dbt_exec = fn; }
static QueryResult* dbt_exec(const char* sql) { return g_dbt_exec ? g_dbt_exec(sql) : db_execute(sql); }

QueryResult* dbt_search(const char* db, const char* needle, int limit, int* tables_hit, bool* truncated) {
    static const char* const NAMES[4] = { "Table", "Column", "Value", "Row" };
    if (tables_hit) *tables_hit = 0;
    if (truncated) *truncated = false;
    if (limit <= 0) limit = 1000;
    QueryResult* out = new_result(4, NAMES, NULL);
    NameList* tables = db_list_tables(db);
    if (!out || !tables || !needle || !needle[0]) { if (tables) db_namelist_free(tables); return out; }
    int cap = 0;
    for (int t = 0; t < tables->count && out->num_rows < limit; t++) {
        char* sql = dbt_search_select(db, tables->names[t], needle);
        if (!sql) continue;
        QueryResult* r = dbt_exec(sql);
        free(sql);
        if (!r || !r->success || r->num_rows == 0) { db_result_free(r); continue; }
        if (tables_hit) (*tables_hit)++;
        // chiave della riga: le colonne della chiave primaria ("id=3"), altrimenti il numero della riga
        int n = 0;
        ColumnInfo* cols = db_list_columns(db, tables->names[t], &n);
        int pk[16], npk = 0;                            // SV_MAX_KEY_COLS
        for (int c = 0; c < r->num_cols && npk < 16; c++)
            for (int k = 0; k < n; k++)
                if (cols[k].primary_key && !strcasecmp(cols[k].name, r->col_names[c])) pk[npk++] = c;
        db_columns_free(cols, n);
        for (int i = 0; i < r->num_rows && out->num_rows < limit; i++) {
            char key[256];
            size_t kl = 0;
            key[0] = '\0';
            for (int k = 0; k < npk; k++)
                kl += (size_t)snprintf(key + kl, sizeof(key) - kl < 2 ? 0 : sizeof(key) - kl, "%s%s=%.60s", k ? ", " : "",
                                       r->col_names[pk[k]], r->rows[i].cells[pk[k]].value);
            if (!npk) snprintf(key, sizeof(key), "row %d", i + 1);
            for (int c = 0; c < r->num_cols && out->num_rows < limit; c++) {
                const Cell* cell = &r->rows[i].cells[c];
                if (cell->is_null || !ci_contains(cell->value, needle)) continue;
                const char* v[4] = { tables->names[t], r->col_names[c], cell->value, key };
                add_row(out, &cap, v, NULL);
            }
        }
        if (out->num_rows >= limit && truncated) *truncated = true;
        db_result_free(r);
    }
    db_namelist_free(tables);
    return out;
}

// ── panoramica ──────────────────────────────────────────────────

static void human_size(uint64_t b, char* out, size_t n) {
    if (b < 1024) snprintf(out, n, "%llu B", (unsigned long long)b);
    else if (b < 1024 * 1024) snprintf(out, n, "%.1f KB", (double)b / 1024);
    else snprintf(out, n, "%.1f MB", (double)b / (1024.0 * 1024.0));
}

QueryResult* dbt_overview(const char* db) {
    static const char* const NAMES[8] = { "Table", "Rows", "Columns", "Primary key", "Indexes", "Foreign keys", "Referenced by", "Size" };
    static const char* const TYPES[8] = { "TEXT", "INT", "INT", "TEXT", "INT", "INT", "TEXT", "TEXT" };
    QueryResult* out = new_result(8, NAMES, TYPES);
    NameList* tables = db_list_tables(db);
    if (!out || !tables) { if (tables) db_namelist_free(tables); return out; }
    int nf = 0;
    ForeignKeyInfo* fks = db_list_foreign_keys(db, &nf);
    int cap = 0;
    uint64_t tot_rows = 0, tot_size = 0;
    clock_t start = clock();
    bool estimated = false;
    for (int t = 0; t < tables->count; t++) {
        const char* name = tables->names[t];
        char sql[200], rows[32] = "?", ncols[16], pk[200] = "", nidx[16] = "0", fko[16], refs[300] = "", size[32] = "";
        TableInfo ti;
        int ni = 0;
        bool have_info = db_table_info(db, name, &ti, &ni);
        // righe contate; dopo ~1,5 s di conteggi il contatore del catalogo ("~")
        if ((double)(clock() - start) / CLOCKS_PER_SEC < 1.5 || !have_info) {
            snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM `%.120s`", name);
            QueryResult* c = dbt_exec(sql);
            if (c && c->success && c->num_rows) { snprintf(rows, sizeof(rows), "%s", c->rows[0].cells[0].value); tot_rows += strtoull(rows, NULL, 10); }
            db_result_free(c);
        } else {
            snprintf(rows, sizeof(rows), "~%llu", (unsigned long long)ti.num_rows);
            tot_rows += ti.num_rows;
            estimated = true;
        }
        int n = 0;
        ColumnInfo* cols = db_list_columns(db, name, &n);
        snprintf(ncols, sizeof(ncols), "%d", n);
        size_t pl = 0;
        for (int k = 0; k < n; k++)
            if (cols[k].primary_key && pl + 2 < sizeof(pk))
                pl += (size_t)snprintf(pk + pl, sizeof(pk) - pl, "%s%.60s", pl ? ", " : "", cols[k].name);
        db_columns_free(cols, n);
        if (have_info) {
            snprintf(nidx, sizeof(nidx), "%d", ni);
            human_size(ti.size_bytes, size, sizeof(size));
            tot_size += ti.size_bytes;
        }
        int nout = 0;
        size_t rl = 0;
        for (int k = 0; k < nf; k++) {
            if (!strcasecmp(fks[k].table, name)) nout++;
            if (!strcasecmp(fks[k].ref_table, name) && rl + 2 < sizeof(refs)) {
                bool dup = false;     // una tabella sola volta
                for (int j = 0; j < k && !dup; j++) dup = !strcasecmp(fks[j].ref_table, name) && !strcasecmp(fks[j].table, fks[k].table);
                if (!dup) rl += (size_t)snprintf(refs + rl, sizeof(refs) - rl, "%s%.60s", rl ? ", " : "", fks[k].table);
            }
        }
        snprintf(fko, sizeof(fko), "%d", nout);
        const char* v[8] = { name, rows, ncols, pk[0] ? pk : NULL, nidx, fko, refs, size };
        static const CellType T[8] = { CELL_TYPE_STRING, CELL_TYPE_INT, CELL_TYPE_INT, CELL_TYPE_STRING, CELL_TYPE_INT,
                                       CELL_TYPE_INT, CELL_TYPE_STRING, CELL_TYPE_STRING };
        add_row(out, &cap, v, T);
    }
    // riga dei totali
    char trows[32], tsize[32], tcount[48];
    snprintf(trows, sizeof(trows), "%s%llu", estimated ? "~" : "", (unsigned long long)tot_rows);
    human_size(tot_size, tsize, sizeof(tsize));
    snprintf(tcount, sizeof(tcount), "%d tables", tables->count);
    const char* v[8] = { tcount, trows, "", "", "", "", "", tsize };
    static const CellType T[8] = { CELL_TYPE_STRING, CELL_TYPE_INT, CELL_TYPE_INT, CELL_TYPE_STRING, CELL_TYPE_INT,
                                   CELL_TYPE_INT, CELL_TYPE_STRING, CELL_TYPE_STRING };
    if (tables->count) add_row(out, &cap, v, T);
    db_foreign_keys_free(fks);
    db_namelist_free(tables);
    return out;
}

// ── esercizi (DI1): correzione confrontando i risultati ─────────

// impronta di un risultato: FNV-1a sulle righe; senza ORDER BY le righe sono un multiinsieme (impronte ordinate).
// shortcut: valori confrontati come testo (2.5 e 2.50 differiscono), da normalizzare i numeri se i docenti lo chiedono
static unsigned long long fnv(unsigned long long h, const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}
static int cmp_u64(const void* a, const void* b) {
    unsigned long long x = *(const unsigned long long*)a, y = *(const unsigned long long*)b;
    return x < y ? -1 : x > y;
}
static bool result_digest(const QueryResult* r, bool ordered, unsigned long long* out) {
    unsigned long long* rh = malloc(sizeof(*rh) * (size_t)(r->num_rows ? r->num_rows : 1));
    if (!rh) return false;
    for (int i = 0; i < r->num_rows; i++) {
        unsigned long long h = 1469598103934665603ULL;
        for (int c = 0; c < r->num_cols && c < r->rows[i].num_cells; c++) {
            const Cell* cell = &r->rows[i].cells[c];
            if (cell->is_null) h = fnv(h, "\1N", 2);
            else h = fnv(h, cell->value, strlen(cell->value));
            h = fnv(h, "\0", 1);
        }
        rh[i] = h;
    }
    if (!ordered) qsort(rh, (size_t)r->num_rows, sizeof(*rh), cmp_u64);
    unsigned long long h = fnv(1469598103934665603ULL, (const char*)&r->num_cols, sizeof(r->num_cols));
    for (int i = 0; i < r->num_rows; i++) h = fnv(h, (const char*)&rh[i], sizeof(rh[i]));
    free(rh);
    *out = h;
    return true;
}

typedef struct {
    char title[160];
    char* expect;           // query attesa (malloc) o NULL se sigillata
    bool sealed, ordered;
    int rows, cols;
    unsigned long long hash;
    char* answer;           // testo dello studente (malloc), "" se manca
    const char* head;       // inizio della riga "-- @exercise" (per il sigillo)
} Exercise;

static char* dup_range(const char* a, const char* b) {
    char* s = malloc((size_t)(b - a) + 1);
    if (s) { memcpy(s, a, (size_t)(b - a)); s[b - a] = '\0'; }
    return s;
}
static bool append_text(char** s, const char* a, size_t n) {
    size_t old = *s ? strlen(*s) : 0;
    char* p = realloc(*s, old + n + 2);
    if (!p) return false;
    if (old) p[old++] = ' ';
    memcpy(p + old, a, n);
    p[old + n] = '\0';
    *s = p;
    return true;
}
// "-- @nome resto": puntatore a resto (spazi saltati) se la riga [l, e) è quel marcatore
static const char* marker(const char* l, const char* e, const char* name) {
    while (l < e && (*l == ' ' || *l == '\t')) l++;
    if (e - l < 4 || strncmp(l, "--", 2)) return NULL;
    l += 2;
    while (l < e && (*l == ' ' || *l == '\t')) l++;
    size_t n = strlen(name);
    if ((size_t)(e - l) < n + 1 || *l != '@' || strncasecmp(l + 1, name, n)) return NULL;
    l += 1 + n;
    if (l < e && *l != ' ' && *l != '\t' && *l != '\r') return NULL;
    while (l < e && (*l == ' ' || *l == '\t')) l++;
    return l;
}
static const char* trim_end(const char* a, const char* e) {
    while (e > a && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n' || e[-1] == ';')) e--;
    return e;
}

static void exercises_free(Exercise* ex, int n) {
    for (int i = 0; i < n; i++) { free(ex[i].expect); free(ex[i].answer); }
    free(ex);
}

// divide lo script; *db = database di "-- @database nome" (o ""). NULL + err se nessun esercizio o manca memoria
static Exercise* exercises_parse(const char* s, int* out_n, char* db, size_t dbn, char* err, size_t errn) {
    Exercise* ex = NULL;
    int n = 0, cap = 0;
    db[0] = '\0';
    const char* body = NULL;   // inizio della risposta dell'esercizio corrente
    for (const char* l = s; *l;) {
        const char* e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        const char* v;
        if ((v = marker(l, e, "exercise"))) {
            if (n) ex[n - 1].answer = body ? dup_range(body, l) : NULL;
            if (n == cap) {
                Exercise* p = realloc(ex, sizeof(*ex) * (size_t)(cap = cap ? cap * 2 : 8));
                if (!p) goto oom;
                ex = p;
            }
            memset(&ex[n], 0, sizeof(*ex));
            snprintf(ex[n].title, sizeof(ex[n].title), "%.*s", (int)(trim_end(v, e) - v), v);
            ex[n].head = l;
            n++;
            body = *e ? e + 1 : e;
        } else if (n && body == l && (v = marker(l, e, "expect"))) {
            if (!append_text(&ex[n - 1].expect, v, (size_t)(trim_end(v, e) - v))) goto oom;
            body = *e ? e + 1 : e;
        } else if (n && body == l && (v = marker(l, e, "hash"))) {
            char o = 0;
            if (sscanf(v, "%c %d %d %llx", &o, &ex[n - 1].rows, &ex[n - 1].cols, &ex[n - 1].hash) == 4) {
                ex[n - 1].sealed = true;
                ex[n - 1].ordered = o == 'o';
            }
            body = *e ? e + 1 : e;
        } else if (!n && (v = marker(l, e, "database"))) {
            snprintf(db, dbn, "%.*s", (int)(trim_end(v, e) - v), v);
        }
        l = *e ? e + 1 : e;
    }
    if (!n) {
        snprintf(err, errn, "%s", "No exercises: start each one with a line -- @exercise <title>");
        return NULL;
    }
    ex[n - 1].answer = dup_range(body, body + strlen(body));
    for (int i = 0; i < n; i++) {
        if (!ex[i].answer) goto oom;
        if (!ex[i].ordered && ex[i].expect) ex[i].ordered = ci_contains(ex[i].expect, "ORDER BY");
    }
    *out_n = n;
    return ex;
oom:
    if (ex) exercises_free(ex, n);
    snprintf(err, errn, "%s", "Out of memory");
    return NULL;
}

// testo senza spazi, ';' finali e righe di solo commento: "" = nessuna risposta
static bool has_code(const char* s) {
    for (const char* l = s; *l;) {
        const char* e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        const char* p = l;
        while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == ';')) p++;
        if (p < e && strncmp(p, "--", 2) && *p != '#') return true;
        l = *e ? e + 1 : e;
    }
    return false;
}

static bool use_db(const char* db, char* err, size_t errn) {
    if (!db[0]) return true;
    char sql[160];
    snprintf(sql, sizeof(sql), "USE `%.64s`", db);
    QueryResult* r = dbt_exec(sql);
    bool ok = r && r->success;
    if (!ok) snprintf(err, errn, "Database '%.60s' not found", db);
    db_result_free(r);
    return ok;
}

// esegue la query attesa (se c'è) e ne prende righe, colonne e impronta
static bool expect_digest(Exercise* x, char* err, size_t errn) {
    if (x->sealed) return true;
    if (!x->expect) { snprintf(err, errn, "%s", "no -- @expect query"); return false; }
    QueryResult* r = db_statement_is_read(x->expect) ? dbt_exec(x->expect) : NULL;
    bool ok = r && r->success && result_digest(r, x->ordered, &x->hash);
    if (ok) { x->rows = r->num_rows; x->cols = r->num_cols; }
    else snprintf(err, errn, "the expected query fails: %.300s", r ? r->error : "it is not a SELECT");
    db_result_free(r);
    return ok;
}

QueryResult* dbt_grade(const char* script, int* correct, int* total, char* err, size_t errn) {
    char db[80];
    int n = 0;
    *correct = *total = 0;
    Exercise* ex = exercises_parse(script, &n, db, sizeof(db), err, errn);
    if (!ex) return NULL;
    if (!use_db(db, err, errn)) { exercises_free(ex, n); return NULL; }
    static const char* const NAMES[4] = { "#", "Exercise", "Result", "Detail" };
    QueryResult* out = new_result(4, NAMES, NULL);
    int cap = 0, ok_n = 0, graded = n;   // senza query attesa l'esercizio non conta nel voto
    for (int i = 0; out && i < n; i++) {
        Exercise* x = &ex[i];
        char num[16], detail[400], ans_err[340];
        const char* verdict = "wrong";
        snprintf(num, sizeof(num), "%d", i + 1);
        detail[0] = '\0';
        char* a = x->answer;
        a[trim_end(a, a + strlen(a)) - a] = '\0';
        if (!expect_digest(x, ans_err, sizeof(ans_err))) {
            verdict = "not graded";
            graded--;
            snprintf(detail, sizeof(detail), "%s", ans_err);
        } else if (!has_code(a)) {
            verdict = "missing";
            snprintf(detail, sizeof(detail), "%s", "No query written under the exercise");
        } else if (!db_statement_is_read(a)) {
            verdict = "error";
            snprintf(detail, sizeof(detail), "%s", "Only one SELECT is graded: no changes to the data");
        } else {
            QueryResult* r = dbt_exec(a);
            unsigned long long h = 0;
            if (!r || !r->success) {
                verdict = "error";
                snprintf(detail, sizeof(detail), "%.390s", r ? r->error : "Out of memory");
            } else if (!result_digest(r, x->ordered, &h)) {
                verdict = "error";
                snprintf(detail, sizeof(detail), "%s", "Out of memory");
            } else if (h == x->hash && r->num_rows == x->rows && r->num_cols == x->cols) {
                verdict = "correct";
                ok_n++;
            } else if (r->num_cols != x->cols) {
                snprintf(detail, sizeof(detail), "%d columns expected, %d returned", x->cols, r->num_cols);
            } else if (r->num_rows != x->rows) {
                snprintf(detail, sizeof(detail), "%d rows expected, %d returned", x->rows, r->num_rows);
            } else {
                snprintf(detail, sizeof(detail), "%s", x->ordered ? "Same number of rows, different values or order"
                                                                  : "Same number of rows, different values");
            }
            db_result_free(r);
        }
        const char* v[4] = { num, x->title, verdict, detail };
        if (!add_row(out, &cap, v, NULL)) { db_result_free(out); out = NULL; }
    }
    if (out) {
        char score[32], grade[32];
        snprintf(score, sizeof(score), "%d/%d", ok_n, graded);
        if (graded > 0) snprintf(grade, sizeof(grade), "%d/30", (ok_n * 30 * 2 + graded) / (2 * graded));   // arrotondato
        else snprintf(grade, sizeof(grade), "%s", "-");
        const char* v[4] = { "", "Grade", score, grade };
        if (!add_row(out, &cap, v, NULL)) { db_result_free(out); out = NULL; }
    }
    if (!out) snprintf(err, errn, "%s", "Out of memory");
    *correct = ok_n;
    *total = graded;
    exercises_free(ex, n);
    return out;
}

char* dbt_seal(const char* script, char* err, size_t errn) {
    char db[80];
    int n = 0;
    Exercise* ex = exercises_parse(script, &n, db, sizeof(db), err, errn);
    if (!ex) return NULL;
    if (!use_db(db, err, errn)) { exercises_free(ex, n); return NULL; }
    size_t cap = strlen(script) + (size_t)n * 64 + 1, k = 0;
    char* out = malloc(cap);
    const char* p = script;
    for (int i = 0; out && i < n; i++) {
        Exercise* x = &ex[i];
        char e2[340];
        if (!x->expect && !x->sealed) continue;   // esercizio libero: resta com'è, non entra nel voto
        if (!expect_digest(x, e2, sizeof(e2))) {
            snprintf(err, errn, "Exercise %d: %s", i + 1, e2);
            free(out);
            out = NULL;
            break;
        }
        // il testo fino all'esercizio, la sua riga, l'impronta al posto di @expect / @hash, poi la risposta
        const char* e = strchr(x->head, '\n');
        e = e ? e + 1 : x->head + strlen(x->head);
        memcpy(out + k, p, (size_t)(e - p));
        k += (size_t)(e - p);
        k += (size_t)snprintf(out + k, cap - k, "-- @hash %c %d %d %016llx\n", x->ordered ? 'o' : 'u', x->rows, x->cols, x->hash);
        p = e;
        while (*p) {   // salta le righe @expect / @hash già presenti
            const char* le = strchr(p, '\n');
            if (!le) le = p + strlen(p);
            if (!marker(p, le, "expect") && !marker(p, le, "hash")) break;
            p = *le ? le + 1 : le;
        }
    }
    if (out) {
        size_t rest = strlen(p);
        memcpy(out + k, p, rest + 1);
    } else if (!err[0]) snprintf(err, errn, "%s", "Out of memory");
    exercises_free(ex, n);
    return out;
}
