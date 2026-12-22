#include "../app/i18n.h"
#include "window_int.h"
#include "../app/devtools.h"
#include "../app/sample_db.h"

void refresh_tree(AppWindow* app);
Cell* grid_cell(AppWindow* app);
bool grid_ready(const AppWindow* app);
void update_session(AppWindow* app);
bool busy_guard(AppWindow* app);
void finish_run(AppWindow* app);
void style_run_button(AppWindow* app);
void cell_view_open(AppWindow* app);
void edit_begin(AppWindow* app, const char* initial);
void gedit_refresh(AppWindow* app);
bool gedit_editing(const AppWindow* app);
void edit_end(AppWindow* app);
void run_text(AppWindow* app, char* text, int base, bool from_editor, const char* label);
ExportOptions export_options(const char* table);
bool import_csv(AppWindow* app, const char* path);
bool run_file(AppWindow* app, const char* path);
bool dump_database(AppWindow* app, const char* path);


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

const char* find_db_name(TreeNode* node);

// l'albero segue il database in uso: punto sul suo nodo e selezione spostata lì se era su un altro database
static void sync_tree_db(AppWindow* app) {
    if (!app->tree) return;
    const char* db = db_current_database();
    TreeNode* cur = tree_view_set_current_db(app->tree, db);
    const char* sel_db = app->tree->selected ? find_db_name(app->tree->selected) : NULL;
    if (cur && (!sel_db || strcmp(sel_db, cur->label) != 0)) tree_view_select(app->tree, cur);
}

void update_session(AppWindow* app) {
    const char* db = db_current_database();
    label_set_text(app->lbl_db_name, db && db[0] ? db : "no database");
    if (app->remote) label_set_text(app->lbl_db_name, remote_label(app->remote));   // shortcut: albero, Explain e Designer restano sul motore locale, finché serve un explorer remoto
    sync_tree_db(app);
    // Designer aperto: il diagramma segue il database in uso (click nell'albero, USE, import)
    if (app->schema && app->page == PAGE_DESIGNER && db && db[0] && strcmp(db, schema_view_db(app->schema)) != 0)
        schema_view_show_db(app->schema, db, NULL);
    SessionInfo* s = db_session_info();
    app->in_transaction = s ? s->in_transaction : false;
    if (s) db_session_free(s);
    update_completions(app);
}

void layout_widgets(AppWindow* app);

// imposta i risultati mostrati (uno per scheda); i precedenti vengono liberati dopo aver
// aggiornato la griglia, così la table view non punta mai a memoria liberata
void set_result_tabs(AppWindow* app, QueryResult** rs, int n, int select) {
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

void show_result(AppWindow* app, QueryResult* r) {
    set_result_tabs(app, r ? &r : NULL, r ? 1 : 0, 0);
}

static void select_result_tab(AppWindow* app, int i) {
    if (i < 0 || i >= app->num_tabs || i == app->cur_tab) return;
    app->cur_tab = i;
    app->last_result = app->tabs[i];
    table_view_set_result(app->results, app->last_result);
    gedit_refresh(app);
    QueryResult* r = app->last_result;
    if (r) snprintf(app->status_meta, sizeof(app->status_meta), tr("%d rows  \xc2\xb7  %d cols  \xc2\xb7  %.1f ms"),
                    r->num_rows, r->num_cols, r->exec_time_ms);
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
    snprintf(msg, sizeof(msg), tr("The editor holds up to %d MB of text: that change was not made"), TEXTBOX_MAX_LEN >> 20);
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
void sync_scrollbars(AppWindow* app) {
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
const char* find_db_name(TreeNode* node) {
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
void refresh_tree(AppWindow* app) {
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
            snprintf(msg, sizeof(msg), ok ? tr("Using database %s") : tr("Cannot use database %s"), name);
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

AppWindow* s_ui_app;          // finestra principale (per ui_exec delle funzioni senza app)

static void ui_exec_worker(void* arg) {
    UiExec* u = (UiExec*)arg;
    db_set_thread_cancel(&u->cancel);
    if (u->fn) u->fn(u->arg);
    else u->res = db_execute(u->sql);
    db_set_thread_cancel(NULL);
    atomic_store(&u->done, 1);
}

// avanzamento di un lavoro lungo di ui_call (import in streaming, P4.6): byte fatti / totali, scritti dal thread del
// lavoro e letti dal ridisegno del riquadro; s_ui_cancel = Annulla / Esc del lavoro in corso
atomic_llong s_prog_done, s_prog_total;
atomic_int*  s_ui_cancel;

static void ui_wait_msg(char* msg, size_t n, uint64_t since, bool cancelling) {
    unsigned secs = (unsigned)((platform_time_ms() - since) / 1000);
    long long pd = atomic_load(&s_prog_done), pt = atomic_load(&s_prog_total);
    if (cancelling) snprintf(msg, n, "%s", tr("Cancelling\xe2\x80\xa6"));
    else if (pt > 0) snprintf(msg, n, tr("Importing\xe2\x80\xa6 %lld / %lld MB (%d%%) %us"), pd >> 20, pt >> 20,
                              (int)(pd * 100 / pt), secs);
    else snprintf(msg, n, tr("Waiting for the database\xe2\x80\xa6 %us"), secs);
}

#define UI_WAIT_SUB tr("Another session may hold a lock \xc2\xb7 Esc cancels")

// largo quanto il testo più lungo più il pulsante: le scritte non finiscono sotto Cancel
static Rect ui_wait_box(PlatformWindow* win, int win_w, int win_h, const char* msg, Rect* cancel_btn) {
    int t1 = platform_measure_text_ex(win, msg, -1, TH_FONT_UI, FONT_UI_BOLD);
    int t2 = platform_measure_text_ex(win, UI_WAIT_SUB, -1, TH_FONT_SMALL, FONT_UI);
    int w = 18 + (t1 > t2 ? t1 : t2) + 16 + 96, h = 64;
    if (w < 380) w = 380;
    Rect box = { (win_w - w) / 2, (win_h - h) / 2, w, h };
    if (cancel_btn) *cancel_btn = (Rect){ box.x + box.w - 96, box.y + 16, 80, 32 };
    return box;
}

static void ui_wait_draw(AppWindow* app, int win_w, int win_h, uint64_t since, bool cancelling) {
    PlatformWindow* win = app->win;
    Rect cb;
    char msg[96];
    ui_wait_msg(msg, sizeof(msg), since, cancelling);
    Rect box = ui_wait_box(win, win_w, win_h, msg, &cb);
    ui_round_box(win, (Rect){box.x - 1, box.y - 1, box.w + 2, box.h + 2}, TH_BORDER_STRONG, TH_BORDER_STRONG, 9);
    ui_round_box(win, box, TH_ELEVATED, TH_BORDER, 8);
    int fs = TH_FONT_UI;
    platform_draw_text_ex(win, msg, -1, (Point){box.x + 18, box.y + 14}, TH_TEXT, fs, FONT_UI_BOLD);
    platform_draw_text_ex(win, UI_WAIT_SUB, -1,
                          (Point){box.x + 18, box.y + 36}, TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI);
    ui_round_box(win, cb, cancelling ? TH_ELEVATED_PRESS : TH_ELEVATED_HOVER, TH_BORDER_STRONG, 6);
    int tw = platform_measure_text_ex(win, tr("Cancel"), -1, fs, FONT_UI);
    platform_draw_text_ex(win, tr("Cancel"), -1, (Point){cb.x + (cb.w - tw) / 2, ui_text_y(win, cb, fs, FONT_UI)},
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
void ui_call(void (*fn)(void* arg), void* arg) {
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

void backup_job(void* a) {
    BackupJob* j = a;
    j->ok = j->backup ? db_backup(j->path, j->err, j->errn)
          : j->until ? db_restore_at(j->path, j->until, j->err, j->errn) : db_restore(j->path, j->err, j->errn);
}

// lettura di un file intero in un thread (CR-A3)
char* read_whole_file(const char* path, size_t* out_len);
typedef struct { const char* path; char* data; size_t len; int err; } ReadJob;
static void read_job(void* a) {
    ReadJob* j = a;
    errno = 0;
    j->data = read_whole_file(j->path, &j->len);
    j->err = j->data ? 0 : (errno ? errno : EIO);
}
char* ui_read_file(const char* path, size_t* out_len) {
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
                    char msg[96];
                    ui_wait_msg(msg, sizeof(msg), t0, cancelling);
                    ui_wait_box(app->win, cur_w, cur_h, msg, &cb);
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

// USE / DROP DATABASE tipizzati (CR-M11: il nome non diventa SQL) in un thread, come ui_exec: un lock di un'altra
// sessione non ferma la finestra
typedef struct { const char* db; bool drop, ok; char err[400]; } DbNameJob;
static void db_name_job(void* a) {
    DbNameJob* j = a;
    j->ok = j->drop ? db_drop_database(j->db, j->err, sizeof(j->err)) : db_use(j->db, j->err, sizeof(j->err));
}

bool use_database(AppWindow* app, const char* db) {
    const char* cur = db_current_database();
    if (cur && strcmp(cur, db) == 0) return true;
    DbNameJob j = { db, false, false, "" };
    ui_call(db_name_job, &j);
    update_session(app);
    bool ok = j.ok;
    return ok;
}

// anteprima dei dati di una tabella o vista nella griglia (pagina SQL)
void preview_table(AppWindow* app, const char* db, const char* table) {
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
        snprintf(msg, sizeof(msg), tr("Preview of %.120s"), table);
        snprintf(meta, sizeof(meta), tr("%d rows  \xc2\xb7  %d columns  \xc2\xb7  %.1f ms"),
                 r->num_rows, r->num_cols, r->exec_time_ms);
        set_status(app, STATUS_OK, msg, meta);
    } else {
        snprintf(msg, sizeof(msg), tr("Error: %.240s"), r ? r->error : tr("no response"));
        table_view_set_message(app->results, TABLE_MSG_ERROR, "Preview failed", r ? r->error : "");
        set_status(app, STATUS_ERROR, msg, "");
        if (r) db_result_free(r);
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
    CTX_FK_PARENT, CTX_FK_CHILDREN, CTX_SAVE_QUERY, CTX_SAVED_LIST, CTX_SAVED_EXPORT, CTX_SAVED_IMPORT, CTX_TBL_CHECK, CTX_TBL_ANALYZE, CTX_TBL_OPTIMIZE,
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
    CTX_STOP, CTX_EXPLAIN, CTX_EXPLAIN_STEPS, CTX_BEGIN, CTX_COMMIT, CTX_ROLLBACK,
    CTX_SNIP_SELECT, CTX_SNIP_JOIN, CTX_SNIP_GROUP, CTX_SNIP_INSERT, CTX_SNIP_UPDATE, CTX_SNIP_DELETE, CTX_SNIP_CREATE,
    // Import / Export
    CTX_IMPORT_CSV, CTX_RUN_FILE,
    CTX_EXPORT_CSV, CTX_EXPORT_TSV, CTX_EXPORT_JSON, CTX_EXPORT_MD, CTX_EXPORT_HTML, CTX_EXPORT_SQL, CTX_EXPORT_XLSX, CTX_EXPORT_PDF,
    CTX_COPY_JSON, CTX_COPY_MD, CTX_COPY_SQL, CTX_DUMP_DB, CTX_BACKUP, CTX_RESTORE,
    // struttura ed explorer
    CTX_NEW_TABLE, CTX_EDIT_STRUCTURE, CTX_TREE_BROWSE, CTX_TREE_USE_DB, CTX_TREE_COPY_NAME, CTX_TREE_SELECT_SQL,
    CTX_TREE_DDL, CTX_TREE_DESIGNER, CTX_PAGE_SQL, CTX_PAGE_DESIGNER,
    CTX_SEARCH_DB, CTX_SCHEMA_DIFF, CTX_DB_OVERVIEW, CTX_GRADE, CTX_SEAL, CTX_TRUNCATE_TABLE, CTX_DROP_TABLE, CTX_DROP_DB, CTX_USERS,
    CTX_REMOTE, CTX_REMOTE_OFF,
    // Settings / Help
    CTX_SETTINGS, CTX_SETTINGS_RESET, CTX_SHORTCUTS, CTX_SQL_REFERENCE, CTX_DOCS, CTX_UPDATE, CTX_ABOUT,
    CTX_SAMPLE_UNI, CTX_SAMPLE_SHOP, CTX_SAMPLE_RENTAL,     // nello stesso ordine di sample_db_sql()
    // barra dei menu del pannello server: un comando del pannello per ogni ServerCmd
    CTX_SV_BASE, CTX_SV_LAST = CTX_SV_BASE + SC_COUNT - 1,
    CTX_SV_SQL_EDITOR, CTX_SV_DL_PHP, CTX_SV_DL_COMPOSER, CTX_SV_DL_NODE, CTX_SV_DL_GIT, CTX_SV_DL_VSCODE,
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
    [CTX_EXPLAIN_STEPS] = { "Explain step by step",      NULL },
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
    [CTX_SAVED_EXPORT]  = { "Export saved queries\xe2\x80\xa6", NULL },
    [CTX_SAVED_IMPORT]  = { "Import saved queries\xe2\x80\xa6", NULL },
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
    [CTX_SCHEMA_DIFF]   = { "Compare schema with\xe2\x80\xa6", "" },
    [CTX_REMOTE]        = { "Connect to a MySQL/MariaDB server\xe2\x80\xa6", "" },
    [CTX_REMOTE_OFF]    = { "Disconnect from the server", "" },
    [CTX_DB_OVERVIEW]   = { "Database overview",         NULL },
    [CTX_GRADE]         = { "Grade exercises",           NULL },
    [CTX_SEAL]          = { "Copy exercises for students", NULL },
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
    [CTX_UPDATE]        = { "Update SegVault",           NULL },
    [CTX_ABOUT]         = { "About SegVault",            NULL },
    [CTX_SAMPLE_UNI]    = { "Sample database: university", NULL },
    [CTX_SAMPLE_SHOP]   = { "Sample database: online shop", NULL },
    [CTX_SAMPLE_RENTAL] = { "Sample database: film rental", NULL },
    [CTX_SV_BASE + SC_TOGGLE]      = { "Start server",              NULL },
    [CTX_SV_BASE + SC_RESTART]     = { "Restart server",            NULL },
    [CTX_SV_BASE + SC_COPY_URL]    = { "Copy address",              NULL },
    [CTX_SV_BASE + SC_COPY_LAN]    = { "Copy LAN address",          NULL },
    [CTX_SV_BASE + SC_COPY_MYSQL]  = { "Copy MySQL address",        NULL },
    [CTX_SV_BASE + SC_COPY_TOKEN]  = { "Copy API token",            NULL },
    [CTX_SV_BASE + SC_COPY_ROOTPW] = { "Copy root password",        NULL },
    [CTX_SV_BASE + SC_OPEN_SITE]   = { "Open site in browser",      NULL },
    [CTX_SV_BASE + SC_OPEN_HTTPS]  = { "Open HTTPS site",           NULL },
    [CTX_SV_BASE + SC_OPEN_DASH]   = { "Admin dashboard",           NULL },
    [CTX_SV_BASE + SC_OPEN_MAIL]   = { "Mail inbox",                NULL },
    [CTX_SV_BASE + SC_EDIT_PHPINI] = { "Edit php.ini",              NULL },
    [CTX_SV_BASE + SC_TRUST_CA]    = { "Trust HTTPS certificate",   NULL },
    [CTX_SV_BASE + SC_OPEN_WEB_DIR]  = { "Open web folder",         NULL },
    [CTX_SV_BASE + SC_OPEN_DATA_DIR] = { "Open data folder",        NULL },
    [CTX_SV_BASE + SC_OPEN_SERVER_INI] = { "Open server.ini",       NULL },
    [CTX_SV_BASE + SC_OPEN_IN_EDITOR]  = { "Open web folder in VS Code", NULL },
    [CTX_SV_BASE + SC_TAB_SITES]   = { "Sites",                     NULL },
    [CTX_SV_BASE + SC_TAB_REQ]     = { "Requests",                  NULL },
    [CTX_SV_BASE + SC_TAB_MON]     = { "Monitor",                   NULL },
    [CTX_SV_BASE + SC_LF_ALL]      = { "All requests",              NULL },
    [CTX_SV_BASE + SC_LF_WEB]      = { "Web only",                  NULL },
    [CTX_SV_BASE + SC_LF_PHP]      = { "PHP only",                  NULL },
    [CTX_SV_BASE + SC_LF_API]      = { "API only",                  NULL },
    [CTX_SV_BASE + SC_LF_MYSQL]    = { "MySQL only",                NULL },
    [CTX_SV_BASE + SC_LF_MAIL]     = { "Mail only",                 NULL },
    [CTX_SV_BASE + SC_CLEAR_LOG]   = { "Clear request log",         NULL },
    [CTX_SV_BASE + SC_NEW_SITE]    = { "New site\xe2\x80\xa6",      NULL },
    [CTX_SV_BASE + SC_IMPORT]      = { "Import from XAMPP / Laragon", NULL },
    [CTX_SV_BASE + SC_TOOLS]       = { "Developer tools\xe2\x80\xa6", NULL },
    [CTX_SV_BASE + SC_GET_PHP]     = { "Get PHP",                   NULL },
    [CTX_SV_BASE + SC_RECHECK]     = { "Check tools again",         NULL },
    [CTX_SV_SQL_EDITOR]  = { "Open SQL editor",          NULL },
    [CTX_SV_DL_PHP]      = { "Download PHP",             NULL },
    [CTX_SV_DL_COMPOSER] = { "Download Composer",        NULL },
    [CTX_SV_DL_NODE]     = { "Download Node.js",         NULL },
    [CTX_SV_DL_GIT]      = { "Download Git",             NULL },
    [CTX_SV_DL_VSCODE]   = { "Download VS Code",         NULL },
};

#define CTX_ROW_H 28
#define CTX_SEP_H 9
#define CTX_W     272
#define CTX_MENU_W 300


// ── barra dei menu ───────────────────────────────────────────────

static const int M_FILE[] = { CTX_NEW, CTX_OPEN, CTX_SAVE, CTX_SAVE_AS, CTX_SEP, CTX_RUN_FILE, CTX_SEP, CTX_BACKUP, CTX_RESTORE, CTX_SEP,
                              CTX_SERVER, CTX_SEP, CTX_QUIT };
static const int M_EDIT[] = { CTX_UNDO, CTX_REDO, CTX_SEP, CTX_CUT, CTX_COPY, CTX_PASTE, CTX_SELECT_ALL, CTX_SEP,
                              CTX_FIND, CTX_REPLACE, CTX_GOTO, CTX_SEP, CTX_DUP_LINE, CTX_DEL_LINE, CTX_COMMENT,
                              CTX_UPPER, CTX_LOWER, CTX_SEP, CTX_FORMAT };
static const int M_VIEW[] = { CTX_PAGE_SQL, CTX_PAGE_DESIGNER, CTX_SEP, CTX_TOGGLE_SIDEBAR, CTX_TOGGLE_FOOTER, CTX_TOGGLE_LINENUMS, CTX_TOGGLE_ROWNUMS, CTX_SEP,
                              CTX_ZOOM_IN, CTX_ZOOM_OUT, CTX_ZOOM_RESET, CTX_SEP, CTX_NEXT_THEME, CTX_SEP,
                              CTX_HISTORY, CTX_REFRESH_TREE };
static const int M_QUERY[] = { CTX_RUN, CTX_RUN_STMT, CTX_EXPLAIN, CTX_EXPLAIN_STEPS, CTX_STOP, CTX_SEP, CTX_BEGIN, CTX_COMMIT, CTX_ROLLBACK,
                               CTX_SEP, CTX_SNIP_SELECT, CTX_SNIP_JOIN, CTX_SNIP_GROUP, CTX_SNIP_INSERT, CTX_SNIP_UPDATE,
                               CTX_SNIP_DELETE, CTX_SNIP_CREATE, CTX_SEP, CTX_NEW_TABLE, CTX_EDIT_STRUCTURE, CTX_SEP,
                               CTX_SEARCH_DB, CTX_SCHEMA_DIFF, CTX_DB_OVERVIEW, CTX_SEP, CTX_SAVE_QUERY, CTX_SAVED_LIST,
                               CTX_SAVED_EXPORT, CTX_SAVED_IMPORT, CTX_SEP, CTX_GRADE, CTX_SEAL, CTX_SEP,
                               CTX_REMOTE, CTX_REMOTE_OFF };
static const int M_IMPORT[] = { CTX_IMPORT_CSV, CTX_SEP, CTX_OPEN, CTX_RUN_FILE };
static const int M_EXPORT[] = { CTX_EXPORT_XLSX, CTX_EXPORT_PDF, CTX_EXPORT_CSV, CTX_EXPORT_TSV, CTX_EXPORT_JSON, CTX_EXPORT_MD,
                                CTX_EXPORT_HTML, CTX_EXPORT_SQL, CTX_SEP, CTX_COPY_ALL, CTX_COPY_JSON, CTX_COPY_MD, CTX_COPY_SQL, CTX_SEP,
                                CTX_DUMP_DB };
static const int M_SETTINGS[] = { CTX_SETTINGS, CTX_USERS, CTX_SEP, CTX_NEXT_THEME, CTX_TOGGLE_SIDEBAR, CTX_TOGGLE_FOOTER,
                                  CTX_TOGGLE_LINENUMS, CTX_TOGGLE_ROWNUMS, CTX_SEP, CTX_SETTINGS_RESET };
static const int M_HELP[] = { CTX_SHORTCUTS, CTX_SQL_REFERENCE, CTX_DOCS, CTX_SEP,
                               CTX_SAMPLE_UNI, CTX_SAMPLE_SHOP, CTX_SAMPLE_RENTAL, CTX_SEP, CTX_UPDATE, CTX_ABOUT };

typedef struct { const char* title; const int* items; int n; char key; } MenuDef;
#define MENU(t, a, k) { t, a, (int)(sizeof(a) / sizeof(a[0])), k }
static const MenuDef MENUS[] = {
    MENU("File", M_FILE, 'f'), MENU("Edit", M_EDIT, 'e'), MENU("View", M_VIEW, 'v'), MENU("Query", M_QUERY, 'q'),
    MENU("Import", M_IMPORT, 'i'), MENU("Export", M_EXPORT, 'x'), MENU("Settings", M_SETTINGS, 's'),
    MENU("Help", M_HELP, 'h'),
};

// pannello server: comandi utili a chi sviluppa e fa debug di un sito
#define SV(c) (CTX_SV_BASE + (c))
static const int SM_FILE[] = { SV(SC_OPEN_WEB_DIR), SV(SC_OPEN_IN_EDITOR), SV(SC_OPEN_DATA_DIR), CTX_SEP,
                               SV(SC_OPEN_SERVER_INI), SV(SC_EDIT_PHPINI), CTX_SEP, CTX_SV_SQL_EDITOR, CTX_SEP, CTX_QUIT };
static const int SM_SERVER[] = { SV(SC_TOGGLE), SV(SC_RESTART), CTX_SEP,
                                 SV(SC_OPEN_SITE), SV(SC_OPEN_HTTPS), SV(SC_OPEN_DASH), SV(SC_OPEN_MAIL), CTX_SEP,
                                 SV(SC_COPY_URL), SV(SC_COPY_LAN), SV(SC_COPY_MYSQL), SV(SC_COPY_TOKEN), SV(SC_COPY_ROOTPW), CTX_SEP,
                                 SV(SC_TRUST_CA) };
static const int SM_VIEW[] = { SV(SC_TAB_REQ), SV(SC_TAB_MON), SV(SC_TAB_SITES), CTX_SEP,
                               SV(SC_LF_ALL), SV(SC_LF_WEB), SV(SC_LF_PHP), SV(SC_LF_API), SV(SC_LF_MYSQL), SV(SC_LF_MAIL), CTX_SEP,
                               SV(SC_CLEAR_LOG) };
static const int SM_SITES[] = { SV(SC_NEW_SITE), SV(SC_IMPORT) };
static const int SM_TOOLS[] = { SV(SC_TOOLS), SV(SC_GET_PHP), SV(SC_RECHECK), CTX_SEP,
                                CTX_SV_DL_PHP, CTX_SV_DL_COMPOSER, CTX_SV_DL_NODE, CTX_SV_DL_GIT, CTX_SV_DL_VSCODE };
static const int SM_SETTINGS[] = { CTX_SETTINGS, CTX_NEXT_THEME };
static const int SM_HELP[] = { CTX_DOCS, CTX_SQL_REFERENCE, CTX_SEP, CTX_UPDATE, CTX_ABOUT };
#undef SV
static const MenuDef SMENUS[] = {
    MENU("File", SM_FILE, 'f'), MENU("Server", SM_SERVER, 'r'), MENU("View", SM_VIEW, 'v'), MENU("Sites", SM_SITES, 'i'),
    MENU("Tools", SM_TOOLS, 't'), MENU("Settings", SM_SETTINGS, 's'), MENU("Help", SM_HELP, 'h'),
};
#define MENU_COUNT_ED ((int)(sizeof(MENUS) / sizeof(MENUS[0])))
#define MENU_COUNT_SV ((int)(sizeof(SMENUS) / sizeof(SMENUS[0])))
#define MENU_COUNT (app->mode == APP_MODE_SERVER ? MENU_COUNT_SV : MENU_COUNT_ED)
#define CUR_MENUS  (app->mode == APP_MODE_SERVER ? SMENUS : MENUS)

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
    if (a >= CTX_SV_BASE && a <= CTX_SV_LAST) { int chk; return server_panel_cmd_state(app->server, (ServerCmd)(a - CTX_SV_BASE), &chk); }
    if (a >= CTX_SV_SQL_EDITOR && a <= CTX_SV_DL_VSCODE) return true;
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
        case CTX_RUN: case CTX_RUN_STMT: case CTX_EXPLAIN: case CTX_EXPLAIN_STEPS: case CTX_RUN_FILE: case CTX_IMPORT_CSV:
        case CTX_SAMPLE_UNI: case CTX_SAMPLE_SHOP: case CTX_SAMPLE_RENTAL: case CTX_GRADE: case CTX_SEAL: return idle;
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
        case CTX_REMOTE: return idle && !app->remote;
        case CTX_REMOTE_OFF: return idle && app->remote;
        case CTX_SEARCH_DB: case CTX_SCHEMA_DIFF: case CTX_DB_OVERVIEW: { char d[64]; return idle && design_db(app, d, sizeof(d)); }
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
    if (a >= CTX_SV_BASE && a <= CTX_SV_LAST) {
        int chk;
        server_panel_cmd_state(app->server, (ServerCmd)(a - CTX_SV_BASE), &chk);
        return chk;
    }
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
    if (a == CTX_RUN && textbox_has_selection(app->editor)) return tr("Run selection");
    if (a == CTX_SV_BASE + SC_TOGGLE && server_panel_running(app->server)) return tr("Stop server");
    if (a == CTX_EDIT_STRUCTURE && app->job == NULL) {     // il nome della tabella: si vede su cosa agisce
        static char lbl[120];
        char d[64], t[64];
        if (design_table(app, d, sizeof(d), t, sizeof(t))) { snprintf(lbl, sizeof(lbl), tr("Structure of %.60s\xe2\x80\xa6"), t); return lbl; }
    }
    if (a == CTX_NEW_TABLE && app->job == NULL && app->ctx_kind != CTXK_TREE) {
        static char lbl[120];
        char d[64];
        if (design_db(app, d, sizeof(d))) { snprintf(lbl, sizeof(lbl), tr("New table in %.60s\xe2\x80\xa6"), d); return lbl; }
    }
    return tr(CTX_INFO[a].label);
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
    for (int i = 0; i < app->ctx_count; i++) {      // largo quanto la voce più lunga, come la disegna draw_ctx_menu
        int a = app->ctx_items[i];
        if (a == CTX_SEP) continue;
        const char* keys = CTX_INFO[a].keys;
        int need = 8 + (kind == CTXK_MENU ? 30 : 12) + platform_measure_text_ex(app->win, ctx_label(app, a), -1, TH_FONT_UI, FONT_UI)
                 + 12 + (keys ? platform_measure_text_ex(app->win, keys, -1, TH_FONT_SMALL, FONT_UI) + 12 : 0);
        w = SV_MAX(w, need);
    }
    w = SV_MIN(w, SV_MAX(CTX_W, app->win_w - 8));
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
    static const int TREE_DB[] = { CTX_TREE_DESIGNER, CTX_TREE_USE_DB, CTX_DB_OVERVIEW, CTX_SEARCH_DB, CTX_SCHEMA_DIFF, CTX_NEW_TABLE, CTX_SEP,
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
    ctx_open_items(app, CTXK_MENU, CUR_MENUS[i].items, CUR_MENUS[i].n, t.x, MENUBAR_H - 1);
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

void draw_ctx_menu(AppWindow* app) {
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

void draw_menubar(AppWindow* app) {
    PlatformWindow* win = app->win;
    int W = app->win_w;
    if (app->ctx_kind != CTXK_MENU) app->menu_open = -1;
    platform_fill_rect(win, (Rect){0, 0, W, MENUBAR_H}, TH_SURFACE);
    platform_fill_rect(win, (Rect){0, MENUBAR_H - 1, W, 1}, TH_BORDER);
    int x = 8;
    for (int i = 0; i < MENU_COUNT; i++) {
        int tw = platform_measure_text_ex(win, tr(CUR_MENUS[i].title), -1, TH_FONT_UI, FONT_UI);
        Rect t = {x, 3, tw + 20, MENUBAR_H - 6};
        app->menu_rects[i] = t;
        bool open = app->menu_open == i;
        bool hover = rect_has(t, app->mouse_x, app->mouse_y);
        if (open)       platform_fill_rect_rounded(win, t, TH_ACCENT_SOFT, 5);
        else if (hover) platform_fill_rect_rounded(win, t, TH_ELEVATED_HOVER, 5);
        platform_draw_text_ex(win, tr(CUR_MENUS[i].title), -1, (Point){t.x + 10, ui_text_y(win, t, TH_FONT_UI, FONT_UI)},
                              open ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_UI, FONT_UI);
        x += t.w + 2;
    }
    // a destra: passaggio Server / Database, uguale in entrambe le modalità (il server resta acceso)
    int right = W - 12;
    {
        const char* lbl[2] = { tr("Server"), tr("Database") };
        int fs = TH_FONT_SMALL + 1, h = MENUBAR_H - 8, w[2];
        for (int i = 0; i < 2; i++) w[i] = platform_measure_text_ex(win, lbl[i], -1, fs, FONT_UI_BOLD) + (i == 0 ? 34 : 22);
        Rect all = { right - w[0] - w[1], 4, w[0] + w[1], h };
        app->mode_tabs[0] = app->mode_tabs[1] = (Rect){0, 0, 0, 0};
        if (all.x > x + 20) {
            ui_round_box(win, all, TH_ELEVATED, TH_BORDER, h / 2);
            int tx = all.x;
            for (int i = 0; i < 2; i++) {
                Rect r = { tx, all.y, w[i], h };
                bool on = (app->mode == APP_MODE_SERVER) == (i == 0), hov = rect_has(r, app->mouse_x, app->mouse_y);
                if (on) platform_fill_rect_rounded(win, (Rect){r.x + 2, r.y + 2, r.w - 4, r.h - 4}, TH_ACCENT_SOFT, (h - 4) / 2);
                else if (hov) platform_fill_rect_rounded(win, (Rect){r.x + 2, r.y + 2, r.w - 4, r.h - 4}, TH_HOVER, (h - 4) / 2);
                int lx = r.x + 11;
                if (i == 0) {
                    ui_circle(win, r.x + 14, r.y + h / 2, 4, server_panel_running(app->server) ? TH_SUCCESS : TH_TEXT_FAINT);
                    lx = r.x + 23;
                }
                platform_a11y_node(win, A11Y_TAB, lbl[i], NULL, r, on ? A11Y_SELECTED : 0);
                platform_draw_text_ex(win, lbl[i], -1, (Point){lx, ui_text_y(win, r, fs, FONT_UI_BOLD)},
                                      on ? TH_ACCENT_TEXT : TH_TEXT_MUTED, fs, FONT_UI_BOLD);
                app->mode_tabs[i] = r;
                tx += w[i];
            }
            right = all.x - 14;
        }
    }
    if (app->mode == APP_MODE_SERVER) return;      // il pannello server mostra già stato e indirizzi
    // file aperto e modifiche non salvate
    char name[300];
    snprintf(name, sizeof(name), "%.200s%s", app->file_path[0] ? base_name(app->file_path) : "untitled.sql",
             app->modified ? "  \xe2\x97\x8f" : "");
    int nw = platform_measure_text_ex(win, name, -1, TH_FONT_SMALL + 1, FONT_UI);
    if (right - nw > x + 20)
        platform_draw_text_ex(win, name, -1, (Point){right - nw, ui_text_y(win, (Rect){0, 0, 0, MENUBAR_H}, TH_FONT_SMALL + 1, FONT_UI)},
                              TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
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

ExportOptions export_options(const char* table) {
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
    snprintf(what, sizeof(what), tr("%d rows as %s"), table_view_row_count(app->results), export_format_name(f));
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
    if (!copy) { snprintf(err, errn, tr("Out of memory")); return 0; }
    for (const char* p = copy; (p = strstr(p, ";\n")); p += 2) (*total)++;
    for (char* p = copy; p; ) {
        char* e = strstr(p, ";\n");
        if (e) *e = '\0';
        QueryResult* r = ui_exec(p);
        bool ok = r && r->success;
        if (!ok) snprintf(err, errn, "%.380s", r ? r->error : tr("no response"));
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
        snprintf(msg, sizeof(msg), tr("Using database %s"), name);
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
                if (done > 0) snprintf(full, sizeof(full), tr("Statement %d of %d failed (the previous ones were applied): %.380s"), done + 1, total, err);
                else snprintf(full, sizeof(full), "%.450s", err);
                schema_view_exec_done(sv, false, full);
                set_status(app, STATUS_ERROR, full, "");
            }
            break;
        }
        case SCV_QUERY: {   // query builder: la SELECT va nell'editor, l'utente la rilegge e la esegue
            if (busy_guard(app)) break;
            use_database(app, schema_view_db(sv));
            char* sql = strdup(schema_view_sql(sv));
            if (!sql) break;
            size_t n = strlen(sql);
            while (n && sql[n - 1] == '\n') sql[--n] = '\0';
            set_page(app, PAGE_SQL);
            editor_append(app, sql);
            free(sql);
            set_status(app, STATUS_OK, "SELECT written into the editor: review it, then run it", "");
            layout_widgets(app);
            break;
        }
        default: break;
    }
}

// ── pannello utenti ─────────────────────────────────────────────

// operazione della scheda dei siti (creazione, versione di PHP, rimozione) in un thread
typedef struct { SitesView* v; bool ok; char err[400]; } SitesJob;
static void sites_job(void* a) { SitesJob* j = a; j->ok = j->v && sites_view_apply(j->v, j->err, sizeof(j->err)); }

// risultato di un evento o di un comando del pannello server
static void server_view_action(AppWindow* app, ViewAction va) {
    if (va == VIEW_OPEN_EDITOR) app_window_set_mode(app, APP_MODE_EDITOR);
    else if (va == VIEW_SITES_APPLY) {             // scheda dei siti: file e database in un thread (ui_call)
        SitesJob j = { server_panel_sites(app->server), false, "" };
        ui_call(sites_job, &j);
        sites_view_done(j.v, j.ok, j.err);
        server_panel_after_sites(app->server);
    }
}

// operazione del pannello utenti in un thread (un lock di un'altra sessione non ferma la finestra)
typedef struct { UsersView* uv; bool ok; char err[400]; } UvJob;
static void uv_job(void* a) { UvJob* j = a; j->ok = uv_apply(j->uv, j->err, sizeof(j->err)); }

static void users_event(AppWindow* app, sEvent* evt) {
    switch (uv_event(app->uv, evt)) {
        case UV_CLOSE: uv_close(app->uv); break;
        case UV_EXEC: {
            if (busy_guard(app)) break;
            UvJob j = { app->uv, false, "" };
            ui_call(uv_job, &j);                                  // la GUI è l'amministratore
            uv_exec_done(app->uv, j.ok, j.ok ? "Saved" : j.err);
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
    app->conf_open = sql != NULL || drop_db;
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
    if (n >= 0) snprintf(rows, sizeof(rows), tr("%lld row%s"), n, n == 1 ? "" : "s");
    else snprintf(rows, sizeof(rows), tr("rows"));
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
        snprintf(app->conf_title, sizeof(app->conf_title), tr("Drop table %.60s?"), table);
        if (refs) snprintf(app->conf_text, sizeof(app->conf_text), tr("The table and its %s are deleted; %d foreign key%s pointing to it removed."),
                           rows, refs, refs == 1 ? "" : "s");
        else snprintf(app->conf_text, sizeof(app->conf_text), tr("The table and its %s are deleted."), rows);
        snprintf(app->conf_btn, sizeof(app->conf_btn), tr("Drop table"));
        snprintf(app->conf_done, sizeof(app->conf_done), tr("Table %.60s dropped"), table);
    } else {
        char q[SQL_IDENT_MAX];
        sql = sql_ident(q, sizeof(q), table) ? malloc(SQL_IDENT_MAX + 32) : NULL;
        if (sql) snprintf(sql, SQL_IDENT_MAX + 32, "TRUNCATE TABLE %s", q);
        snprintf(app->conf_title, sizeof(app->conf_title), tr("Empty table %.60s?"), table);
        snprintf(app->conf_text, sizeof(app->conf_text), tr("All its %s are deleted; the structure stays."), rows);
        snprintf(app->conf_btn, sizeof(app->conf_btn), "%s", tr("Empty"));
        snprintf(app->conf_done, sizeof(app->conf_done), tr("Table %.60s emptied"), table);
    }
    confirm_open(app, db, sql, false);
}

static void confirm_drop_db(AppWindow* app, const char* db) {
    NameList* t = db_list_tables(db);
    int n = t ? t->count : 0;
    if (t) db_namelist_free(t);
    snprintf(app->conf_title, sizeof(app->conf_title), tr("Drop database %.60s?"), db);
    snprintf(app->conf_text, sizeof(app->conf_text), tr("Its %d table%s and all their data are deleted. This cannot be undone."), n, n == 1 ? "" : "s");
    snprintf(app->conf_btn, sizeof(app->conf_btn), "%s", tr("Drop database"));
    snprintf(app->conf_done, sizeof(app->conf_done), tr("Database %.60s dropped"), db);
    confirm_open(app, db, NULL, true);                          // db_drop_database: nessun SQL composto qui
}

static void confirm_run(AppWindow* app) {
    app->conf_open = false;
    if ((!app->conf_sql && !app->conf_drop_db) || busy_guard(app)) return;
    if (!app->conf_drop_db && !use_database(app, app->conf_db)) { set_status(app, STATUS_ERROR, "Cannot use the database", app->conf_db); return; }
    int total = 1, done = 0;
    char err[400] = "";
    if (app->conf_drop_db) {
        DbNameJob j = { app->conf_db, true, false, "" };
        ui_call(db_name_job, &j);
        done = j.ok;
        snprintf(err, sizeof(err), "%s", j.err);
    } else done = exec_statements(app->conf_sql, &total, err, sizeof(err));
    app->conf_drop_db = false;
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

void draw_confirm(AppWindow* app) {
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
    int cw = platform_measure_text_ex(win, tr("Cancel"), -1, TH_FONT_UI, FONT_UI);
    platform_draw_text_ex(win, tr("Cancel"), -1, (Point){app->conf_cancel.x + (90 - cw) / 2, ui_text_y(win, app->conf_cancel, TH_FONT_UI, FONT_UI)},
                          TH_TEXT, TH_FONT_UI, FONT_UI);
    platform_fill_rect_rounded(win, app->conf_ok, ho ? ui_mix(TH_ERROR, TH_TEXT, 0.15f) : TH_ERROR, 6);
    platform_draw_text_ex(win, app->conf_btn, -1, (Point){app->conf_ok.x + 15, ui_text_y(win, app->conf_ok, TH_FONT_UI, FONT_UI_BOLD)},
                          TH_ON_ACCENT, TH_FONT_UI, FONT_UI_BOLD);
}

// testo in fondo all'editor (su righe nuove), con il cursore alla fine
void editor_append(AppWindow* app, const char* text) {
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
        if (!ok) snprintf(err, sizeof(err), "%.380s", r ? r->error : tr("no response"));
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
        snprintf(msg, sizeof(msg), is_new ? tr("Table %.60s created") : tr("Structure of %.60s updated"), name);
        snprintf(meta, sizeof(meta), tr("%d statement%s"), total, total == 1 ? "" : "s");
        set_status(app, STATUS_OK, msg, meta);
        return;
    }
    if (done > 0) {     // una parte è stata applicata: il modulo riparte dalla struttura attuale
        char full[460];
        snprintf(full, sizeof(full), tr("Statement %d of %d failed (the previous ones were applied): %.380s"), done + 1, total, err);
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

void settings_store(AppWindow* app);
void apply_settings(AppWindow* app);
void settings_open_panel(AppWindow* app);

// azioni del menu contestuale divise in tre gruppi (CR-M6: prima un solo switch di 320 righe); false = non è del gruppo
// griglia dei risultati, filtri, editor
static bool ctx_run_grid_editor(AppWindow* app, int a, TableView* tv) {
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
            snprintf(what, sizeof(what), tr("%d value%s"), nr, nr == 1 ? "" : "s");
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
        case CTX_SAVED_EXPORT: bar_open_file(app, BAR_SAVED_EXPORT); break;
        case CTX_SAVED_IMPORT: bar_open_file(app, BAR_SAVED_IMPORT); break;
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
        default: return false;
    }
    return true;
}

// esecuzione, modelli di SQL, file, celle, albero degli oggetti
static bool ctx_run_query_file_tree(AppWindow* app, int a, TableView* tv) {
    switch (a) {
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
        case CTX_EXPLAIN_STEPS: {   // DI2: il piano in ordine di esecuzione, con una frase semplice per ogni passo
            char* stmt = NULL;
            if (textbox_get_run_text(app->editor, &stmt) < 0 || !stmt) {
                set_status(app, STATUS_INFO, "Put the cursor on a SELECT to explain it", "");
                free(stmt);
                break;
            }
            char err[420] = "";
            QueryResult* r = dbt_plan_steps(stmt, err, sizeof(err));
            free(stmt);
            if (!r) { set_status(app, STATUS_ERROR, err, ""); break; }
            for (int i = 0; i < r->num_rows; i++) r->rows[i].cells[2].value = (char*)tr(r->rows[i].cells[2].value);
            set_page(app, PAGE_SQL);
            show_result(app, r);
            set_status(app, STATUS_OK, "Query plan, step by step", "Steps run from top to bottom; Actual rows are counted while it runs");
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
                snprintf(msg, sizeof(msg), ok ? tr("Using database %.100s") : tr("Cannot use database %.100s"), d);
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
        case CTX_SCHEMA_DIFF: {                          // AP2: il database scelto è il modello, la barra chiede l'altro
            char d[64];
            if (!design_db(app, d, sizeof(d))) break;
            snprintf(app->search_db, sizeof(app->search_db), "%s", d);
            set_page(app, PAGE_SQL);
            bar_open(app, BAR_SCHEMA_DIFF, false);
            break;
        }
        case CTX_REMOTE:                                 // AP1: l'editor esegue sul server indicato nella barra
            set_page(app, PAGE_SQL);
            bar_open(app, BAR_REMOTE, false);
            break;
        case CTX_REMOTE_OFF:
            remote_close(app->remote);
            app->remote = NULL;
            update_session(app);
            set_status(app, STATUS_OK, "Disconnected: the editor runs on SegVault again", "");
            break;
        default: return false;
    }
    return true;
}

// pagine, esportazioni, impostazioni, aiuto
static bool ctx_run_view_settings(AppWindow* app, int a, TableView* tv) {
    switch (a) {
        case CTX_DB_OVERVIEW: {
            char d[64];
            if (!design_db(app, d, sizeof(d)) || !use_database(app, d)) break;
            QueryResult* r = dbt_overview(d);
            set_page(app, PAGE_SQL);
            show_result(app, r);
            char msg[160], meta[64];
            snprintf(msg, sizeof(msg), tr("Overview of %.60s: rows, keys, relationships and space of every table"), d);
            snprintf(meta, sizeof(meta), tr("%d tables"), r && r->num_rows ? r->num_rows - 1 : 0);
            set_status(app, STATUS_OK, msg, meta);
            break;
        }
        case CTX_GRADE: {   // DI1: confronta il risultato di ogni risposta con quello della query attesa
            char err[400] = "";
            int ok = 0, tot = 0;
            QueryResult* r = dbt_grade(textbox_get_text(app->editor), &ok, &tot, err, sizeof(err));
            if (!r) { set_status(app, STATUS_ERROR, err, ""); break; }
            // esito e "Grade" tradotti: i valori stanno nel blocco delle celle (db_row_set), il testo del catalogo è statico
            for (int i = 0; i < r->num_rows; i++) r->rows[i].cells[2].value = (char*)tr(r->rows[i].cells[2].value);
            if (r->num_rows > 0) r->rows[r->num_rows - 1].cells[1].value = (char*)tr("Grade");   // i titoli degli esercizi restano come scritti
            set_page(app, PAGE_SQL);
            show_result(app, r);
            char msg[160], meta[64];
            snprintf(msg, sizeof(msg), tr("%d of %d exercises correct"), ok, tot);
            meta[0] = '\0';
            if (tot > 0) snprintf(meta, sizeof(meta), tr("grade %d/30"), (ok * 60 + tot) / (2 * tot));
            set_status(app, ok == tot ? STATUS_OK : STATUS_INFO, msg, meta);
            break;
        }
        case CTX_SEAL: {
            char err[400] = "";
            char* text = dbt_seal(textbox_get_text(app->editor), err, sizeof(err));
            if (!text) { set_status(app, STATUS_ERROR, err, ""); break; }
            cmd_new_text(app, text);
            free(text);
            set_status(app, STATUS_OK, "Copy for students: the expected queries are now -- @hash lines",
                        "Save it and hand it out; Query > Grade exercises grades their answers");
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
        case CTX_UPDATE:        update_start(app, true); break;
        case CTX_ABOUT:         app->info_page = 1; app->info_scroll = 0; break;
        case CTX_SAMPLE_UNI: case CTX_SAMPLE_SHOP: case CTX_SAMPLE_RENTAL: {
            char* sql = strdup(sample_db_sql(a - CTX_SAMPLE_UNI));   // run_text ne prende la proprietà
            if (!sql) break;
            char label[200];
            snprintf(label, sizeof(label), tr("Run of %s"), tr(CTX_INFO[a].label));
            g_next_run_import = true;
            run_text(app, sql, 0, false, label);
            break;
        }
        case CTX_DOCS:
            if (platform_open_url(SV_DOCS_URL)) set_status(app, STATUS_INFO, "Documentation opened in the browser", SV_DOCS_URL);
            else {
                platform_set_clipboard(app->win, SV_DOCS_URL);
                set_status(app, STATUS_ERROR, "Cannot open the browser: the address is in the clipboard", SV_DOCS_URL);
            }
            break;
        default: return false;
    }
    return true;
}

static void ctx_run(AppWindow* app, int a) {
    TableView* tv = app->results;
    if (!ctx_enabled(app, a)) return;
    if (a >= CTX_SV_BASE && a <= CTX_SV_LAST) {
        server_view_action(app, server_panel_command(app->server, (ServerCmd)(a - CTX_SV_BASE)));
        return;
    }
    if (a == CTX_SV_SQL_EDITOR) { app_window_set_mode(app, APP_MODE_EDITOR); return; }
    if (a >= CTX_SV_DL_PHP && a <= CTX_SV_DL_VSCODE) {
        const char* url = devtools_url(a - CTX_SV_DL_PHP);
        if (url && !platform_open_url(url)) platform_set_clipboard(app->win, url);
        return;
    }
    if (ctx_run_grid_editor(app, a, tv) ||
        ctx_run_query_file_tree(app, a, tv) ||
        ctx_run_view_settings(app, a, tv)) return;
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
            if (CUR_MENUS[i].key == (char)evt->character) {
                menu_open_at(app, i);
                ctx_move_hover(app, +1);
                return true;
            }
        return false;
    }
    if (evt->type != EVT_MOUSE_DOWN && evt->type != EVT_MOUSE_MOVE) return false;
    if (evt->mouse_y >= MENUBAR_H) return false;
    for (int i = 0; i < 2 && evt->type == EVT_MOUSE_DOWN && app->menu_open < 0; i++)
        if (rect_has(app->mode_tabs[i], evt->mouse_x, evt->mouse_y)) {
            AppMode m = i == 0 ? APP_MODE_SERVER : APP_MODE_EDITOR;
            if (app->mode != m) app_window_set_mode(app, m);   // il server resta acceso
            return true;
        }
    int hit = -1;
    for (int i = 0; i < MENU_COUNT; i++) if (rect_has(app->menu_rects[i], evt->mouse_x, evt->mouse_y)) hit = i;
    if (evt->type == EVT_MOUSE_MOVE) {
        app->mouse_x = evt->mouse_x;
        app->mouse_y = evt->mouse_y;
        bool on_mode = rect_has(app->mode_tabs[0], evt->mouse_x, evt->mouse_y) || rect_has(app->mode_tabs[1], evt->mouse_x, evt->mouse_y);
        platform_set_cursor(app->win, hit >= 0 || on_mode ? CURSOR_HAND : CURSOR_ARROW);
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
int db_pill_text_w(AppWindow* app) {
    const char* db = app->lbl_db_name->text;
    bool has_db = strcmp(db, "no database") != 0;
    int cap = app->compact >= 3 ? 80 : app->compact >= 1 ? 140 : 220;
    return SV_MIN(platform_measure_text_ex(app->win, db, -1, TH_FONT_UI, has_db ? FONT_UI_BOLD : FONT_UI), cap);
}

int theme_pill_w(AppWindow* app) {
    if (app->compact >= 2) return 44;   // solo campione + freccia
    const Theme* t = theme_get(theme_current());
    return platform_measure_text_ex(app->win, tr(t->name), -1, TH_FONT_UI, FONT_UI) + 58;
}

// spazio occupato a destra (tema, transazione, database) con il livello corrente
static int toolbar_right_w(AppWindow* app) {
    int w = 16 + db_pill_text_w(app) + 46 + 8 + theme_pill_w(app) + 12;
    if (app->in_transaction) w += (app->compact >= 2 ? 22 : 104) + 8;
    return w;
}

const char* page_label(int page, int level) {
    if (page == PAGE_SQL) return level >= 2 ? "SQL" : "SQL editor";
    return level >= 2 ? "Design" : "Designer";
}

void layout_toolbar(AppWindow* app) {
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

void draw_tooltip(AppWindow* app) {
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
void layout_widgets(AppWindow* app) {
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
    server_panel_start(app->server);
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
        "-- Help > Sample database loads a ready-made university, online shop or film rental.\n"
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
    if (!getenv("SEGVAULT_NO_UPDATE_CHECK") && !getenv("SEGVAULT_UI_SCRIPT")) update_start(app, false);   // U9: solo un avviso, mai un download da solo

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
        // pannelli modali aperti dalla barra dei menu: Settings, informazioni
        if (app->settings_open && evt->type != EVT_MOUSE_UP) { settings_handle_event(app, evt); return; }
        if (app->info_page && evt->type != EVT_MOUSE_UP) {
            if (evt->type == EVT_MOUSE_WHEEL) app->info_scroll -= evt->wheel_delta * 3;
            else if (evt->type == EVT_KEY_DOWN && evt->key == KEY_DOWN) app->info_scroll++;
            else if (evt->type == EVT_KEY_DOWN && evt->key == KEY_UP) app->info_scroll--;
            else if (evt->type == EVT_KEY_DOWN || evt->type == EVT_MOUSE_DOWN) app->info_page = 0;
            if (app->info_scroll < 0) app->info_scroll = 0;
            return;
        }
        if (evt->type == EVT_MOUSE_MOVE) { app->mouse_x = evt->mouse_x; app->mouse_y = evt->mouse_y; }
        if (menubar_handle_event(app, evt)) return;
        if (ctx_handle_event(app, evt)) return;
        if (evt->type == EVT_MOUSE_MOVE) platform_set_cursor(app->win, CURSOR_ARROW);
        server_view_action(app, server_panel_event(app->server, evt));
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
            if (widget_handle_event(order[i], evt)) {
                // l'editor prende il click prima dei risultati: la griglia non lo vede e terrebbe il fuoco (e i tasti)
                if (evt->type == EVT_MOUSE_DOWN && order[i] == (Widget*)app->editor && app->editor->base.state == WIDGET_STATE_FOCUSED)
                    app->results->base.state = WIDGET_STATE_NORMAL;
                break;
            }
    }

    if (evt->type == EVT_MOUSE_MOVE || evt->type == EVT_MOUSE_DOWN || evt->type == EVT_MOUSE_UP)
        update_cursor_shape(app, evt->mouse_x, evt->mouse_y);
}

bool app_window_tick(AppWindow* app, uint64_t now_ms) {
    if (!app) return false;
    bool u = update_tick(app);
    if (app->mode == APP_MODE_SERVER) return server_panel_tick(app->server, now_ms) || u;
    if (app->mode == APP_MODE_START) return u;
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
            if (atomic_load(&app->job->cancel))  snprintf(msg, sizeof(msg), "%s", tr("Cancelling\xe2\x80\xa6"));
            else if (app->job->total_code > 1)   snprintf(msg, sizeof(msg), tr("Running statement %d of %d\xe2\x80\xa6"),
                                                          SV_MAX(cur, 1), app->job->total_code);
            else                                 snprintf(msg, sizeof(msg), "%s", tr("Running\xe2\x80\xa6"));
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
    return a || b || c || d || u;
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
            else if (!strncmp(line, "server_side=", 12)) {
                int sw = 0, closed = 0;
                if (sscanf(line + 12, "%d,%d", &sw, &closed) >= 1) server_panel_set_layout(app->server, sw, closed);
            }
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
    snprintf(note, sizeof(note), tr("Previous session restored%s"), restore_note);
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
        app->mode = APP_MODE_SERVER;          // il server parte solo quando l'utente lo chiede (pulsante, menu, --server)
    } else if (mode == APP_MODE_EDITOR) {
        bool was_server = app->mode == APP_MODE_SERVER;
        app->menu_open = -1;                  // menu e pannelli della barra del server
        app->ctx_kind = 0;
        app->settings_open = false;
        app->info_page = 0;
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
    if (m == START_SERVER) {
        app_window_set_mode(app, APP_MODE_SERVER);
        // solo --server / --tray dalla riga di comando lo accendono; aprire la pagina (anche come scelta
        // d'avvio salvata) lascia il server spento finché l'utente non lo avvia
        if (forced == START_SERVER) server_panel_start(app->server);   // un errore resta visibile nel pannello
    } else if (m == START_ASK) { app->start.hover = -1; app->mode = APP_MODE_START; }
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
    int side_w, closed;
    server_panel_get_layout(app->server, &side_w, &closed);
    fprintf(f, "file=%s\ncursor=%d\nmodified=%d\nfont=%d\ntheme=%s\nsidebar=%d\nserver_side=%d,%d\n",
            app->file_path, app->editor->cursor_pos, app->modified ? 1 : 0, app->editor->font_size,
            theme_get(theme_current())->name, app->sidebar_w, side_w, closed);
    sv_fclose_replace(f, tmp, path);
}
