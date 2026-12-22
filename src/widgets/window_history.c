/*
SCOPO: cronologia delle query e query salvate (pannello, file, ricerca).
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"

// ── cronologia delle query ───────────────────────────────────────

#define HISTORY_FILE  "history.sql"
#define HISTORY_MARK  "-- @run "

void history_trim(AppWindow* app, int keep) {
    if (app->history_count <= keep) return;
    int drop = app->history_count - keep;
    for (int i = 0; i < drop; i++) free(app->history[i].sql);
    memmove(app->history, app->history + drop, sizeof(HistoryEntry) * keep);
    app->history_count = keep;
}

static void history_push(AppWindow* app, char* sql, const char* when, bool ok, int rows, double ms) {
    history_trim(app, SV_MIN(settings_history_limit(), HISTORY_MAX) - 1);
    HistoryEntry* e = &app->history[app->history_count++];
    e->sql = sql;
    snprintf(e->when, sizeof(e->when), "%s", when);
    e->ok = ok;
    e->rows = rows;
    e->ms = ms;
}

void history_add(AppWindow* app, const char* sql, bool ok, int rows, double ms) {
    // testo senza spazi ai bordi
    while (*sql && isspace((unsigned char)*sql)) sql++;
    size_t n = strlen(sql);
    while (n > 0 && isspace((unsigned char)sql[n - 1])) n--;
    if (n == 0) return;
    char* copy = malloc(n + 1);
    if (!copy) return;
    memcpy(copy, sql, n);
    copy[n] = '\0';
    char when[20];
    now_str(when, sizeof(when));
    history_push(app, copy, when, ok, rows, ms);

    if (!app->data_dir[0]) return;
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, HISTORY_FILE);
    FILE* f = fopen(path, "ab" SV_FE);
    if (!f) return;
    fprintf(f, HISTORY_MARK "%s | %s | %d | %.2f\n%s\n", when, ok ? "ok" : "error", rows, ms, copy);
    fclose(f);
}

void history_load(AppWindow* app) {
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, HISTORY_FILE);
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    // legge solo la coda del file: bastano le ultime HISTORY_MAX voci
    long start = size > 512 * 1024 ? size - 512 * 1024 : 0;
    fseek(f, start, SEEK_SET);
    char* buf = malloc(size - start + 1);
    if (!buf) { fclose(f); return; }
    size_t n = fread(buf, 1, size - start, f);
    fclose(f);
    buf[n] = '\0';

    size_t ml = strlen(HISTORY_MARK);
    char* p = strstr(buf, HISTORY_MARK);
    while (p) {
        char* hdr = p + ml;
        char* body = strchr(hdr, '\n');
        if (!body) break;
        *body++ = '\0';
        char* next = strstr(body, "\n" HISTORY_MARK);
        char* end = next ? next : body + strlen(body);
        while (end > body && isspace((unsigned char)end[-1])) end--;

        char when[20] = "", status[16] = "";
        int rows = 0;
        double ms = 0;
        if (sscanf(hdr, "%19[^|] | %15[^ |] | %d | %lf", when, status, &rows, &ms) >= 2 && end > body) {
            size_t wl = strlen(when);
            while (wl > 0 && when[wl - 1] == ' ') when[--wl] = '\0';
            char* sql = malloc(end - body + 1);
            if (sql) {
                memcpy(sql, body, end - body);
                sql[end - body] = '\0';
                history_push(app, sql, when, strcmp(status, "ok") == 0, rows, ms);
            }
        }
        p = next ? next + 1 : NULL;
    }
    free(buf);
}

// ── query salvate ────────────────────────────────────────────────

#define SAVED_FILE "saved_queries.sql"
#define SAVED_MARK "-- @saved "

static bool saved_write_path(AppWindow* app, const char* path) {
    char tmp[1110];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) return false;
    fprintf(f, "-- SegVault saved queries (Query > Saved queries)\n");
    for (int i = 0; i < app->saved_count; i++) fprintf(f, SAVED_MARK "%s\n%s\n", app->saved[i].name, app->saved[i].sql);
    return sv_fclose_replace(f, tmp, path);           // (remove + rename lasciava un istante senza file)
}

static void saved_write(AppWindow* app) {
    if (!app->data_dir[0]) return;
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, SAVED_FILE);
    saved_write_path(app, path);
}

// legge un file "-- @saved nome" e unisce le voci: un nome uguale (maiuscole a parte) sostituisce
// la query; -1 se il file non si legge, altrimenti quante voci sono entrate
static int saved_merge_file(AppWindow* app, const char* path) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = size >= 0 && size < (16 << 20) ? malloc((size_t)size + 1) : NULL;
    size_t n = buf ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!buf) return -1;
    buf[n] = '\0';
    int merged = 0;
    size_t ml = strlen(SAVED_MARK);
    char* p = strstr(buf, SAVED_MARK);
    while (p) {
        char* name = p + ml;
        char* body = strchr(name, '\n');
        if (!body) break;
        *body++ = '\0';
        char* next = strstr(body, "\n" SAVED_MARK);
        char* end = next ? next : body + strlen(body);
        while (end > body && isspace((unsigned char)end[-1])) end--;
        size_t nl = strlen(name);
        while (nl && (name[nl - 1] == '\r' || name[nl - 1] == ' ')) name[--nl] = '\0';
        int idx = -1;
        for (int i = 0; i < app->saved_count; i++) if (!strncasecmp(app->saved[i].name, name, sizeof(app->saved[i].name) - 1)) idx = i;
        char* sql = nl && end > body ? malloc((size_t)(end - body) + 1) : NULL;
        if (sql && (idx >= 0 || app->saved_count < SAVED_MAX)) {
            memcpy(sql, body, (size_t)(end - body));
            sql[end - body] = '\0';
            if (idx < 0) { idx = app->saved_count++; snprintf(app->saved[idx].name, sizeof(app->saved[idx].name), "%.79s", name); }
            else free(app->saved[idx].sql);
            app->saved[idx].sql = sql;
            merged++;
        } else free(sql);
        p = next ? next + 1 : NULL;
    }
    free(buf);
    return merged;
}

void saved_load(AppWindow* app) {
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, SAVED_FILE);
    saved_merge_file(app, path);
}

// AP5: le query salvate in un file da passare ad altri (stesso formato di saved_queries.sql)
bool saved_export(AppWindow* app, const char* path) {
    char msg[1200];
    if (!app->saved_count) { set_status(app, STATUS_INFO, "No saved queries to export: Query \xe2\x80\xba Save query\xe2\x80\xa6 first", ""); return false; }
    if (!saved_write_path(app, path)) {
        snprintf(msg, sizeof(msg), tr("Cannot write %s: %s"), path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    snprintf(msg, sizeof(msg), tr("%d saved queries exported to %.900s"), app->saved_count, path);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

bool saved_import(AppWindow* app, const char* path) {
    char msg[1200];
    int n = saved_merge_file(app, path);
    if (n < 0) {
        snprintf(msg, sizeof(msg), tr("Cannot read %s: %s"), path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    if (n == 0) { set_status(app, STATUS_ERROR, "No saved queries in the file (lines '-- @saved name' before each query)", path); return false; }
    saved_write(app);
    saved_show(app);
    snprintf(msg, sizeof(msg), tr("%d saved queries imported (same names replaced)"), n);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

static QueryResult* make_grid(const char* const* cols, const char* const* types, int ncols, int nrows);

void saved_show(AppWindow* app) {
    static const char* const cols[]  = { "name", "statement" };
    static const char* const types[] = { "", "" };
    QueryResult* r = make_grid(cols, types, 2, app->saved_count);
    if (!r) return;
    for (int i = 0; i < app->saved_count; i++) {
        char stmt[512];
        int k = 0;
        bool sp = false;
        for (const char* s = app->saved[i].sql; *s && k < (int)sizeof(stmt) - 4; s++) {
            if (isspace((unsigned char)*s)) { if (!sp && k) stmt[k++] = ' '; sp = true; }
            else { stmt[k++] = *s; sp = false; }
        }
        stmt[k] = '\0';
        const char* vals[2] = { app->saved[i].name, stmt };
        if (!db_row_set(&r->rows[i], 2, vals, NULL)) break;
        r->num_rows++;
    }
    show_result(app, r);
    app->showing_history = true;
    app->list_saved = true;
    char meta[64];
    snprintf(meta, sizeof(meta), tr("%d quer%s"), app->saved_count, app->saved_count == 1 ? "y" : "ies");
    set_status(app, STATUS_INFO, app->saved_count ? "Saved queries \xc2\xb7 double-click or Enter inserts it into the editor, Del removes it"
                                                  : "No saved queries yet: Query \xe2\x80\xba Save query\xe2\x80\xa6 stores the statement under the cursor", meta);
}

// salva lo statement sotto il cursore (o la selezione) con un nome; un nome uguale lo sostituisce
bool saved_add(AppWindow* app, const char* name_in) {
    char name[80];
    while (*name_in == ' ') name_in++;
    snprintf(name, sizeof(name), "%.79s", name_in);
    size_t nl = strlen(name);
    while (nl && name[nl - 1] == ' ') name[--nl] = '\0';
    for (char* c = name; *c; c++) if (*c == '\n' || *c == '\r') *c = ' ';
    if (!nl) return false;
    char* text = NULL;
    if (textbox_get_run_text(app->editor, &text) < 0 || !text) {
        set_status(app, STATUS_INFO, "Nothing to save: put the cursor on a statement (or select it)", "");
        free(text);
        return false;
    }
    int idx = -1;
    for (int i = 0; i < app->saved_count; i++) if (!strcasecmp(app->saved[i].name, name)) idx = i;
    if (idx < 0) {
        if (app->saved_count >= SAVED_MAX) { free(text); set_status(app, STATUS_ERROR, "Too many saved queries", ""); return false; }
        idx = app->saved_count++;
        snprintf(app->saved[idx].name, sizeof(app->saved[idx].name), "%s", name);
    } else free(app->saved[idx].sql);
    app->saved[idx].sql = text;
    saved_write(app);
    char msg[160];
    snprintf(msg, sizeof(msg), tr("Saved as '%.80s' (Query \xe2\x80\xba Saved queries)"), name);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

void saved_delete(AppWindow* app, int row) {
    if (row < 0 || row >= app->saved_count) return;
    char msg[160];
    snprintf(msg, sizeof(msg), tr("Removed '%.80s'"), app->saved[row].name);
    free(app->saved[row].sql);
    memmove(&app->saved[row], &app->saved[row + 1], sizeof(SavedQuery) * (size_t)(app->saved_count - row - 1));
    app->saved_count--;
    saved_write(app);
    int sel = app->results->selected_row;
    saved_show(app);
    if (app->saved_count) app->results->selected_row = SV_MIN(sel, app->saved_count - 1);
    set_status(app, STATUS_OK, msg, "");
}

// risultato sintetico (stesse regole di allocazione di db_result_free)
static QueryResult* make_grid(const char* const* cols, const char* const* types, int ncols, int nrows) {
    QueryResult* r = calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    r->success   = true;
    r->col_names = calloc(ncols, sizeof(char*));
    r->col_types = calloc(ncols, sizeof(char*));
    r->rows      = calloc(nrows > 0 ? nrows : 1, sizeof(Row));
    if (!r->col_names || !r->col_types || !r->rows) { db_result_free(r); return NULL; }
    r->num_cols = ncols;
    for (int c = 0; c < ncols; c++) {
        r->col_names[c] = strdup(cols[c]);
        r->col_types[c] = strdup(types[c]);
    }
    (void)nrows;   // le righe le riempie il chiamante con db_row_set, aumentando num_rows
    return r;
}

static void history_show(AppWindow* app) {
    static const char* const cols[]  = { "time", "status", "rows", "ms", "statement" };
    static const char* const types[] = { "", "", "", "", "" };
    int n = app->history_count;
    QueryResult* r = make_grid(cols, types, 5, n);
    if (!r) return;
    for (int i = 0; i < n; i++) {
        const HistoryEntry* e = &app->history[n - 1 - i];   // più recente in alto
        char rows_s[16], ms_s[32], stmt[512];
        snprintf(rows_s, sizeof(rows_s), "%d", e->rows);
        snprintf(ms_s, sizeof(ms_s), "%.1f", e->ms);
        // statement su una riga sola
        int k = 0;
        bool sp = false;
        for (const char* s = e->sql; *s && k < (int)sizeof(stmt) - 4; s++) {
            if (isspace((unsigned char)*s)) { if (!sp && k) stmt[k++] = ' '; sp = true; }
            else { stmt[k++] = *s; sp = false; }
        }
        stmt[k] = '\0';
        const char* vals[5] = { e->when, e->ok ? "ok" : "error", rows_s, ms_s, stmt };
        static const CellType ct[5] = { CELL_TYPE_STRING, CELL_TYPE_STRING, CELL_TYPE_INT, CELL_TYPE_FLOAT, CELL_TYPE_STRING };
        if (!db_row_set(&r->rows[i], 5, vals, ct)) break;
        r->num_rows++;
    }
    show_result(app, r);
    app->showing_history = true;
    app->list_saved = false;
    char meta[64];
    snprintf(meta, sizeof(meta), tr("%d entr%s"), n, n == 1 ? "y" : "ies");
    set_status(app, STATUS_INFO, n ? "Query history \xc2\xb7 double-click or Enter inserts the statement into the editor"
                                   : "Query history is empty", meta);
}

void history_toggle(AppWindow* app) {
    if (app->showing_history) {
        show_result(app, NULL);
        set_status(app, STATUS_IDLE, "Ready", "");
    } else {
        history_show(app);
    }
}

void on_history_click(void* ud) { history_toggle((AppWindow*)ud); }

// doppio click su una riga della cronologia: inserisce lo statement nell'editor
// sugli altri risultati apre il visualizzatore della cella
void on_results_activate(int row, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (!app->showing_history) {
        // cella modificabile: editor; altrimenti il visualizzatore (con il motivo nello stato)
        if (grid_edit_cell_ok(&app->gedit, app->results->selected_col)) edit_begin(app, NULL);
        else cell_view_open(app);
        return;
    }
    row = table_view_source_row(app->results, row);              // griglia filtrata / ordinata
    const char* src_sql;
    if (app->list_saved) {
        if (row < 0 || row >= app->saved_count) return;
        src_sql = app->saved[row].sql;
    } else {
        if (row < 0 || row >= app->history_count) return;
        src_sql = app->history[app->history_count - 1 - row].sql;
    }
    struct { const char* sql; } e0 = { src_sql }, *e = &e0;
    size_t n = strlen(e->sql);
    char* text = malloc(n + 3);
    if (!text) return;
    memcpy(text, e->sql, n);
    if (n == 0 || e->sql[n - 1] != ';') text[n++] = ';';
    text[n] = '\0';
    TextBox* tb = app->editor;
    // accoda in fondo allo script (separato da una riga vuota) e lo seleziona:
    // inserirlo al cursore rischierebbe di spezzare lo statement corrente
    int end = tb->text_len;
    while (end > 0 && (tb->text[end - 1] == ' ' || tb->text[end - 1] == '\n')) end--;
    char* full = malloc(n + 4);
    if (!full) { free(text); return; }
    snprintf(full, n + 4, "%s%s", end > 0 ? "\n\n" : "", text);
    textbox_replace_text(tb, end, tb->text_len, full, false);
    int stmt_start = end + (end > 0 ? 2 : 0);
    tb->sel_anchor = stmt_start;
    textbox_scroll_to_line(tb, textbox_line_of_offset(tb, stmt_start));
    free(full);
    free(text);
    textbox_focus(tb, true);
    set_status(app, STATUS_OK, "Statement inserted into the editor", "");
}


