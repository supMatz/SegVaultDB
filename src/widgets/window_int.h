// Tipi e funzioni comuni ai file della finestra principale (window.c e window_*.c): privato di src/widgets.
// CR-M6: window.c era di 6 400 righe.
#ifndef SV_WINDOW_INT_H
#define SV_WINDOW_INT_H
#include "../app/i18n.h"
#include "window.h"
#include "../platform/platform.h"
#include "label.h"
#include "theme.h"
#include "../app/sql_text.h"
#include "settings.h"
#include "view_export.h"
#include "../app/csv_import.h"
#include "table_designer.h"
#include "schema_view.h"
#include "learn_view.h"
#include "../app/schema_model.h"
#include "../app/db_tools.h"
#include "../app/remote_db.h"
#include "users_view.h"
#include "sites_view.h"
#include "mysql_import.h"
#include "sql_import.h"
#include "sql_dump.h"
#include <stdio.h>
#include <strings.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <sys/stat.h>
#include "platform_compat.h"
#include "../app/sql_quote.h"
#include <errno.h>
#include <time.h>
#include <stdatomic.h>


// esecuzione in background (vedi app_window_run)
typedef struct { char* sql; bool ok; int rows; double ms; } RunLog;

typedef struct RunJob {
    char*        text;            // copia del testo eseguito
    SqlRange*    ranges;
    int          n;
    int          total_code;      // statement con codice
    RunLog*      log;             // uno per statement eseguito (per la cronologia)
    int          log_n;
    QueryResult* grids[MAX_RESULT_TABS];   // risultati tabellari (gli ultimi MAX_RESULT_TABS)
    int          ngrids;
    QueryResult* failed;
    int          failed_idx, failed_offset;
    int          executed, affected;
    double       total_ms;
    bool         changed;         // DDL/DML eseguito: albero e completamento da aggiornare
    bool         cancelled;       // fermato prima di uno statement
    bool         keep_going;      // Settings: continua dopo un errore
    int          nerrors;         // statement falliti (con keep_going)
    bool         import;          // import di un file: le stored routine non supportate vengono saltate
    int          routines_skipped;
    char         routines[256];   // nomi delle routine saltate ("a, b, c")
    char         label[96];       // descrizione per lo stato ("Import of clienti.csv", ...)
    atomic_int   done;
    atomic_int   cancel;
    atomic_int   current;         // statement in esecuzione (1-based)
    struct RemoteDb* remote;      // AP1: statement mandati al server esterno invece che al motore
} RunJob;

typedef SvStrBuf SBuf;   // buffer comune (CR-B2); oom: un pezzo è andato perso e i successivi sono ignorati
#define sb_add svsb_puts

#define BAR_ROW_H  32             // barra comandi (trova / sostituisci / vai alla riga)
#define BAR_BTN_W  26

typedef struct { const char* path; const char* until; char* err; size_t errn; bool backup, ok; } BackupJob;   // until: PITR
enum { CTXK_NONE = 0, CTXK_GRID, CTXK_EDITOR, CTXK_MENU, CTXK_TREE };
// ── funzioni condivise fra i file della finestra ──
int theme_pill_w(AppWindow* app);
bool theme_handle_event(AppWindow* app, sEvent* evt);
void sync_scrollbars(AppWindow* app);
void set_theme(AppWindow* app, int index, bool announce);
void saved_show(AppWindow* app);
void saved_load(AppWindow* app);
void preview_table(AppWindow* app, const char* db, const char* table);
const char* page_label(int page, int level);
void on_tree_activate(TreeNode* node, void* ud);
void on_results_activate(int row, void* ud);
void on_history_click(void* ud);
void layout_toolbar(AppWindow* app);
void history_toggle(AppWindow* app);
void history_load(AppWindow* app);
bool fk_follow(AppWindow* app, bool parent, bool run);
const char* find_db_name(TreeNode* node);
void draw_tooltip(AppWindow* app);
void draw_menubar(AppWindow* app);
void draw_ctx_menu(AppWindow* app);
void draw_confirm(AppWindow* app);
int db_pill_text_w(AppWindow* app);
void settings_store(AppWindow* app);
void settings_open_panel(AppWindow* app);
#define SETTINGS_SECT_ASSISTANT 7          // posizione di "Assistant" in SETTINGS_SECTIONS
void settings_handle_event(AppWindow* app, sEvent* evt);
bool saved_add(AppWindow* app, const char* name_in);
void refresh_widget_colors(AppWindow* app);
void layout_widgets(AppWindow* app);
void history_trim(AppWindow* app, int keep);
ExportOptions export_options(const char* table);
void draw_settings(AppWindow* app);
void draw_info(AppWindow* app);
void draw_help(AppWindow* app);
void backup_job(void* a);
void apply_settings(AppWindow* app);
bool write_text_file(const char* path, const char* text);
char* ui_read_file(const char* path, size_t* out_len);
void ui_call(void (*fn)(void* arg), void* arg);
typedef struct { const char* db; bool drop, ok; char err[400]; } DbNameJob;   // window_wait.c: USE o DROP DATABASE
void db_name_job(void* a);
bool save_to(AppWindow* app, const char* path);
extern atomic_int*  s_ui_cancel;
extern atomic_llong s_prog_done, s_prog_total;
bool run_file(AppWindow* app, const char* path);
char* read_whole_file(const char* path, size_t* out_len);
char* read_text_file(const char* path, bool* truncated);
bool open_from(AppWindow* app, const char* path);
void on_bar_input_change(LineEdit* le, void* ud);
void now_str(char* buf, size_t n);
void layout_bar(AppWindow* app);
void join_path(char* out, size_t n, const char* dir, const char* name);
void editor_append(AppWindow* app, const char* text);
bool import_csv(AppWindow* app, const char* path);
bool file_pick_tick(AppWindow* app);
void file_pick_start(AppWindow* app);
void expand_path(const char* in, char* out, size_t n);
bool dump_database(AppWindow* app, const char* path);
void draw_bar(AppWindow* app);
void cmd_new(AppWindow* app);
// nuovo script senza file con questo testo (da salvare: non sovrascrive il file aperto)
void cmd_new_text(AppWindow* app, const char* text);
const char* base_name(const char* p);
bool bar_visible(const AppWindow* app);
void bar_submit(AppWindow* app, bool shift, bool ctrl);
void bar_replace_one(AppWindow* app);
void bar_replace_all(AppWindow* app);
void bar_open_file(AppWindow* app, BarMode mode);
void bar_open(AppWindow* app, BarMode mode, bool replace);
const char* bar_label(const AppWindow* app);
bool bar_handle_event(AppWindow* app, sEvent* evt);
void bar_find(AppWindow* app, bool backwards);
void bar_close(AppWindow* app);
void bar_apply_search(AppWindow* app, bool select_first);
void update_session(AppWindow* app);
void style_run_button(AppWindow* app);
void show_result(AppWindow* app, QueryResult* r);
void set_result_tabs(AppWindow* app, QueryResult** rs, int n, int select);
extern AppWindow* s_ui_app;          // finestra principale (per ui_exec delle funzioni senza app);
void run_text(AppWindow* app, char* text, int base, bool from_editor, const char* label);
void refresh_tree(AppWindow* app);
extern bool g_next_run_import;          // il prossimo run_text viene da un file (dump / script);
void finish_run(AppWindow* app);
bool busy_guard(AppWindow* app);
void set_page(AppWindow* app, int page);
bool design_db(AppWindow* app, char* db, size_t n);
// IM1, window_learn.c: la pagina degli esercizi (il corso e' il testo dell'editor)
void learn_page_sync(AppWindow* app);
void learn_page_draw(AppWindow* app);
bool learn_page_event(AppWindow* app, sEvent* evt);
void update_start(AppWindow* app, bool apply);   // U9, window_exec.c
bool update_tick(AppWindow* app);
bool use_database(AppWindow* app, const char* db);
QueryResult* ui_exec(const char* sql);
char* win_sql_literal(const Cell* c);
void set_status(AppWindow* app, StatusKind kind, const char* text, const char* meta);
void saved_delete(AppWindow* app, int row);
bool saved_export(AppWindow* app, const char* path);
bool saved_import(AppWindow* app, const char* path);
void row_delete(AppWindow* app);
bool rect_has(Rect r, int x, int y);
void on_filter_change(LineEdit* le, void* ud);
void history_add(AppWindow* app, const char* sql, bool ok, int rows, double ms);
Row* grid_row(AppWindow* app, int i);
bool grid_ready(const AppWindow* app);
bool grid_has_row(AppWindow* app);
bool grid_has_col(AppWindow* app);
Cell* grid_cell(AppWindow* app);
void gedit_refresh(AppWindow* app);
void gedit_place_editor(AppWindow* app);
bool gedit_handle_event(AppWindow* app, sEvent* evt);
bool gedit_editing(const AppWindow* app);
bool filter_handle_event(AppWindow* app, sEvent* evt);
void filter_focus(AppWindow* app);
void edit_set_null(AppWindow* app);
void edit_end(AppWindow* app);
void edit_begin(AppWindow* app, const char* initial);
void draw_cell_view(AppWindow* app);
void draw_bar_button(AppWindow* app, Rect r, const char* text, bool active);

// window_chat.c: chat laterale dell'assistente (AS2)
typedef struct ChatPanel ChatPanel;
void chat_toggle(AppWindow* app);
void chat_ask(AppWindow* app, const char* question);   // apre la chat e manda la domanda
void chat_free(AppWindow* app);
bool chat_visible(const AppWindow* app);
bool chat_event(AppWindow* app, sEvent* evt);
bool chat_tick(AppWindow* app, uint64_t now_ms);
void draw_chat(AppWindow* app);
// window_dock.c: pannelli sui lati, linguette, bordi trascinabili
void dock_layout(AppWindow* app); void dock_draw_drag(AppWindow* app); void dock_reset(AppWindow* app);
bool chat_header_hit(const AppWindow* app, int x, int y);   // riga del titolo, pulsanti esclusi
 void dock_draw_tabs(AppWindow* app); bool dock_event(AppWindow* app, sEvent* evt);
bool dock_panel_rect(const AppWindow* app, int panel, Rect* r); bool dock_panel_shown(const AppWindow* app, int panel);
bool draft_save(AppWindow* app);
void draft_discard(AppWindow* app);
void draft_add(AppWindow* app);
void copy_and_report(AppWindow* app, const char* text, const char* what);
void chart_toggle(AppWindow* app);
bool chart_showing(AppWindow* app);
void cell_view_open(AppWindow* app);
void cell_view_handle_event(AppWindow* app, sEvent* evt);
const char* cell_text(const Cell* c);
void apply_filter_text(AppWindow* app, const char* text);

#endif
