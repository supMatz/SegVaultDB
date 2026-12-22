/*
SCOPO: disegno della finestra (editor, griglia, barre, pannelli sovrapposti), grafico dei risultati e scelta del tema.
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"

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
bool fk_follow(AppWindow* app, bool parent, bool run) {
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
    char target[SV_MAX_NAME_LEN] = "", tcol[SV_MAX_NAME_LEN] = "";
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
        snprintf(msg, sizeof(msg), parent ? tr("Row of %.60s referenced by %.60s.%.60s") : tr("Rows of %.60s that reference %.60s.%.60s"),
                 target, tbl, colname);
        snprintf(meta, sizeof(meta), tr("%d row%s"), r->num_rows, r->num_rows == 1 ? "" : "s");
        set_status(app, STATUS_OK, msg, meta);
    } else {
        snprintf(msg, sizeof(msg), tr("Error: %.240s"), r ? r->error : tr("no response"));
        set_status(app, STATUS_ERROR, msg, "");
        if (r) db_result_free(r);
    }
    return true;
}

// doppio click: azione rapida sul nodo
void on_tree_activate(TreeNode* node, void* ud) {
    AppWindow* app = (AppWindow*)ud;
    if (busy_guard(app)) return;
    if (!node) return;

    switch (node->type) {
        case TREE_NODE_DATABASE: {
            char msg[256];
            bool ok = use_database(app, node->label);
            snprintf(msg, sizeof(msg), ok ? tr("Using database %s") : tr("Cannot use database %s"), node->label);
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

// ── temi ─────────────────────────────────────────────────────────

#define THEME_ROW_H 34

// ricarica i colori dei widget che li memorizzano (gli altri leggono il tema a ogni frame)
int theme_pill_w(AppWindow* app);

void refresh_widget_colors(AppWindow* app) {
    Button* btns[] = { app->btn_run, app->btn_run_current, app->btn_commit, app->btn_rollback,
                       app->btn_format, app->btn_refresh, app->btn_history };
    for (size_t i = 0; i < sizeof(btns) / sizeof(btns[0]); i++) button_set_style(btns[i], btns[i]->style);
    button_set_icon(app->btn_run_current, BUTTON_ICON_PLAY, TH_ACCENT_TEXT);
    button_set_icon(app->btn_commit, BUTTON_ICON_CHECK, TH_SUCCESS);
    button_set_icon(app->btn_rollback, BUTTON_ICON_UNDO, TH_WARNING);
    table_view_apply_theme(app->results);
    tree_view_apply_theme(app->tree);
    learn_view_apply_theme(app->learn);
    Scrollbar* sbs[] = { app->tree_scroll, app->editor_scroll, app->editor_scroll_h, app->results_scroll_v, app->results_scroll_h };
    for (size_t i = 0; i < sizeof(sbs) / sizeof(sbs[0]); i++) scrollbar_apply_theme(sbs[i]);
    Color c = TH_TEXT_MUTED;
    if (app->status_kind == STATUS_OK)    c = TH_TEXT;
    if (app->status_kind == STATUS_ERROR) c = TH_ERROR;
    label_set_color(app->lbl_status, c);
    label_set_color(app->lbl_db_name, TH_TEXT);
    style_run_button(app);
}

void settings_store(AppWindow* app);

void set_theme(AppWindow* app, int index, bool announce) {
    if (!theme_get(index)) return;
    theme_apply(index);
    g_settings.theme = index;
    settings_store(app);
    refresh_widget_colors(app);
    if (announce) {
        char msg[96];
        snprintf(msg, sizeof(msg), tr("Theme: %s"), tr(theme_get(index)->name));
        set_status(app, STATUS_INFO, msg, "Ctrl+Shift+T next theme");
    }
}

// campione del tema: sfondo + accento
static void draw_theme_swatch(PlatformWindow* win, const Theme* t, int cx, int cy, int r) {
    ui_circle(win, cx, cy, r + 1, t->border_strong);
    ui_circle(win, cx, cy, r, t->surface_2);
    ui_circle(win, cx + r / 3, cy, r * 2 / 3, t->accent);
}

#define THEME_HEAD_H 26   // titoli delle colonne: scuri | chiari
#define THEME_COL_W 230

static Rect theme_row_rect(Rect menu, int index) {
    int col, pos = theme_menu_slot(index, &col);
    return (Rect){menu.x + 4 + col * THEME_COL_W, menu.y + THEME_HEAD_H + pos * THEME_ROW_H, THEME_COL_W - 8, THEME_ROW_H};
}

// tema successivo (dir = +1) o precedente nella stessa colonna, ricominciando dall'altro capo
static int theme_menu_step(int index, int dir) {
    int n = theme_count();
    for (int i = (index + dir + n) % n; i != index; i = (i + dir + n) % n)
        if (theme_get(i)->light == theme_get(index)->light) return i;
    return index;
}

static void draw_theme_menu(AppWindow* app) {
    if (!app->theme_menu_open) return;
    PlatformWindow* win = app->win;
    int n = theme_count();
    int w = 2 * THEME_COL_W, h = THEME_HEAD_H + theme_menu_rows() * THEME_ROW_H + 6;
    Rect b = app->theme_btn;
    Rect r = {SV_MAX(8, b.x + b.w - w), b.y + b.h + 6, w, h};
    app->theme_menu = r;
    platform_fill_rect_rounded(win, (Rect){r.x - 2, r.y + 3, r.w + 4, r.h + 4}, ui_alpha(TH_BG, 170), 10);
    ui_round_box(win, r, TH_SURFACE_2, TH_BORDER_STRONG, 8);
    const char* heads[2] = { tr("Dark themes"), tr("Light themes") };
    for (int c = 0; c < 2; c++) {
        Rect hr = {r.x + 4 + c * THEME_COL_W + 12, r.y + 4, THEME_COL_W - 20, THEME_HEAD_H - 4};
        platform_a11y_node(win, A11Y_LABEL, heads[c], NULL, hr, 0);
        platform_draw_text_ex(win, heads[c], -1, (Point){hr.x, ui_text_y(win, hr, TH_FONT_SMALL, FONT_UI_BOLD)},
                              TH_TEXT_DIM, TH_FONT_SMALL, FONT_UI_BOLD);
    }
    platform_fill_rect(win, (Rect){r.x + THEME_COL_W, r.y + 8, 1, r.h - 16}, TH_BORDER);
    for (int i = 0; i < n; i++) {
        const Theme* t = theme_get(i);
        Rect row = theme_row_rect(r, i);
        if (i == app->theme_hover) platform_fill_rect_rounded(win, row, TH_ELEVATED_HOVER, 6);
        draw_theme_swatch(win, t, row.x + 18, row.y + row.h / 2, 8);
        bool cur = i == theme_current();
        platform_a11y_node(win, A11Y_MENU_ITEM, tr(t->name), NULL, row, cur ? A11Y_SELECTED : 0);
        platform_draw_text_ex(win, tr(t->name), -1, (Point){row.x + 36, ui_text_y(win, row, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI)},
                              TH_TEXT, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI);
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
    platform_a11y_node(win, A11Y_BUTTON, tr(t->name), NULL, b, 0);
    bool hover = rect_has(b, app->mouse_x, app->mouse_y) || app->theme_menu_open;
    ui_round_box(win, b, hover ? TH_ELEVATED_HOVER : TH_ELEVATED, TH_BORDER_STRONG, 15);
    draw_theme_swatch(win, t, b.x + 17, b.y + 15, 7);
    if (app->compact < 2)
        platform_draw_text_ex(win, tr(t->name), -1, (Point){b.x + 32, ui_text_y(win, b, TH_FONT_UI, FONT_UI)}, TH_TEXT, TH_FONT_UI, FONT_UI);
    ui_icon_chevron(win, b.x + b.w - 15, b.y + 15, 9, app->theme_menu_open ? CHEVRON_UP : CHEVRON_DOWN, TH_TEXT_MUTED);
    return b.x;
}

// ritorna true se l'evento è stato consumato dal selettore temi
bool theme_handle_event(AppWindow* app, sEvent* evt) {
    if (evt->type == EVT_MOUSE_DOWN && evt->mouse_button == SV_MOUSE_LEFT && rect_has(app->theme_btn, evt->mouse_x, evt->mouse_y)) {
        app->theme_menu_open = !app->theme_menu_open;
        app->theme_hover = theme_current();
        return true;
    }
    if (!app->theme_menu_open) return false;
    Rect r = app->theme_menu;
    int dy = evt->mouse_y - r.y - THEME_HEAD_H, col = (evt->mouse_x - r.x - 4) / THEME_COL_W;
    int row = dy < 0 || col < 0 || col > 1 ? -1 : theme_menu_at(col, dy / THEME_ROW_H);
    bool in = rect_has(r, evt->mouse_x, evt->mouse_y) && row >= 0;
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
                case KEY_UP:     app->theme_hover = theme_menu_step(app->theme_hover, -1); return true;
                case KEY_DOWN:   app->theme_hover = theme_menu_step(app->theme_hover, +1); return true;
                case KEY_LEFT:
                case KEY_RIGHT: {   // l'altra colonna, alla stessa riga o all'ultima se è più corta
                    int c, pos = theme_menu_slot(app->theme_hover, &c), to = -1;
                    for (; pos >= 0 && to < 0; pos--) to = theme_menu_at(1 - c, pos);
                    if (to >= 0) app->theme_hover = to;
                    return true;
                }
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
    if (app->compact < 4) {   // con la finestra al minimo la versione lascia posto alla barra
        Rect vr = {52 + nw + 8, (MENUBAR_H + TOOLBAR_H / 2) - 9, 0, 18};
        char ver[32];
        snprintf(ver, sizeof(ver), "v%s", SV_VERSION_STR);
        vr.w = platform_measure_text_ex(win, ver, -1, TH_FONT_SMALL, FONT_MONO) + 12;
        platform_fill_rect_rounded(win, vr, TH_ELEVATED, 9);
        platform_draw_text_ex(win, ver, -1, (Point){vr.x + 6, ui_text_y(win, vr, TH_FONT_SMALL, FONT_MONO)},
                              TH_TEXT_DIM, TH_FONT_SMALL, FONT_MONO);
    }

    // selettore di pagina (segmenti)
    {
        Rect a = app->page_tabs[0], b = app->page_tabs[PAGE_TABS - 1];
        Rect all = { a.x, a.y, b.x + b.w - a.x, a.h };
        ui_round_box(win, all, TH_ELEVATED, TH_BORDER_STRONG, 8);
        for (int p = 0; p < PAGE_TABS; p++) {
            Rect r = app->page_tabs[p];
            bool on = app->page == p, hov = rect_has(r, app->mouse_x, app->mouse_y);
            Rect in = { r.x + 3, r.y + 3, r.w - 6, r.h - 6 };
            if (on) platform_fill_rect_rounded(win, in, TH_ACCENT_SOFT, 6);
            else if (hov) platform_fill_rect_rounded(win, in, TH_HOVER, 6);
            const char* lbl = page_label(p, app->compact);
            platform_a11y_node(win, A11Y_TAB, page_label(p, 0), NULL, r, on ? A11Y_SELECTED : 0);
            int w = platform_measure_text_ex(win, lbl, -1, TH_FONT_UI, FONT_UI_BOLD);
            platform_draw_text_ex(win, lbl, -1, (Point){r.x + (r.w - w) / 2, ui_text_y(win, r, TH_FONT_UI, FONT_UI_BOLD)},
                                  on ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_UI, FONT_UI_BOLD);
        }
        Rect pb = app->page_tabs[PAGE_TABS - 1];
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
    // Icona della chat: sempre all'estrema destra, 8 px dal bordo.
    Rect cb = {W - 8 - 28, (MENUBAR_H + TOOLBAR_H / 2) - 12, 28, 24};
    app->chat_btn = cb;
    platform_a11y_node(win, A11Y_BUTTON, tr("Assistant chat (Ctrl+Shift+A)"), NULL, cb, 0);
    bool chat_on = chat_visible(app);
    if (chat_on || rect_has(cb, app->mouse_x, app->mouse_y))
        platform_fill_rect_rounded(win, cb, chat_on ? TH_ACCENT_SOFT : TH_ELEVATED_HOVER, 6);
    ui_icon_chat(win, cb.x + 14, cb.y + 12, 15, chat_on ? TH_ACCENT : TH_TEXT_DIM);

    Rect pill = {cb.x - 8 - (tw + 46), (MENUBAR_H + TOOLBAR_H / 2) - 15, tw + 46, 30};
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
    platform_draw_text_ex(win, tr("EXPLORER"), -1,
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
    platform_draw_text_ex(win, tr("RESULTS"), -1, (Point){cx + 18, ui_text_y(win, st, TH_FONT_SMALL, FONT_UI_BOLD)},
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
    const char* meta = tr(app->status_meta);
    bool filtered = table_view_filtered(app->results) && grid_ready(app);
    if (filtered) {
        snprintf(meta_buf, sizeof(meta_buf), tr("%d of %d rows"), table_view_row_count(app->results),
                 app->results->result->num_rows);
        meta = meta_buf;
    }
    if (meta[0]) {
        int mw = platform_measure_text_ex(win, meta, -1, TH_FONT_SMALL + 1, FONT_MONO);
        int msg_w = platform_measure_text_ex(win, tr(app->lbl_status->text), -1, TH_FONT_UI, FONT_UI);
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
        snprintf(label, sizeof(label), tr("Result %d \xc2\xb7 %d row%s"), i + 1, r ? r->num_rows : 0,
                 r && r->num_rows == 1 ? "" : "s");
        int tw = platform_measure_text_ex(win, label, -1, TH_FONT_SMALL + 1, FONT_UI);
        Rect t = {x, y + 4, tw + 22, RESULT_TABS_H - 8};
        if (t.x + t.w > cx + cw - 10) break;   // le schede che non entrano restano raggiungibili con Ctrl+Tab
        app->tab_rects[i] = t;
        bool active = i == app->cur_tab;
        bool hover = rect_has(t, app->mouse_x, app->mouse_y);
        platform_a11y_node(win, A11Y_TAB, label, NULL, t, active ? A11Y_SELECTED : 0);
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
    if (se > sa) snprintf(sel, sizeof(sel), tr(" (%d selected)"), se - sa);
    char variants[3][160];
    snprintf(variants[0], sizeof(variants[0]), tr("Ln %d, Col %d%s    %d lines    UTF-8    SQL"),
             tb->cursor_line + 1, tb->cursor_col + 1, sel, tb->num_lines);
    snprintf(variants[1], sizeof(variants[1]), tr("Ln %d, Col %d%s"), tb->cursor_line + 1, tb->cursor_col + 1, sel);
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
    int tx_w   = app->in_transaction ? 12 + platform_measure_text_ex(win, tr("Transaction open"), -1, fs, FONT_UI) : 0;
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
        ui_text_clipped(win, tr("Transaction open"), x, ty, SV_MAX(0, limit - x), TH_WARNING, fs, FONT_UI);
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
        server_panel_set_top(app->server, MENUBAR_H);   // sopra il pannello, la barra dei menu
        server_panel_draw(app->server, app->win_w, app->win_h);
        draw_menubar(app);
        draw_ctx_menu(app);
        draw_settings(app);
        draw_info(app);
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
    } else if (app->page == PAGE_LEARN) {
        learn_page_draw(app);
    } else {
    widget_draw((Widget*)app->editor,           win);
    widget_draw((Widget*)app->editor_scroll,    win);
    widget_draw((Widget*)app->editor_scroll_h,  win);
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
    draw_chat(app);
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


