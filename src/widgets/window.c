#include "window_int.h"

static void refresh_tree(AppWindow* app);
Cell* grid_cell(AppWindow* app);
bool grid_ready(const AppWindow* app);
static void update_session(AppWindow* app);
static bool busy_guard(AppWindow* app);
static void finish_run(AppWindow* app);
static void style_run_button(AppWindow* app);
void cell_view_open(AppWindow* app);
void edit_begin(AppWindow* app, const char* initial);
void gedit_refresh(AppWindow* app);
bool gedit_editing(const AppWindow* app);
void edit_end(AppWindow* app);
static void run_text(AppWindow* app, char* text, int base, bool from_editor, const char* label);
static ExportOptions export_options(const char* table);
static bool import_csv(AppWindow* app, const char* path);
static bool run_file(AppWindow* app, const char* path);
static bool dump_database(AppWindow* app, const char* path);


// ── stato / status bar ───────────────────────────────────────────

void set_status(AppWindow* app, StatusKind kind, const char* text, const char* meta) {
    app->status_kind = kind;
    label_set_text(app->lbl_status, text ? text : "");
    Color c = TH_TEXT_MUTED;
    if (kind == STATUS_OK)    c = TH_TEXT;
    if (kind == STATUS_ERROR) c = TH_ERROR;
    label_set_color(app->lbl_status, c);
    snprintf(app->status_meta, sizeof(app->status_meta), "%.127s", meta ? meta : "");
}

// ── autocompletamento: oggetti del database corrente ─────────────

typedef struct { CompletionItem* v; int n, cap; } CompList;

static void comp_push(CompList* l, CompletionKind k, const char* name, const char* detail, const char* parent) {
    if (!name || !name[0]) return;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 128;
        CompletionItem* nv = realloc(l->v, sizeof(CompletionItem) * cap);
        if (!nv) return;
        l->v = nv;
        l->cap = cap;
    }
    CompletionItem* it = &l->v[l->n++];
    memset(it, 0, sizeof(*it));
    snprintf(it->name, sizeof(it->name), "%s", name);
    snprintf(it->detail, sizeof(it->detail), "%s", detail ? detail : "");
    snprintf(it->parent, sizeof(it->parent), "%s", parent ? parent : "");
    it->kind = k;
}

static void update_completions(AppWindow* app) {
    CompList l = {0};
    NameList* dbs = db_list_databases();
    if (dbs) {
        for (int i = 0; i < dbs->count; i++) comp_push(&l, COMP_DATABASE, dbs->names[i], "database", NULL);
        db_namelist_free(dbs);
    }
    const char* cur = db_current_database();
    if (cur && cur[0]) {
        char db[128];
        snprintf(db, sizeof(db), "%s", cur);
        NameList* tables = db_list_tables(db);
        if (tables) {
            for (int i = 0; i < tables->count; i++) {
                comp_push(&l, COMP_TABLE, tables->names[i], "table", NULL);
                int nc = 0;
                ColumnInfo* cols = db_list_columns(db, tables->names[i], &nc);
                for (int c = 0; cols && c < nc; c++)
                    comp_push(&l, COMP_COLUMN, cols[c].name, cols[c].type, tables->names[i]);
                if (cols) db_columns_free(cols, nc);
            }
            db_namelist_free(tables);
        }
        NameList* views = db_list_views(db);
        if (views) {
            for (int i = 0; i < views->count; i++) comp_push(&l, COMP_VIEW, views->names[i], "view", NULL);
            db_namelist_free(views);
        }
    }
    textbox_set_completions(app->editor, l.v, l.n);
    free(l.v);
}

static const char* find_db_name(TreeNode* node);

// l'albero segue il database in uso: punto sul suo nodo e selezione spostata lì se era su un altro database
static void sync_tree_db(AppWindow* app) {
    if (!app->tree) return;
    const char* db = db_current_database();
    TreeNode* cur = tree_view_set_current_db(app->tree, db);
    const char* sel_db = app->tree->selected ? find_db_name(app->tree->selected) : NULL;
    if (cur && (!sel_db || strcmp(sel_db, cur->label) != 0)) tree_view_select(app->tree, cur);
}

static void update_session(AppWindow* app) {
    const char* db = db_current_database();
    label_set_text(app->lbl_db_name, db && db[0] ? db : "no database");
    sync_tree_db(app);
    // Designer aperto: il diagramma segue il database in uso (click nell'albero, USE, import)
    if (app->schema && app->page == PAGE_DESIGNER && db && db[0] && strcmp(db, schema_view_db(app->schema)) != 0)
        schema_view_show_db(app->schema, db, NULL);
    SessionInfo* s = db_session_info();
    app->in_transaction = s ? s->in_transaction : false;
    if (s) db_session_free(s);
    update_completions(app);
}

static void layout_widgets(AppWindow* app);

// imposta i risultati mostrati (uno per scheda); i precedenti vengono liberati dopo aver
// aggiornato la griglia, così la table view non punta mai a memoria liberata
static void set_result_tabs(AppWindow* app, QueryResult** rs, int n, int select) {
    QueryResult* old[MAX_RESULT_TABS];
    int nold = app->num_tabs;
    memcpy(old, app->tabs, sizeof(old));
    n = SV_CLAMP(n, 0, MAX_RESULT_TABS);
    for (int i = 0; i < n; i++) app->tabs[i] = rs[i];
    app->num_tabs = n;
    app->cur_tab  = n ? SV_CLAMP(select, 0, n - 1) : 0;
    app->last_result = n ? app->tabs[app->cur_tab] : NULL;
    app->showing_history = false;
    app->list_saved = false;
    app->cell_open = false;
    app->ctx_kind  = 0;
    if (app->filter_input && app->filter_input->text[0]) line_edit_set_text(app->filter_input, "");
    table_view_set_filter(app->results, "", -1, false);
    table_view_set_result(app->results, app->last_result);
    for (int i = 0; i < nold; i++) {
        bool kept = false;
        for (int k = 0; k < n && !kept; k++) kept = app->tabs[k] == old[i];
        if (!kept && old[i]) db_result_free(old[i]);
    }
    gedit_refresh(app);    // cosa si può modificare nel risultato nuovo
    layout_widgets(app);   // la barra delle schede compare solo con più risultati
}

static void show_result(AppWindow* app, QueryResult* r) {
    set_result_tabs(app, r ? &r : NULL, r ? 1 : 0, 0);
}

static void select_result_tab(AppWindow* app, int i) {
    if (i < 0 || i >= app->num_tabs || i == app->cur_tab) return;
    app->cur_tab = i;
    app->last_result = app->tabs[i];
    table_view_set_result(app->results, app->last_result);
    gedit_refresh(app);
    QueryResult* r = app->last_result;
    if (r) snprintf(app->status_meta, sizeof(app->status_meta), "%d rows  \xc2\xb7  %d cols  \xc2\xb7  %.1f ms",
                    r->num_rows, r->num_cols, r->exec_time_ms);
}

// ── file ─────────────────────────────────────────────────────────

// legge un file di testo (al più quanto ne tiene l'editor, TEXTBOX_MAX_LEN - 1 byte; *truncated se è più lungo);
// malloc'd o NULL
static char* read_text_file(const char* path, bool* truncated) {
    if (truncated) *truncated = false;
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    size_t cap = TEXTBOX_MAX_LEN;
    char* buf = malloc(cap);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, cap - 1, f);
    if (truncated && n == cap - 1 && fgetc(f) != EOF) *truncated = true;
    fclose(f);
    buf[n] = '\0';
    // salta il BOM UTF-8
    if (n >= 3 && (unsigned char)buf[0] == 0xEF && (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF)
        memmove(buf, buf + 3, n - 2);
    return buf;
}

// salvataggio atomico (file accanto + fsync + rename): disco pieno o caduta a metà lasciano il file di prima,
// non uno troncato. Un collegamento simbolico si scrive sul posto (il rename sostituirebbe il link)
static bool write_text_file(const char* path, const char* text) {
    size_t n = strlen(text);
    char tmp[1200];
    bool in_place = (size_t)snprintf(tmp, sizeof(tmp), "%s.sv-tmp", path) >= sizeof(tmp);
#ifndef _WIN32
    struct stat st;
    bool have = lstat(path, &st) == 0;
    if (have && S_ISLNK(st.st_mode)) in_place = true;
#endif
    FILE* f = fopen(in_place ? path : tmp, "wb" SV_FE);
    if (!f) return false;
    bool ok = fwrite(text, 1, n, f) == n;
    if (in_place) return (fclose(f) == 0) && ok;
#ifndef _WIN32
    if (have) (void)fchmod(fileno(f), st.st_mode & 07777);   // stessi permessi del file sostituito
#endif
    if (!ok) { fclose(f); remove(tmp); return false; }
    return sv_fclose_replace(f, tmp, path);
}

// espande "~/" e toglie gli spazi ai bordi
static void expand_path(const char* in, char* out, size_t n) {
    while (*in == ' ') in++;
    const char* home = getenv("HOME");
#ifdef _WIN32
    if (!home) home = getenv("USERPROFILE");
#endif
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\\' || in[1] == '\0') && home)
        snprintf(out, n, "%s%s", home, in + 1);
    else
        snprintf(out, n, "%s", in);
    size_t l = strlen(out);
    while (l > 0 && out[l - 1] == ' ') out[--l] = '\0';
}

static const char* base_name(const char* p) {
    const char* b = p;
    for (const char* s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

static void join_path(char* out, size_t n, const char* dir, const char* name) {
    size_t l = strlen(dir);
    bool sep = l > 0 && (dir[l - 1] == '/' || dir[l - 1] == '\\');
    snprintf(out, n, "%s%s%s", dir, (sep || l == 0) ? "" : "/", name);
}

static void now_str(char* buf, size_t n) {
    time_t t = time(NULL);
    struct tm* tm = localtime(&t);
    if (tm) strftime(buf, n, "%Y-%m-%d %H:%M:%S", tm);
    else snprintf(buf, n, "-");
}

// sostituisce il testo dell'editor (annullabile con Ctrl+Z) e porta il cursore in cima
static void editor_load_text(AppWindow* app, const char* text) {
    TextBox* tb = app->editor;
    textbox_replace_text(tb, 0, tb->text_len, text, false);
    tb->cursor_pos = 0;
    tb->sel_anchor = -1;
    tb->cursor_line = tb->cursor_col = tb->pref_col = 0;
    tb->scroll_x = tb->scroll_y = 0;
    textbox_set_error_line(tb, -1);
    app->modified = false;
}

static bool save_to(AppWindow* app, const char* path) {
    char msg[1200];
    if (!write_text_file(path, textbox_get_text(app->editor))) {
        snprintf(msg, sizeof(msg), "Cannot save %s: %s", path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    if (path != app->file_path) snprintf(app->file_path, sizeof(app->file_path), "%s", path);
    app->modified = false;
    snprintf(msg, sizeof(msg), "Saved %s", path);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

static bool open_from(AppWindow* app, const char* path) {
    char msg[1200];
    bool trunc = false;
    char* text = read_text_file(path, &trunc);
    if (!text) {
        snprintf(msg, sizeof(msg), "Cannot open %s: %s", path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    // più grande di quanto tiene l'editor: non si apre (prima si apriva troncato, e salvarlo troncava il file vero)
    if (trunc) {
        free(text);
        snprintf(msg, sizeof(msg), "%s is larger than %d MB, the most the editor holds", path, TEXTBOX_MAX_LEN >> 20);
        set_status(app, STATUS_ERROR, msg, "File > Run SQL file runs or imports a script of any size without opening it");
        return false;
    }
    editor_load_text(app, text);
    free(text);
    snprintf(app->file_path, sizeof(app->file_path), "%s", path);
    snprintf(msg, sizeof(msg), "Opened %s", path);
    set_status(app, STATUS_OK, msg, "Ctrl+Z restores the previous text");
    return true;
}

static void cmd_new(AppWindow* app) {
    editor_load_text(app, "");
    app->file_path[0] = '\0';
    set_status(app, STATUS_INFO, "New script", "Ctrl+Z restores the previous text");
    textbox_focus(app->editor, true);
}

// ── cronologia delle query ───────────────────────────────────────

#define HISTORY_FILE  "history.sql"
#define HISTORY_MARK  "-- @run "

static void history_trim(AppWindow* app, int keep) {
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

static void history_load(AppWindow* app) {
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

static void saved_write(AppWindow* app) {
    if (!app->data_dir[0]) return;
    char path[1100], tmp[1110];
    join_path(path, sizeof(path), app->data_dir, SAVED_FILE);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) return;
    fprintf(f, "-- SegVault saved queries (Query > Saved queries)\n");
    for (int i = 0; i < app->saved_count; i++) fprintf(f, SAVED_MARK "%s\n%s\n", app->saved[i].name, app->saved[i].sql);
    sv_fclose_replace(f, tmp, path);                 // (remove + rename lasciava un istante senza file)
}

static void saved_load(AppWindow* app) {
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, SAVED_FILE);
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* buf = size > 0 && size < (16 << 20) ? malloc((size_t)size + 1) : NULL;
    size_t n = buf ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    if (!buf) return;
    buf[n] = '\0';
    size_t ml = strlen(SAVED_MARK);
    char* p = strstr(buf, SAVED_MARK);
    while (p && app->saved_count < SAVED_MAX) {
        char* name = p + ml;
        char* body = strchr(name, '\n');
        if (!body) break;
        *body++ = '\0';
        char* next = strstr(body, "\n" SAVED_MARK);
        char* end = next ? next : body + strlen(body);
        while (end > body && isspace((unsigned char)end[-1])) end--;
        SavedQuery* q = &app->saved[app->saved_count];
        snprintf(q->name, sizeof(q->name), "%.79s", name);
        q->sql = malloc((size_t)(end - body) + 1);
        if (q->sql) { memcpy(q->sql, body, (size_t)(end - body)); q->sql[end - body] = '\0'; app->saved_count++; }
        p = next ? next + 1 : NULL;
    }
    free(buf);
}

static QueryResult* make_grid(const char* const* cols, const char* const* types, int ncols, int nrows);

static void saved_show(AppWindow* app) {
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
    snprintf(meta, sizeof(meta), "%d quer%s", app->saved_count, app->saved_count == 1 ? "y" : "ies");
    set_status(app, STATUS_INFO, app->saved_count ? "Saved queries \xc2\xb7 double-click or Enter inserts it into the editor, Del removes it"
                                                  : "No saved queries yet: Query \xe2\x80\xba Save query\xe2\x80\xa6 stores the statement under the cursor", meta);
}

// salva lo statement sotto il cursore (o la selezione) con un nome; un nome uguale lo sostituisce
static bool saved_add(AppWindow* app, const char* name_in) {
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
    snprintf(msg, sizeof(msg), "Saved as '%.80s' (Query \xe2\x80\xba Saved queries)", name);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

void saved_delete(AppWindow* app, int row) {
    if (row < 0 || row >= app->saved_count) return;
    char msg[160];
    snprintf(msg, sizeof(msg), "Removed '%.80s'", app->saved[row].name);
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
    snprintf(meta, sizeof(meta), "%d entr%s", n, n == 1 ? "y" : "ies");
    set_status(app, STATUS_INFO, n ? "Query history \xc2\xb7 double-click or Enter inserts the statement into the editor"
                                   : "Query history is empty", meta);
}

static void history_toggle(AppWindow* app) {
    if (app->showing_history) {
        show_result(app, NULL);
        set_status(app, STATUS_IDLE, "Ready", "");
    } else {
        history_show(app);
    }
}

static void on_history_click(void* ud) { history_toggle((AppWindow*)ud); }

// doppio click su una riga della cronologia: inserisce lo statement nell'editor
// sugli altri risultati apre il visualizzatore della cella
static void on_results_activate(int row, void* ud) {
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

// ── callbacks dei bottoni ────────────────────────────────────────

// mentre una query è in esecuzione il pulsante Run diventa Stop
static void on_run_click(void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (app->job) app_window_cancel(app);
    else          app_window_run(app, RUN_SCRIPT);
}
static void on_run_current_click(void* ud) { app_window_run((AppWindow*)ud, RUN_CURRENT); }

static void on_commit_click(void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;
    bool ok = db_commit();
    update_session(app);
    set_status(app, ok ? STATUS_OK : STATUS_ERROR, ok ? "COMMIT executed" : "COMMIT failed", "");
}

static void on_rollback_click(void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;
    bool ok = db_rollback();
    update_session(app);
    refresh_tree(app);
    set_status(app, ok ? STATUS_OK : STATUS_ERROR, ok ? "ROLLBACK executed" : "ROLLBACK failed", "");
}

// formatta la selezione (estesa a righe intere) o l'intero script
static void format_sql(AppWindow* app) {
    TextBox* tb = app->editor;
    int a = 0, b = tb->text_len;
    bool sel = textbox_has_selection(tb);
    if (sel) {
        textbox_get_selection_range(tb, &a, &b);
        while (a > 0 && tb->text[a - 1] != '\n') a--;
    }
    char* out = sql_format(tb->text + a, b - a);
    if (!out) { set_status(app, STATUS_ERROR, "Format failed (out of memory)", ""); return; }
    if ((int)strlen(out) == b - a && memcmp(out, tb->text + a, b - a) == 0) {
        set_status(app, STATUS_INFO, "Already formatted", "");
    } else {
        textbox_replace_text(tb, a, b, out, sel);
        set_status(app, STATUS_OK, sel ? "Selection formatted" : "Script formatted", "Ctrl+Z to undo");
    }
    free(out);
    textbox_focus(tb, true);
}

static void on_format_click(void* ud) { format_sql((AppWindow*)ud); }

static void on_refresh_click(void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;
    refresh_tree(app);
    set_status(app, STATUS_INFO, "Explorer refreshed", "");
}

// callback dell'editor: Ctrl+Enter esegue lo statement corrente (o la selezione)
static void on_editor_change(const char* text, void* ud) {
    (void)text;
    ((AppWindow*)ud)->modified = true;
}

// una modifica che porterebbe il testo oltre il limite dell'editor è stata rifiutata: si dice perché
static void on_editor_limit(void* ud) {
    char msg[160];
    snprintf(msg, sizeof(msg), "The editor holds up to %d MB of text: that change was not made", TEXTBOX_MAX_LEN >> 20);
    set_status((AppWindow*)ud, STATUS_ERROR, msg, "File > Run SQL file runs a bigger script without opening it");
}

static void on_editor_execute(const char* text, void* ud) {
    (void)text;
    app_window_run((AppWindow*)ud, RUN_CURRENT);
}

// ── scrollbar → widget ───────────────────────────────────────────

static void on_editor_scroll(int pos, void* ud)    { ((AppWindow*)ud)->editor->scroll_y = pos; }
static void on_tree_scroll(int pos, void* ud)      { ((AppWindow*)ud)->tree->scroll_y = pos; }
static void on_results_scroll_v(int pos, void* ud) { ((AppWindow*)ud)->results->scroll_y = pos; }
static void on_results_scroll_h(int pos, void* ud) { ((AppWindow*)ud)->results->scroll_x = pos; }

// widget → scrollbar (da chiamare prima di disegnare e di gestire eventi)
static void sync_scrollbars(AppWindow* app) {
    TextBox* tb = app->editor;
    scrollbar_set_range(app->editor_scroll, tb->num_lines + 1, textbox_visible_lines(tb));
    scrollbar_set_position(app->editor_scroll, tb->scroll_y);

    tree_view_clamp_scroll(app->tree);
    scrollbar_set_range(app->tree_scroll, tree_view_row_count(app->tree), tree_view_visible_rows(app->tree));
    scrollbar_set_position(app->tree_scroll, app->tree->scroll_y);

    TableView* tv = app->results;
    table_view_clamp_scroll(tv);
    bool grid = tv->msg_kind == TABLE_MSG_NONE && tv->result && tv->result->success && tv->result->num_cols > 0;
    scrollbar_set_range(app->results_scroll_v, grid ? table_view_row_count(tv) : 0, table_view_visible_rows(tv));
    scrollbar_set_position(app->results_scroll_v, tv->scroll_y);
    scrollbar_set_range(app->results_scroll_h, grid ? table_view_content_width(tv) : 0, table_view_viewport_width(tv));
    scrollbar_set_position(app->results_scroll_h, tv->scroll_x);
}

// ── sidebar ──────────────────────────────────────────────────────

// risale l'albero fino a trovare il database genitore
static const char* find_db_name(TreeNode* node) {
    while (node) {
        if (node->type == TREE_NODE_DATABASE) return node->label;
        node = node->parent;
    }
    return NULL;
}

static void load_db_children(TreeNode* db_node) {
    const char* db_name = db_node->label;
    NameList* tables = db_list_tables(db_name);
    if (tables) {
        for (int i = 0; i < tables->count; i++)
            tree_node_add_child(db_node, TREE_NODE_TABLE, tables->names[i], NULL);
        db_namelist_free(tables);
    }
    NameList* views = db_list_views(db_name);
    if (views) {
        for (int i = 0; i < views->count; i++)
            tree_node_add_child(db_node, TREE_NODE_VIEW, views->names[i], NULL);
        db_namelist_free(views);
    }
    db_node->loaded = true;
}

static void load_table_children(TreeNode* tbl_node) {
    const char* db_name = find_db_name(tbl_node);
    if (!db_name) return;
    int ncols = 0;
    ColumnInfo* cols = db_list_columns(db_name, tbl_node->label, &ncols);
    if (!cols) return;
    for (int i = 0; i < ncols; i++) {
        char extra[64];
        snprintf(extra, sizeof(extra), "%.56s%s", cols[i].type, cols[i].primary_key ? " PK" : "");
        tree_node_add_child(tbl_node, TREE_NODE_COLUMN, cols[i].name, extra);
    }
    db_columns_free(cols, ncols);
    tbl_node->loaded = true;
}

// ricarica l'albero mantenendo espansi i nodi che lo erano
static void refresh_tree(AppWindow* app) {
    enum { MAXN = 512 };
    char (*names)[192] = calloc(MAXN, 192);
    int n = 0;
    TreeNode* root = app->tree->root;
    if (names) {
        for (int i = 0; i < root->num_children && n < MAXN; i++) {
            TreeNode* db = &root->children[i];
            if (!db->expanded) continue;
            snprintf(names[n++], 192, "%.120s", db->label);
            for (int j = 0; j < db->num_children && n < MAXN; j++)
                if (db->children[j].expanded)
                    snprintf(names[n++], 192, "%.60s/%.120s", db->label, db->children[j].label);
        }
    }

    int old_scroll = app->tree->scroll_y;
    tree_view_refresh(app->tree);
    app->tree->scroll_y = old_scroll;
    sync_tree_db(app);

    if (!names) return;
    root = app->tree->root;
    for (int i = 0; i < root->num_children; i++) {
        TreeNode* db = &root->children[i];
        bool found = false;
        for (int k = 0; k < n && !found; k++) found = strcmp(names[k], db->label) == 0;
        if (!found) continue;
        db->expanded = true;
        load_db_children(db);
        for (int j = 0; j < db->num_children; j++) {
            char key[192];
            snprintf(key, sizeof(key), "%.60s/%.120s", db->label, db->children[j].label);
            for (int k = 0; k < n; k++)
                if (strcmp(names[k], key) == 0) {
                    db->children[j].expanded = true;
                    load_table_children(&db->children[j]);
                    break;
                }
        }
    }
    free(names);
}

// click su un nodo: caricamento lazy dei figli quando viene espanso
bool use_database(AppWindow* app, const char* db);

static void on_tree_select(TreeNode* node, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;   // il motore è occupato dal thread di lavoro
    // il database del nodo cliccato diventa quello in uso: albero e indicatore in alto mostrano lo stesso
    const char* db = node ? find_db_name(node) : NULL;
    if (db) {
        const char* cur = db_current_database();
        if (!cur || strcmp(cur, db) != 0) {
            char name[128], msg[200];
            snprintf(name, sizeof(name), "%s", db);
            bool ok = use_database(app, name);
            snprintf(msg, sizeof(msg), ok ? "Using database %s" : "Cannot use database %s", name);
            set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
        }
    }
    if (!node || !node->expanded) return;
    if (node->type == TREE_NODE_DATABASE && !node->loaded) {
        load_db_children(node);
    } else if (node->type == TREE_NODE_TABLE || node->type == TREE_NODE_VIEW) {
        // le colonne vengono ricaricate ad ogni espansione (schema sempre aggiornato)
        tree_node_clear_children(node);
        node->expanded = true;
        load_table_children(node);
    }
}

// ── chiamate al motore dalla GUI ─────────────────────────────────
// Ogni statement lanciato da un gestore di eventi (anteprima di una tabella, chiavi esterne, modifica
// della griglia, Designer, import, dump...) gira in un thread di lavoro: il motore può aspettare il lock
// di un'altra sessione (server PHP / MySQL nello stesso processo, fino a 30 s) o leggere una tabella
// grande. Intanto la finestra resta viva: dopo 150 ms compare "Waiting for the database" con Cancel
// (anche Esc), che ferma una SELECT o l'attesa di un lock. In attesa si ridisegna solo il riquadro sopra
// l'ultimo fotogramma (lo stato dell'app è a metà di un gestore: non si tocca), un ridimensionamento
// viene applicato dopo, la chiusura della finestra pure.
typedef struct {
    const char*  sql;
    QueryResult* res;
    void       (*fn)(void* arg);     // ui_call: lavoro qualsiasi (backup, lettura di un file...) al posto di sql
    void*        arg;
    atomic_int   done;
    atomic_int   cancel;
} UiExec;

static AppWindow* s_ui_app;          // finestra principale (per ui_exec delle funzioni senza app)

static void ui_exec_worker(void* arg) {
    UiExec* u = (UiExec*)arg;
    db_set_thread_cancel(&u->cancel);
    if (u->fn) u->fn(u->arg);
    else u->res = db_execute(u->sql);
    db_set_thread_cancel(NULL);
    atomic_store(&u->done, 1);
}

static Rect ui_wait_box(int win_w, int win_h, Rect* cancel_btn) {
    int w = 380, h = 64;
    Rect box = { (win_w - w) / 2, (win_h - h) / 2, w, h };
    if (cancel_btn) *cancel_btn = (Rect){ box.x + box.w - 96, box.y + 16, 80, 32 };
    return box;
}

// avanzamento di un lavoro lungo di ui_call (import in streaming, P4.6): byte fatti / totali, scritti dal thread del
// lavoro e letti dal ridisegno del riquadro; s_ui_cancel = Annulla / Esc del lavoro in corso
static atomic_llong s_prog_done, s_prog_total;
static atomic_int*  s_ui_cancel;
static void ui_wait_draw(AppWindow* app, int win_w, int win_h, uint64_t since, bool cancelling) {
    PlatformWindow* win = app->win;
    Rect cb;
    Rect box = ui_wait_box(win_w, win_h, &cb);
    ui_round_box(win, (Rect){box.x - 1, box.y - 1, box.w + 2, box.h + 2}, TH_BORDER_STRONG, TH_BORDER_STRONG, 9);
    ui_round_box(win, box, TH_ELEVATED, TH_BORDER, 8);
    char msg[96];
    unsigned secs = (unsigned)((platform_time_ms() - since) / 1000);
    long long pd = atomic_load(&s_prog_done), pt = atomic_load(&s_prog_total);
    if (cancelling) snprintf(msg, sizeof(msg), "Cancelling\xe2\x80\xa6");
    else if (pt > 0) snprintf(msg, sizeof(msg), "Importing\xe2\x80\xa6 %lld / %lld MB (%d%%) %us", pd >> 20, pt >> 20,
                              (int)(pd * 100 / pt), secs);
    else snprintf(msg, sizeof(msg), "Waiting for the database\xe2\x80\xa6 %us", secs);
    int fs = TH_FONT_UI;
    platform_draw_text_ex(win, msg, -1, (Point){box.x + 18, box.y + 14}, TH_TEXT, fs, FONT_UI_BOLD);
    platform_draw_text_ex(win, "Another session may hold a lock \xc2\xb7 Esc cancels", -1,
                          (Point){box.x + 18, box.y + 36}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
    ui_round_box(win, cb, cancelling ? TH_ELEVATED_PRESS : TH_ELEVATED_HOVER, TH_BORDER_STRONG, 6);
    int tw = platform_measure_text_ex(win, "Cancel", -1, fs, FONT_UI);
    platform_draw_text_ex(win, "Cancel", -1, (Point){cb.x + (cb.w - tw) / 2, ui_text_y(win, cb, fs, FONT_UI)},
                          TH_TEXT, fs, FONT_UI);
    platform_present(win);
}

// esegue u (statement o funzione) in un thread mentre la finestra resta viva (ridisegno, Esc / Annulla)
static void ui_wait_for(UiExec* u);

QueryResult* ui_exec(const char* sql) {
    AppWindow* app = s_ui_app;
    if (!app || !app->win) return db_execute(sql);
    UiExec* u = calloc(1, sizeof(UiExec));
    if (!u) return db_execute(sql);
    u->sql = sql;
    ui_wait_for(u);
    QueryResult* r = u->res;
    free(u);
    return r;
}

// lavoro lungo che non deve fermare l'interfaccia (CR-A3: backup, restore, lettura e traduzione dei file di import).
// fn gira in un altro thread: non tocca widget né stato della finestra, solo i dati di arg
static void ui_call(void (*fn)(void* arg), void* arg) {
    AppWindow* app = s_ui_app;
    UiExec* u = app && app->win ? calloc(1, sizeof(UiExec)) : NULL;
    if (!u) { fn(arg); return; }
    u->fn = fn;
    u->arg = arg;
    s_ui_cancel = &u->cancel;
    ui_wait_for(u);
    s_ui_cancel = NULL;
    free(u);
}

typedef struct { const char* path; char* err; size_t errn; bool backup, ok; } BackupJob;
static void backup_job(void* a) {
    BackupJob* j = a;
    j->ok = j->backup ? db_backup(j->path, j->err, j->errn) : db_restore(j->path, j->err, j->errn);
}

// lettura di un file intero in un thread (CR-A3)
static char* read_whole_file(const char* path, size_t* out_len);
typedef struct { const char* path; char* data; size_t len; int err; } ReadJob;
static void read_job(void* a) {
    ReadJob* j = a;
    errno = 0;
    j->data = read_whole_file(j->path, &j->len);
    j->err = j->data ? 0 : (errno ? errno : EIO);
}
static char* ui_read_file(const char* path, size_t* out_len) {
    ReadJob j = { path, NULL, 0, 0 };
    ui_call(read_job, &j);
    if (out_len) *out_len = j.len;
    errno = j.err;
    return j.data;
}

static void ui_wait_for(UiExec* u) {
    AppWindow* app = s_ui_app;
    PlatformThread* t = platform_thread_start(ui_exec_worker, u);
    if (!t) { ui_exec_worker(u); return; }
    uint64_t t0 = platform_time_ms(), last_draw = 0;
    bool shown = false, cancelling = false;
    int pend_w = 0, pend_h = 0, cur_w = app->win_w, cur_h = app->win_h;
    while (!atomic_load(&u->done)) {
        uint64_t now = platform_time_ms();
        bool redraw = false;
        if (!shown && now - t0 >= 150) { shown = true; redraw = true; }
        sEvent ev;
        while (platform_poll_event(app->win, &ev)) {
            switch (ev.type) {
                case EVT_PAINT: redraw = shown; break;
                case EVT_RESIZE:                         // il contenuto è da rifare: sfondo + riquadro
                    pend_w = cur_w = ev.new_width; pend_h = cur_h = ev.new_height;
                    if (shown) platform_clear(app->win, TH_BG);
                    redraw = shown;
                    break;
                case EVT_QUIT: app->quit_requested = true; /* fallthrough */
                case EVT_KEY_DOWN:
                    if (ev.type == EVT_QUIT || ev.key == KEY_ESCAPE) { cancelling = true; atomic_store(&u->cancel, 1); redraw = shown; }
                    break;
                case EVT_MOUSE_DOWN: {
                    Rect cb;
                    ui_wait_box(cur_w, cur_h, &cb);
                    if (shown && ev.mouse_x >= cb.x && ev.mouse_x < cb.x + cb.w && ev.mouse_y >= cb.y && ev.mouse_y < cb.y + cb.h) {
                        cancelling = true;
                        atomic_store(&u->cancel, 1);
                        redraw = true;
                    }
                    break;
                }
                default: break;                          // il resto dell'input è ignorato finché si aspetta
            }
        }
        if (shown && now - last_draw >= 1000) redraw = true;      // contatore dei secondi
        if (redraw) { ui_wait_draw(app, cur_w, cur_h, t0, cancelling); last_draw = now; }
        platform_wait_event(app->win, 15);
    }
    platform_thread_join(t);
    if (pend_w > 0 && pend_h > 0) app_window_resize(app, pend_w, pend_h);
}

bool use_database(AppWindow* app, const char* db) {
    const char* cur = db_current_database();
    if (cur && strcmp(cur, db) == 0) return true;
    char sql[SQL_IDENT_MAX + 8], q[SQL_IDENT_MAX];
    if (!sql_ident(q, sizeof(q), db)) return false;          // nome che non si può scrivere tra backtick
    snprintf(sql, sizeof(sql), "USE %s;", q);
    QueryResult* r = ui_exec(sql);
    bool ok = r && r->success;
    if (r) db_result_free(r);
    update_session(app);
    return ok;
}

// anteprima dei dati di una tabella o vista nella griglia (pagina SQL)
static void preview_table(AppWindow* app, const char* db, const char* table) {
    if (db) use_database(app, db);
    char sql[256], q[SQL_IDENT_MAX];
    // tra backtick: un nome con spazi o ';' è legale e non deve diventare SQL
    if (!sql_ident(q, sizeof(q), table)) snprintf(sql, sizeof(sql), "SELECT 'This name has a backtick or a control character' AS error");
    else snprintf(sql, sizeof(sql), "SELECT * FROM %s LIMIT 200;", q);
    QueryResult* r = ui_exec(sql);
    char msg[256], meta[128];
    app->page = PAGE_SQL;
    if (r && r->success) {
        show_result(app, r);
        snprintf(msg, sizeof(msg), "Preview of %.120s", table);
        snprintf(meta, sizeof(meta), "%d rows  \xc2\xb7  %d columns  \xc2\xb7  %.1f ms",
                 r->num_rows, r->num_cols, r->exec_time_ms);
        set_status(app, STATUS_OK, msg, meta);
    } else {
        snprintf(msg, sizeof(msg), "Error: %.240s", r ? r->error : "no response");
        table_view_set_message(app->results, TABLE_MSG_ERROR, "Preview failed", r ? r->error : "");
        set_status(app, STATUS_ERROR, msg, "");
        if (r) db_result_free(r);
    }
}

// ── grafico dei risultati ────────────────────────────────────────

bool chart_showing(AppWindow* app) { return app->chart_on && grid_ready(app) && !app->showing_history; }

// righe mostrate dalla griglia (filtro e ordinamento), al massimo 5000; malloc'd
static int* chart_rows(AppWindow* app, int* n) {
    int nr = table_view_row_count(app->results);
    if (nr > 5000) nr = 5000;
    int* rows = malloc(sizeof(int) * (size_t)(nr ? nr : 1));
    if (!rows) { *n = 0; return NULL; }
    for (int i = 0; i < nr; i++) rows[i] = table_view_source_row(app->results, i);
    *n = nr;
    return rows;
}

void chart_toggle(AppWindow* app) {
    if (app->chart_on) { app->chart_on = false; set_status(app, STATUS_IDLE, "Table view", ""); return; }
    int n = 0;
    int* rows = chart_rows(app, &n);
    char why[160];
    app->chart.line_auto = true;
    if (!rows || !chart_model_build(app->results->result, rows, n, &app->chart, why, sizeof(why))) {
        set_status(app, STATUS_INFO, why, "");
        free(rows);
        return;
    }
    free(rows);
    app->chart_on = true;
}

static void draw_chart(AppWindow* app) {
    int n = 0;
    int* rows = chart_rows(app, &n);
    char why[160];
    // il modello segue i dati (nuova query, filtro): se non c'è più niente da disegnare si torna alla tabella
    ChartModel m = app->chart;
    if (!rows || !chart_model_build(app->results->result, rows, n, &m, why, sizeof(why))) {
        app->chart_on = false;
        free(rows);
        widget_draw((Widget*)app->results, app->win);
        return;
    }
    app->chart.label_col = m.label_col;
    app->chart.nseries = m.nseries;
    memcpy(app->chart.series, m.series, sizeof(m.series));
    if (app->chart.line_auto) app->chart.line = m.line;
    chart_draw(app->win, app->results->base.bounds, app->results->result, rows, n, &app->chart,
               app->mouse_x, app->mouse_y, !g_theme.light);
    free(rows);
}

// chiavi esterne dalla griglia: dal valore della cella selezionata alla riga riferita (parent) o
// alle righe che la riferiscono (!parent). Solo verifica con run = false (menu abilitato o no)
static bool fk_follow(AppWindow* app, bool parent, bool run) {
    TableView* tv = app->results;
    Cell* cell = grid_cell(app);
    QueryResult* res = tv->result;
    int col = tv->selected_col;
    if (!cell || cell->is_null || !res || !res->col_tables || col < 0 || col >= res->num_cols ||
        !res->col_tables[col] || !res->col_columns || !res->col_columns[col]) return false;
    const char* db = res->source_db[0] ? res->source_db : db_current_database();
    if (!db || !db[0]) return false;
    char tbl[64], colname[64];
    snprintf(tbl, sizeof(tbl), "%s", res->col_tables[col]);
    snprintf(colname, sizeof(colname), "%s", res->col_columns[col]);
    int nfk = 0;
    ForeignKeyInfo* fks = db_list_foreign_keys(db, &nfk);
    char target[64] = "", tcol[64] = "";
    for (int i = 0; fks && i < nfk && !target[0]; i++) {
        const ForeignKeyInfo* f = &fks[i];
        if (f->ncols != 1) continue;                    // chiavi composte: non da una sola cella
        if (parent && !strcasecmp(f->table, tbl) && !strcasecmp(f->cols[0], colname)) {
            snprintf(target, sizeof(target), "%s", f->ref_table);
            snprintf(tcol, sizeof(tcol), "%s", f->ref_cols[0]);
            if (!tcol[0]) {                              // la chiave primaria del genitore
                int nc = 0;
                ColumnInfo* ci = db_list_columns(db, f->ref_table, &nc);
                for (int k = 0; ci && k < nc; k++) if (ci[k].primary_key) { snprintf(tcol, sizeof(tcol), "%s", ci[k].name); break; }
                db_columns_free(ci, nc);
            }
        } else if (!parent && !strcasecmp(f->ref_table, tbl)) {
            const char* rc = f->ref_cols[0];
            bool match = rc[0] ? !strcasecmp(rc, colname) : false;
            if (!rc[0]) {
                int nc = 0;
                ColumnInfo* ci = db_list_columns(db, tbl, &nc);
                for (int k = 0; ci && k < nc; k++) if (ci[k].primary_key && !strcasecmp(ci[k].name, colname)) match = true;
                db_columns_free(ci, nc);
            }
            if (match) { snprintf(target, sizeof(target), "%s", f->table); snprintf(tcol, sizeof(tcol), "%s", f->cols[0]); }
        }
    }
    db_foreign_keys_free(fks);
    if (!target[0] || !tcol[0]) return false;
    if (!run) return true;
    char* lit = export_sql_literal(cell);
    char sql[1400], qt[SQL_IDENT_MAX], qc[SQL_IDENT_MAX];
    if (!sql_ident(qt, sizeof(qt), target) || !sql_ident(qc, sizeof(qc), tcol) || (lit && strlen(lit) > 1000)) { free(lit); return false; }
    snprintf(sql, sizeof(sql), "SELECT * FROM %s WHERE %s = %s LIMIT 200;", qt, qc, lit ? lit : "NULL");
    free(lit);
    if (db) use_database(app, db);
    QueryResult* r = ui_exec(sql);
    char msg[300], meta[128];
    if (r && r->success) {
        r->sql = strdup(sql);
        show_result(app, r);
        snprintf(msg, sizeof(msg), parent ? "Row of %.60s referenced by %.60s.%.60s" : "Rows of %.60s that reference %.60s.%.60s",
                 target, tbl, colname);
        snprintf(meta, sizeof(meta), "%d row%s", r->num_rows, r->num_rows == 1 ? "" : "s");
        set_status(app, STATUS_OK, msg, meta);
    } else {
        snprintf(msg, sizeof(msg), "Error: %.240s", r ? r->error : "no response");
        set_status(app, STATUS_ERROR, msg, "");
        if (r) db_result_free(r);
    }
    return true;
}

// doppio click: azione rapida sul nodo
static void on_tree_activate(TreeNode* node, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;
    if (!node) return;

    switch (node->type) {
        case TREE_NODE_DATABASE: {
            char msg[256];
            bool ok = use_database(app, node->label);
            snprintf(msg, sizeof(msg), ok ? "Using database %s" : "Cannot use database %s", node->label);
            set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
            break;
        }
        case TREE_NODE_TABLE:
        case TREE_NODE_VIEW:
            preview_table(app, find_db_name(node), node->label);
            break;
        case TREE_NODE_COLUMN:
            // inserisce il nome della colonna nell'editor
            textbox_insert(app->editor, node->label);
            textbox_focus(app->editor, true);
            break;
        default:
            break;
    }
}

// ── barra comandi: trova / sostituisci / vai alla riga ───────────

#define BAR_ROW_H  32
#define BAR_BTN_W  26

static bool bar_visible(const AppWindow* app) { return app->bar_mode != BAR_NONE; }

static const char* bar_label(const AppWindow* app) {
    switch (app->bar_mode) {
        case BAR_GOTO:    return "Go to line";
        case BAR_OPEN:    return "Open file";
        case BAR_SAVE_AS: return "Save as";
        case BAR_EXPORT:  return "Export results";
        case BAR_IMPORT_CSV: return "Import CSV";
        case BAR_RUN_FILE: return "Run SQL file";
        case BAR_DUMP:    return "Database dump";
        case BAR_BACKUP:  return "Backup all data";
        case BAR_RESTORE: return "Restore backup";
        case BAR_SEARCH_DB: return "Search in database";
        case BAR_SAVE_QUERY: return "Save query as";
        default:       return NULL;
    }
}

static void layout_bar(AppWindow* app) {
    for (int i = 0; i < BAR_BTN_COUNT; i++) app->bar_btn[i] = (Rect){0, 0, 0, 0};
    app->bar_input->base.visible = app->bar_replace_input->base.visible = false;
    if (!bar_visible(app)) { app->bar_rect = (Rect){0, 0, 0, 0}; return; }

    int center_w = app->win_w - app->side_w;
    int bw = SV_MIN(560, center_w - 40);
    bool two_rows = app->bar_mode == BAR_FIND && app->bar_replace;
    int bh = (two_rows ? 2 : 1) * BAR_ROW_H + 12 + (two_rows ? 4 : 0);
    Rect r = {app->win_w - SCROLLBAR_W - 14 - bw, TOP_H + 8, bw, bh};
    app->bar_rect = r;

    int y1 = r.y + 6, y2 = y1 + BAR_ROW_H + 4;
    int ih = BAR_ROW_H - 4;
    int right = r.x + r.w - 6;
    Rect* b = app->bar_btn;

    b[BAR_BTN_CLOSE] = (Rect){right - BAR_BTN_W, y1 + 2, BAR_BTN_W, ih};
    int in_x = r.x + 8;
    int in_r;
    if (app->bar_mode == BAR_FIND) {
        b[BAR_BTN_TOGGLE_REPLACE] = (Rect){r.x + 6, y1 + 2, 20, two_rows ? ih * 2 + 4 + 4 : ih};
        in_x = r.x + 30;
        b[BAR_BTN_NEXT] = (Rect){b[BAR_BTN_CLOSE].x - 2 - BAR_BTN_W, y1 + 2, BAR_BTN_W, ih};
        b[BAR_BTN_PREV] = (Rect){b[BAR_BTN_NEXT].x - 2 - BAR_BTN_W, y1 + 2, BAR_BTN_W, ih};
        int info_w = 84;
        b[BAR_BTN_WORD] = (Rect){b[BAR_BTN_PREV].x - 6 - info_w - BAR_BTN_W, y1 + 2, BAR_BTN_W, ih};
        b[BAR_BTN_CASE] = (Rect){b[BAR_BTN_WORD].x - 2 - BAR_BTN_W, y1 + 2, BAR_BTN_W, ih};
        in_r = b[BAR_BTN_CASE].x - 6;
        if (two_rows) {
            int aw = 44, rw = 72;
            b[BAR_BTN_REPLACE_ALL] = (Rect){right - aw, y2 + 2, aw, ih};
            b[BAR_BTN_REPLACE]     = (Rect){b[BAR_BTN_REPLACE_ALL].x - 4 - rw, y2 + 2, rw, ih};
            app->bar_replace_input->base.bounds  = (Rect){in_x, y2 + 2, in_r - in_x, ih};
            app->bar_replace_input->base.visible = true;
        }
    } else {
        in_x = r.x + 12 + app->bar_label_w + 10;
        in_r = b[BAR_BTN_CLOSE].x - 96;
    }
    app->bar_input->base.bounds  = (Rect){in_x, y1 + 2, SV_MAX(60, in_r - in_x), ih};
    app->bar_input->base.visible = true;
}

static void bar_apply_search(AppWindow* app, bool select_first) {
    LineEdit* in = app->bar_input;
    textbox_set_search(app->editor, in->text, app->find_case, app->find_word);
    if (!in->text[0]) { in->error = false; return; }
    bool found = select_first ? textbox_find_next(app->editor, false, true) : textbox_search_count(app->editor, NULL) > 0;
    in->error = !found;
}

static void bar_open(AppWindow* app, BarMode mode, bool replace) {
    bool was_find = app->bar_mode == BAR_FIND;
    app->bar_mode = mode;
    if (mode == BAR_FIND) app->bar_replace = replace || (was_find && app->bar_replace);
    const char* lbl = bar_label(app);
    app->bar_label_w = lbl ? platform_measure_text_ex(app->win, lbl, -1, TH_FONT_UI, FONT_UI_BOLD) : 0;

    if (mode == BAR_FIND) {
        // precompila con la selezione o la parola sotto il cursore
        char* w = textbox_word_or_selection(app->editor);
        if (w && w[0]) line_edit_set_text(app->bar_input, w);
        free(w);
        app->bar_input->placeholder = "Find";
        bar_apply_search(app, false);
    } else if (mode == BAR_GOTO) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d", app->editor->cursor_line + 1);
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = "Line number";
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_EXPORT) {
        char buf[1100];
        join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".", "result.csv");
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = "File path: .csv .tsv .json .md .html .sql .xlsx .pdf choose the format";
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_SAVE_QUERY) {
        line_edit_set_text(app->bar_input, "");
        app->bar_input->placeholder = "Name for the statement under the cursor (or the selection)";
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_SEARCH_DB) {
        char* w = textbox_word_or_selection(app->editor);
        line_edit_set_text(app->bar_input, w && textbox_has_selection(app->editor) ? w : "");
        free(w);
        static char ph[120];
        snprintf(ph, sizeof(ph), "Text to find in every table of %.60s (any column, any case)", app->search_db);
        app->bar_input->placeholder = ph;
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_BACKUP || mode == BAR_RESTORE) {
        char buf[1100], name[100];
        time_t t = time(NULL);
        struct tm* tm = localtime(&t);
        if (mode == BAR_BACKUP && tm) strftime(name, sizeof(name), "backups/segvault-%Y%m%d-%H%M%S", tm);
        else snprintf(name, sizeof(name), "backups/");
        join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".", name);
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = mode == BAR_BACKUP ? "New folder for the backup (all databases, users included)"
                                    : "Backup folder to restore (the current data is kept in before-restore)";
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_IMPORT_CSV || mode == BAR_RUN_FILE || mode == BAR_DUMP) {
        char buf[1100];
        const char* db = db_current_database();
        char name[200];
        if (mode == BAR_DUMP) snprintf(name, sizeof(name), "%.100s_dump.sql", db && db[0] ? db : "database");
        else name[0] = '\0';
        join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".", name);
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = mode == BAR_IMPORT_CSV ? "Path of the .csv file (the table takes the file name)"
                                    : mode == BAR_RUN_FILE   ? "Path of the .sql file to execute"
                                                             : "Path of the .sql dump to write";
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_OPEN || mode == BAR_SAVE_AS) {
        char buf[1100];
        if (app->file_path[0] && mode == BAR_SAVE_AS) {
            snprintf(buf, sizeof(buf), "%s", app->file_path);
        } else if (app->file_path[0]) {
            snprintf(buf, sizeof(buf), "%s", app->file_path);
            char* b = (char*)base_name(buf);
            *b = '\0';                               // solo la cartella
        } else {
            join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".",
                      mode == BAR_SAVE_AS ? "script.sql" : "");
        }
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = "Path of the .sql file";
        textbox_set_search(app->editor, NULL, false, false);
    }
    layout_bar(app);
    textbox_focus(app->editor, false);
    line_edit_focus(app->bar_replace_input, false);
    line_edit_focus(app->bar_input, true);
    if (mode == BAR_OPEN || mode == BAR_SAVE_AS || mode == BAR_EXPORT || mode == BAR_IMPORT_CSV ||
        mode == BAR_RUN_FILE || mode == BAR_DUMP || mode == BAR_BACKUP || mode == BAR_RESTORE) app->bar_input->anchor = -1; // cursore in fondo
    else line_edit_select_all(app->bar_input);
}

static void bar_close(AppWindow* app) {
    if (!bar_visible(app)) return;
    app->bar_mode = BAR_NONE;
    app->tip_target = -1;
    textbox_set_search(app->editor, NULL, false, false);
    line_edit_focus(app->bar_input, false);
    line_edit_focus(app->bar_replace_input, false);
    app->bar_input->error = false;
    layout_bar(app);
    textbox_focus(app->editor, true);
}

static void bar_find(AppWindow* app, bool backwards) {
    if (!app->bar_input->text[0]) return;
    textbox_set_search(app->editor, app->bar_input->text, app->find_case, app->find_word);
    app->bar_input->error = !textbox_find_next(app->editor, backwards, false);
}

static void bar_replace_one(AppWindow* app) {
    if (!app->bar_input->text[0]) return;
    bar_apply_search(app, false);
    textbox_replace_current(app->editor, app->bar_replace_input->text);
}

static void bar_replace_all(AppWindow* app) {
    if (!app->bar_input->text[0]) return;
    bar_apply_search(app, false);
    int n = textbox_replace_all(app->editor, app->bar_replace_input->text);
    char msg[96];
    snprintf(msg, sizeof(msg), n ? "Replaced %d occurrence%s" : "No occurrences to replace", n, n == 1 ? "" : "s");
    set_status(app, n ? STATUS_OK : STATUS_INFO, msg, "");
}

// Invio nel campo principale: dipende dalla modalità
static void bar_submit(AppWindow* app, bool shift, bool ctrl) {
    LineEdit* in = app->bar_input;
    switch (app->bar_mode) {
        case BAR_FIND:
            if (line_edit_focused(app->bar_replace_input)) {
                if (ctrl) bar_replace_all(app); else bar_replace_one(app);
            } else {
                bar_find(app, shift);
            }
            break;
        case BAR_GOTO: {
            char* end = NULL;
            long l = strtol(in->text, &end, 10);
            while (end && *end == ' ') end++;
            if (!in->text[0] || (end && *end) || l < 1) { in->error = true; return; }
            textbox_goto_line(app->editor, (int)l - 1);
            bar_close(app);
            break;
        }
        case BAR_OPEN:
        case BAR_SAVE_AS: {
            char path[1024];
            expand_path(in->text, path, sizeof(path));
            size_t pl = strlen(path);
            if (!pl || path[pl - 1] == '/' || path[pl - 1] == '\\') { in->error = true; return; }
            bool ok = app->bar_mode == BAR_OPEN ? open_from(app, path) : save_to(app, path);
            if (ok) bar_close(app); else in->error = true;
            break;
        }
        case BAR_EXPORT: {
            char path[1024];
            expand_path(in->text, path, sizeof(path));
            if (!path[0]) { in->error = true; return; }
            ExportFormat fmt = export_format_from_path(path);
            csv_table_name_from_path(path, app->export_table, sizeof(app->export_table));
            ExportOptions o = export_options(app->export_table);
            size_t olen = 0;
            const char* title = app->results->result && app->results->result->sql ? app->results->result->sql : "SegVault export";
            unsigned char* out = export_result_bin(app->results, fmt, &o, title, &olen);
            if (!out) { set_status(app, STATUS_INFO, "Nothing to export: run a query first", ""); bar_close(app); return; }
            FILE* ef = fopen(path, "wb" SV_FE);
            bool ok = ef && fwrite(out, 1, olen, ef) == olen;
            if (ef && fclose(ef) != 0) ok = false;
            free(out);
            char msg[1200];
            if (ok) {
                snprintf(msg, sizeof(msg), "Exported %d rows as %s to %s", table_view_row_count(app->results),
                         export_format_name(fmt), path);
                set_status(app, STATUS_OK, msg, "");
                bar_close(app);
            } else {
                snprintf(msg, sizeof(msg), "Cannot write %s: %s", path, strerror(errno));
                set_status(app, STATUS_ERROR, msg, "");
                in->error = true;
            }
            break;
        }
        case BAR_SAVE_QUERY:
            if (saved_add(app, in->text)) bar_close(app); else in->error = true;
            break;
        case BAR_SEARCH_DB: {
            if (!in->text[0]) { in->error = true; return; }
            if (busy_guard(app)) return;
            if (!use_database(app, app->search_db)) { set_status(app, STATUS_ERROR, "Cannot use the database", app->search_db); return; }
            int tables = 0;
            bool truncated = false;
            uint64_t t0 = platform_time_ms();
            QueryResult* r = dbt_search(app->search_db, in->text, 1000, &tables, &truncated);
            if (!r) { in->error = true; return; }
            r->exec_time_ms = (double)(platform_time_ms() - t0);
            int found = r->num_rows;
            show_result(app, r);
            char msg[300], meta[96];
            if (found) snprintf(msg, sizeof(msg), "'%.100s': %d value%s found in %d table%s%s", in->text, found, found == 1 ? "" : "s",
                                tables, tables == 1 ? "" : "s", truncated ? " (first 1000 shown)" : "");
            else snprintf(msg, sizeof(msg), "'%.100s' was not found in %.60s", in->text, app->search_db);
            snprintf(meta, sizeof(meta), "%.1f ms", r->exec_time_ms);
            set_status(app, found ? STATUS_OK : STATUS_INFO, msg, meta);
            in->error = found == 0;
            break;
        }
        case BAR_BACKUP: case BAR_RESTORE: {
            char path[1024], err[600], msg[1300];
            expand_path(in->text, path, sizeof(path));
            size_t pl = strlen(path);
            while (pl > 1 && (path[pl - 1] == '/' || path[pl - 1] == '\\')) path[--pl] = '\0';
            if (!pl) { in->error = true; return; }
            if (busy_guard(app)) return;
            bool backup = app->bar_mode == BAR_BACKUP;
            BackupJob bj = { path, err, sizeof(err), backup, false };
            ui_call(backup_job, &bj);                  // fuori dal thread dell'interfaccia (CR-A3)
            bool ok = bj.ok;
            if (ok) snprintf(msg, sizeof(msg), backup ? "Backup written to %.900s" : "Data restored from %.900s (previous data in before-restore)", path);
            else snprintf(msg, sizeof(msg), "%s failed: %.600s", backup ? "Backup" : "Restore", err);
            set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
            if (ok && !backup) refresh_tree(app);
            if (ok) bar_close(app); else in->error = true;
            break;
        }
        case BAR_IMPORT_CSV: case BAR_RUN_FILE: case BAR_DUMP: {
            char path[1024];
            expand_path(in->text, path, sizeof(path));
            size_t pl = strlen(path);
            if (!pl || path[pl - 1] == '/' || path[pl - 1] == '\\') { in->error = true; return; }
            if (busy_guard(app)) return;   // il motore non è thread-safe: niente accessi durante una query
            bool ok = app->bar_mode == BAR_IMPORT_CSV ? import_csv(app, path)
                    : app->bar_mode == BAR_RUN_FILE   ? run_file(app, path)
                                                      : dump_database(app, path);
            if (ok) bar_close(app); else in->error = true;
            break;
        }
        default: break;
    }
}

// ── finestra "Sfoglia" del sistema per i file (apri, salva, importa, esegui, esporta, dump) ──
// La barra del percorso si apre comunque (con il percorso proposto) e resta come ripiego: se il sistema
// non ha una finestra di scelta (Linux senza zenity / kdialog) il percorso si scrive lì.
// Su Linux la finestra gira in un thread (l'interfaccia continua a ridisegnarsi); su Windows è modale.
typedef struct {
    bool            active;
    atomic_int      done;
    int             result;               // 1 scelto, 0 annullato, -1 nessuna finestra disponibile
    BarMode         mode;
    FileDialogKind  kind;
    PlatformWindow* win;
    PlatformThread* th;
    char            title[64], filter[160], initial[1100], out[1100];
} FilePick;
static FilePick g_pick;
static bool     g_no_file_dialog;          // già provato: nessuna finestra di scelta nel sistema

static bool bar_is_file_mode(BarMode m) {
    return m == BAR_OPEN || m == BAR_SAVE_AS || m == BAR_EXPORT || m == BAR_IMPORT_CSV || m == BAR_RUN_FILE || m == BAR_DUMP;
}

#ifndef _WIN32                                        // su Windows la finestra è modale (nessun thread)
static void file_pick_worker(void* arg) {
    FilePick* p = (FilePick*)arg;
    p->result = platform_file_dialog(NULL, p->kind, p->title, p->filter, p->initial, p->out, sizeof(p->out));
    atomic_store(&p->done, 1);
}
#endif

static void file_pick_finish(AppWindow* app) {
    FilePick* p = &g_pick;
    p->active = false;
    if (p->result == 1) {
        if (app->bar_mode != p->mode) bar_open(app, p->mode, false);
        line_edit_set_text(app->bar_input, p->out);
        app->bar_input->anchor = -1;
        bar_submit(app, false, false);           // come Invio nella barra: stessi controlli e messaggi
    } else if (p->result == 0) {
        if (app->bar_mode == p->mode) bar_close(app);
    } else {
        g_no_file_dialog = true;
        set_status(app, STATUS_INFO, "No file dialog on this system (install zenity or kdialog): "
                   "type the path and press Enter", "");
    }
}

// apre la finestra di scelta per la barra appena aperta (modalità e percorso proposto dalla barra)
static void file_pick_start(AppWindow* app) {
    if (!bar_is_file_mode(app->bar_mode) || g_no_file_dialog) return;
    FilePick* p = &g_pick;
    if (p->active) { set_status(app, STATUS_INFO, "A file dialog is already open", ""); return; }
    BarMode m = app->bar_mode;
    p->mode = m;
    p->kind = (m == BAR_SAVE_AS || m == BAR_EXPORT || m == BAR_DUMP) ? FILE_DIALOG_SAVE : FILE_DIALOG_OPEN;
    const char* title = m == BAR_OPEN ? "Open SQL file" : m == BAR_SAVE_AS ? "Save SQL file as"
                      : m == BAR_EXPORT ? "Export results" : m == BAR_IMPORT_CSV ? "Import CSV file"
                      : m == BAR_RUN_FILE ? "Run / import SQL file (also MySQL dumps)" : "Save database dump";
    snprintf(p->title, sizeof(p->title), "%s", title);
    snprintf(p->filter, sizeof(p->filter), "%s",
             m == BAR_IMPORT_CSV ? "CSV files|*.csv;*.tsv;*.txt"
           : m == BAR_EXPORT     ? "Results|*.csv;*.tsv;*.json;*.md;*.html;*.sql;*.xlsx;*.pdf"
                                 : "SQL files|*.sql;*.txt");
    expand_path(app->bar_input->text, p->initial, sizeof(p->initial));
    p->out[0] = '\0';
    p->result = -1;
    atomic_store(&p->done, 0);
    p->active = true;
#ifdef _WIN32
    p->result = platform_file_dialog(app->win, p->kind, p->title, p->filter, p->initial, p->out, sizeof(p->out));
    file_pick_finish(app);
#else
    p->th = platform_thread_start(file_pick_worker, p);
    if (!p->th) { file_pick_worker(p); file_pick_finish(app); }   // senza thread: bloccante
#endif
}

// chiamato a ogni giro: la finestra di scelta (thread) ha finito?
static bool file_pick_tick(AppWindow* app) {
    if (!g_pick.active || !atomic_load(&g_pick.done)) return false;
    if (g_pick.th) { platform_thread_join(g_pick.th); g_pick.th = NULL; }
    file_pick_finish(app);
    return true;
}

// barra del percorso + finestra "Sfoglia"
static void bar_open_file(AppWindow* app, BarMode mode) {
    bar_open(app, mode, false);
    file_pick_start(app);
}

static void on_bar_input_change(LineEdit* le, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    (void)le;
    if (app->bar_mode == BAR_FIND) bar_apply_search(app, true);
}

static void bar_click(AppWindow* app, BarButton btn) {
    switch (btn) {
        case BAR_BTN_TOGGLE_REPLACE:
            app->bar_replace = !app->bar_replace;
            layout_bar(app);
            break;
        case BAR_BTN_CASE: app->find_case = !app->find_case; bar_apply_search(app, false); break;
        case BAR_BTN_WORD: app->find_word = !app->find_word; bar_apply_search(app, false); break;
        case BAR_BTN_PREV: bar_find(app, true);  break;
        case BAR_BTN_NEXT: bar_find(app, false); break;
        case BAR_BTN_CLOSE: bar_close(app); break;
        case BAR_BTN_REPLACE: bar_replace_one(app); break;
        case BAR_BTN_REPLACE_ALL: bar_replace_all(app); break;
        default: break;
    }
}

bool rect_has(Rect r, int x, int y) {
    return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// ritorna true se l'evento è stato consumato dalla barra
static bool bar_handle_event(AppWindow* app, sEvent* evt) {
    if (!bar_visible(app)) return false;
    LineEdit* in = app->bar_input;
    LineEdit* rp = app->bar_replace_input;
    bool focused = line_edit_focused(in) || line_edit_focused(rp);

    switch (evt->type) {
        case EVT_MOUSE_DOWN: {
            bool inside = rect_has(app->bar_rect, evt->mouse_x, evt->mouse_y);
            // i campi gestiscono da soli acquisizione/perdita del focus
            bool hit_in = widget_handle_event((Widget*)in, evt);
            bool hit_rp = rp->base.visible && widget_handle_event((Widget*)rp, evt);
            if (!inside) return false;
            if (hit_in || hit_rp) { textbox_focus(app->editor, false); return true; }
            for (int i = 0; i < BAR_BTN_COUNT; i++)
                if (rect_has(app->bar_btn[i], evt->mouse_x, evt->mouse_y)) { bar_click(app, (BarButton)i); break; }
            return true;
        }
        case EVT_MOUSE_MOVE:
        case EVT_MOUSE_UP: {
            bool a = widget_handle_event((Widget*)in, evt);
            bool b = rp->base.visible && widget_handle_event((Widget*)rp, evt);
            return a || b;
        }
        case EVT_MOUSE_WHEEL:
            return rect_has(app->bar_rect, evt->mouse_x, evt->mouse_y);

        case EVT_KEY_DOWN: {
            bool shift = evt->modifiers & SV_MOD_SHIFT;
            bool ctrl  = evt->modifiers & SV_MOD_CTRL;
            bool alt   = evt->modifiers & SV_MOD_ALT;
            if (evt->key == KEY_ESCAPE && (focused || app->editor->base.state == WIDGET_STATE_FOCUSED)) {
                bar_close(app);
                return true;
            }
            if (!focused) return false;
            if (evt->key == KEY_ENTER) { bar_submit(app, shift, ctrl); return true; }
            if (evt->key == KEY_TAB && app->bar_mode == BAR_FIND && app->bar_replace) {
                bool to_rp = line_edit_focused(in);
                line_edit_focus(in, !to_rp);
                line_edit_focus(rp, to_rp);
                line_edit_select_all(to_rp ? rp : in);
                return true;
            }
            if (app->bar_mode == BAR_FIND && evt->key == KEY_LETTER && alt) {
                if (evt->character == 'c') { bar_click(app, BAR_BTN_CASE); return true; }
                if (evt->character == 'w') { bar_click(app, BAR_BTN_WORD); return true; }
                if (evt->character == 'r') { bar_replace_one(app); return true; }
                if (evt->character == 'a') { bar_replace_all(app); return true; }
            }
            if (app->bar_mode == BAR_FIND && (evt->key == KEY_UP || evt->key == KEY_DOWN)) {
                bar_find(app, evt->key == KEY_UP);
                return true;
            }
            LineEdit* target = line_edit_focused(rp) ? rp : in;
            widget_handle_event((Widget*)target, evt);
            return true; // con il focus nella barra, i tasti non arrivano all'editor
        }
        case EVT_CHAR:
            if (!focused) return false;
            widget_handle_event((Widget*)(line_edit_focused(rp) ? rp : in), evt);
            return true;
        default:
            return false;
    }
}

void draw_bar_button(AppWindow* app, Rect r, const char* text, bool active) {
    PlatformWindow* win = app->win;
    bool hover = rect_has(r, app->mouse_x, app->mouse_y);
    Color bg = active ? TH_ACCENT_SOFT : hover ? TH_ELEVATED_HOVER : (text && strlen(text) > 2) ? TH_ELEVATED
                                                                         : (Color){0, 0, 0, 0};
    if (bg.a) ui_round_box(win, r, bg, active ? TH_ACCENT : bg, 4);
    if (text) {
        int tw = platform_measure_text_ex(win, text, -1, TH_FONT_SMALL + 1, FONT_UI_BOLD);
        platform_draw_text_ex(win, text, -1, (Point){r.x + (r.w - tw) / 2, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI_BOLD)},
                              active ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI_BOLD);
    }
}

static void draw_bar(AppWindow* app) {
    if (!bar_visible(app)) return;
    PlatformWindow* win = app->win;
    Rect r = app->bar_rect;
    Rect* b = app->bar_btn;

    // ombra + pannello
    platform_fill_rect_rounded(win, (Rect){r.x - 1, r.y + 2, r.w + 2, r.h + 2}, ui_alpha(TH_BG, 160), 8);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 7);

    if (app->bar_mode == BAR_FIND) {
        Rect t = b[BAR_BTN_TOGGLE_REPLACE];
        bool hv = rect_has(t, app->mouse_x, app->mouse_y);
        if (hv) platform_fill_rect_rounded(win, t, TH_ELEVATED_HOVER, 4);
        ui_icon_chevron(win, t.x + t.w / 2, t.y + BAR_ROW_H / 2 - 2, 10,
                        app->bar_replace ? CHEVRON_DOWN : CHEVRON_RIGHT, TH_TEXT_MUTED);

        draw_bar_button(app, b[BAR_BTN_CASE], "Aa", app->find_case);
        draw_bar_button(app, b[BAR_BTN_WORD], "W", app->find_word);

        // contatore risultati
        char info[64] = "";
        if (app->bar_input->text[0]) {
            int cur = 0, n = textbox_search_count(app->editor, &cur);
            if (n == 0)      snprintf(info, sizeof(info), "No results");
            else if (cur)    snprintf(info, sizeof(info), "%d of %d", cur, n);
            else             snprintf(info, sizeof(info), "%d found", n);
        }
        int ix = b[BAR_BTN_WORD].x + BAR_BTN_W + 8;
        Rect ir = {ix, b[BAR_BTN_WORD].y, b[BAR_BTN_PREV].x - ix - 4, b[BAR_BTN_WORD].h};
        if (info[0])
            ui_text_clipped(win, info, ir.x, ui_text_y(win, ir, TH_FONT_SMALL + 1, FONT_UI), ir.w,
                            app->bar_input->error ? TH_ERROR : TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);

        for (int k = 0; k < 2; k++) {
            Rect br = b[k ? BAR_BTN_NEXT : BAR_BTN_PREV];
            draw_bar_button(app, br, NULL, false);
            ui_icon_chevron(win, br.x + br.w / 2, br.y + br.h / 2, 10, k ? CHEVRON_DOWN : CHEVRON_UP, TH_TEXT_MUTED);
        }
        if (app->bar_replace) {
            draw_bar_button(app, b[BAR_BTN_REPLACE], "Replace", false);
            draw_bar_button(app, b[BAR_BTN_REPLACE_ALL], "All", false);
            widget_draw((Widget*)app->bar_replace_input, win);
        }
    } else {
        const char* lbl = bar_label(app);
        if (lbl) {
            Rect lr = {r.x + 12, r.y + 6, app->bar_label_w, BAR_ROW_H};
            platform_draw_text_ex(win, lbl, -1, (Point){lr.x, ui_text_y(win, lr, TH_FONT_UI, FONT_UI_BOLD)},
                                  TH_TEXT_MUTED, TH_FONT_UI, FONT_UI_BOLD);
        }
        Rect ib = app->bar_input->base.bounds;
        const char* hint = app->bar_input->error ? "Invalid" : "Enter to confirm";
        Rect hr = {ib.x + ib.w + 8, ib.y, b[BAR_BTN_CLOSE].x - (ib.x + ib.w + 8) - 4, ib.h};
        ui_text_clipped(win, hint, hr.x, ui_text_y(win, hr, TH_FONT_SMALL + 1, FONT_UI), hr.w,
                        app->bar_input->error ? TH_ERROR : TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
    }

    widget_draw((Widget*)app->bar_input, win);
    Rect c = b[BAR_BTN_CLOSE];
    draw_bar_button(app, c, NULL, false);
    ui_icon_cross(win, c.x + c.w / 2, c.y + c.h / 2, 9, TH_TEXT_MUTED);
}

// ── temi ─────────────────────────────────────────────────────────

#define THEME_ROW_H 34

// ricarica i colori dei widget che li memorizzano (gli altri leggono il tema a ogni frame)
static int theme_pill_w(AppWindow* app);

static void refresh_widget_colors(AppWindow* app) {
    Button* btns[] = { app->btn_run, app->btn_run_current, app->btn_commit, app->btn_rollback,
                       app->btn_format, app->btn_refresh, app->btn_history };
    for (size_t i = 0; i < sizeof(btns) / sizeof(btns[0]); i++) button_set_style(btns[i], btns[i]->style);
    button_set_icon(app->btn_run_current, BUTTON_ICON_PLAY, TH_ACCENT_TEXT);
    button_set_icon(app->btn_commit, BUTTON_ICON_CHECK, TH_SUCCESS);
    button_set_icon(app->btn_rollback, BUTTON_ICON_UNDO, TH_WARNING);
    table_view_apply_theme(app->results);
    tree_view_apply_theme(app->tree);
    Scrollbar* sbs[] = { app->tree_scroll, app->editor_scroll, app->results_scroll_v, app->results_scroll_h };
    for (size_t i = 0; i < sizeof(sbs) / sizeof(sbs[0]); i++) scrollbar_apply_theme(sbs[i]);
    Color c = TH_TEXT_MUTED;
    if (app->status_kind == STATUS_OK)    c = TH_TEXT;
    if (app->status_kind == STATUS_ERROR) c = TH_ERROR;
    label_set_color(app->lbl_status, c);
    label_set_color(app->lbl_db_name, TH_TEXT);
    style_run_button(app);
}

static void settings_store(AppWindow* app);

static void set_theme(AppWindow* app, int index, bool announce) {
    if (!theme_get(index)) return;
    theme_apply(index);
    g_settings.theme = index;
    settings_store(app);
    refresh_widget_colors(app);
    if (announce) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Theme: %s", theme_get(index)->name);
        set_status(app, STATUS_INFO, msg, "Ctrl+Shift+T next theme");
    }
}

// campione del tema: sfondo + accento
static void draw_theme_swatch(PlatformWindow* win, const Theme* t, int cx, int cy, int r) {
    ui_circle(win, cx, cy, r + 1, t->border_strong);
    ui_circle(win, cx, cy, r, t->surface_2);
    ui_circle(win, cx + r / 3, cy, r * 2 / 3, t->accent);
}

static void draw_theme_menu(AppWindow* app) {
    if (!app->theme_menu_open) return;
    PlatformWindow* win = app->win;
    int n = theme_count();
    int w = 230, h = n * THEME_ROW_H + 8;
    Rect b = app->theme_btn;
    Rect r = {SV_MAX(8, b.x + b.w - w), b.y + b.h + 6, w, h};
    app->theme_menu = r;
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 3, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 170), 10);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 8);
    for (int i = 0; i < n; i++) {
        const Theme* t = theme_get(i);
        Rect row = {r.x + 4, r.y + 4 + i * THEME_ROW_H, r.w - 8, THEME_ROW_H};
        if (i == app->theme_hover) platform_fill_rect_rounded(win, row, TH_ELEVATED_HOVER, 6);
        draw_theme_swatch(win, t, row.x + 18, row.y + row.h / 2, 8);
        bool cur = i == theme_current();
        platform_draw_text_ex(win, t->name, -1, (Point){row.x + 36, ui_text_y(win, row, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI)},
                              TH_TEXT, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI);
        const char* kind = t->light ? "light" : "dark";
        int kw = platform_measure_text_ex(win, kind, -1, TH_FONT_SMALL, FONT_UI);
        platform_draw_text_ex(win, kind, -1, (Point){row.x + row.w - 34 - kw, ui_text_y(win, row, TH_FONT_SMALL, FONT_UI)},
                              TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
        if (cur) ui_icon_check(win, row.x + row.w - 16, row.y + row.h / 2, 12, TH_ACCENT);
    }
}

// pillola nella toolbar; x_right = bordo destro disponibile. Ritorna la x sinistra.
static int draw_theme_button(AppWindow* app, int x_right) {
    PlatformWindow* win = app->win;
    const Theme* t = theme_get(theme_current());
    int pw = theme_pill_w(app);
    Rect b = {x_right - pw, MENUBAR_H + TOOLBAR_H / 2 - 15, pw, 30};
    app->theme_btn = b;
    bool hover = rect_has(b, app->mouse_x, app->mouse_y) || app->theme_menu_open;
    ui_round_box(win, b, hover ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER_STRONG, 15);
    draw_theme_swatch(win, t, b.x + 17, b.y + 15, 7);
    if (app->compact < 2)
        platform_draw_text_ex(win, t->name, -1, (Point){b.x + 32, ui_text_y(win, b, TH_FONT_UI, FONT_UI)}, TH_TEXT, TH_FONT_UI, FONT_UI);
    ui_icon_chevron(win, b.x + b.w - 15, b.y + 15, 9, app->theme_menu_open ? CHEVRON_UP : CHEVRON_DOWN, TH_TEXT_MUTED);
    return b.x;
}

// ritorna true se l'evento è stato consumato dal selettore temi
static bool theme_handle_event(AppWindow* app, sEvent* evt) {
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT && rect_has(app->theme_btn, evt->mouse_x, evt->mouse_y)) {
        app->theme_menu_open = !app->theme_menu_open;
        app->theme_hover = theme_current();
        return true;
    }
    if (!app->theme_menu_open) return false;
    Rect r = app->theme_menu;
    int row = (evt->mouse_y - r.y - 4) / THEME_ROW_H;
    bool in = rect_has(r, evt->mouse_x, evt->mouse_y) && row >= 0 && row < theme_count();
    switch (evt->type) {
        case EVT_MOUSE_MOVE:
            if (in) app->theme_hover = row;
            return in;
        case EVT_MOUSE_DOWN:
            if (in) set_theme(app, row, true);
            app->theme_menu_open = false;
            return true;   // il click fuori chiude il menu senza agire sotto
        case EVT_MOUSE_WHEEL:
            return true;
        case EVT_KEY_DOWN:
            switch (evt->key) {
                case KEY_UP:     app->theme_hover = (app->theme_hover + theme_count() - 1) % theme_count(); return true;
                case KEY_DOWN:   app->theme_hover = (app->theme_hover + 1) % theme_count(); return true;
                case KEY_ENTER:  set_theme(app, app->theme_hover, true); app->theme_menu_open = false; return true;
                case KEY_ESCAPE: app->theme_menu_open = false; return true;
                default: return false;
            }
        case EVT_CHAR:
            return true;
        default:
            return false;
    }
}

// ── menu contestuale ─────────────────────────────────────────────

typedef enum {
    CTX_SEP = 0,
    // griglia
    CTX_VIEW, CTX_COPY_VALUE, CTX_COPY_LITERAL, CTX_INSERT_VALUE, CTX_COPY_ROW, CTX_COPY_COLUMN, CTX_COPY_COL_NAME,
    CTX_SORT_ASC, CTX_SORT_DESC, CTX_SORT_CLEAR, CTX_FIT_COL, CTX_COPY_ALL, CTX_EXPORT,
    CTX_FILTER_VALUE, CTX_FILTER_ROWS, CTX_FILTER_CLEAR,
    CTX_EDIT_CELL, CTX_SET_NULL, CTX_ADD_ROW, CTX_SAVE_ROW, CTX_DISCARD_ROW, CTX_DELETE_ROW,
    CTX_FK_PARENT, CTX_FK_CHILDREN, CTX_SAVE_QUERY, CTX_SAVED_LIST, CTX_TBL_CHECK, CTX_TBL_ANALYZE, CTX_TBL_OPTIMIZE,
    // editor
    CTX_CUT, CTX_COPY, CTX_PASTE, CTX_SELECT_ALL, CTX_RUN, CTX_RUN_STMT, CTX_FORMAT, CTX_COMMENT,
    // File
    CTX_NEW, CTX_OPEN, CTX_SAVE, CTX_SAVE_AS, CTX_SERVER, CTX_QUIT,
    // Edit
    CTX_UNDO, CTX_REDO, CTX_FIND, CTX_REPLACE, CTX_GOTO, CTX_DUP_LINE, CTX_DEL_LINE, CTX_UPPER, CTX_LOWER,
    // View
    CTX_TOGGLE_SIDEBAR, CTX_TOGGLE_FOOTER, CTX_TOGGLE_LINENUMS, CTX_TOGGLE_ROWNUMS,
    CTX_ZOOM_IN, CTX_ZOOM_OUT, CTX_ZOOM_RESET, CTX_NEXT_THEME, CTX_REFRESH_TREE, CTX_HISTORY,
    // Query
    CTX_STOP, CTX_EXPLAIN, CTX_BEGIN, CTX_COMMIT, CTX_ROLLBACK,
    CTX_SNIP_SELECT, CTX_SNIP_JOIN, CTX_SNIP_GROUP, CTX_SNIP_INSERT, CTX_SNIP_UPDATE, CTX_SNIP_DELETE, CTX_SNIP_CREATE,
    // Import / Export
    CTX_IMPORT_CSV, CTX_RUN_FILE,
    CTX_EXPORT_CSV, CTX_EXPORT_TSV, CTX_EXPORT_JSON, CTX_EXPORT_MD, CTX_EXPORT_HTML, CTX_EXPORT_SQL, CTX_EXPORT_XLSX, CTX_EXPORT_PDF,
    CTX_COPY_JSON, CTX_COPY_MD, CTX_COPY_SQL, CTX_DUMP_DB, CTX_BACKUP, CTX_RESTORE,
    // struttura ed explorer
    CTX_NEW_TABLE, CTX_EDIT_STRUCTURE, CTX_TREE_BROWSE, CTX_TREE_USE_DB, CTX_TREE_COPY_NAME, CTX_TREE_SELECT_SQL,
    CTX_TREE_DDL, CTX_TREE_DESIGNER, CTX_PAGE_SQL, CTX_PAGE_DESIGNER,
    CTX_SEARCH_DB, CTX_DB_OVERVIEW, CTX_TRUNCATE_TABLE, CTX_DROP_TABLE, CTX_DROP_DB, CTX_USERS,
    // Settings / Help
    CTX_SETTINGS, CTX_SETTINGS_RESET, CTX_SHORTCUTS, CTX_SQL_REFERENCE, CTX_DOCS, CTX_ABOUT,
    CTX_ACTION_COUNT
} CtxAction;

typedef struct { const char* label; const char* keys; } CtxInfo;

static const CtxInfo CTX_INFO[CTX_ACTION_COUNT] = {
    [CTX_VIEW]          = { "View value",                "Enter" },
    [CTX_COPY_VALUE]    = { "Copy value",                "Ctrl+C" },
    [CTX_COPY_LITERAL]  = { "Copy as SQL literal",       NULL },
    [CTX_INSERT_VALUE]  = { "Insert value into editor",  NULL },
    [CTX_COPY_ROW]      = { "Copy row",                  NULL },
    [CTX_COPY_COLUMN]   = { "Copy column values",        NULL },
    [CTX_COPY_COL_NAME] = { "Copy column name",          NULL },
    [CTX_SORT_ASC]      = { "Sort ascending",            NULL },
    [CTX_SORT_DESC]     = { "Sort descending",           NULL },
    [CTX_SORT_CLEAR]    = { "Original order",            NULL },
    [CTX_FIT_COL]       = { "Fit column width",          NULL },
    [CTX_COPY_ALL]      = { "Copy results as TSV",       "Ctrl+Shift+C" },
    [CTX_EXPORT]        = { "Export\xe2\x80\xa6",        "Ctrl+E" },
    [CTX_FILTER_VALUE]  = { "Show only this value",      NULL },
    [CTX_FILTER_ROWS]   = { "Filter rows\xe2\x80\xa6",   "Ctrl+F" },
    [CTX_FILTER_CLEAR]  = { "Clear filter",              NULL },
    [CTX_CUT]           = { "Cut",                       "Ctrl+X" },
    [CTX_COPY]          = { "Copy",                      "Ctrl+C" },
    [CTX_PASTE]         = { "Paste",                     "Ctrl+V" },
    [CTX_SELECT_ALL]    = { "Select all",                "Ctrl+A" },
    [CTX_RUN]           = { "Run script",                "F5" },
    [CTX_RUN_STMT]      = { "Run statement",             "Ctrl+Enter" },
    [CTX_FORMAT]        = { "Format SQL",                "Ctrl+Shift+F" },
    [CTX_COMMENT]       = { "Toggle comment",            "Ctrl+/" },
    [CTX_NEW]           = { "New script",                "Ctrl+N" },
    [CTX_OPEN]          = { "Open SQL file\xe2\x80\xa6", "Ctrl+O" },
    [CTX_SAVE]          = { "Save",                      "Ctrl+S" },
    [CTX_SAVE_AS]       = { "Save as\xe2\x80\xa6",       "Ctrl+Shift+S" },
    [CTX_SERVER]        = { "Server: web, PHP, MySQL\xe2\x80\xa6", NULL },
    [CTX_QUIT]          = { "Exit",                      NULL },
    [CTX_UNDO]          = { "Undo",                      "Ctrl+Z" },
    [CTX_REDO]          = { "Redo",                      "Ctrl+Y" },
    [CTX_FIND]          = { "Find\xe2\x80\xa6",          "Ctrl+F" },
    [CTX_REPLACE]       = { "Replace\xe2\x80\xa6",       "Ctrl+H" },
    [CTX_GOTO]          = { "Go to line\xe2\x80\xa6",    "Ctrl+G" },
    [CTX_DUP_LINE]      = { "Duplicate line",            "Ctrl+D" },
    [CTX_DEL_LINE]      = { "Delete line",               "Ctrl+Shift+K" },
    [CTX_UPPER]         = { "UPPERCASE",                 "Ctrl+Shift+U" },
    [CTX_LOWER]         = { "lowercase",                 "Ctrl+U" },
    [CTX_TOGGLE_SIDEBAR]  = { "Explorer sidebar",        "Ctrl+B" },
    [CTX_TOGGLE_FOOTER]   = { "Status bar",              NULL },
    [CTX_TOGGLE_LINENUMS] = { "Line numbers",            NULL },
    [CTX_TOGGLE_ROWNUMS]  = { "Row numbers in results",  NULL },
    [CTX_ZOOM_IN]       = { "Zoom in",                   "Ctrl+=" },
    [CTX_ZOOM_OUT]      = { "Zoom out",                  "Ctrl+-" },
    [CTX_ZOOM_RESET]    = { "Reset zoom",                "Ctrl+0" },
    [CTX_NEXT_THEME]    = { "Next color theme",          "Ctrl+Shift+T" },
    [CTX_REFRESH_TREE]  = { "Refresh explorer",          NULL },
    [CTX_HISTORY]       = { "Query history",             "Ctrl+Shift+H" },
    [CTX_STOP]          = { "Stop",                      "Esc" },
    [CTX_EXPLAIN]       = { "Explain statement",         "Ctrl+Shift+E" },
    [CTX_BEGIN]         = { "Begin transaction",         NULL },
    [CTX_COMMIT]        = { "Commit",                    NULL },
    [CTX_ROLLBACK]      = { "Rollback",                  NULL },
    [CTX_SNIP_SELECT]   = { "Insert SELECT template",    NULL },
    [CTX_SNIP_JOIN]     = { "Insert JOIN template",      NULL },
    [CTX_SNIP_GROUP]    = { "Insert GROUP BY template",  NULL },
    [CTX_SNIP_INSERT]   = { "Insert INSERT template",    NULL },
    [CTX_SNIP_UPDATE]   = { "Insert UPDATE template",    NULL },
    [CTX_SNIP_DELETE]   = { "Insert DELETE template",    NULL },
    [CTX_SNIP_CREATE]   = { "Insert CREATE TABLE template", NULL },
    [CTX_IMPORT_CSV]    = { "Import CSV into a table\xe2\x80\xa6", NULL },
    [CTX_RUN_FILE]      = { "Run SQL file / MySQL dump\xe2\x80\xa6", NULL },
    [CTX_EXPORT_CSV]    = { "Results as CSV\xe2\x80\xa6", NULL },
    [CTX_EXPORT_TSV]    = { "Results as TSV\xe2\x80\xa6", NULL },
    [CTX_EXPORT_JSON]   = { "Results as JSON\xe2\x80\xa6", NULL },
    [CTX_EXPORT_MD]     = { "Results as Markdown\xe2\x80\xa6", NULL },
    [CTX_EXPORT_HTML]   = { "Results as HTML\xe2\x80\xa6", NULL },
    [CTX_EXPORT_SQL]    = { "Results as SQL INSERTs\xe2\x80\xa6", NULL },
    [CTX_EXPORT_XLSX]   = { "Results as Excel (.xlsx)\xe2\x80\xa6", NULL },
    [CTX_EXPORT_PDF]    = { "Results as PDF\xe2\x80\xa6", NULL },
    [CTX_COPY_JSON]     = { "Copy results as JSON",      NULL },
    [CTX_COPY_MD]       = { "Copy results as Markdown",  NULL },
    [CTX_COPY_SQL]      = { "Copy results as SQL INSERTs", NULL },
    [CTX_EDIT_CELL]     = { "Edit cell",                 "F2" },
    [CTX_FK_PARENT]     = { "Open referenced row",       "Ctrl+Click" },
    [CTX_SAVE_QUERY]    = { "Save query\xe2\x80\xa6",       NULL },
    [CTX_TBL_CHECK]     = { "Check table",               NULL },
    [CTX_TBL_ANALYZE]   = { "Analyze table",             NULL },
    [CTX_TBL_OPTIMIZE]  = { "Optimize table",            NULL },
    [CTX_SAVED_LIST]    = { "Saved queries",             NULL },
    [CTX_FK_CHILDREN]   = { "Show rows that reference this", NULL },
    [CTX_SET_NULL]      = { "Set to NULL",               NULL },
    [CTX_ADD_ROW]       = { "Add row",                   NULL },
    [CTX_SAVE_ROW]      = { "Save new row",              "Ctrl+Enter" },
    [CTX_DISCARD_ROW]   = { "Discard new row",           "Esc" },
    [CTX_DELETE_ROW]    = { "Delete row",                "Del" },
    [CTX_DUMP_DB]       = { "Database dump (.sql)\xe2\x80\xa6", NULL },
    [CTX_BACKUP]        = { "Backup all data\xe2\x80\xa6", NULL },
    [CTX_RESTORE]       = { "Restore backup\xe2\x80\xa6", NULL },
    [CTX_NEW_TABLE]     = { "New table\xe2\x80\xa6",     NULL },
    [CTX_EDIT_STRUCTURE] = { "Edit table structure\xe2\x80\xa6", NULL },
    [CTX_TREE_BROWSE]   = { "Browse data",               "Double click" },
    [CTX_TREE_USE_DB]   = { "Use this database",         "Double click" },
    [CTX_TREE_COPY_NAME] = { "Copy name",                NULL },
    [CTX_TREE_SELECT_SQL] = { "Insert SELECT into editor", NULL },
    [CTX_TREE_DDL]      = { "Insert CREATE TABLE into editor", NULL },
    [CTX_TREE_DESIGNER] = { "Show in the designer",      NULL },
    [CTX_SEARCH_DB]     = { "Search in database\xe2\x80\xa6", "Ctrl+Shift+G" },
    [CTX_DB_OVERVIEW]   = { "Database overview",         NULL },
    [CTX_TRUNCATE_TABLE] = { "Empty table\xe2\x80\xa6",   NULL },
    [CTX_DROP_TABLE]    = { "Drop table\xe2\x80\xa6",     NULL },
    [CTX_DROP_DB]       = { "Drop database\xe2\x80\xa6",  NULL },
    [CTX_USERS]         = { "Users & permissions\xe2\x80\xa6", NULL },
    [CTX_PAGE_SQL]      = { "SQL editor",                "Ctrl+Shift+D" },
    [CTX_PAGE_DESIGNER] = { "Schema designer (ER / UML)", "Ctrl+Shift+D" },
    [CTX_SETTINGS]      = { "Settings\xe2\x80\xa6",      "Ctrl+," },
    [CTX_SETTINGS_RESET] = { "Reset all settings",       NULL },
    [CTX_SHORTCUTS]     = { "Keyboard shortcuts",        "F1" },
    [CTX_SQL_REFERENCE] = { "Supported SQL",             NULL },
    [CTX_DOCS]          = { "Online documentation",      NULL },
    [CTX_ABOUT]         = { "About SegVault",            NULL },
};

#define CTX_ROW_H 28
#define CTX_SEP_H 9
#define CTX_W     272
#define CTX_MENU_W 300

enum { CTXK_NONE = 0, CTXK_GRID, CTXK_EDITOR, CTXK_MENU, CTXK_TREE };

// ── barra dei menu ───────────────────────────────────────────────

static const int M_FILE[] = { CTX_NEW, CTX_OPEN, CTX_SAVE, CTX_SAVE_AS, CTX_SEP, CTX_RUN_FILE, CTX_SEP, CTX_BACKUP, CTX_RESTORE, CTX_SEP,
                              CTX_SERVER, CTX_SEP, CTX_QUIT };
static const int M_EDIT[] = { CTX_UNDO, CTX_REDO, CTX_SEP, CTX_CUT, CTX_COPY, CTX_PASTE, CTX_SELECT_ALL, CTX_SEP,
                              CTX_FIND, CTX_REPLACE, CTX_GOTO, CTX_SEP, CTX_DUP_LINE, CTX_DEL_LINE, CTX_COMMENT,
                              CTX_UPPER, CTX_LOWER, CTX_SEP, CTX_FORMAT };
static const int M_VIEW[] = { CTX_PAGE_SQL, CTX_PAGE_DESIGNER, CTX_SEP, CTX_TOGGLE_SIDEBAR, CTX_TOGGLE_FOOTER, CTX_TOGGLE_LINENUMS, CTX_TOGGLE_ROWNUMS, CTX_SEP,
                              CTX_ZOOM_IN, CTX_ZOOM_OUT, CTX_ZOOM_RESET, CTX_SEP, CTX_NEXT_THEME, CTX_SEP,
                              CTX_HISTORY, CTX_REFRESH_TREE };
static const int M_QUERY[] = { CTX_RUN, CTX_RUN_STMT, CTX_EXPLAIN, CTX_STOP, CTX_SEP, CTX_BEGIN, CTX_COMMIT, CTX_ROLLBACK,
                               CTX_SEP, CTX_SNIP_SELECT, CTX_SNIP_JOIN, CTX_SNIP_GROUP, CTX_SNIP_INSERT, CTX_SNIP_UPDATE,
                               CTX_SNIP_DELETE, CTX_SNIP_CREATE, CTX_SEP, CTX_NEW_TABLE, CTX_EDIT_STRUCTURE, CTX_SEP,
                               CTX_SEARCH_DB, CTX_DB_OVERVIEW, CTX_SEP, CTX_SAVE_QUERY, CTX_SAVED_LIST };
static const int M_IMPORT[] = { CTX_IMPORT_CSV, CTX_SEP, CTX_OPEN, CTX_RUN_FILE };
static const int M_EXPORT[] = { CTX_EXPORT_XLSX, CTX_EXPORT_PDF, CTX_EXPORT_CSV, CTX_EXPORT_TSV, CTX_EXPORT_JSON, CTX_EXPORT_MD,
                                CTX_EXPORT_HTML, CTX_EXPORT_SQL, CTX_SEP, CTX_COPY_ALL, CTX_COPY_JSON, CTX_COPY_MD, CTX_COPY_SQL, CTX_SEP,
                                CTX_DUMP_DB };
static const int M_SETTINGS[] = { CTX_SETTINGS, CTX_USERS, CTX_SEP, CTX_NEXT_THEME, CTX_TOGGLE_SIDEBAR, CTX_TOGGLE_FOOTER,
                                  CTX_TOGGLE_LINENUMS, CTX_TOGGLE_ROWNUMS, CTX_SEP, CTX_SETTINGS_RESET };
static const int M_HELP[] = { CTX_SHORTCUTS, CTX_SQL_REFERENCE, CTX_DOCS, CTX_SEP, CTX_ABOUT };

typedef struct { const char* title; const int* items; int n; char key; } MenuDef;
#define MENU(t, a, k) { t, a, (int)(sizeof(a) / sizeof(a[0])), k }
static const MenuDef MENUS[] = {
    MENU("File", M_FILE, 'f'), MENU("Edit", M_EDIT, 'e'), MENU("View", M_VIEW, 'v'), MENU("Query", M_QUERY, 'q'),
    MENU("Import", M_IMPORT, 'i'), MENU("Export", M_EXPORT, 'x'), MENU("Settings", M_SETTINGS, 's'),
    MENU("Help", M_HELP, 'h'),
};
#define MENU_COUNT ((int)(sizeof(MENUS) / sizeof(MENUS[0])))

// ── bersaglio del designer di tabelle ────────────────────────────

// nodo tabella / vista selezionato nell'explorer (una colonna vale come la sua tabella), NULL se nessuno
static TreeNode* tree_sel_table(AppWindow* app) {
    TreeNode* n = app->tree ? app->tree->selected : NULL;
    if (n && n->type == TREE_NODE_COLUMN) n = n->parent;
    return n && (n->type == TREE_NODE_TABLE || n->type == TREE_NODE_VIEW) ? n : NULL;
}

// database per "New table": quello selezionato nell'explorer, altrimenti quello in uso
static bool design_db(AppWindow* app, char* db, size_t n) {
    TreeNode* sel = app->tree ? app->tree->selected : NULL;
    const char* d = sel ? find_db_name(sel) : NULL;
    if (!d) d = db_current_database();
    if (!d || !d[0]) return false;
    snprintf(db, n, "%.63s", d);
    return true;
}

// tabella per "Edit structure": quella selezionata nell'explorer, altrimenti quella del risultato modificabile
static bool design_table(AppWindow* app, char* db, size_t dn, char* table, size_t tn) {
    TreeNode* t = tree_sel_table(app);
    if (t) {
        if (t->type != TREE_NODE_TABLE) return false;
        const char* d = find_db_name(t);
        if (!d) return false;
        snprintf(db, dn, "%.63s", d);
        snprintf(table, tn, "%.63s", t->label);
        return true;
    }
    if (!app->showing_history && app->last_result && app->gedit.r == app->last_result && app->gedit.row_table >= 0) {
        snprintf(db, dn, "%.63s", app->gedit.db);
        snprintf(table, tn, "%.63s", app->gedit.t[app->gedit.row_table].name);
        return db[0] != '\0';
    }
    return false;
}

// ── stato delle voci ─────────────────────────────────────────────

static bool ctx_enabled(AppWindow* app, int a) {
    TableView* tv = app->results;
    bool idle = app->job == NULL;
    switch (a) {
        case CTX_SEP: return false;
        case CTX_VIEW: case CTX_COPY_VALUE: case CTX_COPY_LITERAL: case CTX_INSERT_VALUE:
            return grid_cell(app) != NULL;
        case CTX_COPY_ROW: return grid_has_row(app);
        case CTX_COPY_COLUMN: case CTX_COPY_COL_NAME: case CTX_FIT_COL: return grid_has_col(app);
        case CTX_SORT_ASC:  return grid_has_col(app) && !(tv->sort_col == tv->selected_col && tv->sort_asc);
        case CTX_SORT_DESC: return grid_has_col(app) && !(tv->sort_col == tv->selected_col && !tv->sort_asc);
        case CTX_SORT_CLEAR: return grid_ready(app) && tv->sort_col >= 0;
        case CTX_COPY_ALL: case CTX_EXPORT: case CTX_FILTER_ROWS:
        case CTX_EXPORT_CSV: case CTX_EXPORT_TSV: case CTX_EXPORT_JSON: case CTX_EXPORT_MD: case CTX_EXPORT_HTML:
        case CTX_EXPORT_SQL: case CTX_EXPORT_XLSX: case CTX_EXPORT_PDF: case CTX_COPY_JSON: case CTX_COPY_MD: case CTX_COPY_SQL:
            return grid_ready(app);
        case CTX_FILTER_VALUE: return grid_cell(app) != NULL;
        case CTX_FK_PARENT: case CTX_FK_CHILDREN: return idle && fk_follow(app, a == CTX_FK_PARENT, false);
        case CTX_FILTER_CLEAR: return table_view_filtered(tv);
        case CTX_CUT: case CTX_COPY: return textbox_has_selection(app->editor);
        case CTX_UNDO: return app->editor->undo_count > 0;
        case CTX_REDO: return app->editor->redo_count > 0;
        case CTX_RUN: case CTX_RUN_STMT: case CTX_EXPLAIN: case CTX_RUN_FILE: case CTX_IMPORT_CSV: return idle;
        case CTX_STOP: return !idle;
        case CTX_EDIT_CELL: case CTX_SET_NULL:
            return idle && !app->showing_history && grid_cell(app) != NULL && grid_edit_cell_ok(&app->gedit, tv->selected_col);
        case CTX_ADD_ROW: return idle && !app->showing_history && grid_ready(app) && app->draft_src < 0 && grid_edit_rows_ok(&app->gedit);
        case CTX_SAVE_ROW: case CTX_DISCARD_ROW: return idle && app->draft_src >= 0;
        case CTX_DELETE_ROW: return idle && !app->showing_history && grid_has_row(app) && grid_edit_rows_ok(&app->gedit);
        case CTX_SERVER: return idle && !app->in_transaction;
        case CTX_NEW_TABLE: { char d[64]; return idle && design_db(app, d, sizeof(d)); }
        case CTX_EDIT_STRUCTURE: { char d[64], t[64]; return idle && design_table(app, d, sizeof(d), t, sizeof(t)); }
        case CTX_TREE_BROWSE: case CTX_TREE_USE_DB: case CTX_TREE_DDL: case CTX_TREE_DESIGNER: return idle;
        case CTX_TRUNCATE_TABLE: case CTX_DROP_TABLE: case CTX_DROP_DB: return idle && !app->in_transaction;
        case CTX_TBL_CHECK: case CTX_TBL_ANALYZE: return idle;
        case CTX_TBL_OPTIMIZE: return idle && !app->in_transaction;
        case CTX_BACKUP: case CTX_RESTORE: return idle && !app->in_transaction;
        case CTX_USERS: return idle;
        case CTX_SEARCH_DB: case CTX_DB_OVERVIEW: { char d[64]; return idle && design_db(app, d, sizeof(d)); }
        case CTX_BEGIN: return idle && !app->in_transaction;
        case CTX_COMMIT: case CTX_ROLLBACK: return idle;
        case CTX_DUMP_DB: {   // il motore si interroga solo se libero (il thread di lavoro lo tiene occupato)
            if (!idle) return false;
            const char* db = db_current_database();
            return db && db[0];
        }
        default: return true;
    }
}

// voci con una spunta (interruttori): -1 = nessuna spunta
static int ctx_checked(AppWindow* app, int a) {
    switch (a) {
        case CTX_TOGGLE_SIDEBAR:  return g_settings.show_sidebar;
        case CTX_TOGGLE_FOOTER:   return g_settings.show_footer;
        case CTX_TOGGLE_LINENUMS: return g_settings.line_numbers;
        case CTX_TOGGLE_ROWNUMS:  return g_settings.row_numbers;
        case CTX_HISTORY:         return app->showing_history;
        case CTX_PAGE_SQL:        return app->page == PAGE_SQL;
        case CTX_PAGE_DESIGNER:   return app->page == PAGE_DESIGNER;
        default: return -1;
    }
}

static const char* ctx_label(AppWindow* app, int a) {
    if (a == CTX_RUN && textbox_has_selection(app->editor)) return "Run selection";
    if (a == CTX_EDIT_STRUCTURE && app->job == NULL) {     // il nome della tabella: si vede su cosa agisce
        static char lbl[120];
        char d[64], t[64];
        if (design_table(app, d, sizeof(d), t, sizeof(t))) { snprintf(lbl, sizeof(lbl), "Structure of %.60s\xe2\x80\xa6", t); return lbl; }
    }
    if (a == CTX_NEW_TABLE && app->job == NULL && app->ctx_kind != CTXK_TREE) {
        static char lbl[120];
        char d[64];
        if (design_db(app, d, sizeof(d))) { snprintf(lbl, sizeof(lbl), "New table in %.60s\xe2\x80\xa6", d); return lbl; }
    }
    return CTX_INFO[a].label;
}

static void ctx_open_items(AppWindow* app, int kind, const int* items, int n, int x, int y) {
    app->ctx_count = 0;
    int h = 8;
    for (int i = 0; i < n && app->ctx_count < (int)(sizeof(app->ctx_items) / sizeof(app->ctx_items[0])); i++) {
        app->ctx_items[app->ctx_count++] = items[i];
        h += items[i] == CTX_SEP ? CTX_SEP_H : CTX_ROW_H;
    }
    app->ctx_kind  = kind;
    app->ctx_hover = -1;
    app->ctx_x = x;
    app->ctx_y = y;
    int w = kind == CTXK_MENU ? CTX_MENU_W : CTX_W;
    int rx = x + w > app->win_w - 4 ? SV_MAX(4, (kind == CTXK_MENU ? app->win_w - 4 : x) - w) : x;
    int ry = y + h > app->win_h - 4 ? SV_MAX(4, app->win_h - 4 - h) : y;
    app->ctx_rect = (Rect){rx, ry, w, h};
}

static void ctx_open(AppWindow* app, int kind, int x, int y) {
    static const int GRID[] = {
        CTX_VIEW, CTX_EDIT_CELL, CTX_SET_NULL, CTX_SEP,
        CTX_FK_PARENT, CTX_FK_CHILDREN, CTX_SEP,
        CTX_ADD_ROW, CTX_SAVE_ROW, CTX_DISCARD_ROW, CTX_DELETE_ROW, CTX_SEP,
        CTX_COPY_VALUE, CTX_COPY_LITERAL, CTX_INSERT_VALUE, CTX_SEP,
        CTX_COPY_ROW, CTX_COPY_COLUMN, CTX_COPY_COL_NAME, CTX_SEP,
        CTX_FILTER_VALUE, CTX_FILTER_ROWS, CTX_FILTER_CLEAR, CTX_SEP,
        CTX_SORT_ASC, CTX_SORT_DESC, CTX_SORT_CLEAR, CTX_FIT_COL, CTX_SEP,
        CTX_COPY_ALL, CTX_EXPORT,
    };
    static const int EDITOR[] = {
        CTX_CUT, CTX_COPY, CTX_PASTE, CTX_SELECT_ALL, CTX_SEP,
        CTX_RUN, CTX_RUN_STMT, CTX_EXPLAIN, CTX_SEP, CTX_FORMAT, CTX_COMMENT,
    };
    static const int TREE_DB[] = { CTX_TREE_DESIGNER, CTX_TREE_USE_DB, CTX_DB_OVERVIEW, CTX_SEARCH_DB, CTX_NEW_TABLE, CTX_SEP,
                                   CTX_TREE_COPY_NAME, CTX_REFRESH_TREE, CTX_SEP, CTX_DROP_DB };
    static const int TREE_TABLE[] = {
        CTX_TREE_BROWSE, CTX_EDIT_STRUCTURE, CTX_TREE_DESIGNER, CTX_SEP,
        CTX_TREE_SELECT_SQL, CTX_TREE_DDL, CTX_TREE_COPY_NAME, CTX_SEP,
        CTX_NEW_TABLE, CTX_REFRESH_TREE, CTX_SEP,
        CTX_TBL_CHECK, CTX_TBL_ANALYZE, CTX_TBL_OPTIMIZE, CTX_SEP,
        CTX_TRUNCATE_TABLE, CTX_DROP_TABLE,
    };
    static const int TREE_VIEW[] = { CTX_TREE_BROWSE, CTX_SEP, CTX_TREE_SELECT_SQL, CTX_TREE_COPY_NAME, CTX_SEP, CTX_REFRESH_TREE };
    if (kind == CTXK_TREE) {
        TreeNode* t = tree_sel_table(app);
        if (!t)                                ctx_open_items(app, kind, TREE_DB, (int)(sizeof(TREE_DB) / sizeof(TREE_DB[0])), x, y);
        else if (t->type == TREE_NODE_TABLE)   ctx_open_items(app, kind, TREE_TABLE, (int)(sizeof(TREE_TABLE) / sizeof(TREE_TABLE[0])), x, y);
        else                                   ctx_open_items(app, kind, TREE_VIEW, (int)(sizeof(TREE_VIEW) / sizeof(TREE_VIEW[0])), x, y);
        return;
    }
    if (kind == CTXK_GRID) ctx_open_items(app, kind, GRID, (int)(sizeof(GRID) / sizeof(GRID[0])), x, y);
    else                   ctx_open_items(app, kind, EDITOR, (int)(sizeof(EDITOR) / sizeof(EDITOR[0])), x, y);
}

static void menu_open_at(AppWindow* app, int i) {
    if (i < 0 || i >= MENU_COUNT) return;
    app->menu_open = i;
    Rect t = app->menu_rects[i];
    ctx_open_items(app, CTXK_MENU, MENUS[i].items, MENUS[i].n, t.x, MENUBAR_H - 1);
}

static void menu_close(AppWindow* app) {
    app->menu_open = -1;
    if (app->ctx_kind == CTXK_MENU) app->ctx_kind = CTXK_NONE;
}

static Rect ctx_item_rect(AppWindow* app, int i) {
    int y = app->ctx_rect.y + 4;
    for (int k = 0; k < i; k++) y += app->ctx_items[k] == CTX_SEP ? CTX_SEP_H : CTX_ROW_H;
    int h = app->ctx_items[i] == CTX_SEP ? CTX_SEP_H : CTX_ROW_H;
    return (Rect){app->ctx_rect.x + 4, y, app->ctx_rect.w - 8, h};
}

static int ctx_item_at(AppWindow* app, int x, int y) {
    if (!rect_has(app->ctx_rect, x, y)) return -1;
    for (int i = 0; i < app->ctx_count; i++)
        if (rect_has(ctx_item_rect(app, i), x, y)) return i;
    return -1;
}

static void draw_ctx_menu(AppWindow* app) {
    if (!app->ctx_kind) return;
    PlatformWindow* win = app->win;
    Rect r = app->ctx_rect;
    bool menu = app->ctx_kind == CTXK_MENU;
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 3, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 170), 10);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 8);
    for (int i = 0; i < app->ctx_count; i++) {
        int a = app->ctx_items[i];
        Rect ir = ctx_item_rect(app, i);
        if (a == CTX_SEP) {
            platform_fill_rect(win, (Rect){ir.x + 6, ir.y + ir.h / 2, ir.w - 12, 1}, TH_BORDER);
            continue;
        }
        bool en = ctx_enabled(app, a);
        if (i == app->ctx_hover && en) platform_fill_rect_rounded(win, ir, TH_ELEVATED_HOVER, 6);
        Color tc = en ? TH_TEXT : TH_TEXT_FAINT;
        int lx = ir.x + (menu ? 30 : 12);
        int chk = ctx_checked(app, a);
        if (chk == 1) ui_icon_check(win, ir.x + 15, ir.y + ir.h / 2, 11, TH_ACCENT);
        const char* keys = CTX_INFO[a].keys;
        int kw = keys ? platform_measure_text_ex(win, keys, -1, TH_FONT_SMALL, FONT_UI) : 0;
        ui_text_clipped(win, ctx_label(app, a), lx, ui_text_y(win, ir, TH_FONT_UI, FONT_UI),
                        ir.x + ir.w - lx - 12 - kw - 12, tc, TH_FONT_UI, FONT_UI);
        if (keys)
            platform_draw_text_ex(win, keys, -1, (Point){ir.x + ir.w - 12 - kw, ui_text_y(win, ir, TH_FONT_SMALL, FONT_UI)},
                                  en ? TH_TEXT_DIM : TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    }
}

static void draw_menubar(AppWindow* app) {
    PlatformWindow* win = app->win;
    int W = app->win_w;
    if (app->ctx_kind != CTXK_MENU) app->menu_open = -1;
    platform_fill_rect(win, (Rect){0, 0, W, MENUBAR_H}, TH_SURFACE);
    platform_fill_rect(win, (Rect){0, MENUBAR_H - 1, W, 1}, TH_BORDER);
    int x = 8;
    for (int i = 0; i < MENU_COUNT; i++) {
        int tw = platform_measure_text_ex(win, MENUS[i].title, -1, TH_FONT_UI, FONT_UI);
        Rect t = {x, 3, tw + 20, MENUBAR_H - 6};
        app->menu_rects[i] = t;
        bool open = app->menu_open == i;
        bool hover = rect_has(t, app->mouse_x, app->mouse_y);
        if (open)       platform_fill_rect_rounded(win, t, TH_ACCENT_SOFT, 5);
        else if (hover) platform_fill_rect_rounded(win, t, TH_ELEVATED_HOVER, 5);
        platform_draw_text_ex(win, MENUS[i].title, -1, (Point){t.x + 10, ui_text_y(win, t, TH_FONT_UI, FONT_UI)},
                              open ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
        x += t.w + 2;
    }
    // a destra: file aperto e modifiche non salvate
    char name[300];
    snprintf(name, sizeof(name), "%.200s%s", app->file_path[0] ? base_name(app->file_path) : "untitled.sql",
             app->modified ? "  \xe2\x97\x8f" : "");
    int nw = platform_measure_text_ex(win, name, -1, TH_FONT_SMALL + 1, FONT_UI);
    int right = W - 16;
    if (right - nw > x + 20) {
        platform_draw_text_ex(win, name, -1, (Point){right - nw, ui_text_y(win, (Rect){0, 0, 0, MENUBAR_H}, TH_FONT_SMALL + 1, FONT_UI)},
                              TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
        right -= nw + 14;
    }
    // il server continua a girare mentre si lavora nell'editor: indicatore cliccabile
    app->server_pill = (Rect){0, 0, 0, 0};
    if (server_panel_running(app->server)) {
        char lbl[48];
        snprintf(lbl, sizeof(lbl), "Server :%d", g_settings.server_port);
        int lw = platform_measure_text_ex(win, lbl, -1, TH_FONT_SMALL + 1, FONT_UI_BOLD);
        Rect pill = { right - (lw + 30), 4, lw + 30, MENUBAR_H - 8 };
        if (pill.x > x + 20) {
            bool hov = rect_has(pill, app->mouse_x, app->mouse_y);
            ui_round_box(win, pill, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER, pill.h / 2);
            ui_circle(win, pill.x + 12, pill.y + pill.h / 2, 4, TH_SUCCESS);
            platform_draw_text_ex(win, lbl, -1, (Point){pill.x + 22, ui_text_y(win, pill, TH_FONT_SMALL + 1, FONT_UI_BOLD)},
                                  TH_TEXT, TH_FONT_SMALL + 1, FONT_UI_BOLD);
            app->server_pill = pill;
        }
    }
}

// ── azioni ───────────────────────────────────────────────────────

// invia all'editor una scorciatoia Ctrl(+Shift)+tasto (taglia, copia, annulla, ...)
static void editor_key(AppWindow* app, char ch, bool shift) {
    sEvent k;
    memset(&k, 0, sizeof(k));
    k.type      = EVT_KEY_DOWN;
    k.key       = KEY_LETTER;
    k.character = (uint32_t)ch;
    k.modifiers = SV_MOD_CTRL | (shift ? SV_MOD_SHIFT : 0);
    textbox_focus(app->editor, true);
    widget_handle_event((Widget*)app->editor, &k);
}

static void insert_snippet(AppWindow* app, const char* snippet) {
    TextBox* tb = app->editor;
    textbox_focus(tb, true);
    // su una riga non vuota il modello va su una riga nuova
    int ls = tb->line_starts[tb->cursor_line];
    bool empty = true;
    for (int i = ls; i < tb->text_len && tb->text[i] != '\n'; i++) if (tb->text[i] != ' ') { empty = false; break; }
    char buf[600];
    snprintf(buf, sizeof(buf), "%s%s\n", empty ? "" : "\n", snippet);
    if (!empty) {   // fine riga
        while (tb->cursor_pos < tb->text_len && tb->text[tb->cursor_pos] != '\n') tb->cursor_pos++;
        tb->sel_anchor = -1;
    }
    textbox_insert(tb, buf);
    set_status(app, STATUS_OK, "Template inserted: replace the placeholder names", "");
}

static ExportOptions export_options(const char* table) {
    ExportOptions o;
    o.delimiter    = settings_csv_delimiter();
    o.header       = g_settings.csv_header != 0;
    o.null_as_text = g_settings.csv_null == CSVNULL_TEXT;
    o.json_pretty  = g_settings.json_pretty != 0;
    o.table        = table;
    return o;
}

static void copy_results_as(AppWindow* app, ExportFormat f) {
    ExportOptions o = export_options(app->export_table[0] ? app->export_table : "my_table");
    char* t = export_result(app->results, f, &o);
    char what[64];
    snprintf(what, sizeof(what), "%d rows as %s", table_view_row_count(app->results), export_format_name(f));
    copy_and_report(app, t, what);
    free(t);
}

static void open_export_bar(AppWindow* app, ExportFormat f) {
    bar_open(app, BAR_EXPORT, false);
    char buf[1100];
    join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".", "result.");
    size_t n = strlen(buf);
    snprintf(buf + n, sizeof(buf) - n, "%s", export_format_ext(f));
    line_edit_set_text(app->bar_input, buf);
    file_pick_start(app);
}

// ── pagine: editor SQL / designer dello schema ──────────────────

static void set_page(AppWindow* app, int page) {
    if (app->page == page) return;
    app->page = page;
    app->ctx_kind = CTXK_NONE;
    app->menu_open = -1;
    app->tip_visible = false;
    if (page == PAGE_DESIGNER) {
        textbox_focus(app->editor, false);
        app->editor->popup_open = false;
        // il diagramma parte dal database in uso (lo stesso dell'albero e dell'indicatore in alto)
        const char* d = app->job ? NULL : db_current_database();
        if (d && d[0] && strcmp(d, schema_view_db(app->schema)) != 0) schema_view_show_db(app->schema, d, NULL);
        else if (!schema_view_db(app->schema)[0]) {
            TreeNode* sel = app->tree->selected;
            schema_view_show_db(app->schema, sel ? find_db_name(sel) : NULL, NULL);
        }
        schema_view_invalidate(app->schema);
    } else textbox_focus(app->editor, true);
    layout_widgets(app);
}

// esegue statement separati da ";\n" fino al primo errore; ritorna quanti sono riusciti
static int exec_statements(const char* sql, int* total, char* err, size_t errn) {
    char* copy = strdup(sql);
    int done = 0;
    *total = 1;
    err[0] = '\0';
    if (!copy) { snprintf(err, errn, "Out of memory"); return 0; }
    for (const char* p = copy; (p = strstr(p, ";\n")); p += 2) (*total)++;
    for (char* p = copy; p; ) {
        char* e = strstr(p, ";\n");
        if (e) *e = '\0';
        QueryResult* r = ui_exec(p);
        bool ok = r && r->success;
        if (!ok) snprintf(err, errn, "%.380s", r ? r->error : "no response");
        db_result_free(r);
        if (!ok) break;
        done++;
        p = e ? e + 2 : NULL;
    }
    free(copy);
    return done;
}

// database scelto nel menu a tendina del Designer -> diventa quello in uso (indicatore in alto a destra,
// albero, editor). Un nome che non esiste ancora (database nuovo) viene provato una volta sola
static void schema_sync_db(AppWindow* app) {
    static char tried[128];
    const char* sdb = schema_view_db(app->schema);
    if (!sdb[0] || app->job) return;
    const char* cur = db_current_database();
    if (cur && !strcmp(cur, sdb)) { tried[0] = '\0'; return; }
    if (!strcmp(tried, sdb)) return;
    char name[128], msg[200];
    snprintf(name, sizeof(name), "%s", sdb);
    snprintf(tried, sizeof(tried), "%s", name);
    if (use_database(app, name)) {
        snprintf(msg, sizeof(msg), "Using database %s", name);
        set_status(app, STATUS_OK, msg, "");
    }
}

static void schema_action(AppWindow* app, SchemaViewAction a) {
    SchemaView* sv = app->schema;
    if (app->page == PAGE_DESIGNER) schema_sync_db(app);
    switch (a) {
        case SCV_NEW_TABLE:
            if (busy_guard(app)) break;
            td_open(app->td, schema_view_db(sv), NULL);
            break;
        case SCV_EDIT_TABLE:
            if (busy_guard(app)) break;
            if (!td_open(app->td, schema_view_db(sv), schema_view_table(sv)))
                set_status(app, STATUS_ERROR, "Cannot read the structure of the table", schema_view_table(sv));
            break;
        case SCV_BROWSE_TABLE:
            if (busy_guard(app)) break;
            preview_table(app, schema_view_db(sv), schema_view_table(sv));
            layout_widgets(app);
            break;
        case SCV_EXEC: {
            if (busy_guard(app)) { schema_view_exec_done(sv, false, "A query is running: wait for it or stop it"); break; }
            const char* sql = schema_view_sql(sv);
            bool create_db = !strncmp(sql, "CREATE DATABASE", 15);
            if (!create_db && !use_database(app, schema_view_db(sv))) { schema_view_exec_done(sv, false, "Cannot use the database"); break; }
            int total = 0;
            char err[400];
            int done = exec_statements(sql, &total, err, sizeof(err));
            if (done > 0) { update_session(app); refresh_tree(app); }
            if (done == total) {
                schema_view_exec_done(sv, true, NULL);
                set_status(app, STATUS_OK, "Schema updated", sql);
            } else {
                char full[460];
                if (done > 0) snprintf(full, sizeof(full), "Statement %d of %d failed (the previous ones were applied): %.380s", done + 1, total, err);
                else snprintf(full, sizeof(full), "%.450s", err);
                schema_view_exec_done(sv, false, full);
                set_status(app, STATUS_ERROR, full, "");
            }
            break;
        }
        default: break;
    }
}

// ── pannello utenti ─────────────────────────────────────────────

static void users_event(AppWindow* app, sEvent* evt) {
    switch (uv_event(app->uv, evt)) {
        case UV_CLOSE: uv_close(app->uv); break;
        case UV_EXEC: {
            if (busy_guard(app)) break;
            int total = 0;
            char err[400];
            int done = exec_statements(uv_sql(app->uv), &total, err, sizeof(err));   // la GUI è l'amministratore
            uv_exec_done(app->uv, done == total, done == total ? "Saved" : err);
            break;
        }
        default: break;
    }
}

// ── conferma delle azioni distruttive ───────────────────────────

static void confirm_open(AppWindow* app, const char* db, char* sql, bool drop_db) {
    free(app->conf_sql);
    app->conf_sql = sql;
    snprintf(app->conf_db, sizeof(app->conf_db), "%.63s", db);
    app->conf_drop_db = drop_db;
    app->conf_open = sql != NULL;
    app->ctx_kind = CTXK_NONE;
}

static long long count_rows(const char* table) {
    char sql[200], q[SQL_IDENT_MAX];
    if (!sql_ident(q, sizeof(q), table)) return -1;
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s", q);
    QueryResult* r = ui_exec(sql);
    long long n = r && r->success && r->num_rows ? atoll(r->rows[0].cells[0].value) : -1;
    db_result_free(r);
    return n;
}

static void confirm_table_action(AppWindow* app, const char* db, const char* table, bool drop) {
    if (!use_database(app, db)) return;
    long long n = count_rows(table);
    char rows[64];
    if (n >= 0) snprintf(rows, sizeof(rows), "%lld row%s", n, n == 1 ? "" : "s");
    else snprintf(rows, sizeof(rows), "rows");
    char* sql = NULL;
    if (drop) {
        // le chiavi esterne delle altre tabelle verso questa vanno tolte prima
        SchemaModel m;
        int refs = 0;
        if (sm_load(&m, db)) {
            int i = sm_find(&m, table);
            for (int k = 0; i >= 0 && k < m.nr; k++) refs += m.r[k].parent == i && m.r[k].child != i;
            if (i >= 0) sql = sm_drop_table_sql(&m, i);
            sm_free(&m);
        }
        snprintf(app->conf_title, sizeof(app->conf_title), "Drop table %.60s?", table);
        if (refs) snprintf(app->conf_text, sizeof(app->conf_text), "The table and its %s are deleted; %d foreign key%s pointing to it removed.",
                           rows, refs, refs == 1 ? "" : "s");
        else snprintf(app->conf_text, sizeof(app->conf_text), "The table and its %s are deleted.", rows);
        snprintf(app->conf_btn, sizeof(app->conf_btn), "Drop table");
        snprintf(app->conf_done, sizeof(app->conf_done), "Table %.60s dropped", table);
    } else {
        char q[SQL_IDENT_MAX];
        sql = sql_ident(q, sizeof(q), table) ? malloc(SQL_IDENT_MAX + 32) : NULL;
        if (sql) snprintf(sql, SQL_IDENT_MAX + 32, "TRUNCATE TABLE %s", q);
        snprintf(app->conf_title, sizeof(app->conf_title), "Empty table %.60s?", table);
        snprintf(app->conf_text, sizeof(app->conf_text), "All its %s are deleted; the structure stays.", rows);
        snprintf(app->conf_btn, sizeof(app->conf_btn), "Empty");
        snprintf(app->conf_done, sizeof(app->conf_done), "Table %.60s emptied", table);
    }
    confirm_open(app, db, sql, false);
}

static void confirm_drop_db(AppWindow* app, const char* db) {
    NameList* t = db_list_tables(db);
    int n = t ? t->count : 0;
    if (t) db_namelist_free(t);
    char q[SQL_IDENT_MAX];
    char* sql = sql_ident(q, sizeof(q), db) ? malloc(SQL_IDENT_MAX + 32) : NULL;   // il nome tra backtick: mai SQL
    if (sql) snprintf(sql, SQL_IDENT_MAX + 32, "DROP DATABASE %s", q);
    snprintf(app->conf_title, sizeof(app->conf_title), "Drop database %.60s?", db);
    snprintf(app->conf_text, sizeof(app->conf_text), "Its %d table%s and all their data are deleted. This cannot be undone.", n, n == 1 ? "" : "s");
    snprintf(app->conf_btn, sizeof(app->conf_btn), "Drop database");
    snprintf(app->conf_done, sizeof(app->conf_done), "Database %.60s dropped", db);
    confirm_open(app, db, sql, true);
}

static void confirm_run(AppWindow* app) {
    app->conf_open = false;
    if (!app->conf_sql || busy_guard(app)) return;
    if (!app->conf_drop_db && !use_database(app, app->conf_db)) { set_status(app, STATUS_ERROR, "Cannot use the database", app->conf_db); return; }
    int total = 0;
    char err[400];
    int done = exec_statements(app->conf_sql, &total, err, sizeof(err));
    update_session(app);
    refresh_tree(app);
    schema_view_invalidate(app->schema);
    if (done == total) {
        set_status(app, STATUS_OK, app->conf_done, "");
    } else set_status(app, STATUS_ERROR, err, "");
    free(app->conf_sql);
    app->conf_sql = NULL;
}

static void confirm_event(AppWindow* app, sEvent* evt) {
    if (evt->type == EVT_KEY_DOWN) {
        if (evt->key == KEY_ESCAPE) app->conf_open = false;
        else if (evt->key == KEY_ENTER) confirm_run(app);
        return;
    }
    if (evt->type == EVT_MOUSE_MOVE) { app->mouse_x = evt->mouse_x; app->mouse_y = evt->mouse_y; platform_set_cursor(app->win, CURSOR_ARROW); return; }
    if (evt->type != EVT_MOUSE_DOWN || evt->mouse_button != SV_MOUSE_LEFT) return;
    int x = evt->mouse_x, y = evt->mouse_y;
    if (rect_has(app->conf_ok, x, y)) confirm_run(app);
    else if (rect_has(app->conf_cancel, x, y) || !rect_has(app->conf_rect, x, y)) app->conf_open = false;
}

static void draw_confirm(AppWindow* app) {
    if (!app->conf_open) return;
    PlatformWindow* win = app->win;
    platform_fill_rect(win, (Rect){0, 0, app->win_w, app->win_h}, ui_alpha(TH_BG, 170));
    int w = SV_MIN(500, app->win_w - 40), h = 156;
    Rect r = { (app->win_w - w) / 2, (app->win_h - h) / 2, w, h };
    app->conf_rect = r;
    ui_round_box(win, r, TH_SURFACE, TH_BORDER_STRONG, 10);
    platform_draw_text_ex(win, app->conf_title, -1, (Point){r.x + 22, r.y + 20}, TH_TEXT, 15, FONT_UI_BOLD);
    ui_text_clipped(win, app->conf_text, r.x + 22, r.y + 52, w - 44, TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
    int bw = platform_measure_text_ex(win, app->conf_btn, -1, TH_FONT_UI, FONT_UI_BOLD) + 30;
    app->conf_ok = (Rect){ r.x + w - 22 - bw, r.y + h - 22 - 34, bw, 34 };
    app->conf_cancel = (Rect){ app->conf_ok.x - 10 - 90, app->conf_ok.y, 90, 34 };
    bool hc = rect_has(app->conf_cancel, app->mouse_x, app->mouse_y), ho = rect_has(app->conf_ok, app->mouse_x, app->mouse_y);
    ui_round_box(win, app->conf_cancel, hc ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER, 6);
    int cw = platform_measure_text_ex(win, "Cancel", -1, TH_FONT_UI, FONT_UI);
    platform_draw_text_ex(win, "Cancel", -1, (Point){app->conf_cancel.x + (90 - cw) / 2, ui_text_y(win, app->conf_cancel, TH_FONT_UI, FONT_UI)},
                          TH_TEXT, TH_FONT_UI, FONT_UI);
    platform_fill_rect_rounded(win, app->conf_ok, ho ? ui_mix(TH_ERROR, TH_TEXT, 0.15f) : TH_ERROR, 6);
    platform_draw_text_ex(win, app->conf_btn, -1, (Point){app->conf_ok.x + 15, ui_text_y(win, app->conf_ok, TH_FONT_UI, FONT_UI_BOLD)},
                          TH_ON_ACCENT, TH_FONT_UI, FONT_UI_BOLD);
}

// testo in fondo all'editor (su righe nuove), con il cursore alla fine
static void editor_append(AppWindow* app, const char* text) {
    TextBox* tb = app->editor;
    textbox_focus(tb, true);
    tb->cursor_pos = tb->text_len;
    tb->sel_anchor = -1;
    size_t n = strlen(text);
    char* buf = malloc(n + 8);
    if (!buf) return;
    const char* sep = tb->text_len == 0 ? "" : tb->text[tb->text_len - 1] == '\n' ? "\n" : "\n\n";
    bool semi = n > 0 && text[n - 1] != ';';
    snprintf(buf, n + 8, "%s%s%s\n", sep, text, semi ? ";" : "");
    textbox_insert(tb, buf);
    free(buf);
}

// esegue l'SQL del designer statement per statement (separati da ";\n")
static void designer_apply(AppWindow* app) {
    const char* s = td_sql(app->td);
    if (!s) return;
    char* sql = strdup(s);
    if (!sql) return;
    char db[64], name[64], orig[64];
    snprintf(db, sizeof(db), "%.63s", td_db(app->td));
    snprintf(name, sizeof(name), "%.63s", td_table(app->td));
    snprintf(orig, sizeof(orig), "%.63s", td_orig_table(app->td));
    bool is_new = td_is_new(app->td);
    if (!use_database(app, db)) {
        free(sql);
        td_set_error(app->td, "Cannot use the database of the table");
        return;
    }
    int total = 1, done = 0;
    for (const char* p = sql; (p = strstr(p, ";\n")); p += 2) total++;
    char err[400] = "";
    for (char* p = sql; p; ) {
        char* e = strstr(p, ";\n");
        if (e) *e = '\0';
        QueryResult* r = ui_exec(p);
        bool ok = r && r->success;
        if (!ok) snprintf(err, sizeof(err), "%.380s", r ? r->error : "no response");
        db_result_free(r);
        if (!ok) break;
        done++;
        p = e ? e + 2 : NULL;
    }
    free(sql);
    if (done > 0) { update_session(app); refresh_tree(app); schema_view_invalidate(app->schema); }
    if (done == total) {
        if (is_new) schema_view_table_created(app->schema, name);
        else if (strcmp(orig, name)) schema_view_table_renamed(app->schema, orig, name);
        td_close(app->td);
        char msg[160], meta[64];
        snprintf(msg, sizeof(msg), is_new ? "Table %.60s created" : "Structure of %.60s updated", name);
        snprintf(meta, sizeof(meta), "%d statement%s", total, total == 1 ? "" : "s");
        set_status(app, STATUS_OK, msg, meta);
        return;
    }
    if (done > 0) {     // una parte è stata applicata: il modulo riparte dalla struttura attuale
        char full[460];
        snprintf(full, sizeof(full), "Statement %d of %d failed (the previous ones were applied): %.380s", done + 1, total, err);
        if (!is_new) td_open(app->td, db, orig);
        td_set_error(app->td, full);
        return;
    }
    td_set_error(app->td, err);
}

static void designer_event(AppWindow* app, sEvent* evt) {
    switch (td_event(app->td, evt)) {
        case TD_CLOSE: td_close(app->td); break;
        case TD_APPLY: designer_apply(app); break;
        case TD_TO_EDITOR: {
            const char* sql = td_sql(app->td);
            if (!sql) break;
            char* copy = strdup(sql);
            td_close(app->td);
            if (copy) {
                editor_append(app, copy);
                set_status(app, STATUS_INFO, "Table SQL inserted into the editor", "Select it and press F5 to run it");
            }
            free(copy);
            break;
        }
        default: break;
    }
}

static void settings_store(AppWindow* app);
static void apply_settings(AppWindow* app);
static void settings_open_panel(AppWindow* app);

static void ctx_run(AppWindow* app, int a) {
    TableView* tv = app->results;
    if (!ctx_enabled(app, a)) return;
    switch (a) {
        case CTX_VIEW: cell_view_open(app); break;
        case CTX_COPY_VALUE: copy_and_report(app, cell_text(grid_cell(app)), "the value"); break;
        case CTX_COPY_LITERAL: {
            char* lit = win_sql_literal(grid_cell(app));
            copy_and_report(app, lit, "the SQL literal");
            free(lit);
            break;
        }
        case CTX_INSERT_VALUE: {
            char* lit = win_sql_literal(grid_cell(app));
            if (lit) {
                textbox_focus(app->editor, true);
                textbox_insert(app->editor, lit);
                set_status(app, STATUS_OK, "Value inserted into the editor", "");
            }
            free(lit);
            break;
        }
        case CTX_COPY_ROW: {
            Row* row = grid_row(app, tv->selected_row);
            SBuf b = {0};
            for (int c = 0; c < row->num_cells; c++) {
                if (c) sb_add(&b, "\t");
                sb_add(&b, cell_text(&row->cells[c]));
            }
            copy_and_report(app, b.p ? b.p : "", "the row");
            free(b.p);
            break;
        }
        case CTX_COPY_COLUMN: {
            SBuf b = {0};
            int c = tv->selected_col;
            int nr = table_view_row_count(tv);
            for (int i = 0; i < nr; i++) {
                Row* row = grid_row(app, i);
                if (i) sb_add(&b, "\n");
                if (c < row->num_cells) sb_add(&b, cell_text(&row->cells[c]));
            }
            char what[64];
            snprintf(what, sizeof(what), "%d value%s", nr, nr == 1 ? "" : "s");
            copy_and_report(app, b.p ? b.p : "", what);
            free(b.p);
            break;
        }
        case CTX_COPY_COL_NAME: copy_and_report(app, tv->result->col_names[tv->selected_col], "the column name"); break;
        case CTX_SORT_ASC:   table_view_sort(tv, tv->selected_col, true);  break;
        case CTX_SORT_DESC:  table_view_sort(tv, tv->selected_col, false); break;
        case CTX_SORT_CLEAR: table_view_sort(tv, -1, true); break;
        case CTX_FIT_COL:    table_view_fit_column(tv, tv->selected_col); break;
        case CTX_COPY_ALL:   copy_results_as(app, EXPORT_TSV); break;
        case CTX_EXPORT:     bar_open_file(app, BAR_EXPORT); break;
        case CTX_FK_PARENT: case CTX_FK_CHILDREN: fk_follow(app, a == CTX_FK_PARENT, true); break;
        case CTX_SAVE_QUERY: bar_open(app, BAR_SAVE_QUERY, false); break;
        case CTX_TBL_CHECK: case CTX_TBL_ANALYZE: case CTX_TBL_OPTIMIZE: {
            TreeNode* sel = app->tree->selected;
            TreeNode* t = tree_sel_table(app);
            const char* d = sel ? find_db_name(sel) : NULL;
            if (!t || !d) break;
            char sql[200], qd[SQL_IDENT_MAX], qt[SQL_IDENT_MAX];
            if (!sql_ident(qd, sizeof(qd), d) || !sql_ident(qt, sizeof(qt), t->label)) break;
            snprintf(sql, sizeof(sql), "%s TABLE %s.%s;", a == CTX_TBL_CHECK ? "CHECK" : a == CTX_TBL_ANALYZE ? "ANALYZE" : "OPTIMIZE", qd, qt);
            char* text = strdup(sql);
            if (text) run_text(app, text, 0, false, a == CTX_TBL_CHECK ? "Checking the table\xe2\x80\xa6" : "Table maintenance\xe2\x80\xa6");
            break;
        }
        case CTX_SAVED_LIST: saved_show(app); break;
        case CTX_FILTER_VALUE: {
            Cell* c = grid_cell(app);
            const char* name = tv->result->col_names[tv->selected_col];
            const char* dot = name ? strrchr(name, '.') : NULL;
            char text[LINE_EDIT_MAX];
            snprintf(text, sizeof(text), "%.60s = %.400s", dot ? dot + 1 : (name ? name : ""), cell_text(c));
            line_edit_set_text(app->filter_input, text);
            apply_filter_text(app, text);
            break;
        }
        case CTX_FILTER_ROWS: filter_focus(app); break;
        case CTX_FILTER_CLEAR:
            line_edit_set_text(app->filter_input, "");
            table_view_set_filter(tv, "", -1, false);
            break;

        // editor
        case CTX_CUT:        editor_key(app, 'x', false); break;
        case CTX_COPY:       editor_key(app, 'c', false); break;
        case CTX_PASTE:      editor_key(app, 'v', false); break;
        case CTX_SELECT_ALL: editor_key(app, 'a', false); break;
        case CTX_COMMENT:    editor_key(app, '/', false); break;
        case CTX_UNDO:       editor_key(app, 'z', false); break;
        case CTX_REDO:       editor_key(app, 'y', false); break;
        case CTX_DUP_LINE:   editor_key(app, 'd', false); break;
        case CTX_DEL_LINE:   editor_key(app, 'k', true);  break;
        case CTX_UPPER:      editor_key(app, 'u', true);  break;
        case CTX_LOWER:      editor_key(app, 'u', false); break;
        case CTX_ZOOM_IN:    editor_key(app, '=', false); settings_store(app); break;
        case CTX_ZOOM_OUT:   editor_key(app, '-', false); settings_store(app); break;
        case CTX_ZOOM_RESET: editor_key(app, '0', false); settings_store(app); break;
        case CTX_FIND:       bar_open(app, BAR_FIND, false); break;
        case CTX_REPLACE:    bar_open(app, BAR_FIND, true); break;
        case CTX_GOTO:       bar_open(app, BAR_GOTO, false); break;
        case CTX_FORMAT:     format_sql(app); break;
        case CTX_RUN:        app_window_run(app, RUN_SCRIPT); break;
        case CTX_RUN_STMT:   app_window_run(app, RUN_CURRENT); break;
        case CTX_STOP:       app_window_cancel(app); break;
        case CTX_EXPLAIN: {
            char* stmt = NULL;
            int base = textbox_get_run_text(app->editor, &stmt);
            if (base < 0 || !stmt) { set_status(app, STATUS_INFO, "Put the cursor on a SELECT to explain it", ""); break; }
            const char* p = stmt;
            while (*p == ' ' || *p == '\n' || *p == '\t') p++;
            size_t n = strlen(p) + 16;
            char* q = malloc(n);
            if (q) {
                if (strncasecmp(p, "EXPLAIN", 7) == 0) snprintf(q, n, "%s", p);
                else snprintf(q, n, "EXPLAIN %s", p);
                run_text(app, q, base, true, "Explain");
            }
            free(stmt);
            break;
        }
        case CTX_BEGIN: {
            QueryResult* r = ui_exec("BEGIN");
            bool ok = r && r->success;
            db_result_free(r);
            update_session(app);
            set_status(app, ok ? STATUS_OK : STATUS_ERROR, ok ? "Transaction started: COMMIT or ROLLBACK to finish"
                                                         : "BEGIN failed", "");
            break;
        }
        case CTX_COMMIT:     on_commit_click(app); break;
        case CTX_ROLLBACK:   on_rollback_click(app); break;
        case CTX_SNIP_SELECT: insert_snippet(app, "SELECT *\nFROM table_name\nWHERE column = 'value'\nORDER BY column\nLIMIT 100;"); break;
        case CTX_SNIP_JOIN:   insert_snippet(app, "SELECT a.*, b.*\nFROM table_a a\nJOIN table_b b ON a.id = b.a_id\nWHERE a.id > 0;"); break;
        case CTX_SNIP_GROUP:  insert_snippet(app, "SELECT column, COUNT(*) AS n, AVG(value) AS average\nFROM table_name\nGROUP BY column\nHAVING COUNT(*) > 1\nORDER BY n DESC;"); break;
        case CTX_SNIP_INSERT: insert_snippet(app, "INSERT INTO table_name (column1, column2)\nVALUES ('value1', 2);"); break;
        case CTX_SNIP_UPDATE: insert_snippet(app, "UPDATE table_name\nSET column = 'new value'\nWHERE id = 1;"); break;
        case CTX_SNIP_DELETE: insert_snippet(app, "DELETE FROM table_name\nWHERE id = 1;"); break;
        case CTX_SNIP_CREATE: insert_snippet(app, "CREATE TABLE table_name (\n    id INT PRIMARY KEY AUTO_INCREMENT,\n    name VARCHAR(100) NOT NULL,\n    price FLOAT,\n    created DATE\n);"); break;

        // file
        case CTX_NEW:     cmd_new(app); break;
        case CTX_OPEN:    bar_open_file(app, BAR_OPEN); break;
        case CTX_SAVE:    if (app->file_path[0]) save_to(app, app->file_path); else bar_open_file(app, BAR_SAVE_AS); break;
        case CTX_SAVE_AS: bar_open_file(app, BAR_SAVE_AS); break;
        case CTX_QUIT:    app->quit_requested = true; break;
        case CTX_SERVER:  app_window_set_mode(app, APP_MODE_SERVER); break;
        case CTX_EDIT_CELL:    edit_begin(app, NULL); break;
        case CTX_SET_NULL:     edit_set_null(app); break;
        case CTX_ADD_ROW:      draft_add(app); break;
        case CTX_SAVE_ROW:     draft_save(app); break;
        case CTX_DISCARD_ROW:  draft_discard(app); break;
        case CTX_DELETE_ROW:
            app->del_until = platform_time_ms() + 3000;      // dal menu: la scelta è già la conferma
            app->del_src = table_view_source_row(app->results, app->results->selected_row);
            row_delete(app);
            break;
        case CTX_RUN_FILE:   bar_open_file(app, BAR_RUN_FILE); break;
        case CTX_IMPORT_CSV: bar_open_file(app, BAR_IMPORT_CSV); break;
        case CTX_DUMP_DB:    bar_open_file(app, BAR_DUMP); break;
        case CTX_BACKUP:     bar_open(app, BAR_BACKUP, false); break;
        case CTX_RESTORE:    bar_open(app, BAR_RESTORE, false); break;

        // struttura ed explorer
        case CTX_NEW_TABLE: {
            char d[64];
            if (design_db(app, d, sizeof(d))) td_open(app->td, d, NULL);
            break;
        }
        case CTX_EDIT_STRUCTURE: {
            char d[64], t[64];
            if (design_table(app, d, sizeof(d), t, sizeof(t)) && !td_open(app->td, d, t))
                set_status(app, STATUS_ERROR, "Cannot read the structure of the table", t);
            break;
        }
        case CTX_TREE_BROWSE: {
            TreeNode* t = tree_sel_table(app);
            if (t) on_tree_activate(t, app);
            break;
        }
        case CTX_TREE_USE_DB: {
            TreeNode* sel = app->tree->selected;
            const char* d = sel ? find_db_name(sel) : NULL;
            if (d) {
                char msg[160];
                bool ok = use_database(app, d);
                snprintf(msg, sizeof(msg), ok ? "Using database %.100s" : "Cannot use database %.100s", d);
                set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
            }
            break;
        }
        case CTX_TREE_DESIGNER: {
            TreeNode* sel = app->tree->selected;
            TreeNode* t = tree_sel_table(app);
            const char* d = sel ? find_db_name(sel) : NULL;
            if (d) { schema_view_show_db(app->schema, d, t ? t->label : NULL); set_page(app, PAGE_DESIGNER); }
            break;
        }
        case CTX_SEARCH_DB: {
            char d[64];
            if (!design_db(app, d, sizeof(d))) break;
            snprintf(app->search_db, sizeof(app->search_db), "%s", d);
            set_page(app, PAGE_SQL);
            bar_open(app, BAR_SEARCH_DB, false);
            break;
        }
        case CTX_DB_OVERVIEW: {
            char d[64];
            if (!design_db(app, d, sizeof(d)) || !use_database(app, d)) break;
            QueryResult* r = dbt_overview(d);
            set_page(app, PAGE_SQL);
            show_result(app, r);
            char msg[160], meta[64];
            snprintf(msg, sizeof(msg), "Overview of %.60s: rows, keys, relationships and space of every table", d);
            snprintf(meta, sizeof(meta), "%d tables", r && r->num_rows ? r->num_rows - 1 : 0);
            set_status(app, STATUS_OK, msg, meta);
            break;
        }
        case CTX_TRUNCATE_TABLE: case CTX_DROP_TABLE: {
            TreeNode* t = tree_sel_table(app);
            const char* d = t ? find_db_name(t) : NULL;
            if (!d || t->type != TREE_NODE_TABLE) break;
            confirm_table_action(app, d, t->label, a == CTX_DROP_TABLE);
            break;
        }
        case CTX_DROP_DB: {
            TreeNode* sel = app->tree->selected;
            const char* d = sel ? find_db_name(sel) : NULL;
            if (d) confirm_drop_db(app, d);
            break;
        }
        case CTX_USERS: uv_open(app->uv); break;
        case CTX_PAGE_SQL:      set_page(app, PAGE_SQL); break;
        case CTX_PAGE_DESIGNER: set_page(app, PAGE_DESIGNER); break;
        case CTX_TREE_COPY_NAME: {
            TreeNode* sel = app->tree->selected;
            if (sel) copy_and_report(app, sel->label, "the name");
            break;
        }
        case CTX_TREE_SELECT_SQL: {
            TreeNode* t = tree_sel_table(app);
            if (!t) break;
            char sql[256], q[SQL_IDENT_MAX];
            if (!sql_ident(q, sizeof(q), t->label)) break;           // frammento che poi si esegue: il nome tra backtick
            snprintf(sql, sizeof(sql), "SELECT *\nFROM %s\nLIMIT 100;", q);
            insert_snippet(app, sql);
            break;
        }
        case CTX_TREE_DDL: {
            TreeNode* t = tree_sel_table(app);
            const char* d = t ? find_db_name(t) : NULL;
            if (!d || !use_database(app, d)) break;
            char sql[256], q[SQL_IDENT_MAX];
            if (!sql_ident(q, sizeof(q), t->label)) break;
            snprintf(sql, sizeof(sql), "SHOW CREATE TABLE %s", q);
            QueryResult* r = ui_exec(sql);
            if (r && r->success && r->num_rows > 0 && r->num_cols > 1 && !r->rows[0].cells[1].is_null) {
                // (SHOW CREATE TABLE dà il testo di MySQL, senza ";": nell'editor serve, per non legarlo allo statement dopo)
                const char* ddl = r->rows[0].cells[1].value;
                size_t dl = strlen(ddl);
                char* with = malloc(dl + 2);
                if (with) { memcpy(with, ddl, dl + 1); if (dl && ddl[dl - 1] != ';') { with[dl] = ';'; with[dl + 1] = '\0'; } }
                editor_append(app, with ? with : ddl);
                free(with);
                set_status(app, STATUS_OK, "CREATE TABLE inserted into the editor", t->label);
            } else set_status(app, STATUS_ERROR, "Cannot read the CREATE statement", r ? r->error : "");
            db_result_free(r);
            break;
        }

        // export
        case CTX_EXPORT_CSV:  open_export_bar(app, EXPORT_CSV); break;
        case CTX_EXPORT_TSV:  open_export_bar(app, EXPORT_TSV); break;
        case CTX_EXPORT_JSON: open_export_bar(app, EXPORT_JSON); break;
        case CTX_EXPORT_MD:   open_export_bar(app, EXPORT_MARKDOWN); break;
        case CTX_EXPORT_HTML: open_export_bar(app, EXPORT_HTML); break;
        case CTX_EXPORT_SQL:  open_export_bar(app, EXPORT_SQL); break;
        case CTX_EXPORT_XLSX: open_export_bar(app, EXPORT_XLSX); break;
        case CTX_EXPORT_PDF:  open_export_bar(app, EXPORT_PDF); break;
        case CTX_COPY_JSON:   copy_results_as(app, EXPORT_JSON); break;
        case CTX_COPY_MD:     copy_results_as(app, EXPORT_MARKDOWN); break;
        case CTX_COPY_SQL:    copy_results_as(app, EXPORT_SQL); break;

        // vista
        case CTX_TOGGLE_SIDEBAR:  g_settings.show_sidebar = !g_settings.show_sidebar; apply_settings(app); settings_store(app); break;
        case CTX_TOGGLE_FOOTER:   g_settings.show_footer  = !g_settings.show_footer;  apply_settings(app); settings_store(app); break;
        case CTX_TOGGLE_LINENUMS: g_settings.line_numbers = !g_settings.line_numbers; apply_settings(app); settings_store(app); break;
        case CTX_TOGGLE_ROWNUMS:  g_settings.row_numbers  = !g_settings.row_numbers;  apply_settings(app); settings_store(app); break;
        case CTX_NEXT_THEME:      set_theme(app, (theme_current() + 1) % theme_count(), true); break;
        case CTX_REFRESH_TREE:    refresh_tree(app); set_status(app, STATUS_OK, "Explorer refreshed", ""); break;
        case CTX_HISTORY:         history_toggle(app); break;

        // settings / aiuto
        case CTX_SETTINGS:       settings_open_panel(app); break;
        case CTX_SETTINGS_RESET: {
            int sidebar = app->sidebar_w;
            settings_reset();
            app->sidebar_w = sidebar;
            apply_settings(app);
            settings_store(app);
            set_status(app, STATUS_OK, "All settings restored to their defaults", "");
            break;
        }
        case CTX_SHORTCUTS:     app->help_open = true; break;
        case CTX_SQL_REFERENCE: app->info_page = 2; app->info_scroll = 0; break;
        case CTX_ABOUT:         app->info_page = 1; app->info_scroll = 0; break;
        case CTX_DOCS:
            if (platform_open_url(SV_DOCS_URL)) set_status(app, STATUS_INFO, "Documentation opened in the browser", SV_DOCS_URL);
            else {
                platform_set_clipboard(app->win, SV_DOCS_URL);
                set_status(app, STATUS_ERROR, "Cannot open the browser: the address is in the clipboard", SV_DOCS_URL);
            }
            break;
        default: break;
    }
}

static void ctx_move_hover(AppWindow* app, int dir) {
    for (int step = 0; step < app->ctx_count; step++) {
        int i = app->ctx_hover < 0 ? (dir > 0 ? 0 : app->ctx_count - 1)
                                   : (app->ctx_hover + dir + app->ctx_count) % app->ctx_count;
        app->ctx_hover = i;
        if (ctx_enabled(app, app->ctx_items[i])) return;
    }
}

// true se l'evento è stato consumato dal menu aperto
static bool ctx_handle_event(AppWindow* app, sEvent* evt) {
    if (!app->ctx_kind) return false;
    switch (evt->type) {
        case EVT_MOUSE_MOVE: {
            app->mouse_x = evt->mouse_x;
            app->mouse_y = evt->mouse_y;
            int i = ctx_item_at(app, evt->mouse_x, evt->mouse_y);
            app->ctx_hover = i;
            bool en = i >= 0 && ctx_enabled(app, app->ctx_items[i]);
            platform_set_cursor(app->win, en ? CURSOR_HAND : CURSOR_ARROW);
            return true;
        }
        case EVT_MOUSE_DOWN: {
            int i = ctx_item_at(app, evt->mouse_x, evt->mouse_y);
            if (i >= 0) {
                if (!ctx_enabled(app, app->ctx_items[i])) return true;   // voce disabilitata: il menu resta
                int a = app->ctx_items[i];
                app->ctx_kind = CTXK_NONE;
                app->menu_open = -1;
                ctx_run(app, a);
                return true;
            }
            app->ctx_kind = CTXK_NONE;
            app->menu_open = -1;
            // un altro tasto destro riapre il menu nel nuovo punto: lascia passare l'evento
            return evt->mouse_button != SV_MOUSE_RIGHT;
        }
        case EVT_MOUSE_WHEEL: case EVT_CHAR:
            return true;
        case EVT_KEY_DOWN:
            switch (evt->key) {
                case KEY_UP:     ctx_move_hover(app, -1); break;
                case KEY_DOWN:   ctx_move_hover(app, +1); break;
                case KEY_LEFT: case KEY_RIGHT:
                    if (app->ctx_kind == CTXK_MENU && app->menu_open >= 0) {
                        int d = evt->key == KEY_LEFT ? -1 : 1;
                        menu_open_at(app, (app->menu_open + d + MENU_COUNT) % MENU_COUNT);
                        ctx_move_hover(app, +1);
                    }
                    break;
                case KEY_ENTER:
                    if (app->ctx_hover >= 0) {
                        int a = app->ctx_items[app->ctx_hover];
                        app->ctx_kind = CTXK_NONE;
                        app->menu_open = -1;
                        ctx_run(app, a);
                    }
                    break;
                case KEY_ESCAPE: app->ctx_kind = CTXK_NONE; app->menu_open = -1; break;
                default: break;
            }
            return true;
        default:
            return false;
    }
}

// barra dei menu: click sui titoli, passaggio da un menu all'altro, Alt+lettera
static bool menubar_handle_event(AppWindow* app, sEvent* evt) {
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_LETTER && (evt->modifiers & SV_MOD_ALT) &&
        !(evt->modifiers & SV_MOD_CTRL)) {
        for (int i = 0; i < MENU_COUNT; i++)
            if (MENUS[i].key == (char)evt->character) {
                menu_open_at(app, i);
                ctx_move_hover(app, +1);
                return true;
            }
        return false;
    }
    if (evt->type != EVT_MOUSE_DOWN && evt->type != EVT_MOUSE_MOVE) return false;
    if (evt->mouse_y >= MENUBAR_H) return false;
    if (evt->type == EVT_MOUSE_DOWN && app->menu_open < 0 && rect_has(app->server_pill, evt->mouse_x, evt->mouse_y)) {
        app_window_set_mode(app, APP_MODE_SERVER);          // la pagina del server (che resta acceso)
        return true;
    }
    int hit = -1;
    for (int i = 0; i < MENU_COUNT; i++) if (rect_has(app->menu_rects[i], evt->mouse_x, evt->mouse_y)) hit = i;
    if (evt->type == EVT_MOUSE_MOVE) {
        app->mouse_x = evt->mouse_x;
        app->mouse_y = evt->mouse_y;
        platform_set_cursor(app->win, hit >= 0 ? CURSOR_HAND : CURSOR_ARROW);
        if (hit >= 0 && app->menu_open >= 0 && hit != app->menu_open) menu_open_at(app, hit);   // scorre tra i menu
        return true;
    }
    if (hit < 0) { menu_close(app); return true; }
    if (app->menu_open == hit) menu_close(app);
    else menu_open_at(app, hit);
    return true;
}

// tasto destro: seleziona la cella sotto il mouse e apre il menu della griglia, oppure quello dell'editor
static bool ctx_try_open(AppWindow* app, sEvent* evt) {
    if (evt->type != EVT_MOUSE_DOWN || evt->mouse_button != SV_MOUSE_RIGHT) return false;
    int x = evt->mouse_x, y = evt->mouse_y;
    if (app->tree->base.visible && widget_contains_point((Widget*)app->tree, x, y)) {
        app->tree->last_click_node = NULL;                 // un tasto destro non completa un doppio click
        widget_handle_event((Widget*)app->tree, evt);       // seleziona il nodo sotto il mouse
        TreeNode* n = app->tree->selected;
        if (n && n->type != TREE_NODE_ROOT && n->type != TREE_NODE_CATEGORY) {
            textbox_focus(app->editor, false);
            ctx_open(app, CTXK_TREE, x, y);
        }
        return true;
    }
    if (grid_ready(app) && widget_contains_point((Widget*)app->results, x, y)) {
        textbox_focus(app->editor, false);
        widget_handle_event((Widget*)app->results, evt);
        ctx_open(app, CTXK_GRID, x, y);
        return true;
    }
    if (widget_contains_point((Widget*)app->editor, x, y) && x < app->editor->base.bounds.x + app->editor->base.bounds.w - SCROLLBAR_W) {
        app->results->base.state = WIDGET_STATE_NORMAL;
        textbox_focus(app->editor, true);
        ctx_open(app, CTXK_EDITOR, x, y);
        return true;
    }
    return false;
}

// ── Settings ─────────────────────────────────────────────────────

static const char* const SETTINGS_SECTIONS[] = { "Appearance", "Editor", "Results", "Execution", "Export", "Server" };
#define SETTINGS_NSECT 6
#define SET_ROW_H 54

// indici (in settings_get) delle voci della sezione
static int settings_rows(int section, int* out, int max) {
    int n = 0;
    for (int i = 0; i < settings_count() && n < max; i++)
        if (!strcmp(settings_get(i)->section, SETTINGS_SECTIONS[section])) out[n++] = i;
    return n;
}

static void apply_settings(AppWindow* app) {
    Settings* s = &g_settings;
    g_ui_font = SV_CLAMP(s->ui_font_size, 11, 16);
    if (app->win) platform_set_ui_scale(app->win, settings_ui_scale());   // EVT_RESIZE se cambia
    unsigned char rgb[3];
    bool custom = settings_accent_color(rgb);
    theme_set_accent(custom, (Color){rgb[0], rgb[1], rgb[2], 255});
    if (s->theme != theme_current()) theme_apply(s->theme);

    TextBox* tb = app->editor;
    tb->font_size          = SV_CLAMP(s->font_size, 10, 28);
    tb->show_line_nums     = s->line_numbers;
    tb->opt_highlight_line = s->highlight_line;
    tb->opt_auto_close     = s->auto_close;
    tb->opt_auto_popup     = s->autocomplete == COMPLETE_AUTO;
    tb->opt_blink          = s->cursor_blink;
    tb->opt_kw_lower       = s->keyword_case == CASE_LOWER;
    textbox_set_indent(settings_tab_size());
    g_sql_format_indent = settings_tab_size();
    g_sql_format_lower  = s->keyword_case == CASE_LOWER;

    TableView* tv = app->results;
    tv->row_h       = settings_row_height();
    tv->null_text   = settings_null_text();
    tv->zebra       = s->zebra;
    if (tv->show_rownum != (bool)s->row_numbers) {
        tv->show_rownum = s->row_numbers;
        tv->rownum_w = s->row_numbers ? 52 : 0;
    }
    table_view_clamp_scroll(tv);
    history_trim(app, SV_MIN(settings_history_limit(), HISTORY_MAX));

    refresh_widget_colors(app);
    layout_widgets(app);
}

// salva settings.ini (la dimensione del font può essere cambiata con lo zoom)
static void settings_store(AppWindow* app) {
    g_settings.font_size = app->editor->font_size;
    g_settings.theme = theme_current();
    if (app->settings_path[0]) settings_save(app->settings_path);
}

static void settings_changed(AppWindow* app) {
    apply_settings(app);
    settings_store(app);
}

static void settings_open_panel(AppWindow* app) {
    g_settings.font_size = app->editor->font_size;
    app->settings_open = true;
    app->settings_sel = 0;
    app->ctx_kind = CTXK_NONE;
    app->menu_open = -1;
}

static Rect g_set_rows[32], g_set_ctrl[32], g_set_sect[SETTINGS_NSECT], g_set_reset, g_set_done;
static int  g_set_first;   // prima riga visibile (scroll)

static void draw_switch(PlatformWindow* win, Rect r, bool on) {
    platform_fill_rect_rounded(win, r, on ? TH_ACCENT : TH_ELEVATED_HOVER, r.h / 2);
    int d = r.h - 6;
    platform_fill_rect_rounded(win, (Rect){on ? r.x + r.w - 3 - d : r.x + 3, r.y + 3, d, d},
                               on ? TH_ON_ACCENT : TH_TEXT_MUTED, d / 2);
}

static void draw_settings(AppWindow* app) {
    if (!app->settings_open) return;
    PlatformWindow* win = app->win;
    int W = app->win_w, H = app->win_h;
    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 190));
    int pw = SV_MIN(900, W - 32), ph = SV_MIN(640, H - 32);
    Rect r = {(W - pw) / 2, (H - ph) / 2, pw, ph};
    app->settings_rect = r;
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 4, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 200), 12);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 10);
    platform_set_clip(win, r);

    // navigazione delle sezioni
    int nav_w = SV_MIN(190, pw / 4);
    platform_fill_rect(win, (Rect){r.x + nav_w, r.y, 1, r.h}, TH_BORDER);
    platform_draw_text_ex(win, "Settings", -1, (Point){r.x + 20, r.y + 20}, TH_TEXT, 17, FONT_UI_BOLD);
    for (int i = 0; i < SETTINGS_NSECT; i++) {
        Rect sr = {r.x + 10, r.y + 64 + i * 36, nav_w - 20, 32};
        g_set_sect[i] = sr;
        bool cur = i == app->settings_section;
        if (cur) platform_fill_rect_rounded(win, sr, TH_ACCENT_SOFT, 6);
        else if (rect_has(sr, app->mouse_x, app->mouse_y)) platform_fill_rect_rounded(win, sr, TH_ELEVATED_HOVER, 6);
        platform_draw_text_ex(win, SETTINGS_SECTIONS[i], -1, (Point){sr.x + 12, ui_text_y(win, sr, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI)},
                              cur ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI);
    }

    // righe della sezione
    int rows[32];
    int n = settings_rows(app->settings_section, rows, 32);
    int cx = r.x + nav_w + 24, cw = r.w - nav_w - 48;
    int top = r.y + 64, bottom = r.y + r.h - 60;
    int vis = SV_MAX(1, (bottom - top) / SET_ROW_H);
    app->settings_sel = SV_CLAMP(app->settings_sel, 0, n - 1);
    if (app->settings_sel < g_set_first) g_set_first = app->settings_sel;
    if (app->settings_sel >= g_set_first + vis) g_set_first = app->settings_sel - vis + 1;
    g_set_first = SV_CLAMP(g_set_first, 0, SV_MAX(0, n - vis));
    platform_draw_text_ex(win, SETTINGS_SECTIONS[app->settings_section], -1, (Point){cx, r.y + 24},
                          TH_TEXT, 15, FONT_UI_BOLD);
    for (int k = 0; k < 32; k++) g_set_rows[k] = g_set_ctrl[k] = (Rect){0, 0, 0, 0};
    for (int k = g_set_first; k < n && k < g_set_first + vis; k++) {
        const SettingDef* d = settings_get(rows[k]);
        Rect row = {cx - 10, top + (k - g_set_first) * SET_ROW_H, cw + 20, SET_ROW_H - 4};
        g_set_rows[k] = row;
        if (k == app->settings_sel) platform_fill_rect_rounded(win, row, TH_ELEVATED, 8);
        int ctrl_w = SV_MIN(240, cw / 2);
        platform_draw_text_ex(win, d->label, -1, (Point){cx, row.y + 9}, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
        ui_text_clipped(win, d->help, cx, row.y + 29, cw - ctrl_w - 24, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
        char vb[32];
        if (d->kind == SET_BOOL) {
            Rect sw = {cx + cw - 46, row.y + (row.h - 24) / 2, 46, 24};
            g_set_ctrl[k] = sw;
            draw_switch(win, sw, *d->value != 0);
        } else {
            Rect box = {cx + cw - ctrl_w, row.y + (row.h - 30) / 2, ctrl_w, 30};
            g_set_ctrl[k] = box;
            ui_round_box(win, box, TH_SURFACE, TH_BORDER_STRONG, 6);
            const char* v = settings_value_text(rows[k], vb, sizeof(vb));
            bool accent = d->value == &g_settings.accent && *d->value > 0;
            int tw = platform_measure_text_ex(win, v, -1, TH_FONT_UI, FONT_UI);
            int tx = box.x + (box.w - tw) / 2 + (accent ? 9 : 0);
            if (accent) {   // campione del colore scelto
                unsigned char rgb[3];
                if (settings_accent_color(rgb)) ui_circle(win, tx - 12, box.y + box.h / 2, 6, (Color){rgb[0], rgb[1], rgb[2], 255});
            }
            platform_draw_text_ex(win, v, -1, (Point){tx, ui_text_y(win, box, TH_FONT_UI, FONT_UI)}, TH_TEXT, TH_FONT_UI, FONT_UI);
            const char* l = d->kind == SET_INT ? "\xe2\x88\x92" : "\xe2\x80\xb9";
            const char* rr = d->kind == SET_INT ? "+" : "\xe2\x80\xba";
            platform_draw_text_ex(win, l, -1, (Point){box.x + 10, ui_text_y(win, box, 15, FONT_UI_BOLD)}, TH_ACCENT_TEXT, 15, FONT_UI_BOLD);
            int rw = platform_measure_text_ex(win, rr, -1, 15, FONT_UI_BOLD);
            platform_draw_text_ex(win, rr, -1, (Point){box.x + box.w - 10 - rw, ui_text_y(win, box, 15, FONT_UI_BOLD)},
                                  TH_ACCENT_TEXT, 15, FONT_UI_BOLD);
        }
    }

    // piede
    Rect fr = {cx, r.y + r.h - 48, cw, 32};
    g_set_done  = (Rect){fr.x + fr.w - 80, fr.y, 80, fr.h};
    g_set_reset = (Rect){g_set_done.x - 10 - 120, fr.y, 120, fr.h};
    char where[1200];
    snprintf(where, sizeof(where), "Saved automatically \xc2\xb7 %s", app->settings_path[0] ? app->settings_path : "(no data directory)");
    ui_text_clipped(win, where, fr.x, ui_text_y(win, fr, TH_FONT_SMALL, FONT_UI), g_set_reset.x - fr.x - 12,
                    TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    draw_bar_button(app, g_set_reset, "Reset section", false);
    draw_bar_button(app, g_set_done, "Done", true);
    const char* hint = "\xe2\x86\x91\xe2\x86\x93 choose  \xc2\xb7  \xe2\x86\x90\xe2\x86\x92 change  \xc2\xb7  Tab section  \xc2\xb7  Esc close";
    ui_text_clipped(win, hint, r.x + 20, r.y + r.h - 34, nav_w - 24, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    platform_reset_clip(win);
}

static void settings_change(AppWindow* app, int k, int dir) {
    int rows[32];
    int n = settings_rows(app->settings_section, rows, 32);
    if (k < 0 || k >= n) return;
    settings_step(rows[k], dir);
    settings_changed(app);
}

static void settings_handle_event(AppWindow* app, sEvent* evt) {
    int rows[32];
    int n = settings_rows(app->settings_section, rows, 32);
    switch (evt->type) {
        case EVT_MOUSE_MOVE:
            app->mouse_x = evt->mouse_x;
            app->mouse_y = evt->mouse_y;
            break;
        case EVT_MOUSE_WHEEL:
            app->settings_sel = SV_CLAMP(app->settings_sel - evt->wheel_delta, 0, n - 1);
            break;
        case EVT_MOUSE_DOWN: {
            int x = evt->mouse_x, y = evt->mouse_y;
            if (!rect_has(app->settings_rect, x, y) || rect_has(g_set_done, x, y)) { app->settings_open = false; break; }
            if (rect_has(g_set_reset, x, y)) {
                for (int k = 0; k < n; k++) *settings_get(rows[k])->value = settings_get(rows[k])->def;
                settings_changed(app);
                set_status(app, STATUS_OK, "Section restored to its defaults", "");
                break;
            }
            for (int i = 0; i < SETTINGS_NSECT; i++)
                if (rect_has(g_set_sect[i], x, y)) { app->settings_section = i; app->settings_sel = 0; g_set_first = 0; return; }
            for (int k = 0; k < n && k < 32; k++) {
                if (!rect_has(g_set_rows[k], x, y)) continue;
                app->settings_sel = k;
                Rect c = g_set_ctrl[k];
                if (rect_has(c, x, y)) {
                    const SettingDef* d = settings_get(rows[k]);
                    int dir = (d->kind != SET_BOOL && x < c.x + c.w / 2) ? -1 : 1;   // metà sinistra = indietro
                    settings_change(app, k, dir);
                }
                break;
            }
            break;
        }
        case EVT_KEY_DOWN:
            switch (evt->key) {
                case KEY_ESCAPE: app->settings_open = false; break;
                case KEY_UP:     app->settings_sel = SV_MAX(0, app->settings_sel - 1); break;
                case KEY_DOWN:   app->settings_sel = SV_MIN(n - 1, app->settings_sel + 1); break;
                case KEY_LEFT:   settings_change(app, app->settings_sel, -1); break;
                case KEY_RIGHT: case KEY_ENTER: settings_change(app, app->settings_sel, +1); break;
                case KEY_TAB: {
                    int d = (evt->modifiers & SV_MOD_SHIFT) ? -1 : 1;
                    app->settings_section = (app->settings_section + d + SETTINGS_NSECT) % SETTINGS_NSECT;
                    app->settings_sel = 0;
                    g_set_first = 0;
                    break;
                }
                case KEY_LETTER:
                    if ((evt->modifiers & SV_MOD_CTRL) && evt->character == ',') app->settings_open = false;
                    break;
                default: break;
            }
            break;
        case EVT_CHAR:
            if (evt->character == ' ') settings_change(app, app->settings_sel, +1);
            break;
        default:
            break;
    }
}

// ── pannelli informativi: About e SQL supportato ────────────────

static const char* const ABOUT_LINES[] = {
    "#SegVault " SV_VERSION_STR,
    "A relational database engine written in C, with its own SQL editor.",
    "",
    "#Storage",
    "Pages, buffer pool, write-ahead log and B-tree indexes in the data directory.",
    "Catalog, tables and settings live next to each other: copy the folder to move everything.",
    "",
    "#Files in the data directory",
    "segvault.db / segvault.cat   data pages and catalog",
    "session.sql / session.ini    last script, cursor and window state",
    "settings.ini                 all preferences (Settings, Ctrl+,)",
    "history.sql                  executed queries (Query history)",
    "",
    "#Licence",
    "SegVaultDB is free software under the MIT License (LICENSE); third-party notices in NOTICE.",
    "",
    "#Fonts",
    "Fira Sans and JetBrains Mono, SIL Open Font License (assets/fonts).",
};

static const char* const SQL_LINES[] = {
    "#Databases and tables",
    "CREATE DATABASE [IF NOT EXISTS] db;  USE db;  DROP DATABASE [IF EXISTS] db;  SHOW DATABASES;  SHOW TABLES;",
    "CREATE TABLE t (id INT PRIMARY KEY AUTO_INCREMENT, name VARCHAR(50) NOT NULL UNIQUE, qty INT DEFAULT 0 CHECK (qty >= 0),",
    "    d INT REFERENCES dept ON DELETE CASCADE, PRIMARY KEY (a, b), FOREIGN KEY (x) REFERENCES p (y) ON UPDATE SET NULL);",
    "ALTER TABLE t RENAME TO t2 | ADD [COLUMN] c INT | DROP COLUMN c | RENAME COLUMN a TO b | ADD/DROP CONSTRAINT c",
    "ALTER TABLE t ALTER COLUMN c TYPE VARCHAR(40) | SET DEFAULT v | DROP DEFAULT | SET NOT NULL | DROP NOT NULL",
    "DESCRIBE t;  SHOW CREATE TABLE t;  SHOW CONSTRAINTS FROM t;  SHOW INDEXES FROM t;  CREATE INDEX i ON t (col);",
    "CREATE VIEW v AS SELECT ...;  Types: INT BIGINT FLOAT DECIMAL VARCHAR(n) CHAR(n) TEXT BOOLEAN DATE DATETIME",
    "",
    "#Reading data",
    "SELECT [DISTINCT] expr [AS a] FROM t [a] {, t2 | [NATURAL] [LEFT|RIGHT|FULL|CROSS] JOIN t2 ON ... | USING (c)} [WHERE]",
    "       [ORDER BY expr [DESC]] [LIMIT n [OFFSET m]];   UNION [ALL], INTERSECT, EXCEPT between SELECTs",
    "Subqueries: x IN (SELECT ...), NOT IN, EXISTS, NOT EXISTS, x > ALL / ANY (SELECT ...), (SELECT MAX(..)) as a value",
    "FROM (SELECT ...) AS d;  WITH [RECURSIVE] m (cols) AS (...) SELECT ...;  CASE WHEN c THEN a ELSE b END",
    "Window: ROW_NUMBER() RANK() DENSE_RANK() NTILE LAG LEAD SUM/AVG/COUNT(..) OVER (PARTITION BY .. ORDER BY .. [ROWS BETWEEN 2 PRECEDING AND CURRENT ROW])",
    "Operators: + - * / = <> < > <= >= AND OR NOT LIKE [ESCAPE] BETWEEN IN IS [NOT] NULL;  COUNT SUM AVG MIN MAX",
    "Functions: UPPER LOWER LENGTH TRIM CONCAT SUBSTRING REPLACE ABS ROUND FLOOR CEIL MOD COALESCE NULLIF IF NOW YEAR",
    "JSON: JSON_EXTRACT(doc, '$.a[0]')  doc->'$.a'  doc->>'$.a'  JSON_VALID JSON_TYPE JSON_LENGTH JSON_OBJECT JSON_ARRAY;  db.table names",
    "Full-text: WHERE MATCH(title, body) AGAINST('words')  ... AGAINST('+must -not pre* \"exact phrase\"' IN BOOLEAN MODE)",
    "",
    "#Changing data",
    "INSERT INTO t (a, b) VALUES (1, 'x'), (2, 'y');  INSERT INTO t SELECT ...;   all rows or none",
    "UPDATE t SET a = a + 1 WHERE ...;  DELETE FROM t WHERE ...;   constraints checked before writing",
    "",
    "#Transactions and triggers",
    "BEGIN;  COMMIT;  ROLLBACK;  SAVEPOINT s;  ROLLBACK TO s;  CHECKPOINT;",
    "CREATE TRIGGER n {BEFORE|AFTER} {INSERT|UPDATE [OF c]|DELETE} ON t FOR EACH {ROW|STATEMENT} [WHEN (...)]",
    "    BEGIN ...; END   with NEW.col / OLD.col, SET NEW.col = ..., SIGNAL 'message', IF ... THEN ... END IF",
    "CREATE PROCEDURE p([IN] a INT, ...) BEGIN ...; END;   CALL p(1);   DROP PROCEDURE p   (result: the last SELECT)",
    "",
    "#Inside the engine",
    "EXPLAIN SELECT ...  plan with estimated rows;  EXPLAIN ANALYZE SELECT ...  also the actual rows and times",
    "SHOW STATUS  buffer pool hits / misses / CLOCK evictions, log size;  SHOW TRIGGERS",
    "Exercises for Databases 1 and 2: the examples/ folder (01_universita.sql ... 05_bd2_transazioni_trigger.sql)",
};

static void draw_info(AppWindow* app) {
    if (!app->info_page) return;
    PlatformWindow* win = app->win;
    int W = app->win_w, H = app->win_h;
    const char* const* lines = app->info_page == 1 ? ABOUT_LINES : SQL_LINES;
    int n = app->info_page == 1 ? (int)(sizeof(ABOUT_LINES) / sizeof(ABOUT_LINES[0]))
                                : (int)(sizeof(SQL_LINES) / sizeof(SQL_LINES[0]));
    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 190));
    int pw = SV_MIN(860, W - 32), ph = SV_MIN(n * 22 + 110, H - 32);
    Rect r = {(W - pw) / 2, (H - ph) / 2, pw, ph};
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 4, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 200), 12);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 10);
    platform_set_clip(win, r);
    platform_draw_text_ex(win, app->info_page == 1 ? "About SegVault" : "Supported SQL", -1,
                          (Point){r.x + 24, r.y + 18}, TH_TEXT, 16, FONT_UI_BOLD);
    const char* close = "Esc to close \xc2\xb7 wheel to scroll";
    int cw = platform_measure_text_ex(win, close, -1, TH_FONT_SMALL + 1, FONT_UI);
    platform_draw_text_ex(win, close, -1, (Point){r.x + r.w - 24 - cw, r.y + 22}, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
    int vis = SV_MAX(1, (r.h - 80) / 22);
    app->info_scroll = SV_CLAMP(app->info_scroll, 0, SV_MAX(0, n - vis));
    int y = r.y + 60;
    for (int i = app->info_scroll; i < n && i < app->info_scroll + vis; i++, y += 22) {
        const char* l = lines[i];
        if (l[0] == '#') platform_draw_text_ex(win, l + 1, -1, (Point){r.x + 24, y + 4}, TH_ACCENT_TEXT, TH_FONT_SMALL + 1, FONT_UI_BOLD);
        else ui_text_clipped(win, l, r.x + 24, y + 3, r.w - 48, TH_TEXT_MUTED,
                             app->info_page == 2 ? TH_FONT_SMALL + 1 : TH_FONT_UI, app->info_page == 2 ? FONT_MONO : FONT_UI);
    }
    platform_reset_clip(win);
}

// ── import / export su file ─────────────────────────────────────

// legge un file intero (max 256 MB); malloc'd o NULL
static char* read_whole_file(const char* path, size_t* out_len) {
    FILE* f = fopen(path, "rb" SV_FE);
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    char* buf = malloc(cap);
    while (buf) {
        if (n + 1 >= cap) {
            if (cap >= ((size_t)256 << 20)) { free(buf); buf = NULL; errno = EFBIG; break; }
            char* nb = realloc(buf, cap * 2);
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
            cap *= 2;
        }
        size_t got = fread(buf + n, 1, cap - 1 - n, f);
        n += got;
        if (got == 0) {                       // fine del file o errore di lettura: un errore non è un file più corto
            if (ferror(f)) { free(buf); buf = NULL; errno = EIO; }
            break;
        }
    }
    int saved = errno;
    fclose(f);
    errno = saved;
    if (!buf) return NULL;
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

static bool table_exists(const char* name) {
    const char* db = db_current_database();
    if (!db || !db[0]) return false;
    NameList* nl = db_list_tables(db);
    bool found = false;
    for (int i = 0; nl && i < nl->count && !found; i++) found = strcasecmp(nl->names[i], name) == 0;
    db_namelist_free(nl);
    return found;
}

typedef struct { const char* csv; const char* table; bool create; char* sql; CsvImportInfo info; } CsvJob;
static void csv_job(void* a) { CsvJob* j = a; j->sql = csv_to_sql(j->csv, j->table, j->create, 0, &j->info); }

typedef struct { const char* sql; MyImportStats st; char* out; } MyJob;
static void mysql_job(void* a) { MyJob* j = a; j->out = mysql_translate(j->sql, &j->st); }

static bool import_csv(AppWindow* app, const char* path) {
    const char* db = db_current_database();
    if (!db || !db[0]) { set_status(app, STATUS_ERROR, "Select a database first (USE name;) to import into", ""); return true; }
    char* csv = ui_read_file(path, NULL);
    if (!csv) {
        char msg[1200];
        snprintf(msg, sizeof(msg), "Cannot read %s: %s", path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char table[64];
    csv_table_name_from_path(path, table, sizeof(table));
    bool exists = table_exists(table);
    CsvJob cj = { csv, table, !exists, NULL, {0} };
    ui_call(csv_job, &cj);                             // conversione di tutto il file fuori dal thread della UI
    CsvImportInfo info = cj.info;
    char* sql = cj.sql;
    free(csv);
    if (!sql) {
        char msg[400];
        snprintf(msg, sizeof(msg), "CSV import: %s", info.error);
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char label[128];
    snprintf(label, sizeof(label), "Import of %d rows into %s%s", info.rows, table, exists ? " (existing table)" : "");
    run_text(app, sql, 0, false, label);
    return true;
}

static bool g_next_run_import;          // il prossimo run_text viene da un file (dump / script)

// file grandi (dump da centinaia di MB): eseguiti a blocchi, senza caricarli (P4.6). Avanzamento nel riquadro
// d'attesa, Esc annulla; le righe importate fino a un errore restano (come mysql < dump.sql)
#define STREAM_IMPORT_BYTES (16LL << 20)
typedef struct { const char* path; SqlImportProgress p; bool ok; } ImpJob;
static void imp_progress(void* ud, const SqlImportProgress* p) {
    (void)ud;
    atomic_store(&s_prog_done, p->bytes_done);
}
static void import_job(void* a) {
    ImpJob* j = a;
    SqlImportOptions o;
    memset(&o, 0, sizeof(o));
    o.cancel = s_ui_cancel;
    o.progress = imp_progress;
    j->ok = sql_import_file(j->path, &o, &j->p);
}
static bool import_streamed(AppWindow* app, const char* path, long long size) {
    ImpJob* j = calloc(1, sizeof(ImpJob));
    if (!j) { set_status(app, STATUS_ERROR, "Out of memory", ""); return false; }
    j->path = path;
    atomic_store(&s_prog_done, 0);
    atomic_store(&s_prog_total, size);
    ui_call(import_job, j);
    atomic_store(&s_prog_total, 0);
    char msg[1200];
    const SqlImportProgress* p = &j->p;
    if (j->ok)
        snprintf(msg, sizeof(msg), "Import of %.200s: %lld statements%s, %lld rows in %.1f s", base_name(path), p->statements,
                 p->mysql_dump ? " (MySQL dump)" : "", p->rows, p->seconds);
    else if (p->cancelled)
        snprintf(msg, sizeof(msg), "Import of %.200s cancelled after %lld statements (%lld MB): the rows imported so far stay",
                 base_name(path), p->statements, p->bytes_done >> 20);
    else snprintf(msg, sizeof(msg), "Import of %.200s stopped: %.900s", base_name(path), p->error);
    set_status(app, j->ok ? STATUS_OK : STATUS_ERROR, msg, "");
    bool ok = j->ok;
    free(j);
    refresh_tree(app);                                   // tabelle e database nuovi
    return ok;
}

static bool run_file(AppWindow* app, const char* path) {
    {
        FILE* f = fopen(path, "rb");
        long long size = -1;
        if (f) {
#ifdef _WIN32
            if (_fseeki64(f, 0, SEEK_END) == 0) size = _ftelli64(f);
#else
            if (fseeko(f, 0, SEEK_END) == 0) size = (long long)ftello(f);
#endif
            fclose(f);
        }
        if (size >= STREAM_IMPORT_BYTES) return import_streamed(app, path, size);
    }
    char* sql = ui_read_file(path, NULL);
    if (!sql) {
        char msg[1200];
        snprintf(msg, sizeof(msg), "Cannot read %s: %s", path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char label[300];
    if (mysql_looks_like_dump(sql)) {           // dump di MySQL / MariaDB / phpMyAdmin: tradotto prima
        MyJob mj = { sql, {0}, NULL };
        ui_call(mysql_job, &mj);                       // traduzione del dump fuori dal thread della UI
        char* tr = mj.out;
        if (tr) {
            free(sql);
            sql = tr;
            snprintf(label, sizeof(label), "Import of MySQL dump %.200s", base_name(path));
            g_next_run_import = true;
            run_text(app, sql, 0, false, label);
            return true;
        }
    }
    snprintf(label, sizeof(label), "Run of %s", base_name(path));
    g_next_run_import = true;
    run_text(app, sql, 0, false, label);
    return true;
}

// costruzione e scrittura del dump in un thread (CR-A3): solo chiamate al motore e al file, niente widget
typedef struct {
    const char* path;
    char        dbname[128], qdb[SQL_IDENT_MAX];
    char        err[300];                            // perché il file non è stato scritto (sql_dump_database)
    bool        written;
    int         tables;
    long long   rows;
} DumpJob;

static void dump_job(void* arg) {
    DumpJob* j = arg;
    SqlDumpStats st;
    j->written = sql_dump_database(j->dbname, j->path, &st, j->err, sizeof(j->err));
    j->tables = st.tables;
    j->rows = st.rows;
}

// script SQL con struttura e dati di tutte le tabelle del database corrente
static bool dump_database(AppWindow* app, const char* path) {
    const char* db = db_current_database();
    if (!db || !db[0]) { set_status(app, STATUS_ERROR, "No database selected", ""); return true; }
    DumpJob* j = calloc(1, sizeof(DumpJob));
    if (!j) { set_status(app, STATUS_ERROR, "Out of memory", ""); return false; }
    j->path = path;
    snprintf(j->dbname, sizeof(j->dbname), "%s", db);
    // ogni nome tra backtick: il dump si riesegue, un nome come "x; DROP DATABASE y; --" non deve diventare SQL
    // (né andare a capo nel commento della prima riga)
    if (!sql_ident(j->qdb, sizeof(j->qdb), j->dbname)) {
        free(j);
        set_status(app, STATUS_ERROR, "Cannot dump", "the database name has a backtick or a control character");
        return true;
    }
    ui_call(dump_job, j);
    char msg[1300];
    bool ok = j->written;
    if (ok) snprintf(msg, sizeof(msg), "Dump of %s: %d table%s, %lld rows written to %s", j->dbname, j->tables, j->tables == 1 ? "" : "s", j->rows, path);
    else snprintf(msg, sizeof(msg), "Dump not written: %.300s", j->err);
    free(j);
    set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
    return ok;
}

// ── pannello scorciatoie (F1) ───────────────────────────────────

typedef struct { const char* keys; const char* what; } Shortcut;
typedef struct { const char* title; const Shortcut* items; int count; } ShortcutGroup;

static const Shortcut SC_RUN[] = {
    { "F5", "Run script or selection" }, { "Ctrl+Enter", "Run statement under cursor" },
    { "Ctrl+Shift+F", "Format SQL" }, { "Ctrl+Shift+H", "Query history" },
    { "Ctrl+Shift+E", "Explain statement" }, { "Ctrl+Shift+T", "Next color theme" },
    { "Esc / Stop", "Cancel the running query" }, { "Ctrl+,", "Settings" }, { "Ctrl+B", "Show / hide explorer" },
    { "Alt + letter", "Open a menu (File = F, Export = X)" },
};
static const Shortcut SC_FILE[] = {
    { "Ctrl+N", "New script" }, { "Ctrl+O", "Open file" },
    { "Ctrl+S", "Save" }, { "Ctrl+Shift+S", "Save as" },
    { "Ctrl+Shift+D", "SQL editor / schema designer" }, { "Ctrl+Shift+G", "Search in the whole database" }, { "Designer: Enter / Del", "Edit / drop selected table" },
};
static const Shortcut SC_FIND[] = {
    { "Ctrl+F", "Find" }, { "Ctrl+H", "Find and replace" }, { "F3 / Shift+F3", "Next / previous match" },
    { "Alt+C / Alt+W", "Match case / whole word" }, { "Ctrl+G", "Go to line" },
};
static const Shortcut SC_EDIT[] = {
    { "Ctrl+Space", "Autocomplete" }, { "Alt+Up / Down", "Move lines" }, { "Ctrl+D", "Duplicate line" },
    { "Ctrl+Shift+K", "Delete line" }, { "Ctrl+L", "Select line" }, { "Ctrl+/", "Toggle comment" },
    { "Ctrl+Shift+U / U", "Upper / lower case" }, { "Shift+Enter", "New line below" },
    { "Tab / Shift+Tab", "Indent / outdent" }, { "Ctrl+Z / Ctrl+Y", "Undo / redo" },
    { "Ctrl + wheel, Ctrl+0", "Zoom / reset" },
};
static const Shortcut SC_GRID[] = {
    { "Click header", "Sort asc / desc / off" }, { "Double-click / Enter", "View cell value" },
    { "Right-click", "Cell and editor menu" }, { "Ctrl+F (on grid)", "Filter rows" },
    { "Ctrl+C", "Copy cell (or row)" },
    { "Ctrl+Shift+C", "Copy all as TSV" }, { "Ctrl+E", "Export CSV" },
    { "Ctrl+Tab", "Next result tab" },
    { "Double-click border", "Fit column width" },
};

#define SC_GROUP(t, a) { t, a, (int)(sizeof(a) / sizeof(a[0])) }
static const ShortcutGroup SC_GROUPS[] = {
    SC_GROUP("RUN", SC_RUN), SC_GROUP("FILES", SC_FILE), SC_GROUP("FIND", SC_FIND),
    SC_GROUP("EDITING", SC_EDIT), SC_GROUP("RESULTS", SC_GRID),
};

static void draw_help(AppWindow* app) {
    if (!app->help_open) return;
    PlatformWindow* win = app->win;
    int W = app->win_w, H = app->win_h;
    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 200));

    int col_w = 340, row_h = 22, gap = 28;
    int ncols = W >= 2 * col_w + 120 ? 2 : 1;
    int ngroups = (int)(sizeof(SC_GROUPS) / sizeof(SC_GROUPS[0]));
    // colonna sinistra: RUN, FILES, FIND · destra: EDITING, RESULTS
    int split = ncols == 2 ? 3 : ngroups;
    int hcol[2] = {0, 0};
    for (int g = 0; g < ngroups; g++) hcol[g < split ? 0 : 1] += 24 + SC_GROUPS[g].count * row_h + 12;
    int pw = ncols * col_w + (ncols - 1) * gap + 48;
    int ph = SV_MAX(hcol[0], hcol[1]) + 58 + 10;
    Rect r = {(W - pw) / 2, SV_MAX(12, (H - ph) / 2), pw, SV_MIN(ph, H - 24)};
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 4, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 200), 12);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 10);
    platform_set_clip(win, r);

    platform_draw_text_ex(win, "Keyboard shortcuts", -1, (Point){r.x + 24, r.y + 18}, TH_TEXT, 16, FONT_UI_BOLD);
    const char* close = "F1 or Esc to close";
    int cw = platform_measure_text_ex(win, close, -1, TH_FONT_SMALL + 1, FONT_UI);
    platform_draw_text_ex(win, close, -1, (Point){r.x + r.w - 24 - cw, r.y + 22}, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);

    int y0 = r.y + 58;
    int y[2] = {y0, y0};
    for (int g = 0; g < ngroups; g++) {
        int c = g < split ? 0 : 1;
        int x = r.x + 24 + c * (col_w + gap);
        const ShortcutGroup* grp = &SC_GROUPS[g];
        platform_draw_text_ex(win, grp->title, -1, (Point){x, y[c]}, TH_ACCENT_TEXT, TH_FONT_SMALL, FONT_UI_BOLD);
        y[c] += 24;
        for (int i = 0; i < grp->count; i++) {
            Rect kr = {x, y[c], 150, row_h};
            ui_text_clipped(win, grp->items[i].keys, kr.x, ui_text_y(win, kr, TH_FONT_SMALL + 1, FONT_MONO), 150,
                            TH_TEXT, TH_FONT_SMALL + 1, FONT_MONO);
            ui_text_clipped(win, grp->items[i].what, x + 158, ui_text_y(win, kr, TH_FONT_UI, FONT_UI), col_w - 158,
                            TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
            y[c] += row_h;
        }
        y[c] += 12;
    }
    platform_reset_clip(win);
}

// ── layout ───────────────────────────────────────────────────────

// ── toolbar adattiva ─────────────────────────────────────────────

// testo dei pulsanti per livello di compattezza: completo, senza scorciatoia, solo icona
typedef struct { const char* label; const char* hint; bool has_icon; } ToolbarText;

static const ToolbarText TOOLBAR_TEXT[] = {
    { "Run", "F5", true }, { "Run statement", "Ctrl+Enter", true }, { "Commit", NULL, true },
    { "Rollback", NULL, true }, { "Format", "Ctrl+Shift+F", false },
};

static void toolbar_buttons(AppWindow* app, Button** out) {
    out[0] = app->btn_run; out[1] = app->btn_run_current; out[2] = app->btn_commit;
    out[3] = app->btn_rollback; out[4] = app->btn_format;
}

static void apply_toolbar_level(AppWindow* app, int level) {
    Button* b[5];
    toolbar_buttons(app, b);
    for (int i = 0; i < 5; i++) {
        const ToolbarText* t = &TOOLBAR_TEXT[i];
        const char* label = t->label;
        const char* hint  = t->hint;
        if (i == 0 && app->job) { label = "Stop"; hint = "Esc"; }
        if (level >= 2 && t->has_icon) label = "";
        if (level >= 3 && !t->has_icon) label = "Fmt";
        button_set_label(b[i], label);
        button_set_hint(b[i], level == 0 ? hint : NULL);
    }
}

// larghezza del testo nella pillola del database
static int db_pill_text_w(AppWindow* app) {
    const char* db = app->lbl_db_name->text;
    bool has_db = strcmp(db, "no database") != 0;
    int cap = app->compact >= 3 ? 80 : app->compact >= 1 ? 140 : 220;
    return SV_MIN(platform_measure_text_ex(app->win, db, -1, TH_FONT_UI, has_db ? FONT_UI_BOLD : FONT_UI), cap);
}

static int theme_pill_w(AppWindow* app) {
    if (app->compact >= 2) return 44;   // solo campione + freccia
    const Theme* t = theme_get(theme_current());
    return platform_measure_text_ex(app->win, t->name, -1, TH_FONT_UI, FONT_UI) + 58;
}

// spazio occupato a destra (tema, transazione, database) con il livello corrente
static int toolbar_right_w(AppWindow* app) {
    int w = 16 + db_pill_text_w(app) + 46 + 8 + theme_pill_w(app) + 12;
    if (app->in_transaction) w += (app->compact >= 2 ? 22 : 104) + 8;
    return w;
}

static const char* page_label(int page, int level) {
    if (page == PAGE_SQL) return level >= 2 ? "SQL" : "SQL editor";
    return level >= 2 ? "Design" : "Designer";
}

static void layout_toolbar(AppWindow* app) {
    int bh = 32, by = MENUBAR_H + (TOOLBAR_H - bh) / 2;
    Button* b[5];
    toolbar_buttons(app, b);
    for (int level = g_settings.toolbar_style == TOOLBAR_ICONS ? 2 : 0; level <= 3; level++) {
        app->compact = level;
        apply_toolbar_level(app, level);
        int x = SV_MAX(app->side_w, 200) + 14;   // a sinistra c'è il logo
        // selettore di pagina: SQL / Designer
        for (int p = 0; p < 2; p++) {
            const char* lbl = page_label(p, level);
            int w = platform_measure_text_ex(app->win, lbl, -1, TH_FONT_UI, FONT_UI_BOLD) + (level >= 2 ? 20 : 28);
            app->page_tabs[p] = (Rect){x, by, w, bh};
            x += w;
        }
        x += 22;
        for (int i = 0; i < 5; i++) {
            if (app->page == PAGE_DESIGNER && (i == 0 || i == 1 || i == 4)) {   // esecuzione e formattazione: solo nell'editor
                b[i]->base.bounds = (Rect){x, by, 0, 0};
                continue;
            }
            int w = button_preferred_width(b[i], app->win);
            if (level >= 2 && TOOLBAR_TEXT[i].has_icon) w = bh + 2;   // pulsante quadrato con sola icona
            b[i]->base.bounds = (Rect){x, by, w, bh};
            x += w + ((i == 1 || i == 3) ? 22 : 8); // spazio extra tra i gruppi
        }
        if (x + toolbar_right_w(app) <= app->win_w) break;
    }
}

// ── tooltip ──────────────────────────────────────────────────────

#define TIP_DELAY_MS 450
enum { TIP_RUN, TIP_RUN_CURRENT, TIP_COMMIT, TIP_ROLLBACK, TIP_FORMAT, TIP_REFRESH, TIP_THEME, TIP_COUNT };

static const char* TIP_TEXT[TIP_COUNT] = {
    "Run script or selection  \xc2\xb7  F5", "Run statement under cursor  \xc2\xb7  Ctrl+Enter",
    "Commit transaction", "Rollback transaction", "Format SQL  \xc2\xb7  Ctrl+Shift+F",
    "Refresh explorer", "Color theme  \xc2\xb7  Ctrl+Shift+T",
};

static Rect tip_rect_of(AppWindow* app, int t) {
    switch (t) {
        case TIP_RUN:         return app->btn_run->base.bounds;
        case TIP_RUN_CURRENT: return app->btn_run_current->base.bounds;
        case TIP_COMMIT:      return app->btn_commit->base.bounds;
        case TIP_ROLLBACK:    return app->btn_rollback->base.bounds;
        case TIP_FORMAT:      return app->btn_format->base.bounds;
        case TIP_REFRESH:     return app->btn_refresh->base.bounds;
        default:              return app->theme_btn;
    }
}

// i pulsanti con testo e scorciatoia visibili non hanno bisogno del tooltip
static bool tip_needed(AppWindow* app, int t) {
    if (t <= TIP_FORMAT) return app->compact >= 1;
    return true;
}

static void tip_update(AppWindow* app, int mx, int my) {
    int target = -1;
    if (!app->theme_menu_open && !app->help_open)
        for (int t = 0; t < TIP_COUNT && target < 0; t++)
            if (tip_needed(app, t) && rect_has(tip_rect_of(app, t), mx, my)) target = t;
    if (target != app->tip_target) {
        app->tip_target  = target;
        app->tip_since   = platform_time_ms();
        app->tip_visible = false;
    }
}

static void draw_tooltip(AppWindow* app) {
    if (!app->tip_visible || app->tip_target < 0) return;
    PlatformWindow* win = app->win;
    const char* text = TIP_TEXT[app->tip_target];
    if (app->tip_target == TIP_RUN && app->job) text = "Stop the running query  \xc2\xb7  Esc";
    Rect a = tip_rect_of(app, app->tip_target);
    int tw = platform_measure_text_ex(win, text, -1, TH_FONT_SMALL + 1, FONT_UI);
    Rect r = {a.x + a.w / 2 - (tw + 20) / 2, a.y + a.h + 6, tw + 20, 26};
    r.x = SV_CLAMP(r.x, 6, app->win_w - r.w - 6);
    platform_fill_rect_rounded(win, (Rect){r.x - 1, r.y + 2, r.w + 2, r.h + 2}, ui_alpha(TH_BG, 150), 7);
    ui_round_box(win, r, TH_ELEVATED, TH_BORDER_STRONG, 6);
    platform_draw_text_ex(win, text, -1, (Point){r.x + 10, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI)},
                          TH_TEXT, TH_FONT_SMALL + 1, FONT_UI);
}

// ricalcola la posizione e dimensione di tutti i widget in base alle dimensioni correnti della finestra
static void layout_widgets(AppWindow* app) {
    int W = app->win_w;
    int H = app->win_h;

    // sidebar: larghezza scelta dall'utente, ridotta se la finestra è stretta
    if (app->sidebar_w <= 0) app->sidebar_w = SIDEBAR_W;
    app->side_w = g_settings.show_sidebar
                ? SV_CLAMP(app->sidebar_w, SIDEBAR_MIN_W, SV_MAX(SIDEBAR_MIN_W, W - CENTER_MIN_W)) : 0;
    app->footer_h = g_settings.show_footer ? FOOTER_H : 0;
    app->tree->base.visible = app->tree_scroll->base.visible = app->btn_refresh->base.visible = app->side_w > 0;

    // toolbar
    int bh = 32, by = MENUBAR_H + (TOOLBAR_H - bh) / 2;
    layout_toolbar(app);
    app->lbl_db_name->base.bounds = (Rect){W - 210, by, 196, bh};

    // sidebar
    int side_top = TOP_H + SIDEBAR_HEADER_H;
    int side_h   = H - side_top - app->footer_h;
    app->tree->base.bounds        = (Rect){0, side_top, app->side_w - 1, side_h};
    app->tree_scroll->base.bounds = (Rect){app->side_w - 1 - SCROLLBAR_W, side_top, SCROLLBAR_W, side_h};
    app->btn_refresh->base.bounds = (Rect){app->side_w - 38, TOP_H + 5, 28, 28};

    // area centrale: divisa dallo splitter
    int min_y = TOP_H + 90;
    int max_y = H - app->footer_h - STATUSBAR_H - SPLITTER_H - 90;
    if (max_y < min_y) max_y = min_y;
    app->splitter_y = SV_CLAMP(app->splitter_y, min_y, max_y);

    int center_x  = app->side_w;
    int center_w  = W - app->side_w;
    int editor_h  = app->splitter_y - TOP_H;
    int status_y  = app->splitter_y + SPLITTER_H;
    int results_y = status_y + STATUSBAR_H + (app->num_tabs > 1 ? RESULT_TABS_H : 0);
    int results_h = H - app->footer_h - results_y;

    app->editor->base.bounds        = (Rect){center_x, TOP_H, center_w, editor_h};
    app->editor_scroll->base.bounds = (Rect){W - SCROLLBAR_W, TOP_H, SCROLLBAR_W, editor_h};

    app->lbl_status->base.bounds = (Rect){center_x + 112, status_y, center_w - 112 - 260, STATUSBAR_H};
    int hw = button_preferred_width(app->btn_history, app->win);
    app->btn_history->base.bounds = (Rect){W - 12 - hw, status_y + (STATUSBAR_H - 26) / 2, hw, 26};
    int fw = SV_CLAMP(center_w / 4, 150, 230);
    app->filter_input->base.bounds = (Rect){W - 12 - hw - 10 - fw, status_y + (STATUSBAR_H - 26) / 2, fw, 26};

    app->results->base.bounds          = (Rect){center_x, results_y, center_w, results_h};
    app->results_scroll_v->base.bounds = (Rect){W - SCROLLBAR_W, results_y + TABLE_VIEW_HEADER_H,
                                                SCROLLBAR_W, results_h - TABLE_VIEW_HEADER_H - SCROLLBAR_W};
    app->results_scroll_h->base.bounds = (Rect){center_x + app->results->rownum_w, H - app->footer_h - SCROLLBAR_W,
                                                center_w - app->results->rownum_w - SCROLLBAR_W, SCROLLBAR_W};
    layout_bar(app);
}

// ── API pubblica ─────────────────────────────────────────────────

bool app_window_quit_requested(AppWindow* app) { return app && app->quit_requested; }

bool app_window_server_running(AppWindow* app) { return app && server_panel_running(app->server); }

// dall'icona nell'area di notifica: server acceso / spento (la pagina del server mostra l'esito)
void app_window_toggle_server(AppWindow* app) {
    if (!app) return;
    if (server_panel_running(app->server)) { server_panel_stop(app->server); return; }
    if (app->mode != APP_MODE_SERVER) app_window_set_mode(app, APP_MODE_SERVER);
    else server_panel_start(app->server);
}

const char* app_window_dashboard_url(AppWindow* app) { return app ? server_panel_dashboard_url(app->server) : ""; }

AppWindow* app_window_create(PlatformWindow* win, int width, int height) {
    settings_init();
    AppWindow* app = SV_ALLOC(AppWindow);
    if (!app) return NULL;

    app->win    = win;
    if (win) { s_ui_app = app; dbt_set_exec(ui_exec); }
    app->server = server_panel_create(win);
    app->start.hover = -1;
    app->win_w  = width;
    app->win_h  = height;
    app->splitter_y    = TOP_H + (int)((height - TOP_H - FOOTER_H) * 0.52f);
    app->splitter_drag = false;
    app->last_result   = NULL;

    // -- toolbar --
    app->btn_run = button_create(0, 0, 0, 0, "Run", on_run_click, app);
    button_set_style(app->btn_run, BUTTON_STYLE_PRIMARY);
    button_set_icon(app->btn_run, BUTTON_ICON_PLAY, (Color){0, 0, 0, 0});
    button_set_hint(app->btn_run, "F5");

    app->btn_run_current = button_create(0, 0, 0, 0, "Run statement", on_run_current_click, app);
    button_set_icon(app->btn_run_current, BUTTON_ICON_PLAY, TH_ACCENT_TEXT);
    button_set_hint(app->btn_run_current, "Ctrl+Enter");

    app->btn_commit = button_create(0, 0, 0, 0, "Commit", on_commit_click, app);
    button_set_icon(app->btn_commit, BUTTON_ICON_CHECK, TH_SUCCESS);

    app->btn_rollback = button_create(0, 0, 0, 0, "Rollback", on_rollback_click, app);
    button_set_icon(app->btn_rollback, BUTTON_ICON_UNDO, TH_WARNING);

    app->btn_format = button_create(0, 0, 0, 0, "Format", on_format_click, app);
    button_set_hint(app->btn_format, "Ctrl+Shift+F");

    app->lbl_db_name = label_create(0, 0, 0, 0, "", TH_FONT_UI, TH_TEXT);
    app->lbl_db_name->align = LABEL_ALIGN_RIGHT;
    app->lbl_db_name->base.visible = false; // disegnato come "pillola" dalla finestra

    // -- sidebar --
    app->tree = tree_view_create(0, 0, 0, 0);
    app->tree->base.user_data = app;
    app->tree->on_select      = on_tree_select;
    app->tree->on_activate    = on_tree_activate;
    tree_view_refresh(app->tree);

    app->tree_scroll = scrollbar_create(0, 0, 0, 0, SCROLLBAR_VERTICAL);
    app->tree_scroll->base.user_data = app;
    app->tree_scroll->on_scroll = on_tree_scroll;

    app->btn_refresh = button_create(0, 0, 0, 0, "", on_refresh_click, app);
    button_set_style(app->btn_refresh, BUTTON_STYLE_GHOST);
    button_set_icon(app->btn_refresh, BUTTON_ICON_REFRESH, (Color){0, 0, 0, 0});

    // -- editor SQL --
    app->editor = textbox_create(0, 0, 0, 0);
    app->editor->base.user_data = app;
    app->editor->on_execute = on_editor_execute;
    app->editor->win = win;
    textbox_set_text(
        app->editor,
        "-- Welcome to SegVault, a relational database engine written in C.\n"
        "--\n"
        "--   F5            run the whole script, or only the selected text\n"
        "--   Ctrl+Enter    run just the statement under the cursor\n"
        "--   Ctrl+Space    suggest tables, columns and keywords\n"
        "--   Ctrl+,        settings: themes, fonts, editor and safety options\n"
        "--   F1            every keyboard shortcut\n"
        "--\n"
        "-- The example below creates a small database, fills a table and queries it.\n"
        "-- Change it as you like, or start from a blank script with Ctrl+N.\n"
        "--\n"
        "-- Exercises for Databases 1 and 2 (in Italian) are in the examples/ folder:\n"
        "-- open examples/01_universita.sql with Ctrl+O and run it with F5, then 02 ... 05.\n"
        "\n"
        "CREATE DATABASE demo;\n"
        "USE demo;\n"
        "\n"
        "-- The id is assigned automatically; every employee must have a name.\n"
        "CREATE TABLE employees (\n"
        "    id         INT PRIMARY KEY AUTO_INCREMENT,\n"
        "    name       VARCHAR(100) NOT NULL,\n"
        "    department VARCHAR(50),\n"
        "    salary     FLOAT,\n"
        "    active     BOOLEAN\n"
        ");\n"
        "\n"
        "INSERT INTO employees (name, department, salary, active) VALUES ('Alice',  'Engineering', 52000,   1);\n"
        "INSERT INTO employees (name, department, salary, active) VALUES ('Bruno',  'Sales',       38500.5, 1);\n"
        "INSERT INTO employees (name, department, salary, active) VALUES ('Chiara', 'Engineering', 61200,   1);\n"
        "INSERT INTO employees (name, department, salary, active) VALUES ('Davide', 'Sales',       41000,   0);\n"
        "\n"
        "-- Each SELECT opens its own result tab below.\n"
        "SELECT * FROM employees WHERE active = 1 ORDER BY name;\n"
        "\n"
        "SELECT department, COUNT(*) AS people, AVG(salary) AS average_salary\n"
        "FROM employees\n"
        "GROUP BY department\n"
        "ORDER BY department;\n"
    );
    // svuota la cronologia: il testo iniziale non deve essere annullabile
    for (int i = 0; i < app->editor->undo_count; i++) free(app->editor->undo[i].text);
    app->editor->undo_count = 0;
    app->editor->cursor_pos = 0;
    app->editor->sel_anchor = -1;
    app->editor->cursor_line = app->editor->cursor_col = 0;
    app->editor->scroll_x = app->editor->scroll_y = 0;
    textbox_focus(app->editor, true);
    app->editor->on_change = on_editor_change;
    app->editor->on_limit = on_editor_limit;
    app->modified = false;

    app->editor_scroll = scrollbar_create(0, 0, 0, 0, SCROLLBAR_VERTICAL);
    app->editor_scroll->base.user_data = app;
    app->editor_scroll->on_scroll = on_editor_scroll;

    // -- status bar --
    app->lbl_status = label_create(0, 0, 0, 0, "", TH_FONT_UI, TH_TEXT_MUTED);
    app->lbl_status->clip = true;   // testo lungo troncato con "…"
    set_status(app, STATUS_IDLE, "Ready", "");

    // -- risultati --
    app->results = table_view_create(0, 0, 0, 0);
    app->results->base.user_data = app;
    app->results->on_row_activate = on_results_activate;

    app->btn_history = button_create(0, 0, 0, 0, "History", on_history_click, app);
    button_set_style(app->btn_history, BUTTON_STYLE_GHOST);

    app->results_scroll_v = scrollbar_create(0, 0, 0, 0, SCROLLBAR_VERTICAL);
    app->results_scroll_v->base.user_data = app;
    app->results_scroll_v->on_scroll = on_results_scroll_v;

    app->results_scroll_h = scrollbar_create(0, 0, 0, 0, SCROLLBAR_HORIZONTAL);
    app->results_scroll_h->base.user_data = app;
    app->results_scroll_h->on_scroll = on_results_scroll_h;
    app->results_scroll_h->step = 60;

    // -- barra comandi --
    app->bar_input = line_edit_create("Find");
    app->bar_input->base.user_data = app;
    app->bar_input->on_change = on_bar_input_change;
    app->bar_input->win = win;
    app->bar_replace_input = line_edit_create("Replace");
    app->bar_replace_input->win = win;
    app->bar_mode = BAR_NONE;

    app->filter_input = line_edit_create("Filter rows");
    app->filter_input->base.user_data = app;
    app->filter_input->on_change = on_filter_change;
    app->filter_input->win = win;
    app->td = td_create(win);
    app->uv = uv_create(win);
    app->schema = schema_view_create(win);
    app->cell_edit = line_edit_create("");
    if (app->cell_edit) { app->cell_edit->win = win; app->cell_edit->base.visible = false; }
    app->edit_src = app->edit_col = app->draft_src = app->del_src = -1;
    app->filter_input->base.visible = false;
    app->menu_open = app->menu_hover = -1;
    apply_settings(app);

    update_session(app);

    // applica il layout iniziale
    layout_widgets(app);

    return app;
}

static void update_cursor_shape(AppWindow* app, int mx, int my) {
    CursorKind k = CURSOR_ARROW;
    Rect eb = app->editor->base.bounds;
    if (bar_visible(app) && rect_has(app->bar_rect, mx, my)) {
        k = CURSOR_ARROW;
        if (widget_contains_point((Widget*)app->bar_input, mx, my) ||
            (app->bar_replace_input->base.visible && widget_contains_point((Widget*)app->bar_replace_input, mx, my)))
            k = CURSOR_IBEAM;
        for (int i = 0; i < BAR_BTN_COUNT; i++) if (rect_has(app->bar_btn[i], mx, my)) k = CURSOR_HAND;
    } else if (app->sidebar_drag || app->sidebar_hover) {
        k = CURSOR_RESIZE_H;
    } else if (app->splitter_drag || app->splitter_hover) {
        k = CURSOR_RESIZE_V;
    } else if (table_view_hit_resize(app->results, mx, my)) {
        k = CURSOR_RESIZE_H;
    } else if (app->editor->dragging ||
               (widget_contains_point((Widget*)app->editor, mx, my) &&
                mx >= eb.x + app->editor->gutter_w && mx < eb.x + eb.w - SCROLLBAR_W)) {
        k = CURSOR_IBEAM;
    } else {
        Widget* clickable[] = { (Widget*)app->btn_run, (Widget*)app->btn_run_current, (Widget*)app->btn_commit,
                                (Widget*)app->btn_rollback, (Widget*)app->btn_refresh, (Widget*)app->btn_format,
                                (Widget*)app->btn_history };
        for (int i = 0; i < 7; i++)
            if (widget_contains_point(clickable[i], mx, my)) { k = CURSOR_HAND; break; }
        if (rect_has(app->theme_btn, mx, my)) k = CURSOR_HAND;
    }
    platform_set_cursor(app->win, k);
}

// pagina Designer: il diagramma riceve mouse e tastiera della parte centrale; sidebar, toolbar e
// scorciatoie generali restano attive. true = evento consumato.
static bool designer_page_event(AppWindow* app, sEvent* evt) {
    Rect center = { app->side_w + 4, TOP_H, app->win_w - app->side_w - 4, app->win_h - TOP_H - app->footer_h };
    bool mouse = evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_WHEEL;
    if (evt->type == EVT_MOUSE_UP) { schema_action(app, schema_view_event(app->schema, evt)); return false; }
    if (mouse && !app->sidebar_drag && rect_has(center, evt->mouse_x, evt->mouse_y)) {
        if (evt->type == EVT_MOUSE_MOVE) { app->mouse_x = evt->mouse_x; app->mouse_y = evt->mouse_y; app->sidebar_hover = false; }
        if (evt->type == EVT_MOUSE_DOWN && app->job && evt->mouse_button != SV_MOUSE_MIDDLE) { busy_guard(app); return true; }
        schema_action(app, schema_view_event(app->schema, evt));
        return true;
    }
    if (evt->type == EVT_KEY_DOWN || evt->type == EVT_CHAR) {
        if (evt->type == EVT_KEY_DOWN) {
            bool ctrl = evt->modifiers & SV_MOD_CTRL, shift = evt->modifiers & SV_MOD_SHIFT;
            if (evt->key == KEY_F1) return false;
            if (evt->key == KEY_LETTER && ctrl && (evt->character == ',' || evt->character == 'b' ||
                                                   (shift && evt->character == 't') || evt->character == 'o' || evt->character == 'n'))
                return false;
        }
        schema_action(app, schema_view_event(app->schema, evt));
        return true;
    }
    return false;
}

void app_window_handle_event(AppWindow* app, sEvent* evt) {
    if (!app) return;

    // resize: ricalcola il layout
    if (evt->type == EVT_RESIZE) {
        app_window_resize(app, evt->new_width, evt->new_height);
        return;
    }
    if (evt->type == EVT_PAINT) return;

    // scelta iniziale e pannello del server: tutta la finestra è loro
    if (app->mode == APP_MODE_START) {
        if (evt->type == EVT_MOUSE_MOVE) platform_set_cursor(app->win, CURSOR_ARROW);
        ViewAction a = start_screen_event(&app->start, evt);
        if (a == VIEW_OPEN_EDITOR || a == VIEW_OPEN_SERVER) {
            if (app->start.remember) {
                g_settings.startup_mode = a == VIEW_OPEN_SERVER ? START_SERVER : START_EDITOR;
                settings_store(app);
            }
            app_window_set_mode(app, a == VIEW_OPEN_SERVER ? APP_MODE_SERVER : APP_MODE_EDITOR);
        }
        return;
    }
    if (app->mode == APP_MODE_SERVER) {
        if (evt->type == EVT_MOUSE_MOVE) platform_set_cursor(app->win, CURSOR_ARROW);
        if (server_panel_event(app->server, evt) == VIEW_OPEN_EDITOR) app_window_set_mode(app, APP_MODE_EDITOR);
        return;
    }

    sync_scrollbars(app);

    // pannello scorciatoie aperto: qualsiasi tasto o click lo chiude
    if (app->help_open) {
        if (evt->type == EVT_KEY_DOWN || evt->type == EVT_MOUSE_DOWN) app->help_open = false;
        if (evt->type != EVT_MOUSE_MOVE) return;
    }

    // pannelli modali: designer di tabelle, Settings, informazioni
    if (td_is_open(app->td)) { designer_event(app, evt); return; }
    if (app->conf_open) { confirm_event(app, evt); return; }
    if (uv_is_open(app->uv)) { users_event(app, evt); return; }
    if (app->settings_open && evt->type != EVT_MOUSE_UP) { settings_handle_event(app, evt); return; }
    if (app->info_page && evt->type != EVT_MOUSE_UP) {
        if (evt->type == EVT_MOUSE_WHEEL) app->info_scroll -= evt->wheel_delta * 3;
        else if (evt->type == EVT_KEY_DOWN && evt->key == KEY_DOWN) app->info_scroll++;
        else if (evt->type == EVT_KEY_DOWN && evt->key == KEY_UP) app->info_scroll--;
        else if (evt->type == EVT_KEY_DOWN || evt->type == EVT_MOUSE_DOWN) app->info_page = 0;
        if (app->info_scroll < 0) app->info_scroll = 0;
        return;
    }
    if (menubar_handle_event(app, evt)) return;

    // visualizzatore di cella (modale) e menu contestuale
    if (app->cell_open && evt->type != EVT_MOUSE_UP) {
        cell_view_handle_event(app, evt);
        return;
    }
    if (ctx_handle_event(app, evt)) return;

    if (evt->type == EVT_MOUSE_MOVE) {
        app->mouse_x = evt->mouse_x;
        app->mouse_y = evt->mouse_y;
        tip_update(app, evt->mouse_x, evt->mouse_y);
    }
    if (evt->type == EVT_MOUSE_DOWN || evt->type == EVT_KEY_DOWN) {   // qualsiasi azione nasconde il tooltip
        app->tip_visible = false;
        app->tip_since = platform_time_ms() + 100000;
    }
    if (theme_handle_event(app, evt)) {
        if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN)
            platform_set_cursor(app->win, rect_has(app->theme_menu, evt->mouse_x, evt->mouse_y) ||
                                          rect_has(app->theme_btn, evt->mouse_x, evt->mouse_y) ? CURSOR_HAND : CURSOR_ARROW);
        return;
    }

    // selettore di pagina nella toolbar e Ctrl+Shift+D
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT)
        for (int i = 0; i < 2; i++)
            if (rect_has(app->page_tabs[i], evt->mouse_x, evt->mouse_y)) { set_page(app, i); return; }
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_LETTER && (evt->modifiers & SV_MOD_CTRL) &&
        (evt->modifiers & SV_MOD_SHIFT) && evt->character == 'd') {
        set_page(app, app->page == PAGE_SQL ? PAGE_DESIGNER : PAGE_SQL);
        return;
    }
    if (app->page == PAGE_DESIGNER && designer_page_event(app, evt)) return;

    // schede dei risultati
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT) {
        for (int i = 0; i < app->num_tabs; i++)
            if (rect_has(app->tab_rects[i], evt->mouse_x, evt->mouse_y)) { select_result_tab(app, i); return; }
    }
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_TAB && (evt->modifiers & SV_MOD_CTRL) && app->num_tabs > 1) {
        int d = (evt->modifiers & SV_MOD_SHIFT) ? -1 : 1;
        select_result_tab(app, (app->cur_tab + d + app->num_tabs) % app->num_tabs);
        return;
    }

    // -- scorciatoie globali --
    if (evt->type == EVT_KEY_DOWN && evt->key == KEY_F1) {
        app->help_open = true;
        return;
    }
    if (evt->type == EVT_KEY_DOWN) {
        bool ctrl  = evt->modifiers & SV_MOD_CTRL;
        bool shift = evt->modifiers & SV_MOD_SHIFT;
        // Esc ferma la query in esecuzione (se non serve a chiudere popup, barra o selezione)
        if (evt->key == KEY_ESCAPE && app->job && !bar_visible(app) && !app->editor->popup_open &&
            !textbox_has_selection(app->editor)) {
            app_window_cancel(app);
            return;
        }
        if (evt->key == KEY_F5) { app_window_run(app, RUN_SCRIPT); return; }
        if (evt->key == KEY_LETTER && ctrl && !(evt->modifiers & SV_MOD_ALT)) {
            switch (evt->character) {
                case 'f':
                    if (shift) format_sql(app);
                    else if (app->filter_input->base.visible &&
                             (app->results->base.state == WIDGET_STATE_FOCUSED || line_edit_focused(app->filter_input)))
                        filter_focus(app);
                    else bar_open(app, BAR_FIND, false);
                    return;
                case 'h': if (shift) history_toggle(app); else bar_open(app, BAR_FIND, true); return;
                case 'g':
                    if (shift) { ctx_run(app, CTX_SEARCH_DB); return; }
                    bar_open(app, BAR_GOTO, false); return;
                case 't':
                    if (shift) { set_theme(app, (theme_current() + 1) % theme_count(), true); return; }
                    break;
                case 'o': bar_open_file(app, BAR_OPEN); return;
                case ',': settings_open_panel(app); return;
                case 'b': ctx_run(app, CTX_TOGGLE_SIDEBAR); return;

                case 'n': cmd_new(app); return;
                case 'e':
                    if (shift) { ctx_run(app, CTX_EXPLAIN); return; }
                    if (app->results->result && app->results->result->num_cols > 0 &&
                        app->results->msg_kind == TABLE_MSG_NONE) bar_open_file(app, BAR_EXPORT);
                    else set_status(app, STATUS_INFO, "Nothing to export: run a query first", "");
                    return;
                case 's':
                    if (shift || !app->file_path[0]) bar_open_file(app, BAR_SAVE_AS);
                    else save_to(app, app->file_path);
                    return;
                default: break;
            }
        }
        if (evt->key == KEY_F3) {
            if (app->bar_input->text[0]) {
                bar_find(app, shift);
                if (!bar_visible(app)) textbox_set_search(app->editor, NULL, false, false);
            } else {
                bar_open(app, BAR_FIND, false);
            }
            return;
        }
    }
    // popup di autocompletamento: ha la precedenza sul resto (può sporgere sui risultati)
    if ((evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_WHEEL) &&
        textbox_popup_contains(app->editor, evt->mouse_x, evt->mouse_y)) {
        widget_handle_event((Widget*)app->editor, evt);
        platform_set_cursor(app->win, CURSOR_HAND);
        return;
    }
    if (evt->type == EVT_MOUSE_DOWN) app->editor->popup_open = false;

    if (bar_handle_event(app, evt)) {
        if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN) {
            app->mouse_x = evt->mouse_x;
            app->mouse_y = evt->mouse_y;
            update_cursor_shape(app, evt->mouse_x, evt->mouse_y);
        }
        return;
    }
    if (gedit_handle_event(app, evt)) return;
    if (filter_handle_event(app, evt)) {
        if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN)
            platform_set_cursor(app->win, widget_contains_point((Widget*)app->filter_input, evt->mouse_x, evt->mouse_y)
                                          ? CURSOR_IBEAM : CURSOR_ARROW);
        return;
    }
    if (evt->type == EVT_KEY_DOWN) {
        bool editor_focused = app->editor->base.state == WIDGET_STATE_FOCUSED;
        if (evt->key == KEY_ENTER && (evt->modifiers & SV_MOD_CTRL) && !editor_focused) {
            app_window_run(app, RUN_CURRENT);
            return;
        }
    }

    // -- bordo della sidebar (trascinabile) --
    if (evt->type == EVT_MOUSE_MOVE) {
        app->sidebar_hover = app->side_w > 0 && abs(evt->mouse_x - app->side_w) <= 3 &&
                             evt->mouse_y > TOP_H && evt->mouse_y < app->win_h - app->footer_h;
        if (app->sidebar_drag) {
            app->sidebar_w = SV_CLAMP(evt->mouse_x, SIDEBAR_MIN_W, SV_MAX(SIDEBAR_MIN_W, app->win_w - CENTER_MIN_W));
            layout_widgets(app);
            platform_set_cursor(app->win, CURSOR_RESIZE_H);
            return;
        }
    }
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT && app->sidebar_hover) {
        app->sidebar_drag = true;
        return;
    }
    if (evt->type == EVT_MOUSE_UP && app->sidebar_drag) {
        app->sidebar_drag = false;
        return;
    }

    // -- splitter --
    int center_x = app->side_w;
    if (evt->type == EVT_MOUSE_MOVE) {
        app->mouse_x = evt->mouse_x;
        app->mouse_y = evt->mouse_y;
        int sy = app->splitter_y;
        app->splitter_hover = app->page == PAGE_SQL && evt->mouse_x >= center_x &&
                              evt->mouse_y >= sy - 2 && evt->mouse_y <= sy + SPLITTER_H + 2;
    }
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT && app->splitter_hover) {
        app->splitter_drag = true;
        return;
    }
    if (evt->type == EVT_MOUSE_UP && app->splitter_drag) {
        app->splitter_drag = false;
        return;
    }
    if (evt->type == EVT_MOUSE_MOVE && app->splitter_drag) {
        app->splitter_y = evt->mouse_y - SPLITTER_H / 2;
        layout_widgets(app);
        update_cursor_shape(app, evt->mouse_x, evt->mouse_y);
        return;
    }

    // Ctrl+click su un valore di chiave esterna: apre la riga riferita
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT && (evt->modifiers & SV_MOD_CTRL) &&
        !app->job && grid_ready(app) && widget_contains_point((Widget*)app->results, evt->mouse_x, evt->mouse_y)) {
        widget_handle_event((Widget*)app->results, evt);   // seleziona la cella
        if (!fk_follow(app, true, true)) set_status(app, STATUS_INFO, "This value is not a foreign key (Ctrl+click opens the referenced row)", "");
        return;
    }
    if (ctx_try_open(app, evt)) {
        platform_set_cursor(app->win, CURSOR_ARROW);
        return;
    }

    Widget* order[] = {
        (Widget*)app->btn_run, (Widget*)app->btn_run_current, (Widget*)app->btn_commit,
        (Widget*)app->btn_rollback, (Widget*)app->btn_refresh, (Widget*)app->btn_format,
        (Widget*)app->btn_history,
        (Widget*)app->tree_scroll, (Widget*)app->editor_scroll,
        (Widget*)app->results_scroll_v, (Widget*)app->results_scroll_h,
        (Widget*)app->tree, (Widget*)app->editor, (Widget*)app->results,
    };
    int count = (int)(sizeof(order) / sizeof(order[0]));
    if (app->page == PAGE_DESIGNER) {     // senza editor, risultati e pulsanti di esecuzione
        Widget* side[] = { (Widget*)app->btn_commit, (Widget*)app->btn_rollback, (Widget*)app->btn_refresh,
                           (Widget*)app->tree_scroll, (Widget*)app->tree };
        count = (int)(sizeof(side) / sizeof(side[0]));
        for (int i = 0; i < count; i++) order[i] = side[i];
    }

    if (evt->type == EVT_MOUSE_UP) {
        // il rilascio va a tutti: termina qualsiasi trascinamento in corso
        for (int i = 0; i < count; i++) widget_handle_event(order[i], evt);
    } else {
        // smista l'evento ai widget in ordine di priorità (chi è "in primo piano" riceve prima)
        for (int i = 0; i < count; i++)
            if (widget_handle_event(order[i], evt)) break;
    }

    if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_UP)
        update_cursor_shape(app, evt->mouse_x, evt->mouse_y);
}

bool app_window_tick(AppWindow* app, uint64_t now_ms) {
    if (!app) return false;
    if (app->mode == APP_MODE_SERVER) return server_panel_tick(app->server, now_ms);
    if (app->mode == APP_MODE_START) return false;
    if (file_pick_tick(app)) return true;
    bool a = textbox_tick(app->editor, now_ms);
    bool b = line_edit_tick(app->bar_input, now_ms);
    bool c = line_edit_tick(app->bar_replace_input, now_ms);
    c = line_edit_tick(app->filter_input, now_ms) || c;
    if (app->cell_edit && gedit_editing(app)) c = line_edit_tick(app->cell_edit, now_ms) || c;
    c = td_tick(app->td, now_ms) || c;
    c = uv_tick(app->uv, now_ms) || c;
    if (app->page == PAGE_DESIGNER) c = schema_view_tick(app->schema, now_ms) || c;
    // esecuzione in background: completamento e stato con il tempo trascorso
    if (app->job) {
        if (atomic_load(&app->job->done)) {
            finish_run(app);
            return true;
        }
        if (now_ms - app->job_last_status >= 100) {
            app->job_last_status = now_ms;
            char msg[96], meta[48];
            int cur = atomic_load(&app->job->current);
            if (atomic_load(&app->job->cancel))  snprintf(msg, sizeof(msg), "Cancelling\xe2\x80\xa6");
            else if (app->job->total_code > 1)   snprintf(msg, sizeof(msg), "Running statement %d of %d\xe2\x80\xa6",
                                                          SV_MAX(cur, 1), app->job->total_code);
            else                                 snprintf(msg, sizeof(msg), "Running\xe2\x80\xa6");
            snprintf(meta, sizeof(meta), "%.1f s", (now_ms - app->job_started) / 1000.0);
            set_status(app, STATUS_INFO, msg, meta);
            return true;
        }
    }
    bool d = false;
    if (app->tip_target >= 0 && !app->tip_visible && now_ms >= app->tip_since + TIP_DELAY_MS) {
        app->tip_visible = true;
        d = true;
    }
    return a || b || c || d;
}

// ── disegno ──────────────────────────────────────────────────────

static void draw_toolbar(AppWindow* app) {
    PlatformWindow* win = app->win;
    int W = app->win_w;

    platform_fill_rect(win, (Rect){0, MENUBAR_H, W, TOOLBAR_H}, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){0, TOP_H - 1, W, 1}, TH_BORDER);

    // logo e nome
    ui_icon_logo(win, 30, (MENUBAR_H + TOOLBAR_H / 2), 26);
    int ty = ui_text_y(win, (Rect){0, MENUBAR_H, 0, TOOLBAR_H}, 16, FONT_UI_BOLD);
    int nw = platform_draw_text_ex(win, SV_NAME, -1, (Point){52, ty}, TH_TEXT, 16, FONT_UI_BOLD);
    Rect vr = {52 + nw + 8, (MENUBAR_H + TOOLBAR_H / 2) - 9, 0, 18};
    char ver[32];
    snprintf(ver, sizeof(ver), "v%s", SV_VERSION_STR);
    vr.w = platform_measure_text_ex(win, ver, -1, TH_FONT_SMALL, FONT_MONO) + 12;
    platform_fill_rect_rounded(win, vr, TH_ELEVATED, 9);
    platform_draw_text_ex(win, ver, -1, (Point){vr.x + 6, ui_text_y(win, vr, TH_FONT_SMALL, FONT_MONO)},
                          TH_TEXT_DIM, TH_FONT_SMALL, FONT_MONO);

    // selettore di pagina (segmenti)
    {
        Rect a = app->page_tabs[0], b = app->page_tabs[1];
        Rect all = { a.x, a.y, b.x + b.w - a.x, a.h };
        ui_round_box(win, all, TH_ELEVATED, TH_BORDER_STRONG, 8);
        for (int p = 0; p < 2; p++) {
            Rect r = app->page_tabs[p];
            bool on = app->page == p, hov = rect_has(r, app->mouse_x, app->mouse_y);
            Rect in = { r.x + 3, r.y + 3, r.w - 6, r.h - 6 };
            if (on) platform_fill_rect_rounded(win, in, TH_ACCENT_SOFT, 6);
            else if (hov) platform_fill_rect_rounded(win, in, TH_HOVER, 6);
            const char* lbl = page_label(p, app->compact);
            int w = platform_measure_text_ex(win, lbl, -1, TH_FONT_UI, FONT_UI_BOLD);
            platform_draw_text_ex(win, lbl, -1, (Point){r.x + (r.w - w) / 2, ui_text_y(win, r, TH_FONT_UI, FONT_UI_BOLD)},
                                  on ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_UI, FONT_UI_BOLD);
        }
        Rect pb = app->page_tabs[1];
        platform_fill_rect(win, (Rect){pb.x + pb.w + 11, MENUBAR_H + 14, 1, TOOLBAR_H - 28}, TH_BORDER_STRONG);
    }
    Rect rb = app->btn_rollback->base.bounds;
    if (app->page == PAGE_SQL) {
        // separatore tra gruppo "esecuzione" e "transazione"
        Rect rc = app->btn_run_current->base.bounds;
        platform_fill_rect(win, (Rect){rc.x + rc.w + 11, MENUBAR_H + 14, 1, TOOLBAR_H - 28}, TH_BORDER_STRONG);
        platform_fill_rect(win, (Rect){rb.x + rb.w + 11, MENUBAR_H + 14, 1, TOOLBAR_H - 28}, TH_BORDER_STRONG);
        widget_draw((Widget*)app->btn_format, win);
        widget_draw((Widget*)app->btn_run, win);
        widget_draw((Widget*)app->btn_run_current, win);
    }
    widget_draw((Widget*)app->btn_commit, win);
    widget_draw((Widget*)app->btn_rollback, win);

    // pillola del database corrente
    const char* db = app->lbl_db_name->text;
    bool has_db = strcmp(db, "no database") != 0;
    int tw = platform_measure_text_ex(win, db, -1, TH_FONT_UI, has_db ? FONT_UI_BOLD : FONT_UI);
    tw = db_pill_text_w(app);
    Rect pill = {W - 16 - (tw + 46), (MENUBAR_H + TOOLBAR_H / 2) - 15, tw + 46, 30};
    ui_round_box(win, pill, TH_ELEVATED, TH_BORDER_STRONG, 15);
    ui_icon_database(win, pill.x + 18, pill.y + 15, 14, has_db ? TH_ICON_DB : TH_TEXT_FAINT);
    ui_text_clipped(win, db, pill.x + 32, ui_text_y(win, pill, TH_FONT_UI, FONT_UI_BOLD), tw,
                    has_db ? TH_TEXT : TH_TEXT_DIM, TH_FONT_UI, has_db ? FONT_UI_BOLD : FONT_UI);

    int left = pill.x;
    if (app->in_transaction) {
        const char* t = "TRANSACTION";
        bool small = app->compact >= 2;   // solo il pallino
        int w = small ? 22 : platform_measure_text_ex(win, t, -1, TH_FONT_SMALL, FONT_UI_BOLD) + 26;
        Rect b = {pill.x - w - 8, (MENUBAR_H + TOOLBAR_H / 2) - 11, w, 22};
        left = b.x;
        platform_fill_rect_rounded(win, b, TH_WARNING_SOFT, 11);
        ui_circle(win, b.x + 11, b.y + 11, 3, TH_WARNING);
        if (!small)
            platform_draw_text_ex(win, t, -1, (Point){b.x + 19, ui_text_y(win, b, TH_FONT_SMALL, FONT_UI_BOLD)},
                                  TH_WARNING, TH_FONT_SMALL, FONT_UI_BOLD);
    }
    draw_theme_button(app, left - 8);
}

static void draw_sidebar(AppWindow* app) {
    PlatformWindow* win = app->win;
    if (app->side_w <= 0) return;
    Rect hdr = {0, TOP_H, app->side_w - 1, SIDEBAR_HEADER_H};
    platform_fill_rect(win, hdr, TH_SURFACE);
    platform_draw_text_ex(win, "EXPLORER", -1,
                          (Point){18, ui_text_y(win, hdr, TH_FONT_SMALL, FONT_UI_BOLD)},
                          TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    widget_draw((Widget*)app->btn_refresh, win);
    widget_draw((Widget*)app->tree, win);
    widget_draw((Widget*)app->tree_scroll, win);

    // bordo destro della sidebar (evidenziato quando si può trascinare)
    bool active = app->sidebar_drag || app->sidebar_hover;
    platform_fill_rect(win, (Rect){app->side_w - (active ? 2 : 1), TOP_H, active ? 2 : 1,
                                   app->win_h - TOP_H - app->footer_h}, active ? TH_ACCENT : TH_BORDER);
}

static void draw_splitter_and_status(AppWindow* app) {
    PlatformWindow* win = app->win;
    int cx = app->side_w, cw = app->win_w - app->side_w;
    int sy = app->splitter_y;

    // splitter con "maniglia"
    bool active = app->splitter_drag || app->splitter_hover;
    platform_fill_rect(win, (Rect){cx, sy, cw, SPLITTER_H}, TH_SURFACE);
    platform_fill_rect(win, (Rect){cx, sy, cw, 1}, TH_BORDER);
    if (active) platform_fill_rect(win, (Rect){cx, sy + SPLITTER_H / 2 - 1, cw, 2}, ui_alpha(TH_ACCENT, 160));
    int gx = cx + cw / 2;
    for (int i = -1; i <= 1; i++)
        ui_circle(win, gx + i * 8, sy + SPLITTER_H / 2, 2, active ? TH_ACCENT_TEXT : TH_TEXT_FAINT);

    // intestazione risultati
    Rect st = {cx, sy + SPLITTER_H, cw, STATUSBAR_H};
    platform_fill_rect(win, st, TH_SURFACE);
    platform_fill_rect(win, (Rect){cx, st.y + st.h - 1, cw, 1}, TH_BORDER);
    platform_draw_text_ex(win, "RESULTS", -1, (Point){cx + 18, ui_text_y(win, st, TH_FONT_SMALL, FONT_UI_BOLD)},
                          TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);

    Color dot = TH_TEXT_FAINT;
    if (app->status_kind == STATUS_OK)    dot = TH_SUCCESS;
    if (app->status_kind == STATUS_ERROR) dot = TH_ERROR;
    if (app->status_kind == STATUS_INFO)  dot = TH_INFO;
    ui_circle(win, cx + 100, st.y + st.h / 2, 4, dot);

    widget_draw((Widget*)app->btn_history, win);
    if (app->showing_history) {
        Rect hb = app->btn_history->base.bounds;
        platform_fill_rect(win, (Rect){hb.x + 8, hb.y + hb.h, hb.w - 16, 2}, TH_ACCENT);
    }

    // il messaggio ha la precedenza sui dettagli (righe, tempo): se manca spazio i dettagli spariscono
    Rect* lb = &app->lbl_status->base.bounds;
    int right = app->btn_history->base.bounds.x - 14;

    // filtro delle righe: solo con una griglia e abbastanza spazio
    LineEdit* fe = app->filter_input;
    fe->base.visible = grid_ready(app) && cw >= 600;
    if (fe->base.visible) {
        widget_draw((Widget*)fe, win);
        right = fe->base.bounds.x - 14;
    }
    // grafico dei risultati: Chart / Table, Bars / Lines
    app->eb_chart = app->eb_chart_kind = (Rect){0, 0, 0, 0};
    if (!app->showing_history && grid_ready(app) && app->draft_src < 0) {
        int fs = TH_FONT_SMALL + 1, bh = 24, by = st.y + (st.h - bh) / 2;
        const char* labels[2] = { app->chart_on ? "Table" : "Chart", app->chart.line ? "Bars" : "Lines" };
        Rect* rects[2] = { &app->eb_chart, &app->eb_chart_kind };
        for (int i = 0; i < (app->chart_on ? 2 : 1); i++) {
            int bw = platform_measure_text_ex(win, labels[i], -1, fs, FONT_UI) + 20;
            if (right - bw < lb->x + 160) break;
            Rect b = { right - bw, by, bw, bh };
            *rects[i] = b;
            bool hov = rect_has(b, app->mouse_x, app->mouse_y);
            ui_round_box(win, b, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, i == 0 && app->chart_on ? TH_ACCENT : TH_BORDER, 6);
            int tw = platform_measure_text_ex(win, labels[i], -1, fs, FONT_UI);
            platform_draw_text_ex(win, labels[i], -1, (Point){b.x + (bw - tw) / 2, ui_text_y(win, b, fs, FONT_UI)}, TH_TEXT, fs, FONT_UI);
            right = b.x - 8;
        }
    }
    // modifica dei dati: + Row / Save row · Discard, e "Editable" se la griglia si può modificare
    app->eb_add = app->eb_save = app->eb_discard = (Rect){0, 0, 0, 0};
    if (!app->showing_history && !app->chart_on && grid_ready(app) && grid_edit_any(&app->gedit)) {
        int fs = TH_FONT_SMALL + 1, bh = 24, by = st.y + (st.h - bh) / 2;
        const char* labels[2];
        Rect* rects[2];
        int nb = 0;
        if (app->draft_src >= 0) { labels[nb] = "Save row"; rects[nb++] = &app->eb_save; labels[nb] = "Discard"; rects[nb++] = &app->eb_discard; }
        else if (grid_edit_rows_ok(&app->gedit)) { labels[nb] = "+ Row"; rects[nb++] = &app->eb_add; }
        for (int i = nb - 1; i >= 0; i--) {
            bool primary = rects[i] == &app->eb_save;
            int bw = platform_measure_text_ex(win, labels[i], -1, fs, primary ? FONT_UI_BOLD : FONT_UI) + 20;
            if (right - bw < lb->x + 120) break;
            Rect b = { right - bw, by, bw, bh };
            *rects[i] = b;
            bool hov = rect_has(b, app->mouse_x, app->mouse_y);
            if (primary) platform_fill_rect_rounded(win, b, hov ? TH_ACCENT_HOVER : TH_ACCENT, 6);
            else ui_round_box(win, b, hov ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER, 6);
            int tw = platform_measure_text_ex(win, labels[i], -1, fs, primary ? FONT_UI_BOLD : FONT_UI);
            platform_draw_text_ex(win, labels[i], -1, (Point){b.x + (bw - tw) / 2, ui_text_y(win, b, fs, primary ? FONT_UI_BOLD : FONT_UI)},
                                  primary ? TH_ON_ACCENT : TH_TEXT, fs, primary ? FONT_UI_BOLD : FONT_UI);
            right = b.x - 8;
        }
        const char* hint = app->draft_src >= 0 ? "New row" : "Editable";
        int hw = platform_measure_text_ex(win, hint, -1, fs, FONT_UI);
        if (right - hw - 8 > lb->x + 200) {
            platform_draw_text_ex(win, hint, -1, (Point){right - hw, ui_text_y(win, st, fs, FONT_UI)},
                                  app->draft_src >= 0 ? TH_ACCENT_TEXT : TH_TEXT_FAINT, fs, FONT_UI);
            right -= hw + 16;
        }
    }

    char meta_buf[160];
    const char* meta = app->status_meta;
    bool filtered = table_view_filtered(app->results) && grid_ready(app);
    if (filtered) {
        snprintf(meta_buf, sizeof(meta_buf), "%d of %d rows", table_view_row_count(app->results),
                 app->results->result->num_rows);
        meta = meta_buf;
    }
    if (meta[0]) {
        int mw = platform_measure_text_ex(win, meta, -1, TH_FONT_SMALL + 1, FONT_MONO);
        int msg_w = platform_measure_text_ex(win, app->lbl_status->text, -1, TH_FONT_UI, FONT_UI);
        if (right - mw - 16 - lb->x >= SV_MIN(msg_w, 160)) {
            platform_draw_text_ex(win, meta, -1,
                                  (Point){right - mw, ui_text_y(win, st, TH_FONT_SMALL + 1, FONT_MONO)},
                                  filtered ? TH_ACCENT_TEXT : TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_MONO);
            right -= mw + 16;
        }
    }
    lb->w = SV_MAX(0, right - lb->x);
    widget_draw((Widget*)app->lbl_status, win);
}

// schede dei risultati (solo quando un'esecuzione ha prodotto più griglie)
static void draw_result_tabs(AppWindow* app) {
    for (int i = 0; i < MAX_RESULT_TABS; i++) app->tab_rects[i] = (Rect){0, 0, 0, 0};
    if (app->num_tabs <= 1) return;
    PlatformWindow* win = app->win;
    int cx = app->side_w, cw = app->win_w - app->side_w;
    int y = app->splitter_y + SPLITTER_H + STATUSBAR_H;
    platform_fill_rect(win, (Rect){cx, y, cw, RESULT_TABS_H}, TH_SURFACE);
    platform_fill_rect(win, (Rect){cx, y + RESULT_TABS_H - 1, cw, 1}, TH_BORDER);
    int x = cx + 10;
    for (int i = 0; i < app->num_tabs; i++) {
        QueryResult* r = app->tabs[i];
        char label[64];
        snprintf(label, sizeof(label), "Result %d \xc2\xb7 %d row%s", i + 1, r ? r->num_rows : 0,
                 r && r->num_rows == 1 ? "" : "s");
        int tw = platform_measure_text_ex(win, label, -1, TH_FONT_SMALL + 1, FONT_UI);
        Rect t = {x, y + 4, tw + 22, RESULT_TABS_H - 8};
        if (t.x + t.w > cx + cw - 10) break;   // le schede che non entrano restano raggiungibili con Ctrl+Tab
        app->tab_rects[i] = t;
        bool active = i == app->cur_tab;
        bool hover = rect_has(t, app->mouse_x, app->mouse_y);
        if (active || hover) platform_fill_rect_rounded(win, t, active ? TH_ACCENT_SOFT : TH_HOVER, 6);
        platform_draw_text_ex(win, label, -1, (Point){t.x + 11, ui_text_y(win, t, TH_FONT_SMALL + 1, FONT_UI)},
                              active ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_SMALL + 1, active ? FONT_UI_BOLD : FONT_UI);
        x += t.w + 6;
    }
}

static void draw_footer(AppWindow* app) {
    PlatformWindow* win = app->win;
    if (app->footer_h <= 0) return;
    int W = app->win_w, H = app->win_h;
    Rect f = {0, H - FOOTER_H, W, FOOTER_H};
    platform_fill_rect(win, f, TH_SURFACE_2);
    platform_fill_rect(win, (Rect){0, f.y, W, 1}, TH_BORDER);

    int fs = TH_FONT_SMALL + 1;
    int ty = ui_text_y(win, f, fs, FONT_UI);
    int cy = f.y + FOOTER_H / 2;
    char buf[256];

    // -- destra: la variante più ricca che lascia almeno ~45% della larghezza alla parte sinistra --
    TextBox* tb = app->editor;
    int sa, se;
    textbox_get_selection_range(tb, &sa, &se);
    char sel[48] = "";
    if (se > sa) snprintf(sel, sizeof(sel), " (%d selected)", se - sa);
    char variants[3][160];
    snprintf(variants[0], sizeof(variants[0]), "Ln %d, Col %d%s    %d lines    UTF-8    SQL",
             tb->cursor_line + 1, tb->cursor_col + 1, sel, tb->num_lines);
    snprintf(variants[1], sizeof(variants[1]), "Ln %d, Col %d%s", tb->cursor_line + 1, tb->cursor_col + 1, sel);
    snprintf(variants[2], sizeof(variants[2]), "%d:%d", tb->cursor_line + 1, tb->cursor_col + 1);
    const char* help = W >= 700 ? "F1 Shortcuts" : "F1";
    int hw = platform_measure_text_ex(win, help, -1, fs, FONT_UI_BOLD);
    int budget = W - 32 - hw - 22 - W * 45 / 100;
    int v = 0;
    while (v < 2 && platform_measure_text_ex(win, variants[v], -1, fs, FONT_UI) > budget) v++;
    int rw = platform_measure_text_ex(win, variants[v], -1, fs, FONT_UI);
    platform_draw_text_ex(win, help, -1, (Point){W - 16 - hw, ty}, TH_ACCENT_TEXT, fs, FONT_UI_BOLD);
    int right_x = W - 16 - hw - 22 - rw;
    platform_draw_text_ex(win, variants[v], -1, (Point){right_x, ty}, TH_TEXT_DIM, fs, FONT_UI);
    int limit = right_x - 18;   // la parte sinistra non deve superare questo punto

    // -- sinistra, in ordine di importanza: database, file, transazione; il nome del motore solo se c'è posto --
    const char* db = app->lbl_db_name->text;
    const char* fname = app->file_path[0] ? base_name(app->file_path) : "untitled.sql";
    snprintf(buf, sizeof(buf), "%s engine %s", SV_NAME, SV_VERSION_STR);
    int engine_w = 12 + platform_measure_text_ex(win, buf, -1, fs, FONT_UI) + 18;
    int db_w   = 16 + platform_measure_text_ex(win, db, -1, fs, FONT_UI) + 18;
    int file_w = platform_measure_text_ex(win, fname, -1, fs, FONT_UI) + (app->modified ? 14 : 0) + 18;
    int tx_w   = app->in_transaction ? 12 + platform_measure_text_ex(win, "Transaction open", -1, fs, FONT_UI) : 0;
    bool show_engine = 16 + engine_w + db_w + file_w + tx_w <= limit;

    int x = 16;
    if (show_engine) {
        ui_circle(win, x + 3, cy, 3, TH_SUCCESS);
        x += 12;
        x += platform_draw_text_ex(win, buf, -1, (Point){x, ty}, TH_TEXT_DIM, fs, FONT_UI) + 18;
    }
    ui_icon_database(win, x + 6, cy, 11, TH_TEXT_DIM);
    x += 16;
    x += ui_text_clipped(win, db, x, ty, SV_MAX(0, SV_MIN(160, limit - x)), TH_TEXT_MUTED, fs, FONT_UI) + 18;

    // file corrente (● = modifiche non salvate)
    int room = limit - x - (app->modified ? 14 : 0) - (app->in_transaction ? 30 : 0);
    if (room > 30) {
        x += ui_text_clipped(win, fname, x, ty, room, app->file_path[0] ? TH_TEXT_MUTED : TH_TEXT_DIM, fs, FONT_UI);
        if (app->modified) { ui_circle(win, x + 8, cy, 3, TH_ACCENT_TEXT); x += 14; }
        x += 18;
    }
    if (app->in_transaction && x + 12 < limit) {
        ui_circle(win, x + 3, cy, 3, TH_WARNING);
        x += 12;
        ui_text_clipped(win, "Transaction open", x, ty, SV_MAX(0, limit - x), TH_WARNING, fs, FONT_UI);
    }
}

void app_window_draw(AppWindow* app) {
    if (!app) return;
    PlatformWindow* win = app->win;
    if (app->mode == APP_MODE_START) {
        start_screen_draw(&app->start, win, app->win_w, app->win_h, app->data_dir);
        platform_present(win);
        return;
    }
    if (app->mode == APP_MODE_SERVER) {
        server_panel_draw(app->server, app->win_w, app->win_h);
        platform_present(win);
        return;
    }

    sync_scrollbars(app);
    layout_toolbar(app);   // nome del DB, transazione e tema cambiano lo spazio disponibile

    // sfondo generale
    platform_clear(win, TH_BG);

    if (app->page == PAGE_DESIGNER) {
        if (!app->job) schema_view_sync(app->schema);
        schema_view_draw(app->schema, (Rect){app->side_w, TOP_H, app->win_w - app->side_w, app->win_h - TOP_H - app->footer_h});
    } else {
    widget_draw((Widget*)app->editor,           win);
    widget_draw((Widget*)app->editor_scroll,    win);
    if (chart_showing(app)) draw_chart(app);
    else {
    widget_draw((Widget*)app->results,          win);
    if (gedit_editing(app)) {                   // editor della cella sopra la griglia
        gedit_place_editor(app);
        if (app->cell_edit->base.visible) widget_draw((Widget*)app->cell_edit, win);
    }
    widget_draw((Widget*)app->results_scroll_v, win);
    widget_draw((Widget*)app->results_scroll_h, win);
    }
    draw_bar(app);

    draw_splitter_and_status(app);
    draw_result_tabs(app);
    }
    draw_sidebar(app);
    draw_toolbar(app);
    draw_menubar(app);
    draw_footer(app);
    if (app->page == PAGE_SQL) textbox_draw_overlay(app->editor, win, (Rect){0, 0, app->win_w, app->win_h});
    draw_theme_menu(app);
    draw_ctx_menu(app);
    draw_tooltip(app);
    draw_cell_view(app);
    draw_settings(app);
    td_draw(app->td, app->win_w, app->win_h);
    uv_draw(app->uv, app->win_w, app->win_h);
    draw_confirm(app);
    draw_info(app);
    draw_help(app);

    platform_present(win);
}

void app_window_resize(AppWindow* app, int new_w, int new_h) {
    if (!app || new_w <= 0 || new_h <= 0) return;
    // mantieni la proporzione dello splitter
    float ratio = (float)(app->splitter_y - TOP_H) / (float)SV_MAX(1, app->win_h - TOP_H - app->footer_h);
    app->win_w = new_w;
    app->win_h = new_h;

    app->splitter_y = TOP_H + (int)(ratio * (new_h - TOP_H - app->footer_h));
    layout_widgets(app);
}

// ── esecuzione delle query ───────────────────────────────────────

void app_window_run_query(AppWindow* app) {
    app_window_run(app, RUN_SCRIPT);
}

// ── esecuzione in background ─────────────────────────────────────
// Il worker esegue gli statement e accumula i risultati in RunJob senza toccare
// lo stato della GUI; il thread principale (app_window_tick) li mostra a fine corsa.
// Durante l'esecuzione la GUI non chiama il motore (explorer, commit/rollback bloccati).


// "CREATE [OR REPLACE] [DEFINER = ...] PROCEDURE|FUNCTION|EVENT nome": nome in out
static bool routine_name(const char* s, char* out, size_t outsz) {
    const char* p = s;
    int words = 0;
    while (*p && words < 8) {
        while (*p && (isspace((unsigned char)*p) || *p == '=' || *p == '@')) p++;
        if (*p == '`' || *p == '\'' || *p == '"') {              // `root`@`localhost`
            char q = *p++;
            while (*p && *p != q) p++;
            if (*p) p++;
            continue;
        }
        const char* w = p;
        while (*p && (isalnum((unsigned char)*p) || *p == '_')) p++;
        if (p == w) return false;
        words++;
        int wn = (int)(p - w);
        if (words == 1 && !(wn == 6 && !strncasecmp(w, "CREATE", 6))) return false;
        if ((wn == 5 && !strncasecmp(w, "TABLE", 5)) || (wn == 4 && !strncasecmp(w, "VIEW", 4)) ||
            (wn == 5 && !strncasecmp(w, "INDEX", 5)) || (wn == 7 && !strncasecmp(w, "TRIGGER", 7))) return false;
        if ((wn == 9 && !strncasecmp(w, "PROCEDURE", 9)) || (wn == 8 && !strncasecmp(w, "FUNCTION", 8)) ||
            (wn == 5 && !strncasecmp(w, "EVENT", 5))) {
            while (*p && isspace((unsigned char)*p)) p++;
            if (*p == '`') p++;
            const char* nm = p;
            while (*p && (isalnum((unsigned char)*p) || *p == '_' || *p == '.')) p++;
            snprintf(out, outsz, "%.*s", (int)(p - nm), nm);
            return p > nm;
        }
    }
    return false;
}

static void run_worker(void* arg) {
    RunJob* j = (RunJob*)arg;
    for (int i = 0; i < j->n; i++) {
        SqlRange* r = &j->ranges[i];
        if (!r->has_code) continue;
        if (atomic_load(&j->cancel)) { j->cancelled = true; break; }
        int slen = r->end_semi - r->code_start;
        char* stmt = malloc(slen + 1);
        if (!stmt) break;
        memcpy(stmt, j->text + r->code_start, slen);
        stmt[slen] = '\0';
        atomic_store(&j->current, j->executed + 1);

        QueryResult* res = db_execute(stmt);
        j->executed++;
        j->log[j->log_n++] = (RunLog){ stmt, res && res->success,
                                       res ? (res->num_cols > 0 ? res->num_rows : res->rows_affected) : 0,
                                       res ? res->exec_time_ms : 0 };
        char rname[96];
        if (res && !res->success && j->import && routine_name(stmt, rname, sizeof(rname))) {
            // dump con stored procedure / funzioni che il motore non sa ancora eseguire: saltate, l'import continua
            j->routines_skipped++;
            size_t rl = strlen(j->routines);
            if (rl + strlen(rname) + 3 < sizeof(j->routines))
                snprintf(j->routines + rl, sizeof(j->routines) - rl, "%s%s", rl ? ", " : "", rname);
            j->log[j->log_n - 1].ok = false;
            db_result_free(res);
            continue;
        }
        if (!res || !res->success) {
            bool cancelled = res && strcmp(res->error, "Query cancelled") == 0;
            j->nerrors++;
            if (!j->failed) {                 // si tiene il primo errore
                j->failed = res;
                j->failed_idx = j->executed;
                j->failed_offset = r->code_start;
            } else {
                db_result_free(res);
            }
            if (!j->keep_going || cancelled) break;
            continue;
        }
        j->total_ms += res->exec_time_ms;
        if (res->num_cols > 0) {
            if (j->ngrids == MAX_RESULT_TABS) {          // tiene gli ultimi MAX_RESULT_TABS
                db_result_free(j->grids[0]);
                memmove(j->grids, j->grids + 1, sizeof(j->grids[0]) * (MAX_RESULT_TABS - 1));
                j->ngrids--;
            }
            if (!res->sql) {                       // statement d'origine (per rileggere / modificare il risultato)
                size_t sl = (size_t)(r->end - r->code_start);
                res->sql = malloc(sl + 1);
                if (res->sql) { memcpy(res->sql, j->text + r->code_start, sl); res->sql[sl] = '\0'; }
            }
            j->grids[j->ngrids++] = res;
        } else {
            j->affected += res->rows_affected;
            j->changed = true;
            db_result_free(res);
        }
    }
    atomic_store(&j->done, 1);
}

static void job_free(RunJob* j) {
    if (!j) return;
    for (int i = 0; i < j->log_n; i++) free(j->log[i].sql);
    free(j->log);
    free(j->ranges);
    free(j->text);
    for (int i = 0; i < j->ngrids; i++) db_result_free(j->grids[i]);
    if (j->failed) db_result_free(j->failed);
    free(j);
}

// aspetto dei comandi mentre una query è in esecuzione
static void style_run_button(AppWindow* app) {
    Button* b = app->btn_run;
    button_set_style(b, BUTTON_STYLE_PRIMARY);
    if (app->job) {
        button_set_icon(b, BUTTON_ICON_STOP, (Color){0, 0, 0, 0});
        b->color_bg = b->color_border = TH_ERROR;
        b->color_hover   = ui_mix(TH_ERROR, (Color){255, 255, 255, 255}, 0.15f);
        b->color_pressed = ui_mix(TH_ERROR, (Color){0, 0, 0, 255}, 0.15f);
        b->color_text    = (Color){255, 255, 255, 255};
    } else {
        button_set_icon(b, BUTTON_ICON_PLAY, (Color){0, 0, 0, 0});
    }
    bool idle = app->job == NULL;
    button_set_enabled(app->btn_run_current, idle);
    button_set_enabled(app->btn_commit, idle);
    button_set_enabled(app->btn_rollback, idle);
    button_set_enabled(app->btn_refresh, idle);
}

bool app_window_busy(AppWindow* app) { return app && app->job; }

// messaggio standard quando si prova a usare il motore durante un'esecuzione
static bool busy_guard(AppWindow* app) {
    if (!app->job) return false;
    set_status(app, STATUS_INFO, "A query is running \xc2\xb7 press Stop (or Esc) to cancel it", "");
    return true;
}

void app_window_cancel(AppWindow* app) {
    if (!app || !app->job) return;
    atomic_store(&app->job->cancel, 1);
    db_request_cancel();
    set_status(app, STATUS_INFO, "Cancelling\xe2\x80\xa6", "SELECT stops now, other statements finish first");
}

// controlli di Settings > Execution: ritorna il motivo del blocco o NULL
static const char* guard_statement(const char* s, int n) {
    char first[16] = "";
    bool where = false;
    int words = 0;
    for (int i = 0; i < n; ) {
        char c = s[i];
        if (c == '-' && i + 1 < n && s[i + 1] == '-') { while (i < n && s[i] != '\n') i++; continue; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i += 2;
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            i++;
            while (i < n && s[i] != c) { if (s[i] == '\\') i++; i++; }
            i++;
            continue;
        }
        if (isalpha((unsigned char)c) || c == '_') {
            int j = i;
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            if (words++ == 0) snprintf(first, sizeof(first), "%.*s", SV_MIN(j - i, 15), s + i);
            else if (j - i == 5 && !strncasecmp(s + i, "WHERE", 5)) where = true;
            i = j;
            continue;
        }
        i++;
    }
    if (g_settings.safe_updates && !where) {
        if (!strcasecmp(first, "UPDATE")) return "UPDATE without WHERE would change every row";
        if (!strcasecmp(first, "DELETE")) return "DELETE without WHERE would remove every row";
    }
    if (g_settings.confirm_drop) {
        if (!strcasecmp(first, "DROP"))     return "DROP is blocked";
        if (!strcasecmp(first, "TRUNCATE")) return "TRUNCATE is blocked";
    }
    return NULL;
}

// esegue un testo SQL nel thread di lavoro (ne prende la proprietà).
// from_editor: il testo inizia all'offset base dell'editor (gli errori evidenziano la riga);
// altrimenti (import, file eseguito) gli errori indicano solo il numero dello statement.
static void run_text(AppWindow* app, char* text, int base, bool from_editor, const char* label) {
    // una cella in modifica viene chiusa senza salvare: il motore passa all'esecuzione
    if (gedit_editing(app)) edit_end(app);
    TextBox* tb = app->editor;

    // divisione in statement (i ';' dentro stringhe e commenti sono ignorati)
    // al massimo un intervallo per ';' più uno finale: nessun limite fisso al numero di statement
    int max_ranges = 2;
    for (const char* c = text; *c; c++) if (*c == ';') max_ranges++;
    RunJob* j = calloc(1, sizeof(RunJob));
    SqlRange* ranges = malloc(sizeof(SqlRange) * max_ranges);
    if (!j || !ranges) { free(j); free(ranges); free(text); return; }
    j->text = text;
    j->ranges = ranges;
    j->import = g_next_run_import;
    g_next_run_import = false;
    j->n = sql_split(text, (int)strlen(text), ranges, max_ranges);
    for (int i = 0; i < j->n; i++) if (ranges[i].has_code) j->total_code++;
    if (j->total_code == 0) {
        job_free(j);
        set_status(app, STATUS_INFO, "Nothing to run", "");
        return;
    }

    // Settings > Execution: UPDATE/DELETE senza WHERE, DROP/TRUNCATE
    for (int i = 0; i < j->n; i++) {
        SqlRange* r = &ranges[i];
        if (!r->has_code) continue;
        const char* why = guard_statement(text + r->code_start, r->end - r->code_start);
        if (!why) continue;
        int line = 0;
        for (int k = 0; k < r->code_start; k++) if (text[k] == '\n') line++;
        char msg[300], detail[400];
        if (from_editor) {
            line += textbox_line_of_offset(tb, base);
            textbox_set_error_line(tb, line);
            textbox_scroll_to_line(tb, line);
            snprintf(msg, sizeof(msg), "Line %d: %s \xc2\xb7 nothing was executed", line + 1, why);
        } else {
            snprintf(msg, sizeof(msg), "%s \xc2\xb7 nothing was executed", why);
        }
        snprintf(detail, sizeof(detail), "%s. Add a WHERE clause, or turn the protection off in "
                 "Settings \xe2\x80\xba Execution (Ctrl+,).", why);
        show_result(app, NULL);
        table_view_set_message(app->results, TABLE_MSG_ERROR, "Blocked by a safety setting", detail);
        set_status(app, STATUS_ERROR, msg, "");
        job_free(j);
        return;
    }

    j->log = calloc(j->total_code, sizeof(RunLog));
    if (!j->log) { job_free(j); return; }
    j->keep_going = g_settings.on_error == ONERR_CONTINUE;
    snprintf(j->label, sizeof(j->label), "%s", label ? label : "");

    // avvio del thread di lavoro
    textbox_set_error_line(tb, -1);
    db_clear_cancel();
    app->job = j;
    app->job_base_line = from_editor ? textbox_line_of_offset(tb, base) : -1;
    app->job_started = app->job_last_status = platform_time_ms();
    app->job_thread = platform_thread_start(run_worker, j);
    if (!app->job_thread) {          // impossibile creare il thread: esecuzione diretta
        run_worker(j);
    }
    style_run_button(app);
    set_status(app, STATUS_INFO, label && label[0] ? label : "Running\xe2\x80\xa6", "");
}

void app_window_run(AppWindow* app, RunMode mode) {
    if (!app) return;
    if (busy_guard(app)) return;
    TextBox* tb = app->editor;

    // testo da eseguire e suo offset nel documento (per mappare gli errori)
    char* text = NULL;
    int base = 0;
    if (mode == RUN_CURRENT || textbox_has_selection(tb)) {
        base = textbox_get_run_text(tb, &text);
        if (base < 0 || !text) {
            set_status(app, STATUS_INFO, "Nothing to run: the cursor is not on a statement", "");
            return;
        }
    } else {
        text = strdup(textbox_get_text(tb));
        if (!text) return;
    }
    run_text(app, text, base, true, NULL);
}

// a esecuzione terminata (thread principale): cronologia, risultati, errori
static void finish_run(AppWindow* app) {
    RunJob* j = app->job;
    if (app->job_thread) platform_thread_join(app->job_thread);
    app->job_thread = NULL;
    app->job = NULL;
    style_run_button(app);
    schema_view_invalidate(app->schema);

    TextBox* tb = app->editor;
    for (int i = 0; i < j->log_n; i++) history_add(app, j->log[i].sql, j->log[i].ok, j->log[i].rows, j->log[i].ms);

    double wall = (double)(platform_time_ms() - app->job_started);
    char msg[1200], meta[160];
    // annullata davvero solo se uno statement è stato interrotto o saltato: se lo Stop arriva
    // quando tutto è già finito, si mostrano normalmente i risultati
    bool cancelled_select = j->failed && strcmp(j->failed->error, "Query cancelled") == 0;

    if (j->failed_idx > 0 && !cancelled_select && !(j->keep_going && j->executed > j->nerrors)) {
        // errore: evidenzia la riga dello statement nell'editor
        int line = SV_MAX(0, app->job_base_line);
        for (int k = 0; k < j->failed_offset && j->text[k]; k++) if (j->text[k] == '\n') line++;
        const char* err_raw = j->failed ? j->failed->error : "No response from the engine";
        // il motore numera le righe dallo statement ("... (line N)" / "... at line N"):
        // si converte nella riga dell'editor e si toglie dal messaggio
        char err[1024];
        snprintf(err, sizeof(err), "%s", err_raw);
        const char* pats[] = { " (line ", " at line " };
        for (int p = 0; p < 2; p++) {
            char* at = strstr(err, pats[p]);
            int n;
            if (at && sscanf(at + strlen(pats[p]), "%d", &n) == 1 && n >= 1) {
                line += n - 1;
                char* after = at + strlen(pats[p]);
                while (*after >= '0' && *after <= '9') after++;
                if (p == 0 && *after == ')') after++;
                memmove(at, after, strlen(after) + 1);
                break;
            }
        }
        if (app->job_base_line >= 0) {
            textbox_set_error_line(tb, line);
            textbox_scroll_to_line(tb, line);
        }

        char title[128];
        if (j->total_code > 1) snprintf(title, sizeof(title), "Statement %d of %d failed", j->failed_idx, j->total_code);
        else                   snprintf(title, sizeof(title), "Query failed");
        if (app->job_base_line >= 0) snprintf(msg, sizeof(msg), "Line %d: %s", line + 1, err);
        else snprintf(msg, sizeof(msg), "%s%sstatement %d: %s", j->label, j->label[0] ? " failed at " : "Failed at ",
                      j->failed_idx, err);
        snprintf(meta, sizeof(meta), "%d of %d executed", j->failed_idx - 1, j->total_code);
        show_result(app, NULL);
        table_view_set_message(app->results, TABLE_MSG_ERROR, title, err);
        set_status(app, STATUS_ERROR, msg, meta);
    } else if (j->cancelled || cancelled_select) {
        int done_ok = j->executed - (cancelled_select ? 1 : 0);
        snprintf(msg, sizeof(msg), "Cancelled after %d of %d statement%s", done_ok, j->total_code,
                 j->total_code == 1 ? "" : "s");
        snprintf(meta, sizeof(meta), "%.1f s", wall / 1000.0);
        show_result(app, NULL);
        table_view_set_message(app->results, TABLE_MSG_ERROR, "Execution cancelled",
                               "Statements already completed were applied; the rest was not executed.");
        set_status(app, STATUS_INFO, msg, meta);
    } else if (j->ngrids > 0) {
        int ng = j->ngrids;
        QueryResult* grid = j->grids[ng - 1];
        set_result_tabs(app, j->grids, ng, ng - 1);   // la proprietà passa alle schede
        j->ngrids = 0;
        if (ng > 1)          snprintf(msg, sizeof(msg), "%d statements executed \xc2\xb7 %d result sets", j->executed, ng);
        else if (j->executed > 1) snprintf(msg, sizeof(msg), "%d statements executed", j->executed);
        else                 snprintf(msg, sizeof(msg), "%d row%s returned", grid->num_rows, grid->num_rows == 1 ? "" : "s");
        snprintf(meta, sizeof(meta), "%d rows  \xc2\xb7  %d cols  \xc2\xb7  %.1f ms",
                 grid->num_rows, grid->num_cols, j->total_ms);
        set_status(app, STATUS_OK, msg, meta);
    } else {
        show_result(app, NULL);
        char detail[160];
        snprintf(detail, sizeof(detail), "%d row%s affected  \xc2\xb7  %.1f ms",
                 j->affected, j->affected == 1 ? "" : "s", j->total_ms);
        if (j->executed > 1) snprintf(msg, sizeof(msg), "%d statements executed", j->executed);
        else                 snprintf(msg, sizeof(msg), "Query OK");
        table_view_set_message(app->results, TABLE_MSG_OK, msg, detail);
        snprintf(meta, sizeof(meta), "%.1f ms", j->total_ms);
        set_status(app, STATUS_OK, msg, meta);
    }

    if (j->keep_going && j->nerrors > 0 && j->executed > j->nerrors && !j->cancelled) {
        // modalità "continua": risultati mostrati, errori riassunti nello stato
        int line = SV_MAX(0, app->job_base_line);
        for (int k = 0; k < j->failed_offset && j->text[k]; k++) if (j->text[k] == '\n') line++;
        if (app->job_base_line >= 0) { textbox_set_error_line(tb, line); textbox_scroll_to_line(tb, line); }
        snprintf(msg, sizeof(msg), "%d of %d statements failed \xc2\xb7 first at line %d: %s", j->nerrors,
                 j->executed, line + 1, j->failed ? j->failed->error : "?");
        set_status(app, STATUS_ERROR, msg, "");
    } else if (j->label[0] && j->failed_idx == 0 && !j->cancelled && j->routines_skipped) {
        snprintf(msg, sizeof(msg), "%s: done \xc2\xb7 %d statement%s \xc2\xb7 %d stored routine%s not imported "
                 "(DECLARE / functions not supported yet): %s", j->label, j->executed - j->routines_skipped,
                 j->executed - j->routines_skipped == 1 ? "" : "s", j->routines_skipped,
                 j->routines_skipped == 1 ? "" : "s", j->routines);
        set_status(app, STATUS_INFO, msg, "");
        if (app->results->msg_kind != TABLE_MSG_NONE) {   // nessuna griglia: il riepilogo va anche al centro
            char title[160], detail[700];
            snprintf(title, sizeof(title), "Import done \xc2\xb7 %d statements", j->executed - j->routines_skipped);
            snprintf(detail, sizeof(detail), "Tables, views, triggers and data were imported. %d stored procedure%s / "
                     "function%s use statements SegVault does not run yet (DECLARE, RETURN, SELECT ... INTO, loops) "
                     "and were left out: %s.", j->routines_skipped, j->routines_skipped == 1 ? "" : "s",
                     j->routines_skipped == 1 ? "" : "s", j->routines);
            table_view_set_message(app->results, TABLE_MSG_OK, title, detail);
        }
    } else if (j->label[0] && j->failed_idx == 0 && !j->cancelled) {
        snprintf(msg, sizeof(msg), "%s: done \xc2\xb7 %d statement%s", j->label, j->executed, j->executed == 1 ? "" : "s");
        set_status(app, STATUS_OK, msg, "");
    }

    bool changed = j->changed;
    // un dump fermato a metà lascerebbe SET FOREIGN_KEY_CHECKS = 0 nella sessione dell'editor
    if (j->import) db_result_free(ui_exec("SET FOREIGN_KEY_CHECKS = 1"));
    job_free(j);
    db_clear_cancel();

    // aggiornamento nome DB (potrebbe essere cambiato con USE) e albero se il DDL ha modificato la struttura
    update_session(app);
    if (changed) refresh_tree(app);
}

void app_window_destroy(AppWindow* app) {
    if (!app) return;
    if (s_ui_app == app) { s_ui_app = NULL; dbt_set_exec(NULL); }
    server_panel_destroy(app->server);      // prima del motore: le richieste in corso finiscono qui
    app->server = NULL;
    if (app->job) {   // chiusura durante un'esecuzione: annulla e attende il thread prima di chiudere il motore
        atomic_store(&app->job->cancel, 1);
        db_request_cancel();
        if (app->job_thread) platform_thread_join(app->job_thread);
        app->job_thread = NULL;
        finish_run(app);
    }
    for (int i = 0; i < app->num_tabs; i++) db_result_free(app->tabs[i]);
    widget_destroy((Widget*)app->btn_run);
    widget_destroy((Widget*)app->btn_run_current);
    widget_destroy((Widget*)app->btn_commit);
    widget_destroy((Widget*)app->btn_rollback);
    widget_destroy((Widget*)app->btn_refresh);
    widget_destroy((Widget*)app->btn_format);
    widget_destroy((Widget*)app->btn_history);
    for (int i = 0; i < app->history_count; i++) free(app->history[i].sql);
    for (int i = 0; i < app->saved_count; i++) free(app->saved[i].sql);
    widget_destroy((Widget*)app->lbl_db_name);
    widget_destroy((Widget*)app->tree);
    widget_destroy((Widget*)app->tree_scroll);
    widget_destroy((Widget*)app->editor);
    widget_destroy((Widget*)app->editor_scroll);
    widget_destroy((Widget*)app->lbl_status);
    widget_destroy((Widget*)app->results);
    widget_destroy((Widget*)app->results_scroll_v);
    widget_destroy((Widget*)app->results_scroll_h);
    widget_destroy((Widget*)app->bar_input);
    widget_destroy((Widget*)app->bar_replace_input);
    widget_destroy((Widget*)app->filter_input);
    if (app->cell_edit) widget_destroy((Widget*)app->cell_edit);
    td_destroy(app->td);
    uv_destroy(app->uv);
    free(app->conf_sql);
    schema_view_destroy(app->schema);
    for (int c = 0; c < GE_MAX_COLS; c++) free(app->draft_vals[c]);
    free(app);
}

// ── sessione ─────────────────────────────────────────────────────

#define SESSION_TEXT "session.sql"
#define SESSION_META "session.ini"

void app_window_set_data_dir(AppWindow* app, const char* dir) {
    if (!app || !dir) return;
    snprintf(app->data_dir, sizeof(app->data_dir), "%s", dir);
    join_path(app->settings_path, sizeof(app->settings_path), dir, "settings.ini");
    bool have_settings = settings_load(app->settings_path);
    apply_settings(app);
    server_panel_set_paths(app->server, dir, app->settings_path);
    schema_view_set_data_dir(app->schema, dir);
    history_load(app);
    saved_load(app);
    if (!g_settings.restore_session) {
        if (!have_settings) settings_store(app);
        return;
    }

    char path[1100];
    join_path(path, sizeof(path), dir, SESSION_TEXT);
    char* text = read_text_file(path, NULL);
    if (!text) return;   // prima esecuzione: resta lo script di benvenuto

    TextBox* tb = app->editor;
    textbox_replace_text(tb, 0, tb->text_len, text, false);
    free(text);
    // il testo ripristinato non deve essere annullabile
    for (int i = 0; i < tb->undo_count; i++) free(tb->undo[i].text);
    tb->undo_count = 0;

    int cursor = 0, modified = 0;
    join_path(path, sizeof(path), dir, SESSION_META);
    FILE* f = fopen(path, "rb" SV_FE);
    if (f) {
        char line[1200];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (!strncmp(line, "file=", 5))     snprintf(app->file_path, sizeof(app->file_path), "%.1023s", line + 5);
            else if (!strncmp(line, "cursor=", 7))   cursor = atoi(line + 7);
            else if (!strncmp(line, "modified=", 9)) modified = atoi(line + 9);
            else if (!strncmp(line, "font=", 5) && !have_settings) tb->font_size = SV_CLAMP(atoi(line + 5), 10, 28);
            else if (!strncmp(line, "sidebar=", 8)) { app->sidebar_w = atoi(line + 8); layout_widgets(app); }
            else if (!strncmp(line, "theme=", 6) && !have_settings) {
                int ti = theme_find(line + 6);
                if (ti >= 0) set_theme(app, ti, false);
            }
        }
        fclose(f);
    }
    // il file collegato: se la sessione ne ha solo l'inizio (le versioni con il limite di 64 KB aprivano così i file
    // grandi), un Ctrl+S lo troncherebbe. Senza modifiche si ricarica dal disco (intero, se l'editor lo tiene); con
    // modifiche, o se è troppo grande, il testo resta ma il file non si ricollega
    const char* restore_note = "";
    if (app->file_path[0]) {
        bool trunc = false;
        char* disk = read_text_file(app->file_path, &trunc);
        size_t dl = disk ? strlen(disk) : 0;
        bool prefix_only = disk && (trunc || dl > (size_t)tb->text_len) && !strncmp(disk, tb->text, (size_t)tb->text_len);
        if (disk && trunc) {                            // più grande di quanto tiene l'editor: il testo non può essere tutto
            app->file_path[0] = '\0';
            restore_note = " (its file is larger than the editor holds: not linked to it, so saving cannot shorten it)";
        } else if (prefix_only && !modified) {
            textbox_replace_text(tb, 0, tb->text_len, disk, false);
            for (int i = 0; i < tb->undo_count; i++) free(tb->undo[i].text);
            tb->undo_count = 0;
            restore_note = " (the whole file reloaded from disk)";
        } else if (prefix_only && tb->text_len >= 65528 && tb->text_len <= 65535) {
            // (con modifiche: solo se è lungo come i file troncati dal vecchio limite, 64 KB meno BOM e un carattere
            // UTF-8 spezzato; chi ha solo tolto le ultime righe resta collegato al suo file)
            app->file_path[0] = '\0';
            restore_note = " (only the start of the file: not linked to it, so saving cannot shorten it)";
        }
        free(disk);
    }
    tb->cursor_pos = SV_CLAMP(cursor, 0, tb->text_len);
    tb->sel_anchor = -1;
    tb->cursor_line = textbox_line_of_offset(tb, tb->cursor_pos);
    tb->cursor_col = 0;
    for (int i = tb->line_starts[tb->cursor_line]; i < tb->cursor_pos; i++)
        if (((unsigned char)tb->text[i] & 0xC0) != 0x80) tb->cursor_col++;
    tb->pref_col = tb->cursor_col;
    tb->scroll_x = 0;
    tb->scroll_y = SV_MAX(0, tb->cursor_line - 5);
    app->modified = modified != 0;
    if (!have_settings) settings_store(app);   // prima esecuzione con Settings: crea il file
    char note[300];
    snprintf(note, sizeof(note), "Previous session restored%s", restore_note);
    set_status(app, restore_note[0] ? STATUS_INFO : STATUS_IDLE, note, "");
}

// ── modalità: editor SQL / server API ────────────────────────────

void app_window_set_mode(AppWindow* app, AppMode mode) {
    if (!app || mode == app->mode) return;
    if (mode == APP_MODE_SERVER) {
        // il server e l'editor lavorano insieme sullo stesso motore: ogni connessione ha la sua sessione
        // e le transazioni si proteggono con i lock delle tabelle (vedi db_api.h)
        app->menu_open = -1;
        app->ctx_kind = 0;
        app->settings_open = false;
        td_close(app->td);
        app->theme_menu_open = false;
        app->mode = APP_MODE_SERVER;
        if (!server_panel_running(app->server))
            server_panel_start(app->server);  // un errore (es. porta occupata) resta visibile nel pannello
    } else if (mode == APP_MODE_EDITOR) {
        bool was_server = app->mode == APP_MODE_SERVER;
        app->mode = APP_MODE_EDITOR;          // il server resta acceso (si ferma dalla sua pagina)
        update_session(app);                  // le app possono aver cambiato schema e dati
        refresh_tree(app);
        if (was_server && server_panel_running(app->server))
            set_status(app, STATUS_INFO, "The server keeps running: click \"Server\" in the menu bar to see it or stop it", "");
    } else {
        app->mode = mode;
    }
    platform_set_cursor(app->win, CURSOR_ARROW);
}

void app_window_startup(AppWindow* app, int forced) {
    if (!app) return;
    int m = forced >= 0 ? forced : g_settings.startup_mode;
    if (m == START_SERVER) app_window_set_mode(app, APP_MODE_SERVER);
    else if (m == START_ASK) { app->start.hover = -1; app->mode = APP_MODE_START; }
}

void app_window_save_session(AppWindow* app) {
    if (!app || !app->data_dir[0]) return;
    char path[1100];
    join_path(path, sizeof(path), app->data_dir, SESSION_TEXT);
    write_text_file(path, textbox_get_text(app->editor));
    join_path(path, sizeof(path), app->data_dir, SESSION_META);
    char tmp[1110];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb" SV_FE);
    if (!f) return;
    fprintf(f, "file=%s\ncursor=%d\nmodified=%d\nfont=%d\ntheme=%s\nsidebar=%d\n",
            app->file_path, app->editor->cursor_pos, app->modified ? 1 : 0, app->editor->font_size,
            theme_get(theme_current())->name, app->sidebar_w);
    sv_fclose_replace(f, tmp, path);
}
