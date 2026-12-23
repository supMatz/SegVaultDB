/*
SCOPO: pannelli della finestra: impostazioni, About, SQL supportato, scorciatoie (F1).
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"

// ── Settings ─────────────────────────────────────────────────────

static const char* const SETTINGS_SECTIONS[] = { "Appearance", "Layout", "Editor", "Results", "Execution", "Export", "Server", "Assistant" };
#define SETTINGS_NSECT 8
#if SETTINGS_SECT_ASSISTANT != SETTINGS_NSECT - 1
#error "SETTINGS_SECT_ASSISTANT non segue SETTINGS_SECTIONS"
#endif
#define SET_ROW_H 54

// indici (in settings_get) delle voci della sezione
static int settings_rows(int section, int* out, int max) {
    int n = 0;
    for (int i = 0; i < settings_count() && n < max; i++)
        if (!strcmp(settings_get(i)->section, SETTINGS_SECTIONS[section])) out[n++] = i;
    return n;
}

void apply_settings(AppWindow* app) {
    Settings* s = &g_settings;
    i18n_set(s->language);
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
    tb->minimap            = s->minimap;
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
void settings_store(AppWindow* app) {
    g_settings.font_size = app->editor->font_size;
    g_settings.theme = theme_current();
    if (app->settings_path[0]) settings_save(app->settings_path);
}

static void settings_changed(AppWindow* app) {
    apply_settings(app);
    settings_store(app);
}

void settings_open_panel(AppWindow* app) {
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

void draw_settings(AppWindow* app) {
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
    platform_draw_text_ex(win, tr("Settings"), -1, (Point){r.x + 20, r.y + 20}, TH_TEXT, 17, FONT_UI_BOLD);
    for (int i = 0; i < SETTINGS_NSECT; i++) {
        Rect sr = {r.x + 10, r.y + 64 + i * 36, nav_w - 20, 32};
        g_set_sect[i] = sr;
        bool cur = i == app->settings_section;
        if (cur) platform_fill_rect_rounded(win, sr, TH_ACCENT_SOFT, 6);
        else if (rect_has(sr, app->mouse_x, app->mouse_y)) platform_fill_rect_rounded(win, sr, TH_ELEVATED_HOVER, 6);
        platform_draw_text_ex(win, tr(SETTINGS_SECTIONS[i]), -1, (Point){sr.x + 12, ui_text_y(win, sr, TH_FONT_UI, cur ? FONT_UI_BOLD : FONT_UI)},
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
    platform_draw_text_ex(win, tr(SETTINGS_SECTIONS[app->settings_section]), -1, (Point){cx, r.y + 24},
                          TH_TEXT, 15, FONT_UI_BOLD);
    for (int k = 0; k < 32; k++) g_set_rows[k] = g_set_ctrl[k] = (Rect){0, 0, 0, 0};
    for (int k = g_set_first; k < n && k < g_set_first + vis; k++) {
        const SettingDef* d = settings_get(rows[k]);
        Rect row = {cx - 10, top + (k - g_set_first) * SET_ROW_H, cw + 20, SET_ROW_H - 4};
        g_set_rows[k] = row;
        if (k == app->settings_sel) platform_fill_rect_rounded(win, row, TH_ELEVATED, 8);
        int ctrl_w = SV_MIN(240, cw / 2);
        platform_draw_text_ex(win, tr(d->label), -1, (Point){cx, row.y + 9}, TH_TEXT, TH_FONT_UI, FONT_UI_BOLD);
        ui_text_clipped(win, tr(d->help), cx, row.y + 29, cw - ctrl_w - 24, TH_TEXT_DIM, TH_FONT_SMALL + 1, FONT_UI);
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
            bool text = d->kind == SET_TEXT;
            if (!text || !d->text[0]) v = tr(v);           // il testo scritto dall'utente non si traduce
            if (text) {                                      // AS1: campo di testo, si modifica nella barra
                ui_text_clipped(win, v, box.x + 10, ui_text_y(win, box, TH_FONT_UI, FONT_UI), box.w - 20,
                                d->text[0] ? TH_TEXT : TH_TEXT_FAINT, TH_FONT_UI, FONT_UI);
                continue;
            }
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
    snprintf(where, sizeof(where), tr("Saved automatically \xc2\xb7 %s"), app->settings_path[0] ? app->settings_path : tr("(no data directory)"));
    ui_text_clipped(win, where, fr.x, ui_text_y(win, fr, TH_FONT_SMALL, FONT_UI), g_set_reset.x - fr.x - 12,
                    TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    draw_bar_button(app, g_set_reset, "Reset section", false);
    draw_bar_button(app, g_set_done, "Done", true);
    const char* hint = "\xe2\x86\x91\xe2\x86\x93 choose  \xc2\xb7  \xe2\x86\x90\xe2\x86\x92 change  \xc2\xb7  Tab section  \xc2\xb7  Esc close";
    hint = tr(hint);
    ui_text_clipped(win, hint, r.x + 20, r.y + r.h - 34, nav_w - 24, TH_TEXT_FAINT, TH_FONT_SMALL, FONT_UI);
    platform_reset_clip(win);
}

static void settings_change(AppWindow* app, int k, int dir) {
    int rows[32];
    int n = settings_rows(app->settings_section, rows, 32);
    if (k < 0 || k >= n) return;
    if (settings_get(rows[k])->kind == SET_TEXT) {   // AS1: modello, indirizzo, chiave
        app->settings_open = false;
        app->bar_setting = rows[k];
        bar_open(app, BAR_SETTING_TEXT, false);
        return;
    }
    settings_step(rows[k], dir);
    settings_changed(app);
}

void settings_handle_event(AppWindow* app, sEvent* evt) {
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
                for (int k = 0; k < n; k++) {
                    const SettingDef* d = settings_get(rows[k]);
                    if (d->kind == SET_TEXT) d->text[0] = '\0';
                    else *d->value = d->def;
                }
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
    "Exercises for Databases 1 and 2: the examples/ folder (01_universita.sql ... 05_bd2_transazioni_trigger.sql); 02, 03 and 05 also open as Learn pages (Alt+L)",
    "Sample databases (university, online shop, film rental): Help > Sample database",
};

void draw_info(AppWindow* app) {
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
    platform_draw_text_ex(win, app->info_page == 1 ? tr("About SegVault") : tr("Supported SQL"), -1,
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
    { "Ctrl+Shift+D", "SQL editor / schema designer" }, { "Ctrl+Shift+A", "Assistant chat" }, { "Ctrl+Shift+G", "Search in the whole database" }, { "Designer: Enter / Del", "Edit / drop selected table" },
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

void draw_help(AppWindow* app) {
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

    platform_draw_text_ex(win, tr("Keyboard shortcuts"), -1, (Point){r.x + 24, r.y + 18}, TH_TEXT, 16, FONT_UI_BOLD);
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


