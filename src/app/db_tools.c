#include "db_tools.h"
#include "i18n.h"
#include "../../include/common.h"
#include "../platform_compat.h"
#include "sql_dump.h"
#include "sql_import.h"
#include "sql_text.h"
#include "../query/lexer.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef _WIN32
#define TokenType WinTokenType                       // winnt.h ha un TokenType suo, il lexer anche
#include <windows.h>
#undef TokenType
#else
#include <unistd.h>
#endif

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
#define FNV0 1469598103934665603ULL
static unsigned long long fnv(unsigned long long h, const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 1099511628211ULL; }
    return h;
}
static int cmp_u64(const void* a, const void* b) {
    unsigned long long x = *(const unsigned long long*)a, y = *(const unsigned long long*)b;
    return x < y ? -1 : x > y;
}
static unsigned long long row_hash(const QueryResult* r, int i) {
    unsigned long long h = FNV0;
    for (int c = 0; c < r->num_cols && c < r->rows[i].num_cells; c++) {
        const Cell* cell = &r->rows[i].cells[c];
        if (cell->is_null) h = fnv(h, "\1N", 2);
        else h = fnv(h, cell->value, strlen(cell->value));
        h = fnv(h, "\0", 1);
    }
    return h;
}
static bool result_digest(const QueryResult* r, bool ordered, unsigned long long* out) {
    unsigned long long* rh = malloc(sizeof(*rh) * (size_t)(r->num_rows ? r->num_rows : 1));
    if (!rh) return false;
    for (int i = 0; i < r->num_rows; i++) rh[i] = row_hash(r, i);
    if (!ordered) qsort(rh, (size_t)r->num_rows, sizeof(*rh), cmp_u64);
    unsigned long long h = fnv(FNV0, (const char*)&r->num_cols, sizeof(r->num_cols));
    for (int i = 0; i < r->num_rows; i++) h = fnv(h, (const char*)&rh[i], sizeof(rh[i]));
    free(rh);
    *out = h;
    return true;
}

// ── confronto riga per riga (IM2) ───────────────────────────────

typedef struct { unsigned long long h; int i; } RowKey;
static int cmp_key(const void* a, const void* b) {
    const RowKey* x = a;
    const RowKey* y = b;
    if (x->h != y->h) return x->h < y->h ? -1 : 1;
    return (x->i > y->i) - (x->i < y->i);
}
static RowKey* row_keys(const QueryResult* r) {
    RowKey* k = malloc(sizeof(*k) * (size_t)(r->num_rows ? r->num_rows : 1));
    if (!k) return NULL;
    for (int i = 0; i < r->num_rows; i++) { k[i].h = row_hash(r, i); k[i].i = i; }
    qsort(k, (size_t)r->num_rows, sizeof(*k), cmp_key);
    return k;
}
// le righe di r segnate in flag, nell'ordine in cui sono, al massimo limit, con kind nella prima colonna
static bool add_flagged(QueryResult* out, int* cap, const QueryResult* r, const char* flag, int limit, const char* kind) {
    int nc = out->num_cols;
    const char** vals = malloc(sizeof(*vals) * (size_t)nc);
    CellType* types = malloc(sizeof(*types) * (size_t)nc);
    bool ok = vals && types;
    for (int i = 0, done = 0; ok && i < r->num_rows && done < limit; i++) {
        if (!flag[i]) continue;
        vals[0] = kind;
        types[0] = CELL_TYPE_STRING;
        for (int c = 1; c < nc; c++) {
            const Cell* cell = c - 1 < r->rows[i].num_cells ? &r->rows[i].cells[c - 1] : NULL;
            bool null = !cell || cell->is_null;
            vals[c] = null ? NULL : cell->value;
            types[c] = null ? CELL_TYPE_NULL : cell->type;
        }
        ok = add_row(out, cap, vals, types);
        done++;
    }
    free(vals);
    free(types);
    return ok;
}

// shortcut: righe uguali = impronte uguali (FNV 64 bit), confronto esatto delle celle se servisse
QueryResult* dbt_diff(const QueryResult* want, const QueryResult* got, int limit, int* missing, int* extra) {
    *missing = *extra = 0;
    if (want->num_cols != got->num_cols) return NULL;
    RowKey* a = row_keys(want);
    RowKey* b = row_keys(got);
    char* fa = calloc((size_t)want->num_rows + 1, 1);
    char* fb = calloc((size_t)got->num_rows + 1, 1);
    int nc = want->num_cols + 1;
    const char** names = malloc(sizeof(*names) * (size_t)nc);
    const char** ctypes = malloc(sizeof(*ctypes) * (size_t)nc);
    QueryResult* out = NULL;
    if (a && b && fa && fb && names && ctypes) {
        for (int i = 0, j = 0; i < want->num_rows || j < got->num_rows;) {   // le due liste sono ordinate per impronta
            if (j >= got->num_rows || (i < want->num_rows && a[i].h < b[j].h)) { fa[a[i++].i] = 1; (*missing)++; }
            else if (i >= want->num_rows || b[j].h < a[i].h) { fb[b[j++].i] = 1; (*extra)++; }
            else { i++; j++; }
        }
        names[0] = "";
        ctypes[0] = "TEXT";
        for (int c = 1; c < nc; c++) {
            names[c] = want->col_names[c - 1] ? want->col_names[c - 1] : "";
            ctypes[c] = want->col_types && want->col_types[c - 1] ? want->col_types[c - 1] : "TEXT";
        }
        out = new_result(nc, names, ctypes);
        int cap = 0;
        if (out && !(add_flagged(out, &cap, want, fa, limit, tr("missing")) && add_flagged(out, &cap, got, fb, limit, tr("extra")))) {
            db_result_free(out);
            out = NULL;
        }
    }
    free(a); free(b); free(fa); free(fb); free(names); free(ctypes);
    return out;
}

static char* dup_range(const char* a, const char* b) {
    char* s = malloc((size_t)(b - a) + 1);
    if (s) { memcpy(s, a, (size_t)(b - a)); s[b - a] = '\0'; }
    return s;
}
static bool append_text(char** s, const char* a, size_t n, char sep) {
    size_t old = *s ? strlen(*s) : 0;
    char* p = realloc(*s, old + n + 2);
    if (!p) return false;
    if (old) p[old++] = sep;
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
// la risposta [a, b) nello script s: posizione e lunghezza senza spazi e a capo finali (il ';' resta)
static void answer_span(DbtExercise* x, const char* s, const char* a, const char* b) {
    while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' || b[-1] == '\n')) b--;
    x->ans_off = (size_t)(a - s);
    x->ans_len = (size_t)(b - a);
}

void dbt_exercises_free(DbtExercise* ex, int n) {
    if (!ex) return;
    for (int i = 0; i < n; i++) { free(ex[i].expect); free(ex[i].answer); free(ex[i].hint); free(ex[i].check); free(ex[i].data); }
    free(ex);
}

// divide lo script; *db = database di "-- @database nome" (o ""). NULL + err se nessun esercizio o manca memoria
DbtExercise* dbt_exercises_parse(const char* s, int* out_n, char* db, size_t dbn, char* err, size_t errn) {
    DbtExercise* ex = NULL;
    int n = 0, cap = 0;
    db[0] = '\0';
    const char* body = NULL;   // inizio della risposta dell'esercizio corrente
    char* data = NULL;         // le righe "-- @data" prima del primo esercizio, una per riga (IM4)
    for (const char* l = s; *l;) {
        const char* e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        const char* v;
        if ((v = marker(l, e, "exercise"))) {
            if (n && body) { ex[n - 1].answer = dup_range(body, l); answer_span(&ex[n - 1], s, body, l); }
            if (n == cap) {
                DbtExercise* p = realloc(ex, sizeof(*ex) * (size_t)(cap = cap ? cap * 2 : 8));
                if (!p) goto oom;
                ex = p;
            }
            memset(&ex[n], 0, sizeof(*ex));
            snprintf(ex[n].title, sizeof(ex[n].title), "%.*s", (int)(trim_end(v, e) - v), v);
            ex[n].head = l;
            n++;
            body = *e ? e + 1 : e;
        } else if (n && body == l && (v = marker(l, e, "expect"))) {
            // il ';' resta: con @check l'atteso può essere più istruzioni su più righe; quello finale va via sotto
            const char* t = e;
            while (t > v && (t[-1] == ' ' || t[-1] == '\t' || t[-1] == '\r')) t--;
            if (!append_text(&ex[n - 1].expect, v, (size_t)(t - v), ' ')) goto oom;
            body = *e ? e + 1 : e;
        } else if (n && body == l && (v = marker(l, e, "check"))) {
            if (!append_text(&ex[n - 1].check, v, (size_t)(trim_end(v, e) - v), ' ')) goto oom;
            body = *e ? e + 1 : e;
        } else if (n && body == l && (v = marker(l, e, "hint"))) {
            if (!append_text(&ex[n - 1].hint, v, (size_t)(trim_end(v, e) - v), ' ')) goto oom;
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
        } else if (!n && (v = marker(l, e, "data"))) {
            if (!append_text(&data, v, (size_t)(trim_end(v, e) - v), '\n')) goto oom;
        }
        l = *e ? e + 1 : e;
    }
    if (!n) {
        free(data);
        snprintf(err, errn, "%s", "No exercises: start each one with a line -- @exercise <title>");
        return NULL;
    }
    ex[n - 1].answer = dup_range(body, body + strlen(body));
    answer_span(&ex[n - 1], s, body, body + strlen(body));
    for (int i = 0; i < n; i++) {
        if (!ex[i].answer || (data && !(ex[i].data = strdup(data)))) goto oom;
        if (ex[i].expect) ex[i].expect[trim_end(ex[i].expect, ex[i].expect + strlen(ex[i].expect)) - ex[i].expect] = '\0';
        const char* q = ex[i].check ? ex[i].check : ex[i].expect;   // l'ordine conta se lo chiede la query che legge
        if (!ex[i].ordered && q) ex[i].ordered = ci_contains(q, "ORDER BY");
    }
    free(data);
    *out_n = n;
    return ex;
oom:
    free(data);
    if (ex) dbt_exercises_free(ex, n);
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

bool dbt_use(const char* db, char* err, size_t errn) {
    if (!db[0]) return true;
    char sql[160];
    snprintf(sql, sizeof(sql), "USE `%.64s`", db);
    QueryResult* r = dbt_exec(sql);
    bool ok = r && r->success;
    if (!ok) snprintf(err, errn, tr("Database '%.60s' not found"), db);
    db_result_free(r);
    return ok;
}

// ── esercizi che cambiano i dati: una copia che poi si butta (IM3) ──

// shortcut: ogni tentativo copia tutto il database, lento su quelli grandi; i database dei corsi sono piccoli
#define SCRATCH_DB "_svlearn_tmp"

// file per il dump della copia. Su POSIX sta in una cartella 0700, perché il dump crea i suoi file con i permessi
// di umask; su Windows sta nella cartella temporanea dell'utente, che è già solo sua
static bool private_temp(char* out, size_t n) {
#ifdef _WIN32
    char dir[MAX_PATH] = "";
    DWORD l = GetTempPathA(sizeof(dir), dir);
    if (l == 0 || l >= sizeof(dir) || n < MAX_PATH) return false;
    return GetTempFileNameA(dir, "svl", 0, out) != 0;
#else
    const char* d = getenv("TMPDIR");
    int l = snprintf(out, n, "%s/segvault-learn-XXXXXX", d && d[0] == '/' ? d : "/tmp");
    if (l < 0 || (size_t)l + sizeof("/copy.sql") > n || !mkdtemp(out)) return false;   // 0700, nome non prevedibile
    memcpy(out + l, "/copy.sql", sizeof("/copy.sql"));
    return true;
#endif
}

// toglie il file di private_temp, quello lasciato a metà da un dump fallito e su POSIX la cartella
static void private_temp_remove(const char* path) {
    char t[4200];
    snprintf(t, sizeof(t), "%s.sv-tmp", path);
    remove(t);
    remove(path);
#ifndef _WIN32
    snprintf(t, sizeof(t), "%s", path);
    char* slash = strrchr(t, '/');
    if (slash) { *slash = '\0'; rmdir(t); }
#endif
}

static bool word_is(const Token* t, const char* w) { return t->type != TOK_STRING && !strcasecmp(t->text, w); }

// NULL se l'istruzione può girare sulla copia, se no il perché; *skip per USE, che si salta (la copia è già in uso).
// Legge i token del motore, quindi vede anche /*! ... */ come li esegue il database.
// shortcut: guarda solo il testo: i corpi di procedure e trigger già nel database non sono controllati, una tabella o
// un alias con il nome di un database viene rifiutato per errore e il binlog registra anche la copia; basta per i corsi
static const char* scratch_guard(const char* sql, const NameList* dbs, bool* skip) {
    static const char* const first[] = {"SELECT", "WITH", "(", "INSERT", "UPDATE", "DELETE", "REPLACE", "TRUNCATE",
        "CREATE", "ALTER", "DROP", "RENAME", "START", "BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT", "RELEASE",
        "CALL", "SHOW", "DESCRIBE", "DESC", "EXPLAIN", "SET", NULL};
    *skip = false;
    TokenList* tl = lexer_tokenize(sql);
    if (!tl) return tr("Out of memory");
    const Token* t = tl->tokens;
    int n = tl->count, k = 0;
    const char* why = NULL;
    for (int i = 0; i < n; i++) if (t[i].type == TOK_ERROR) n = 0;     // lo rifiuta il motore, con il suo errore
    if (n < 2) { lexer_free(tl); return NULL; }                         // vuota o con un errore
    if (t[0].type == TOK_USE) { *skip = true; lexer_free(tl); return NULL; }
    while (first[k] && !word_is(&t[0], first[k])) k++;
    if (!first[k]) why = tr("this statement is not allowed in an exercise");
    else if (word_is(&t[0], "SET"))                                    // ogni nome assegnato è una @variabile
        for (int i = 1, d = 0; i < n && !why; i++) {
            if (t[i].type == TOK_LPAREN) d++;
            else if (t[i].type == TOK_RPAREN) d--;
            else if (!d && (i == 1 || t[i - 1].type == TOK_COMMA) && (t[i].text[0] != '@' || t[i].text[1] == '@'))
                why = tr("in an exercise SET changes only @variables");
        }
    for (int i = 0; !why && i + 1 < n; i++) {                         // anche nei corpi di procedure ed eventi
        TokenType v = t[i].type;
        if ((v == TOK_CREATE || v == TOK_ALTER || v == TOK_DROP || v == TOK_RENAME) &&
            (t[i + 1].type == TOK_DATABASE || word_is(&t[i + 1], "SCHEMA") ||
             (i == 0 && (word_is(&t[1], "USER") || word_is(&t[1], "ROLE")))))
            why = tr("an exercise cannot create or drop databases and users");
    }
    for (int i = 0; !why && i + 1 < n; i++) {
        if (t[i].type == TOK_STRING || t[i + 1].type != TOK_DOT) continue;
        for (int j = 0; dbs && j < dbs->count && !why; j++)
            if (strcasecmp(dbs->names[j], SCRATCH_DB) && !strcasecmp(t[i].text, dbs->names[j]))
                why = tr("an exercise works only on its own database: write the table names without the database");
    }
    lexer_free(tl);
    return why;
}

// esegue una per una le istruzioni di sql sulla copia, dopo scratch_guard; si ferma alla prima che fallisce
static bool run_statements(const char* sql, char* err, size_t errn) {
    int len = (int)strlen(sql), max = 1, k = 0;
    for (const char* c = sql; *c; c++) max += *c == ';';
    SqlRange* rg = malloc(sizeof(SqlRange) * (size_t)max);
    NameList* dbs = db_list_databases();
    bool ok = rg != NULL;
    if (!ok) snprintf(err, errn, "%s", tr("Out of memory"));
    int n = ok ? sql_split(sql, len, rg, max) : 0;
    for (int i = 0; ok && i < n; i++) {
        if (!rg[i].has_code) continue;
        char* one = dup_range(sql + rg[i].code_start, sql + rg[i].end);
        bool skip = false;
        const char* why = one ? scratch_guard(one, dbs, &skip) : tr("Out of memory");
        k++;
        if (why) { snprintf(err, errn, tr("statement %d: %.360s"), k, why); ok = false; }
        else if (!skip) {
            QueryResult* r = dbt_exec(one);
            if (!r || !r->success) { snprintf(err, errn, tr("statement %d: %.360s"), k, r ? r->error : tr("Out of memory")); ok = false; }
            db_result_free(r);
        }
        free(one);
    }
    db_namelist_free(dbs);
    free(rg);
    return ok;
}

static bool in_tx(void) {
    SessionInfo* si = db_session_info();
    bool tx = si && si->in_transaction;
    if (si) db_session_free(si);
    return tx;
}

// copia il database in uso in SCRATCH_DB, ci esegue stmts e poi check (*out = il suo risultato), torna al database di
// prima e butta la copia. Una transazione lasciata aperta da stmts si annulla prima di check: conta il lavoro confermato
// shortcut: un database dell'utente che si chiama proprio _svlearn_tmp viene buttato; il nome è riservato ai corsi
static bool on_copy(const char* stmts, const char* check, QueryResult** out, char* err, size_t errn) {
    *out = NULL;
    const char* cur = db_current_database();
    char orig[256], tmp[4096], e[420] = "", e2[160];
    snprintf(orig, sizeof(orig), "%s", cur ? cur : "");
    if (in_tx()) snprintf(err, errn, "%s", tr("finish the open transaction first (COMMIT or ROLLBACK): copying the database would commit it"));
    else if (!orig[0] || !strcasecmp(orig, SCRATCH_DB)) snprintf(err, errn, "%s", tr("open the exercise database first"));
    else if (!db_statement_is_read(check)) snprintf(err, errn, "%s", tr("the -- @check query is not a SELECT"));
    else if (!private_temp(tmp, sizeof(tmp))) snprintf(err, errn, "%s", tr("cannot create a temporary file"));
    else goto copy;
    return false;
copy:;
    db_result_free(dbt_exec("DROP DATABASE IF EXISTS `" SCRATCH_DB "`"));
    bool ok = sql_dump_database_as(orig, SCRATCH_DB, tmp, NULL, e, sizeof(e));
    if (ok) {
        SqlImportOptions o = {0};
        SqlImportProgress p = {0};
        ok = sql_import_file(tmp, &o, &p);
        if (!ok) snprintf(e, sizeof(e), "%.400s", p.error);
    }
    if (!ok) { snprintf(e2, sizeof(e2), "%.150s", e); snprintf(e, sizeof(e), tr("cannot copy the database: %.300s"), e2); }
    else if (dbt_use(SCRATCH_DB, e, sizeof(e))) ok = run_statements(stmts, e, sizeof(e));
    else ok = false;
    if (in_tx()) db_result_free(dbt_exec("ROLLBACK"));
    if (ok) {
        QueryResult* r = dbt_exec(check);
        if (r && r->success) { *out = r; r = NULL; }
        else { snprintf(e, sizeof(e), tr("the -- @check query fails: %.300s"), r ? r->error : tr("Out of memory")); ok = false; }
        db_result_free(r);
    }
    if (!dbt_use(orig, e2, sizeof(e2)) && ok) { snprintf(e, sizeof(e), "%s", e2); ok = false; }
    db_result_free(dbt_exec("DROP DATABASE IF EXISTS `" SCRATCH_DB "`"));
    private_temp_remove(tmp);
    if (!ok) { db_result_free(*out); *out = NULL; snprintf(err, errn, "%s", e); }
    return ok;
}

// esegue la query attesa (se c'è) e ne prende righe, colonne e impronta; *keep = il suo risultato
static bool expect_digest(DbtExercise* x, QueryResult** keep, char* err, size_t errn) {
    if (x->sealed) return true;
    if (!x->expect) { snprintf(err, errn, "%s", tr("no -- @expect query")); return false; }
    char e[420] = "";
    QueryResult* r = NULL;
    if (x->check) on_copy(x->expect, x->check, &r, e, sizeof(e));   // IM3: lo stato dopo l'atteso, su una copia
    else if (db_statement_is_read(x->expect)) r = dbt_exec(x->expect);
    else snprintf(e, sizeof(e), "%s", tr("it is not a SELECT"));
    bool ok = r && r->success && result_digest(r, x->ordered, &x->hash);
    if (ok) { x->rows = r->num_rows; x->cols = r->num_cols; }
    else snprintf(err, errn, tr("the expected query fails: %.300s"), r ? r->error : e);
    if (ok && keep) { *keep = r; r = NULL; }
    db_result_free(r);
    return ok;
}

const char* dbt_verdict_name(DbtVerdict v) {
    static const char* const N[] = { "correct", "wrong", "missing", "error", "not graded", "different data" };
    return (unsigned)v < sizeof(N) / sizeof(*N) ? N[v] : "?";
}

// ── avanzamento della pagina Learn (IM1) ────────────────────────

// shortcut: la chiave sono i titoli, aggiungere un esercizio fa ripartire il corso; una chiave stabile se i corsi cambiano mentre li si fa
unsigned long long dbt_course_key(const DbtExercise* ex, int n) {
    unsigned long long h = FNV0;
    for (int i = 0; i < n; i++) h = fnv(h, ex[i].title, strlen(ex[i].title) + 1);   // lo \0 separa i titoli
    return h;
}
static unsigned long long answer_key(const DbtExercise* x) { return fnv(FNV0, x->answer, x->ans_len); }

bool dbt_progress_save(const char* path, const DbtExercise* ex, const signed char* verdict, int n) {
    char tmp[1200];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp)) return false;
    FILE* f = fopen(tmp, "w" SV_FE);
    if (!f) return false;
    fprintf(f, "# SegVault Learn progress: <result> <answer fingerprint> <exercise>\n");
    for (int i = 0; i < n; i++)
        if (verdict[i] >= 0) fprintf(f, "%d %016llx %s\n", verdict[i], answer_key(&ex[i]), ex[i].title);
    return sv_fclose_replace(f, tmp, path);
}

int dbt_progress_load(const char* path, const DbtExercise* ex, signed char* verdict, int n) {
    FILE* f = fopen(path, "r" SV_FE);
    if (!f) return 0;
    char line[256];
    int got = 0;
    while (fgets(line, sizeof(line), f)) {
        int v, at = 0;
        unsigned long long k;
        if (sscanf(line, "%d %llx %n", &v, &k, &at) != 2 || !at || v < DBT_CORRECT || v > DBT_DATA_DIFF) continue;
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < n; i++)   // vale solo se la risposta è ancora quella corretta allora
            if (verdict[i] < 0 && !strcmp(ex[i].title, line + at) && answer_key(&ex[i]) == k) { verdict[i] = (signed char)v; got++; break; }
    }
    fclose(f);
    return got;
}

// aggiunge a d un pezzo della spiegazione, dopo "; " se ce n'è già uno
__attribute__((format(printf, 3, 4)))
static void say(char* d, size_t n, const char* fmt, ...) {
    size_t k = strlen(d);
    if (k + 3 >= n) return;
    if (k) { memcpy(d + k, "; ", 3); k += 2; }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d + k, n - k, fmt, ap);
    va_end(ap);
}
// le colonne dell'atteso che la risposta non ha (per nome, senza maiuscole), le prime 3
static void missing_columns(const QueryResult* want, const QueryResult* r, char* d, size_t n) {
    char list[200] = "";
    int shown = 0;
    for (int c = 0; c < want->num_cols; c++) {
        const char* name = want->col_names[c];
        bool found = !name;
        for (int k = 0; !found && k < r->num_cols; k++) found = r->col_names[k] && !strcasecmp(r->col_names[k], name);
        if (found) continue;
        size_t l = strlen(list);
        if (shown++ == 3) { snprintf(list + l, sizeof(list) - l, "%s", ", \xe2\x80\xa6"); break; }
        snprintf(list + l, sizeof(list) - l, "%s%s", l ? ", " : "", name);
    }
    if (list[0]) say(d, n, tr("missing: %s"), list);
}
// perché la risposta è sbagliata (IM2); want = risultato atteso, NULL se l'esercizio è sigillato
static void explain_wrong(const DbtExercise* x, const QueryResult* want, const QueryResult* r, char* d, size_t n) {
    if (r->num_cols != x->cols) {
        say(d, n, tr("%d columns expected, %d returned"), x->cols, r->num_cols);
        if (want) missing_columns(want, r, d, n);
        return;
    }
    if (want) {
        for (int c = 0; c < r->num_cols; c++)
            if (want->col_names[c] && r->col_names[c] && strcasecmp(want->col_names[c], r->col_names[c])) {
                say(d, n, tr("column %d is %s, expected %s"), c + 1, r->col_names[c], want->col_names[c]);
                break;
            }
        int miss = 0, extra = 0;
        QueryResult* g = dbt_diff(want, r, 0, &miss, &extra);
        bool ok = g != NULL;
        db_result_free(g);
        if (ok && (miss || extra)) {
            say(d, n, tr("%d rows expected, %d returned: %d missing, %d extra"), want->num_rows, r->num_rows, miss, extra);
            return;
        }
        if (ok && x->ordered) { say(d, n, "%s", tr("Same rows, wrong order (the expected query has ORDER BY)")); return; }
    }
    if (r->num_rows != x->rows) say(d, n, tr("%d rows expected, %d returned"), x->rows, r->num_rows);
    else say(d, n, "%s", x->ordered ? tr("Same number of rows, different values or order") : tr("Same number of rows, different values"));
}

// ── impronta dei dati di partenza (IM4) ─────────────────────────

// righe della tabella come multiinsieme, come le impronte dei risultati
static bool table_digest(const char* table, unsigned long long* h) {
    char q[400];
    snprintf(q, sizeof(q), "SELECT * FROM `%.300s`", table);
    QueryResult* r = dbt_exec(q);
    bool ok = r && r->success && result_digest(r, false, h);
    db_result_free(r);
    return ok;
}
// "<impronta> <tabella>\n" per ogni tabella del database corrente (malloc, "" senza tabelle), NULL se manca memoria.
// Tutte e non solo quelle che legge l'atteso: l'elenco svelerebbe la soluzione
static char* data_digest(void) {
    const char* cur = db_current_database();
    char db[256], line[400];
    snprintf(db, sizeof(db), "%s", cur ? cur : "");
    char* out = calloc(1, 1);
    NameList* t = db[0] && out ? db_list_tables(db) : NULL;
    size_t len = 0;
    for (int i = 0; out && t && i < t->count; i++) {
        unsigned long long h;
        if (!table_digest(t->names[i], &h)) continue;   // non leggibile ora: non la si controlla dopo
        int k = snprintf(line, sizeof(line), "%016llx %s\n", h, t->names[i]);
        if (k <= 0 || (size_t)k >= sizeof(line)) continue;   // nome più lungo di quelli che MySQL ammette
        char* p = realloc(out, len + (size_t)k + 1);
        if (!p) { free(out); out = NULL; break; }
        memcpy(p + len, line, (size_t)k + 1);
        len += (size_t)k;
        out = p;
    }
    db_namelist_free(t);
    return out;
}
// la prima tabella del sigillo che manca o ha altre righe, in t; false se i dati sono quelli del compito.
// shortcut: rilegge tutte le tabelle a ogni risposta sbagliata, va bene per i database dei corsi; per tabelle grandi
// un'impronta tenuta dal motore
static bool data_differs(const char* data, char* t, size_t tn) {
    for (const char* l = data; *l;) {
        const char* e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        unsigned long long want = 0, got = 0;
        int at = 0;
        if (sscanf(l, "%llx %n", &want, &at) == 1 && at && l + at < e) {
            snprintf(t, tn, "%.*s", (int)(e - l - at), l + at);
            if (!table_digest(t, &got) || got != want) return true;
        }
        l = *e ? e + 1 : e;
    }
    return false;
}

DbtVerdict dbt_check_one(DbtExercise* x, const char* db, const char* answer,
                         QueryResult** mine, QueryResult** expected, char* detail, size_t detn) {
    if (mine) *mine = NULL;
    if (expected) *expected = NULL;
    detail[0] = '\0';
    QueryResult* want = NULL;   // il risultato atteso serve anche per spiegare l'errore
    if (x->check && in_tx()) {  // detto subito: dopo "the expected query fails" sembrerebbe un errore del compito
        snprintf(detail, detn, "%s", tr("finish the open transaction first (COMMIT or ROLLBACK): copying the database would commit it"));
        return DBT_NOT_GRADED;
    }
    if (!dbt_use(db, detail, detn) || !expect_digest(x, &want, detail, detn)) return DBT_NOT_GRADED;
    char* a = dup_range(answer, trim_end(answer, answer + strlen(answer)));
    if (!a) { db_result_free(want); snprintf(detail, detn, "%s", tr("Out of memory")); return DBT_ERROR; }
    DbtVerdict v = DBT_WRONG;
    if (!has_code(a)) {
        v = DBT_MISSING;
        snprintf(detail, detn, "%s", tr("No query written under the exercise"));
    } else if (!x->check && !db_statement_is_read(a)) {
        v = DBT_ERROR;
        snprintf(detail, detn, "%s", tr("Only one SELECT is graded: no changes to the data"));
    } else {
        char e[420];
        snprintf(e, sizeof(e), "%s", tr("Out of memory"));
        QueryResult* r = NULL;
        if (x->check) on_copy(a, x->check, &r, e, sizeof(e));   // IM3: si confronta lo stato finale della copia
        else r = dbt_exec(a);
        unsigned long long h = 0;
        if (!r || !r->success) {
            v = DBT_ERROR;
            snprintf(detail, detn, "%.390s", r ? r->error : e);
        } else if (!result_digest(r, x->ordered, &h)) {
            v = DBT_ERROR;
            snprintf(detail, detn, "%s", tr("Out of memory"));
        } else if (h == x->hash && r->num_rows == x->rows && r->num_cols == x->cols) {
            v = DBT_CORRECT;
        } else if (x->sealed && x->data && data_differs(x->data, e, sizeof(e))) {   // IM4: e = la tabella
            v = DBT_DATA_DIFF;
            snprintf(detail, detn, tr("the data differ from the assignment's (table %.80s): the answer cannot be checked"), e);
        } else {
            explain_wrong(x, want, r, detail, detn);
        }
        if (mine && r && r->success) { *mine = r; r = NULL; }
        db_result_free(r);
    }
    free(a);
    if (expected) *expected = want;
    else db_result_free(want);
    return v;
}

QueryResult* dbt_grade(const char* script, int* correct, int* total, char* err, size_t errn) {
    char db[80];
    int n = 0;
    *correct = *total = 0;
    DbtExercise* ex = dbt_exercises_parse(script, &n, db, sizeof(db), err, errn);
    if (!ex) return NULL;
    if (!dbt_use(db, err, errn)) { dbt_exercises_free(ex, n); return NULL; }
    static const char* const NAMES[4] = { "#", "Exercise", "Result", "Detail" };
    QueryResult* out = new_result(4, NAMES, NULL);
    int cap = 0, ok_n = 0, graded = n;   // senza query attesa l'esercizio non conta nel voto
    for (int i = 0; out && i < n; i++) {
        char num[16], detail[400];
        snprintf(num, sizeof(num), "%d", i + 1);
        DbtVerdict vd = dbt_check_one(&ex[i], "", ex[i].answer, NULL, NULL, detail, sizeof(detail));
        if (vd == DBT_NOT_GRADED) graded--;
        else if (vd == DBT_CORRECT) ok_n++;
        const char* v[4] = { num, ex[i].title, dbt_verdict_name(vd), detail };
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
    dbt_exercises_free(ex, n);
    return out;
}

char* dbt_seal(const char* script, char* err, size_t errn) {
    char db[80];
    int n = 0;
    DbtExercise* ex = dbt_exercises_parse(script, &n, db, sizeof(db), err, errn);
    if (!ex) return NULL;
    if (!dbt_use(db, err, errn)) { dbt_exercises_free(ex, n); return NULL; }
    char* data = data_digest();
    // ogni riga di data ha almeno 19 caratteri, "-- @data " ne aggiunge 9
    size_t cap = strlen(script) + (size_t)n * 64 + (data ? 2 * strlen(data) : 0) + 1, k = 0;
    char* out = data ? malloc(cap) : NULL;
    const char* p = script;
    // IM4: prima del primo esercizio l'impronta di ogni tabella, al posto di quella di un sigillo precedente
    while (out && p < ex[0].head) {
        const char* le = strchr(p, '\n');
        const char* next = le ? le + 1 : p + strlen(p);
        if (!marker(p, le ? le : next, "data")) { memcpy(out + k, p, (size_t)(next - p)); k += (size_t)(next - p); }
        p = next;
    }
    for (const char* d = data, *de; out && (de = strchr(d, '\n')); d = de + 1)
        k += (size_t)snprintf(out + k, cap - k, "-- @data %.*s\n", (int)(de - d), d);
    free(data);
    for (int i = 0; out && i < n; i++) {
        DbtExercise* x = &ex[i];
        char e2[340];
        if (!x->expect && !x->sealed) continue;   // esercizio libero: resta com'è, non entra nel voto
        if (!expect_digest(x, NULL, e2, sizeof(e2))) {
            snprintf(err, errn, tr("Exercise %d: %s"), i + 1, e2);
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
        while (*p) {   // le righe @expect / @hash già presenti se ne vanno, @hint e @check restano
            const char* le = strchr(p, '\n');
            if (!le) le = p + strlen(p);
            const char* next = *le ? le + 1 : le;
            bool keep = marker(p, le, "hint") || marker(p, le, "check");
            if (!keep && !marker(p, le, "expect") && !marker(p, le, "hash")) break;
            if (keep) { memcpy(out + k, p, (size_t)(next - p)); k += (size_t)(next - p); }
            p = next;
        }
    }
    if (out) {
        size_t rest = strlen(p);
        memcpy(out + k, p, rest + 1);
    } else if (!err[0]) snprintf(err, errn, "%s", "Out of memory");
    dbt_exercises_free(ex, n);
    return out;
}

// ── piano passo per passo ───────────────────────────────────────

// frase semplice per un passo del piano (inglese, la GUI la traduce): la variante la sceglie il dettaglio
static const char* plan_step_text(const char* op, const char* det) {
    if (!strcmp(op, "Table scan"))
        return ci_contains(det, "too many")
            ? "Reads every row: the index would find too many, and reading the pages in order costs less"
            : "Reads every row of the table, page by page (no index helps here)";
    if (!strcmp(op, "Index lookup"))
        return ci_contains(det, "B+tree")
            ? "Descends the B+tree from the root to the leaf with the key: a few pages instead of the whole table"
            : "Looks up the key in the in-memory index and jumps straight to the matching rows";
    if (!strcmp(op, "Index range scan"))
        return "Finds the first key of the range in the index, then walks the keys in order until the range ends";
    if (!strcmp(op, "Full-text index scan"))
        return "Looks up the search words in the inverted index: only rows that contain them are read";
    if (!strcmp(op, "Spatial index scan"))
        return "Asks the R-tree for the shapes whose bounding box meets the geometry: the others are skipped";
    if (!strcmp(op, "View")) return "Runs the view's query and uses its rows like a table";
    if (!strcmp(op, "Filter")) {
        if (ci_contains(det, "hash table")) return "Builds a hash table of the values once, then checks each row with one lookup";
        if (ci_contains(det, "before the joins")) return "Drops the rows that fail the condition early, so the joins see fewer rows";
        return "Keeps only the rows that satisfy the condition";
    }
    if (!strcmp(op, "Hash join"))
        return "Builds a hash table on the join key from one side, then finds the matches of each row with one lookup";
    if (!strcmp(op, "Nested loop join"))
        return "For each row on the left, checks the rows on the right one by one";
    if (!strcmp(op, "Aggregate")) return "Groups the rows and computes COUNT, SUM, AVG... for each group";
    if (!strcmp(op, "Filter groups")) return "Keeps only the groups that satisfy HAVING";
    if (!strcmp(op, "Window")) return "Computes the window functions (OVER) on each row, looking at its partition";
    if (!strcmp(op, "Projection")) return "Computes the columns of the SELECT list for each row";
    if (!strcmp(op, "Distinct")) return "Removes duplicate rows";
    if (!strcmp(op, "Subquery")) return "Runs a nested query whose result is used by the outer one";
    if (!strcmp(op, "Sort")) return "Sorts the rows as ORDER BY asks";
    if (!strcmp(op, "Limit")) return "Stops after the rows LIMIT asks for";
    if (!strcmp(op, "Branch")) return "One SELECT of the compound query, run on its own";
    if (!strcmp(op, "Union all")) return "Puts the rows of the branches one after the other";
    if (!strcmp(op, "Union")) return "Puts the rows of the branches together and removes duplicates";
    if (!strcmp(op, "Intersect")) return "Keeps only the rows found in every branch";
    if (!strcmp(op, "Except")) return "Keeps the rows of the first branch that are not in the second";
    if (!strcmp(op, "Result")) return "The query is done: rows returned and time taken";
    return "";
}

static int col_index(const QueryResult* r, const char* name) {
    for (int i = 0; i < r->num_cols; i++)
        if (!strcasecmp(r->col_names[i], name)) return i;
    return -1;
}

QueryResult* dbt_plan_steps(const char* stmt, char* err, size_t errn) {
    while (*stmt && isspace((unsigned char)*stmt)) stmt++;
    for (int k = 0; k < 2; k++) {   // EXPLAIN e ANALYZE già scritti: li mette questa funzione
        const char* w = k ? "ANALYZE" : "EXPLAIN";
        size_t n = strlen(w);
        if (!strncasecmp(stmt, w, n) && isspace((unsigned char)stmt[n]))
            for (stmt += n; isspace((unsigned char)*stmt);) stmt++;
    }
    if (!*stmt) { snprintf(err, errn, "%s", "No statement to explain"); return NULL; }
    if (!db_statement_is_read(stmt)) {   // ANALYZE esegue davvero lo statement: niente modifiche ai dati
        snprintf(err, errn, "%s", "Only a SELECT can be explained step by step: it runs to count the rows");
        return NULL;
    }
    size_t len = strlen(stmt) + 20;
    char* q = malloc(len);
    if (!q) { snprintf(err, errn, "%s", "Out of memory"); return NULL; }
    snprintf(q, len, "EXPLAIN ANALYZE %s", stmt);
    QueryResult* p = dbt_exec(q);
    free(q);
    if (!p || !p->success) {
        snprintf(err, errn, "%.400s", p ? p->error : "Out of memory");
        db_result_free(p);
        return NULL;
    }
    int ci[5] = { col_index(p, "Step"), col_index(p, "Operation"), col_index(p, "Details"),
                  col_index(p, "Est. rows"), col_index(p, "Actual rows") };
    if (ci[1] < 0 || ci[2] < 0) { snprintf(err, errn, "%s", "Not a query plan"); db_result_free(p); return NULL; }
    static const char* const NAMES[6] = { "Step", "Operation", "What happens", "Details", "Est. rows", "Actual rows" };
    QueryResult* out = new_result(6, NAMES, NULL);
    int cap = 0;
    for (int i = 0; out && i < p->num_rows; i++) {
        const Cell* c = p->rows[i].cells;
        const char* op = c[ci[1]].value;
        const char* bare = op;
        while (*bare == ' ') bare++;   // i rami di UNION hanno il nome rientrato
        const char* v[6] = { ci[0] >= 0 ? c[ci[0]].value : "", op, plan_step_text(bare, c[ci[2]].value),
                             c[ci[2]].value, ci[3] >= 0 ? c[ci[3]].value : "", ci[4] >= 0 ? c[ci[4]].value : "" };
        if (!add_row(out, &cap, v, NULL)) { db_result_free(out); out = NULL; }
    }
    if (!out) snprintf(err, errn, "%s", "Out of memory");
    db_result_free(p);
    return out;
}
