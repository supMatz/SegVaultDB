// Tipi e funzioni comuni ai file della finestra principale (window.c e window_*.c): privato di src/widgets.
// CR-M6: window.c era di 6 400 righe.
#ifndef SV_WINDOW_INT_H
#define SV_WINDOW_INT_H
#include "window.h"
#include "../platform/platform.h"
#include "label.h"
#include "theme.h"
#include "../app/sql_text.h"
#include "settings.h"
#include "result_export.h"
#include "../app/csv_import.h"
#include "table_designer.h"
#include "schema_view.h"
#include "../app/schema_model.h"
#include "../app/db_tools.h"
#include "users_view.h"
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
} RunJob;

typedef SvStrBuf SBuf;   // buffer comune (CR-B2); oom: un pezzo è andato perso e i successivi sono ignorati
#define sb_add svsb_puts

// ── funzioni condivise fra i file della finestra ──
bool use_database(AppWindow* app, const char* db);
QueryResult* ui_exec(const char* sql);
char* win_sql_literal(const Cell* c);
void set_status(AppWindow* app, StatusKind kind, const char* text, const char* meta);
void saved_delete(AppWindow* app, int row);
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
