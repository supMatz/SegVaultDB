/*
SCOPO: griglia dei risultati: cella selezionata, modifica dei dati, visualizzatore di cella, filtro delle righe.
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"

// ── griglia: cella selezionata, visualizzatore di cella, menu contestuale ──

bool grid_ready(const AppWindow* app) {
    const TableView* tv = app->results;
    return tv->result && tv->result->num_cols > 0 && tv->msg_kind == TABLE_MSG_NONE;
}

// riga visualizzata in posizione i (tiene conto dell'ordinamento)
Row* grid_row(AppWindow* app, int i) {
    TableView* tv = app->results;
    return &tv->result->rows[tv->order ? tv->order[i] : i];
}

bool grid_has_row(AppWindow* app) {
    TableView* tv = app->results;
    return grid_ready(app) && tv->selected_row >= 0 && tv->selected_row < table_view_row_count(tv);
}

bool grid_has_col(AppWindow* app) {
    TableView* tv = app->results;
    return grid_ready(app) && tv->selected_col >= 0 && tv->selected_col < tv->result->num_cols;
}

Cell* grid_cell(AppWindow* app) {
    if (!grid_has_row(app) || !grid_has_col(app)) return NULL;
    Row* row = grid_row(app, app->results->selected_row);
    int c = app->results->selected_col;
    return c < row->num_cells ? &row->cells[c] : NULL;
}

const char* cell_text(const Cell* c) { return c->is_null ? "NULL" : c->value; }

// buffer di testo che cresce

// valore della cella come letterale SQL ('testo' con apici raddoppiati, numeri così come sono)
char* win_sql_literal(const Cell* c) {
    return grid_edit_cell_literal(c);   // anche il backslash viene raddoppiato (il lexer lo tratta come escape)
}

void copy_and_report(AppWindow* app, const char* text, const char* what) {
    if (!text) return;
    platform_set_clipboard(app->win, text);
    char msg[128];
    snprintf(msg, sizeof(msg), tr("Copied %s to the clipboard"), what);
    set_status(app, STATUS_OK, msg, "");
}

// ── modifica dei dati nella griglia ──────────────────────────────
// Doppio click (o F2, o un carattere) su una cella modificabile apre l'editor; Invio salva con
// un UPDATE identificato dalla chiave primaria, Esc annulla, Tab passa alla colonna successiva.
// "+ Row" aggiunge una riga nuova (INSERT al salvataggio); Canc elimina la riga (con conferma).
// L'SQL generato finisce nella cronologia; dopo ogni modifica la riga viene riletta dal database.

bool gedit_editing(const AppWindow* app) { return app->edit_src >= 0; }

static void draft_free_vals(AppWindow* app) {
    for (int c = 0; c < GE_MAX_COLS; c++) { free(app->draft_vals[c]); app->draft_vals[c] = NULL; }
    memset(app->draft_set, 0, sizeof(app->draft_set));
    memset(app->draft_null, 0, sizeof(app->draft_null));
}

// risultato mostrato cambiato: si rifà l'analisi (legge lo schema: solo con il motore libero)
void gedit_refresh(AppWindow* app) {
    TableView* tv = app->results;
    app->edit_src = app->edit_col = -1;
    if (app->cell_edit) line_edit_focus(app->cell_edit, false);
    app->draft_src = -1;
    app->del_src = -1;
    draft_free_vals(app);
    memset(app->gedit_cols, 0, sizeof(app->gedit_cols));
    memset(&app->gedit, 0, sizeof(app->gedit));
    app->gedit.row_table = -1;
    tv->draft_row = -1;
    tv->draft_set = app->draft_set;
    tv->col_editable = NULL;
    if (app->job || app->showing_history || !tv->result || tv->result->num_cols == 0) return;
    grid_edit_analyze(&app->gedit, tv->result);
    for (int c = 0; c < tv->result->num_cols && c < GE_MAX_COLS; c++) app->gedit_cols[c] = grid_edit_cell_ok(&app->gedit, c);
    tv->col_editable = app->gedit_cols;
}

// esegue l'SQL generato nel database del risultato (USE temporaneo se l'utente ne ha scelto un
// altro) e lo registra nella cronologia
static QueryResult* gedit_exec(AppWindow* app, const char* sql) {
    char prev[64] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    bool switched = app->gedit.db[0] && strcmp(prev, app->gedit.db) != 0;
    // il nome intero tra backtick (con %.60s un nome lungo diventava un altro database e la modifica finiva
    // su una tabella omonima di quello); se il USE non riesce la modifica non parte
    if (switched && !use_database(app, app->gedit.db)) return NULL;
    uint64_t t0 = platform_time_ms();
    QueryResult* r = ui_exec(sql);
    double ms = (double)(platform_time_ms() - t0);
    if (switched && prev[0]) use_database(app, prev);
    history_add(app, sql, r && r->success, r ? r->rows_affected : 0, ms);
    return r;
}

// sostituisce i valori della riga src (vals[c] = NULL per NULL); i tipi restano quelli della riga
static void result_set_row(QueryResult* r, int src, const char* const* vals) {
    if (r->num_cols > GE_MAX_COLS) return;           // (la griglia è in sola lettura oltre GE_MAX_COLS)
    Row* row = &r->rows[src];
    CellType types[GE_MAX_COLS];
    for (int c = 0; c < r->num_cols && c < GE_MAX_COLS; c++)
        types[c] = c < row->num_cells && row->cells[c].type != CELL_TYPE_NULL ? row->cells[c].type : CELL_TYPE_STRING;
    Row nr = {0};
    if (!db_row_set(&nr, r->num_cols, vals, types)) return;      // (prima: vals può puntare ai testi della riga)
    if (!db_result_own_rows(r)) { free(nr.cells); return; }
    free(row->cells);
    *row = nr;
}

static void result_remove_row(AppWindow* app, QueryResult* r, int src) {
    if (!db_result_own_rows(r)) return;
    free(r->rows[src].cells);
    memmove(&r->rows[src], &r->rows[src + 1], sizeof(Row) * (size_t)(r->num_rows - src - 1));
    r->num_rows--;
    if (app->draft_src > src) app->draft_src--;
    app->results->draft_row = app->draft_src;
}

// rilegge dal database la riga src (colonne della tabella t) con la chiave data
static bool gedit_refetch(AppWindow* app, int src, int t, const char* const* key_vals) {
    QueryResult* r = app->results->result;
    char* sql = grid_edit_fetch_sql(&app->gedit, t, key_vals);
    if (!sql) return false;
    char prev[64] = "";
    const char* cur = db_current_database();
    if (cur) snprintf(prev, sizeof(prev), "%s", cur);
    bool switched = app->gedit.db[0] && strcmp(prev, app->gedit.db) != 0;
    if (switched && !use_database(app, app->gedit.db)) { free(sql); return false; }
    QueryResult* fr = ui_exec(sql);
    if (switched && prev[0]) use_database(app, prev);
    free(sql);
    bool ok = fr && fr->success && fr->num_rows == 1;
    if (ok) {
        const char* vals[GE_MAX_COLS];
        const Row* old = &r->rows[src];
        int k = 0;
        for (int c = 0; c < r->num_cols && c < GE_MAX_COLS; c++) {
            if (app->gedit.col_table[c] == t) {
                const Cell* fc = &fr->rows[0].cells[k++];
                vals[c] = fc->is_null ? NULL : fc->value;
            } else vals[c] = c < old->num_cells && !old->cells[c].is_null ? old->cells[c].value : NULL;
        }
        // i testi puntano a fr e alla riga vecchia: result_set_row li copia prima di liberarla
        result_set_row(r, src, vals);
    }
    db_result_free(fr);
    return ok;
}

// valori di chiave (letterali) della riga src per la tabella t; false se ne manca uno
static bool gedit_key_vals(AppWindow* app, int src, int t, char** out) {
    const Row* row = &app->results->result->rows[src];
    const GeTable* T = &app->gedit.t[t];
    for (int k = 0; k < T->nkey; k++) {
        int c = T->key[k];
        out[k] = c < row->num_cells && !row->cells[c].is_null ? grid_edit_cell_literal(&row->cells[c]) : NULL;
        if (!out[k]) { for (int i = 0; i < k; i++) free(out[i]); return false; }
    }
    return true;
}

void gedit_place_editor(AppWindow* app) {
    LineEdit* le = app->cell_edit;
    if (!le || !gedit_editing(app)) { if (le) le->base.visible = false; return; }
    int vr = table_view_view_row(app->results, app->edit_src);
    Rect rc;
    if (vr < 0 || !table_view_cell_rect(app->results, vr, app->edit_col, &rc)) { le->base.visible = false; return; }
    le->base.bounds = (Rect){ rc.x + 1, rc.y + 1, rc.w - 2, rc.h - 2 };
    le->base.visible = true;
}

// apre l'editor sulla cella selezionata; initial = testo con cui cominciare (NULL = valore attuale)
void edit_begin(AppWindow* app, const char* initial) {
    TableView* tv = app->results;
    if (app->job || !grid_has_row(app) || !grid_has_col(app)) return;
    int c = tv->selected_col;
    if (!grid_edit_cell_ok(&app->gedit, c)) {
        set_status(app, STATUS_INFO, app->gedit.why[0] ? app->gedit.why : "This column is computed: it cannot be edited", "");
        return;
    }
    int src = table_view_source_row(tv, tv->selected_row);
    const Row* row = &tv->result->rows[src];
    const char* cur;
    if (src == app->draft_src) cur = app->draft_set[c] && !app->draft_null[c] && app->draft_vals[c] ? app->draft_vals[c] : "";
    else cur = c < row->num_cells && !row->cells[c].is_null ? row->cells[c].value : "";
    if (!initial && strlen(cur) >= LINE_EDIT_MAX - 1) {
        set_status(app, STATUS_INFO, "This value is too long to edit in the grid: change it with an UPDATE in the editor", "");
        return;
    }
    table_view_ensure_visible(tv);
    app->edit_src = src;
    app->edit_col = c;
    LineEdit* le = app->cell_edit;
    line_edit_set_text(le, initial ? initial : cur);
    if (!initial) line_edit_select_all(le);
    line_edit_focus(le, true);
    textbox_focus(app->editor, false);
    gedit_place_editor(app);
    set_status(app, STATUS_INFO, "Editing \xc2\xb7 Enter saves, Tab next column, Esc cancels",
               app->gedit.t[app->gedit.col_table[c]].name);
}

void edit_end(AppWindow* app) {
    app->edit_src = app->edit_col = -1;
    if (app->cell_edit) { line_edit_focus(app->cell_edit, false); app->cell_edit->base.visible = false; }
    app->results->base.state = WIDGET_STATE_FOCUSED;
}

bool draft_save(AppWindow* app);

// colonna modificabile successiva (dir = +1 / -1) nella riga in modifica, -1 se non c'è
static int edit_next_col(AppWindow* app, int c, int dir) {
    int n = app->results->result->num_cols;
    for (int k = c + dir; k >= 0 && k < n && k < GE_MAX_COLS; k += dir) if (app->gedit_cols[k]) return k;
    return -1;
}

// valore della riga nuova (non scrive nulla nel database fino a "Save row")
static void draft_store(AppWindow* app, int c, const char* text, bool is_null) {
    QueryResult* r = app->results->result;
    free(app->draft_vals[c]);
    app->draft_vals[c] = is_null ? NULL : strdup(text);
    app->draft_set[c] = true;
    app->draft_null[c] = is_null;
    const char* vals[GE_MAX_COLS];
    for (int k = 0; k < r->num_cols && k < GE_MAX_COLS; k++) vals[k] = app->draft_set[k] && !app->draft_null[k] ? app->draft_vals[k] : NULL;
    result_set_row(r, app->draft_src, vals);
}

// salva il valore scritto; move = +1 / -1 passa alla colonna accanto (Tab), 0 resta.
// false se il database l'ha rifiutato (l'editor resta aperto per correggerlo)
static bool edit_commit(AppWindow* app, int move) {
    if (!gedit_editing(app)) return true;
    if (app->job) { edit_end(app); return true; }
    TableView* tv = app->results;
    QueryResult* r = tv->result;
    int src = app->edit_src, c = app->edit_col;
    const char* text = app->cell_edit->text;
    if (src == app->draft_src) {
        draft_store(app, c, text, false);
    } else {
        const Cell* cell = &r->rows[src].cells[c];
        bool same = !cell->is_null && strcmp(cell->value, text) == 0;
        if (!same) {
            char err[200];
            char* sql = grid_edit_update_sql(&app->gedit, &r->rows[src], c, text, false, err, sizeof(err));
            if (!sql) { set_status(app, STATUS_ERROR, err, ""); return false; }
            // chiave dopo la modifica (se si cambia proprio la chiave si rilegge con il valore nuovo)
            int t = app->gedit.col_table[c];
            char* keys[GE_MAX_KEY] = {0};
            bool have_keys = gedit_key_vals(app, src, t, keys);
            for (int k = 0; have_keys && k < app->gedit.t[t].nkey; k++)
                if (app->gedit.t[t].key[k] == c) { free(keys[k]); keys[k] = grid_edit_literal(&app->gedit, c, text); }
            QueryResult* res = gedit_exec(app, sql);
            bool ok = res && res->success;
            char msg[400];
            if (!ok) snprintf(msg, sizeof(msg), "%.390s", res ? res->error : tr("No response from the engine"));
            else if (res->rows_affected == 0) snprintf(msg, sizeof(msg), tr("No row changed: the row is no longer in the table (refresh with F5)"));
            else snprintf(msg, sizeof(msg), tr("Row updated"));
            if (ok && res->rows_affected > 0 && have_keys) gedit_refetch(app, src, t, (const char* const*)keys);
            for (int k = 0; have_keys && k < app->gedit.t[t].nkey; k++) free(keys[k]);
            set_status(app, ok && res->rows_affected > 0 ? STATUS_OK : STATUS_ERROR, msg, sql);
            db_result_free(res);
            free(sql);
            if (!ok) return false;
        }
    }
    int next = move ? edit_next_col(app, c, move) : -1;
    edit_end(app);
    if (next >= 0) {
        tv->selected_col = next;
        edit_begin(app, NULL);
    } else if (move > 0 && src == app->draft_src) {
        draft_save(app);                            // Tab dopo l'ultima colonna della riga nuova: salva
    }
    return true;
}

// imposta NULL nella cella selezionata (o in quella in modifica)
void edit_set_null(AppWindow* app) {
    TableView* tv = app->results;
    if (gedit_editing(app)) { tv->selected_col = app->edit_col; edit_end(app); }
    if (app->job || !grid_has_row(app) || !grid_has_col(app)) return;
    int c = tv->selected_col, src = table_view_source_row(tv, tv->selected_row);
    if (!grid_edit_cell_ok(&app->gedit, c)) { set_status(app, STATUS_INFO, app->gedit.why, ""); return; }
    if (src == app->draft_src) { draft_store(app, c, "", true); return; }
    QueryResult* r = tv->result;
    if (r->rows[src].cells[c].is_null) return;
    char err[200];
    char* sql = grid_edit_update_sql(&app->gedit, &r->rows[src], c, NULL, true, err, sizeof(err));
    if (!sql) { set_status(app, STATUS_ERROR, err, ""); return; }
    int t = app->gedit.col_table[c];
    char* keys[GE_MAX_KEY] = {0};
    bool have_keys = gedit_key_vals(app, src, t, keys);
    QueryResult* res = gedit_exec(app, sql);
    if (res && res->success && res->rows_affected > 0) {
        if (have_keys) gedit_refetch(app, src, t, (const char* const*)keys);
        set_status(app, STATUS_OK, "Row updated", sql);
    } else set_status(app, STATUS_ERROR, res && !res->success ? res->error : "No row changed (refresh with F5)", sql);
    for (int k = 0; have_keys && k < app->gedit.t[t].nkey; k++) free(keys[k]);
    db_result_free(res);
    free(sql);
}

// "+ Row": riga nuova in fondo, da compilare; viene scritta con "Save row"
void draft_add(AppWindow* app) {
    TableView* tv = app->results;
    QueryResult* r = tv->result;
    if (app->job || !r || !grid_edit_rows_ok(&app->gedit)) {
        set_status(app, STATUS_INFO, app->gedit.why[0] ? app->gedit.why : "Rows can be added only to the result of a single table", "");
        return;
    }
    if (app->draft_src >= 0) { set_status(app, STATUS_INFO, "Save or discard the new row first", ""); return; }
    if (gedit_editing(app) && !edit_commit(app, 0)) return;
    Row* nr = realloc(r->rows, sizeof(Row) * (size_t)(r->num_rows + 1));
    if (!nr) return;
    r->rows = nr;
    const char* vals[GE_MAX_COLS] = {0};
    if (!db_row_set(&r->rows[r->num_rows], r->num_cols, vals, NULL)) return;
    app->draft_src = r->num_rows++;
    draft_free_vals(app);
    tv->draft_row = app->draft_src;
    table_view_refresh(tv);
    int vr = table_view_view_row(tv, app->draft_src);
    if (vr < 0) {                                   // nascosta dal filtro: lo si toglie
        table_view_set_filter(tv, "", -1, false);
        if (app->filter_input->text[0]) line_edit_set_text(app->filter_input, "");
        vr = table_view_view_row(tv, app->draft_src);
    }
    tv->selected_row = vr;
    int first = -1;
    for (int c = 0; c < r->num_cols && c < GE_MAX_COLS && first < 0; c++)
        if (app->gedit_cols[c] && c != app->gedit.t[app->gedit.row_table].auto_col) first = c;
    tv->selected_col = first >= 0 ? first : 0;
    tv->base.state = WIDGET_STATE_FOCUSED;
    edit_begin(app, NULL);
}

void draft_discard(AppWindow* app) {
    if (app->draft_src < 0) return;
    if (gedit_editing(app) && app->edit_src == app->draft_src) edit_end(app);
    result_remove_row(app, app->results->result, app->draft_src);
    app->draft_src = -1;
    app->results->draft_row = -1;
    draft_free_vals(app);
    table_view_refresh(app->results);
    set_status(app, STATUS_INFO, "New row discarded", "");
}

bool draft_save(AppWindow* app) {
    if (app->draft_src < 0 || app->job) return false;
    if (gedit_editing(app) && !edit_commit(app, 0)) return false;
    int src = app->draft_src, t = app->gedit.row_table;
    char err[200];
    char* sql = grid_edit_insert_sql(&app->gedit, (const char* const*)app->draft_vals, app->draft_null, app->draft_set, err, sizeof(err));
    if (!sql) { set_status(app, STATUS_ERROR, err, ""); return false; }
    QueryResult* res = gedit_exec(app, sql);
    bool ok = res && res->success;
    if (!ok) {
        set_status(app, STATUS_ERROR, res ? res->error : "No response from the engine", sql);
        db_result_free(res);
        free(sql);
        return false;
    }
    // chiave della riga nuova: valori scritti o id generato da AUTO_INCREMENT; poi la si rilegge
    const GeTable* T = &app->gedit.t[t];
    char* keys[GE_MAX_KEY] = {0};
    bool have = true;
    for (int k = 0; k < T->nkey; k++) {
        int c = T->key[k];
        if (app->draft_set[c] && !app->draft_null[c]) keys[k] = grid_edit_literal(&app->gedit, c, app->draft_vals[c]);
        else if (c == T->auto_col && res->last_insert_id > 0) {
            char num[24];
            snprintf(num, sizeof(num), "%lld", res->last_insert_id);
            keys[k] = strdup(num);
        }
        if (!keys[k]) have = false;
    }
    app->draft_src = -1;
    app->results->draft_row = -1;
    if (have) gedit_refetch(app, src, t, (const char* const*)keys);
    for (int k = 0; k < T->nkey; k++) free(keys[k]);
    draft_free_vals(app);
    table_view_refresh(app->results);
    set_status(app, STATUS_OK, have ? "Row inserted" : "Row inserted (refresh with F5 to see the generated values)", sql);
    db_result_free(res);
    free(sql);
    return true;
}

// Canc: elimina la riga selezionata (secondo Canc entro 3 secondi per confermare)
void row_delete(AppWindow* app) {
    TableView* tv = app->results;
    if (app->job || !grid_has_row(app)) return;
    int src = table_view_source_row(tv, tv->selected_row);
    if (src == app->draft_src) { draft_discard(app); return; }
    if (!grid_edit_rows_ok(&app->gedit)) {
        set_status(app, STATUS_INFO, app->gedit.why[0] ? app->gedit.why : "Rows can be deleted only from the result of a single table", "");
        return;
    }
    uint64_t now = platform_time_ms();
    if (app->del_src != src || now > app->del_until) {
        app->del_src = src;
        app->del_until = now + 3000;
        char msg[160];
        snprintf(msg, sizeof(msg), tr("Press Delete again to delete this row from '%.60s'"), app->gedit.t[app->gedit.row_table].name);
        set_status(app, STATUS_INFO, msg, "");
        return;
    }
    app->del_src = -1;
    char err[200];
    QueryResult* r = tv->result;
    char* sql = grid_edit_delete_sql(&app->gedit, &r->rows[src], err, sizeof(err));
    if (!sql) { set_status(app, STATUS_ERROR, err, ""); return; }
    QueryResult* res = gedit_exec(app, sql);
    if (res && res->success && res->rows_affected > 0) {
        result_remove_row(app, r, src);
        table_view_refresh(tv);
        if (tv->selected_row >= table_view_row_count(tv)) tv->selected_row = table_view_row_count(tv) - 1;
        set_status(app, STATUS_OK, "Row deleted", sql);
    } else {
        set_status(app, STATUS_ERROR, res && !res->success ? res->error : "No row deleted: it is no longer in the table (refresh with F5)", sql);
    }
    db_result_free(res);
    free(sql);
}

// eventi dell'editor di cella e dei tasti di modifica sulla griglia; true = consumato
bool gedit_handle_event(AppWindow* app, sEvent* evt) {
    TableView* tv = app->results;
    LineEdit* le = app->cell_edit;
    if (!le) return false;
    // pulsanti nell'intestazione dei risultati
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT) {
        int x = evt->mouse_x, y = evt->mouse_y;
        if (rect_has(app->eb_chart, x, y))   { chart_toggle(app); return true; }
        if (rect_has(app->eb_chart_kind, x, y)) { app->chart.line = !app->chart.line; app->chart.line_auto = false; return true; }
        if (chart_showing(app) && rect_has(app->results->base.bounds, x, y)) return true;   // il grafico non si clicca
        if (rect_has(app->eb_add, x, y))     { draft_add(app); return true; }
        if (rect_has(app->eb_save, x, y))    { draft_save(app); return true; }
        if (rect_has(app->eb_discard, x, y)) { draft_discard(app); return true; }
    }
    if (gedit_editing(app)) {
        gedit_place_editor(app);
        switch (evt->type) {
            case EVT_KEY_DOWN:
                if (evt->key == KEY_ESCAPE) { edit_end(app); set_status(app, STATUS_IDLE, "Edit cancelled", ""); return true; }
                if (evt->key == KEY_ENTER) {
                    if (evt->modifiers & SV_MOD_CTRL) { if (edit_commit(app, 0) && app->draft_src >= 0) draft_save(app); return true; }
                    edit_commit(app, app->edit_src == app->draft_src ? 1 : 0);
                    return true;
                }
                if (evt->key == KEY_TAB) { edit_commit(app, (evt->modifiers & SV_MOD_SHIFT) ? -1 : 1); return true; }
                widget_handle_event((Widget*)le, evt);
                return true;
            case EVT_CHAR:
                widget_handle_event((Widget*)le, evt);
                return true;
            case EVT_MOUSE_DOWN:
                if (le->base.visible && widget_contains_point((Widget*)le, evt->mouse_x, evt->mouse_y)) {
                    widget_handle_event((Widget*)le, evt);
                    return true;
                }
                if (!edit_commit(app, 0)) return true;          // valore rifiutato: si resta nell'editor
                return false;
            case EVT_MOUSE_MOVE: case EVT_MOUSE_UP:
                widget_handle_event((Widget*)le, evt);
                return false;
            case EVT_MOUSE_WHEEL:
                if (!edit_commit(app, 0)) return true;
                return false;
            default:
                return false;
        }
    }
    // lista delle query salvate: Canc ne toglie una
    if (tv->base.state == WIDGET_STATE_FOCUSED && app->showing_history && app->list_saved && evt->type == EVT_KEY_DOWN &&
        evt->key == KEY_DELETE && !(evt->modifiers & (SV_MOD_CTRL | SV_MOD_ALT)) && grid_has_row(app)) {
        saved_delete(app, table_view_source_row(tv, tv->selected_row));
        return true;
    }
    // griglia con il focus: F2 / un carattere modificano, Canc elimina, Ctrl+Invio salva la riga nuova
    if (tv->base.state != WIDGET_STATE_FOCUSED || !grid_ready(app) || app->showing_history) return false;
    if (evt->type == EVT_KEY_DOWN) {
        if (evt->key == KEY_F2) { edit_begin(app, NULL); return true; }
        if (evt->key == KEY_DELETE && !(evt->modifiers & (SV_MOD_CTRL | SV_MOD_ALT))) { row_delete(app); return true; }
        if (evt->key == KEY_ENTER && (evt->modifiers & SV_MOD_CTRL) && app->draft_src >= 0) { draft_save(app); return true; }
        if (evt->key == KEY_ESCAPE && app->draft_src >= 0 && !app->job) { draft_discard(app); return true; }
    }
    if (evt->type == EVT_CHAR && evt->character >= 32 && evt->character != 127 && !(evt->modifiers & (SV_MOD_CTRL | SV_MOD_ALT)) &&
        grid_has_col(app) && grid_edit_cell_ok(&app->gedit, tv->selected_col)) {
        char first[8] = {0};
        uint32_t cp = evt->character;                      // inizia a scrivere: sostituisce il valore
        if (cp < 0x80) first[0] = (char)cp;
        else if (cp < 0x800) { first[0] = (char)(0xC0 | cp >> 6); first[1] = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { first[0] = (char)(0xE0 | cp >> 12); first[1] = (char)(0x80 | (cp >> 6 & 0x3F)); first[2] = (char)(0x80 | (cp & 0x3F)); }
        else { first[0] = (char)(0xF0 | cp >> 18); first[1] = (char)(0x80 | (cp >> 12 & 0x3F)); first[2] = (char)(0x80 | (cp >> 6 & 0x3F)); first[3] = (char)(0x80 | (cp & 0x3F)); }
        edit_begin(app, first);
        return true;
    }
    return false;
}

// ── visualizzatore di cella ──────────────────────────────────────

#define CELL_VIEW_MAX_LINES 4096
#define CELL_VIEW_LINE_H    20

void cell_view_open(AppWindow* app) {
    TableView* tv = app->results;
    if (!grid_has_row(app)) return;
    if (tv->selected_col < 0) tv->selected_col = 0;
    if (!grid_cell(app)) return;
    app->cell_open   = true;
    app->cell_scroll = 0;
    app->ctx_kind    = 0;
}

// spezza il testo in righe larghe al massimo max_w (a capo sugli spazi quando possibile)
static int wrap_lines(PlatformWindow* win, const char* s, int max_w, int size, FontStyle st,
                      int* starts, int* lens, int max_lines) {
    int n = 0, i = 0, len = (int)strlen(s);
    while (n < max_lines) {
        int j = i, last_space = -1;
        while (j < len && s[j] != '\n') {
            int k = j + 1;
            while (k < len && ((unsigned char)s[k] & 0xC0) == 0x80) k++;   // carattere UTF-8 intero
            if (j > i && platform_measure_text_ex(win, s + i, k - i, size, st) > max_w) break;
            if (s[j] == ' ') last_space = k;
            j = k;
        }
        starts[n] = i;
        if (j < len && s[j] != '\n') {                 // riga troppo lunga: a capo sull'ultimo spazio
            int end = last_space > i ? last_space : j;
            lens[n++] = end - i;
            i = end;
            continue;
        }
        lens[n++] = j - i;
        if (j >= len) break;
        i = j + 1;                                      // salta il '\n'
    }
    return SV_MAX(n, 1);
}

void draw_cell_view(AppWindow* app) {
    if (!app->cell_open) return;
    Cell* cell = grid_cell(app);
    if (!cell) { app->cell_open = false; return; }
    PlatformWindow* win = app->win;
    TableView* tv = app->results;
    QueryResult* res = tv->result;
    int W = app->win_w, H = app->win_h;
    int c = tv->selected_col;

    platform_fill_rect(win, (Rect){0, 0, W, H}, ui_alpha(TH_BG, 170));
    int pw = SV_MIN(760, W - 32), ph = SV_MIN(500, H - 32);
    Rect r = {(W - pw) / 2, (H - ph) / 2, pw, ph};
    app->cell_rect = r;
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 4, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 200), 12);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 10);
    platform_set_clip(win, r);

    // intestazione: colonna, tipo, posizione
    const char* name = res->col_names && res->col_names[c] ? res->col_names[c] : "?";
    const char* type = res->col_types && res->col_types[c] ? res->col_types[c] : "";
    if (!type[0] && !cell->is_null) {   // il motore non sempre riporta il tipo della colonna
        static const char* const NAMES[] = { [CELL_TYPE_INT] = "INT", [CELL_TYPE_FLOAT] = "FLOAT",
            [CELL_TYPE_STRING] = "TEXT", [CELL_TYPE_BOOL] = "BOOLEAN", [CELL_TYPE_DATE] = "DATE", [CELL_TYPE_BLOB] = "BLOB" };
        if ((int)cell->type >= 0 && (int)cell->type < (int)(sizeof(NAMES) / sizeof(NAMES[0])) && NAMES[cell->type])
            type = NAMES[cell->type];
    }
    char pos[96];
    snprintf(pos, sizeof(pos), tr("Row %d of %d  \xc2\xb7  Column %d of %d"), tv->selected_row + 1, table_view_row_count(tv),
             c + 1, res->num_cols);
    int pos_w = platform_measure_text_ex(win, pos, -1, TH_FONT_SMALL + 1, FONT_UI);
    Rect hr = {r.x + 20, r.y + 14, r.w - 40, 26};
    int tw = ui_text_clipped(win, name, hr.x, ui_text_y(win, hr, 16, FONT_UI_BOLD), SV_MAX(60, hr.w - pos_w - 120),
                             TH_TEXT, 16, FONT_UI_BOLD);
    if (type[0]) {
        int bw = platform_measure_text_ex(win, type, -1, TH_FONT_SMALL, FONT_MONO) + 14;
        Rect badge = {hr.x + tw + 10, hr.y + 3, bw, 20};
        ui_round_box(win, badge, TH_ACCENT_SOFT, TH_ACCENT_SOFT, 10);
        platform_draw_text_ex(win, type, -1, (Point){badge.x + 7, ui_text_y(win, badge, TH_FONT_SMALL, FONT_MONO)},
                              TH_ACCENT_TEXT, TH_FONT_SMALL, FONT_MONO);
    }
    platform_draw_text_ex(win, pos, -1, (Point){hr.x + hr.w - pos_w, ui_text_y(win, hr, TH_FONT_SMALL + 1, FONT_UI)},
                          TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);

    // corpo: il valore, a capo automatico e scrollabile
    Rect body = {r.x + 20, r.y + 52, r.w - 40, r.h - 52 - 60};
    ui_round_box(win, body, TH_EDITOR_BG, TH_BORDER, 6);
    static int starts[CELL_VIEW_MAX_LINES], lens[CELL_VIEW_MAX_LINES];
    int inner_w = body.w - 32;
    int vis = SV_MAX(1, (body.h - 20) / CELL_VIEW_LINE_H);
    if (cell->is_null) {
        app->cell_lines = 1;
        platform_draw_text_ex(win, "NULL", -1, (Point){body.x + 14, body.y + 12}, TH_TEXT_FAINT, TH_FONT_MONO, FONT_MONO);
    } else {
        int n = wrap_lines(win, cell->value, inner_w, TH_FONT_MONO, FONT_MONO, starts, lens, CELL_VIEW_MAX_LINES);
        app->cell_lines  = n;
        app->cell_scroll = SV_CLAMP(app->cell_scroll, 0, SV_MAX(0, n - vis));
        platform_set_clip(win, (Rect){body.x + 1, body.y + 1, body.w - 2, body.h - 2});
        for (int i = app->cell_scroll; i < n && i < app->cell_scroll + vis + 1; i++) {
            int y = body.y + 10 + (i - app->cell_scroll) * CELL_VIEW_LINE_H;
            if (lens[i] > 0)
                platform_draw_text_ex(win, cell->value + starts[i], lens[i], (Point){body.x + 14, y + 2},
                                      TH_CELL_TEXT, TH_FONT_MONO, FONT_MONO);
        }
        platform_set_clip(win, r);
        if (n > vis) {   // indicatore di scroll
            int track = body.h - 12;
            int th = SV_MAX(24, track * vis / n);
            int ty = body.y + 6 + (track - th) * app->cell_scroll / SV_MAX(1, n - vis);
            platform_fill_rect_rounded(win, (Rect){body.x + body.w - 9, ty, 4, th}, TH_BORDER_STRONG, 2);
        }
    }

    // piede: statistiche e pulsanti
    Rect fr = {r.x + 20, r.y + r.h - 46, r.w - 40, 30};
    char info[128];
    if (cell->is_null) snprintf(info, sizeof(info), tr("NULL value  \xc2\xb7  arrows move  \xc2\xb7  Esc closes"));
    else {
        int chars = 0;
        for (const char* s = cell->value; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) chars++;
        snprintf(info, sizeof(info), tr("%d character%s  \xc2\xb7  %d line%s  \xc2\xb7  arrows move  \xc2\xb7  Esc closes"),
                 chars, chars == 1 ? "" : "s", app->cell_lines, app->cell_lines == 1 ? "" : "s");
    }
    app->cell_btn_close = (Rect){fr.x + fr.w - 76, fr.y, 76, fr.h};
    app->cell_btn_copy  = (Rect){app->cell_btn_close.x - 8 - 76, fr.y, 76, fr.h};
    ui_text_clipped(win, info, fr.x, ui_text_y(win, fr, TH_FONT_SMALL + 1, FONT_UI), app->cell_btn_copy.x - fr.x - 12,
                    TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
    draw_bar_button(app, app->cell_btn_copy, "Copy", false);
    draw_bar_button(app, app->cell_btn_close, "Close", true);
    platform_reset_clip(win);
}

static void cell_view_move(AppWindow* app, int drow, int dcol) {
    TableView* tv = app->results;
    tv->selected_row = SV_CLAMP(tv->selected_row + drow, 0, table_view_row_count(tv) - 1);
    tv->selected_col = SV_CLAMP(tv->selected_col + dcol, 0, tv->result->num_cols - 1);
    app->cell_scroll = 0;
    table_view_ensure_visible(tv);
}

// il visualizzatore è modale: consuma tutti gli eventi tranne il rilascio del mouse
void cell_view_handle_event(AppWindow* app, sEvent* evt) {
    Cell* cell = grid_cell(app);
    if (!cell) { app->cell_open = false; return; }
    switch (evt->type) {
        case EVT_MOUSE_MOVE:
            app->mouse_x = evt->mouse_x;
            app->mouse_y = evt->mouse_y;
            platform_set_cursor(app->win, rect_has(app->cell_btn_copy, evt->mouse_x, evt->mouse_y) ||
                                          rect_has(app->cell_btn_close, evt->mouse_x, evt->mouse_y) ? CURSOR_HAND : CURSOR_ARROW);
            break;
        case EVT_MOUSE_WHEEL:
            app->cell_scroll = SV_MAX(0, app->cell_scroll - evt->wheel_delta * 3);
            break;
        case EVT_MOUSE_DOWN:
            if (rect_has(app->cell_btn_copy, evt->mouse_x, evt->mouse_y)) copy_and_report(app, cell_text(cell), "the value");
            else if (rect_has(app->cell_btn_close, evt->mouse_x, evt->mouse_y) ||
                     !rect_has(app->cell_rect, evt->mouse_x, evt->mouse_y)) app->cell_open = false;
            break;
        case EVT_KEY_DOWN: {
            bool ctrl = evt->modifiers & SV_MOD_CTRL;
            switch (evt->key) {
                case KEY_ESCAPE: case KEY_ENTER: app->cell_open = false; break;
                case KEY_LETTER:
                    if (ctrl && evt->character == 'c') copy_and_report(app, cell_text(cell), "the value");
                    break;
                case KEY_UP:       cell_view_move(app, -1, 0); break;
                case KEY_DOWN:     cell_view_move(app, +1, 0); break;
                case KEY_LEFT:     cell_view_move(app, 0, -1); break;
                case KEY_RIGHT:    cell_view_move(app, 0, +1); break;
                case KEY_TAB:      cell_view_move(app, 0, (evt->modifiers & SV_MOD_SHIFT) ? -1 : 1); break;
                case KEY_PAGEUP:   app->cell_scroll = SV_MAX(0, app->cell_scroll - 10); break;
                case KEY_PAGEDOWN: app->cell_scroll += 10; break;
                case KEY_HOME:     app->cell_scroll = 0; break;
                case KEY_END:      app->cell_scroll = app->cell_lines; break;
                default: break;
            }
            break;
        }
        default:
            break;
    }
}

// ── filtro delle righe ───────────────────────────────────────────

// testo del filtro: "valore" cerca in tutte le colonne; "colonna: valore" solo in quella colonna;
// "colonna = valore" vuole il valore esatto (apici facoltativi, NULL per i valori nulli)
void apply_filter_text(AppWindow* app, const char* text) {
    TableView* tv = app->results;
    int col = -1;
    bool exact = false;
    const char* val = text;
    char buf[LINE_EDIT_MAX];
    const char* sep = strpbrk(text, ":=");
    if (sep && grid_ready(app)) {
        const char* a = text;
        while (*a == ' ') a++;
        const char* b = sep;
        while (b > a && b[-1] == ' ') b--;
        for (int c = 0; c < tv->result->num_cols && col < 0; c++) {
            const char* name = tv->result->col_names[c];
            if (!name) continue;
            const char* dot = strrchr(name, '.');   // "tabella.colonna" accetta anche "colonna"
            if (((int)strlen(name) == b - a && strncasecmp(name, a, b - a) == 0) ||
                (dot && (int)strlen(dot + 1) == b - a && strncasecmp(dot + 1, a, b - a) == 0)) col = c;
        }
        if (col >= 0) {
            exact = *sep == '=';
            const char* v = sep + 1;
            while (*v == ' ') v++;
            snprintf(buf, sizeof(buf), "%s", v);
            int n = (int)strlen(buf);
            while (n > 0 && buf[n - 1] == ' ') buf[--n] = '\0';
            if (n >= 2 && (buf[0] == '\'' || buf[0] == '"') && buf[n - 1] == buf[0]) {
                memmove(buf, buf + 1, n - 2);
                buf[n - 2] = '\0';
            }
            val = buf;
            if (!val[0]) { table_view_set_filter(tv, "", -1, false); return; }   // "colonna:" ancora senza valore
        }
    }
    if (col < 0) table_view_set_filter(tv, text, -1, false);
    else         table_view_set_filter(tv, val, col, exact);
}

void on_filter_change(LineEdit* le, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    apply_filter_text(app, le->text);
    table_view_ensure_visible(app->results);
}

void filter_focus(AppWindow* app) {
    if (!app->filter_input->base.visible) return;
    textbox_focus(app->editor, false);
    app->results->base.state = WIDGET_STATE_NORMAL;
    line_edit_focus(app->filter_input, true);
    line_edit_select_all(app->filter_input);
}

// true se l'evento è stato consumato dalla casella del filtro
bool filter_handle_event(AppWindow* app, sEvent* evt) {
    LineEdit* le = app->filter_input;
    if (!le->base.visible) {
        if (line_edit_focused(le)) line_edit_focus(le, false);
        return false;
    }
    bool focused = line_edit_focused(le);
    switch (evt->type) {
        case EVT_MOUSE_DOWN:
            if (widget_contains_point((Widget*)le, evt->mouse_x, evt->mouse_y)) {
                textbox_focus(app->editor, false);
                app->results->base.state = WIDGET_STATE_NORMAL;
                widget_handle_event((Widget*)le, evt);
                return true;
            }
            if (focused) line_edit_focus(le, false);
            return false;
        case EVT_MOUSE_MOVE: case EVT_MOUSE_UP:
            return widget_handle_event((Widget*)le, evt);
        case EVT_CHAR:
            return focused && widget_handle_event((Widget*)le, evt);
        case EVT_KEY_DOWN:
            if (!focused) return false;
            if (evt->key == KEY_ESCAPE) {             // prima svuota, poi torna alla griglia
                if (le->text[0]) { line_edit_set_text(le, ""); on_filter_change(le, app); }
                else { line_edit_focus(le, false); app->results->base.state = WIDGET_STATE_FOCUSED; }
                return true;
            }
            if (evt->key == KEY_ENTER || evt->key == KEY_DOWN) {   // passa alla griglia, sulla prima riga
                line_edit_focus(le, false);
                TableView* tv = app->results;
                tv->base.state = WIDGET_STATE_FOCUSED;
                if (table_view_row_count(tv) > 0 && tv->selected_row < 0) { tv->selected_row = 0; table_view_ensure_visible(tv); }
                return true;
            }
            return widget_handle_event((Widget*)le, evt);
        default:
            return false;
    }
}


