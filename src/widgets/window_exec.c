/*
SCOPO: esecuzione delle query in un thread (RunJob): avvio, avanzamento, fine, cronologia, risultati nelle schede.
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"
#include "../app/devtools.h"
#include "../app/sql_explain.h"
#include "../bridge/db_api.h"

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

        QueryResult* res = j->remote ? remote_execute(j->remote, stmt) : db_execute(stmt);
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
void style_run_button(AppWindow* app) {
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
bool busy_guard(AppWindow* app) {
    if (!app->job) return false;
    set_status(app, STATUS_INFO, "A query is running \xc2\xb7 press Stop (or Esc) to cancel it", "");
    return true;
}

void app_window_cancel(AppWindow* app) {
    if (!app || !app->job) return;
    atomic_store(&app->job->cancel, 1);
    db_request_cancel();
    remote_cancel(app->job->remote);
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
void run_text(AppWindow* app, char* text, int base, bool from_editor, const char* label) {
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
            snprintf(msg, sizeof(msg), tr("Line %d: %s \xc2\xb7 nothing was executed"), line + 1, why);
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
    j->remote = app->remote;
    app->job = j;
    app->job_base_line = from_editor ? textbox_line_of_offset(tb, base) : -1;
    app->job_base_off = from_editor ? base : -1;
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
void finish_run(AppWindow* app) {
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
        // DI4: il motore dà anche riga e colonna esatte nello statement: cursore sul punto
        int col = 0;
        const QueryResult* fr = j->failed;
        if (fr && fr->error_line > 0 && app->job_base_off >= 0) {
            int p = j->failed_offset;
            line = SV_MAX(0, app->job_base_line);
            for (int k = 0; k < p && j->text[k]; k++) if (j->text[k] == '\n') line++;
            for (int l = 1; l < fr->error_line && j->text[p]; p++) if (j->text[p] == '\n') { l++; line++; }
            for (int c = 1; c < fr->error_col && j->text[p] && j->text[p] != '\n'; c++) p++;
            col = textbox_goto_offset(tb, app->job_base_off + p);
        }
        if (app->job_base_line >= 0) {
            textbox_set_error_line(tb, line);
            textbox_scroll_to_line(tb, line);
        }

        char title[128];
        if (j->total_code > 1) snprintf(title, sizeof(title), tr("Statement %d of %d failed"), j->failed_idx, j->total_code);
        else                   snprintf(title, sizeof(title), tr("Query failed"));
        if (app->job_base_line >= 0 && col > 0) snprintf(msg, sizeof(msg), tr("Line %d, column %d: %s"), line + 1, col, err);
        else if (app->job_base_line >= 0) snprintf(msg, sizeof(msg), tr("Line %d: %s"), line + 1, err);
        else snprintf(msg, sizeof(msg), tr("%s%sstatement %d: %s"), j->label, j->label[0] ? tr(" failed at ") : tr("Failed at "),
                      j->failed_idx, err);
        snprintf(meta, sizeof(meta), tr("%d of %d executed"), j->failed_idx - 1, j->total_code);
        show_result(app, NULL);
        table_view_set_message(app->results, TABLE_MSG_ERROR, title, err);
        table_view_set_hint(app->results, sql_error_explain(err));
        set_status(app, STATUS_ERROR, msg, meta);
    } else if (j->cancelled || cancelled_select) {
        int done_ok = j->executed - (cancelled_select ? 1 : 0);
        snprintf(msg, sizeof(msg), tr("Cancelled after %d of %d statement%s"), done_ok, j->total_code,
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
        if (ng > 1)          snprintf(msg, sizeof(msg), tr("%d statements executed \xc2\xb7 %d result sets"), j->executed, ng);
        else if (j->executed > 1) snprintf(msg, sizeof(msg), tr("%d statements executed"), j->executed);
        else                 snprintf(msg, sizeof(msg), tr("%d row%s returned"), grid->num_rows, grid->num_rows == 1 ? "" : "s");
        if (j->remote && grid->error[0]) {                        // nota su un risultato riuscito (righe tagliate dal server remoto)
            size_t ml = strlen(msg);
            snprintf(msg + ml, sizeof(msg) - ml, " \xc2\xb7 %s", tr(grid->error));
        }
        snprintf(meta, sizeof(meta), tr("%d rows  \xc2\xb7  %d cols  \xc2\xb7  %.1f ms"),
                 grid->num_rows, grid->num_cols, j->total_ms);
        set_status(app, STATUS_OK, msg, meta);
    } else {
        show_result(app, NULL);
        char detail[160];
        snprintf(detail, sizeof(detail), tr("%d row%s affected  \xc2\xb7  %.1f ms"),
                 j->affected, j->affected == 1 ? "" : "s", j->total_ms);
        if (j->executed > 1) snprintf(msg, sizeof(msg), tr("%d statements executed"), j->executed);
        else                 snprintf(msg, sizeof(msg), tr("Query OK"));
        table_view_set_message(app->results, TABLE_MSG_OK, msg, detail);
        snprintf(meta, sizeof(meta), "%.1f ms", j->total_ms);
        set_status(app, STATUS_OK, msg, meta);
    }

    if (j->keep_going && j->nerrors > 0 && j->executed > j->nerrors && !j->cancelled) {
        // modalità "continua": risultati mostrati, errori riassunti nello stato
        int line = SV_MAX(0, app->job_base_line);
        for (int k = 0; k < j->failed_offset && j->text[k]; k++) if (j->text[k] == '\n') line++;
        if (app->job_base_line >= 0) { textbox_set_error_line(tb, line); textbox_scroll_to_line(tb, line); }
        snprintf(msg, sizeof(msg), tr("%d of %d statements failed \xc2\xb7 first at line %d: %s"), j->nerrors,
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
            snprintf(title, sizeof(title), tr("Import done \xc2\xb7 %d statements"), j->executed - j->routines_skipped);
            snprintf(detail, sizeof(detail), "Tables, views, triggers and data were imported. %d stored procedure%s / "
                     "function%s use statements SegVault does not run yet (DECLARE, RETURN, SELECT ... INTO, loops) "
                     "and were left out: %s.", j->routines_skipped, j->routines_skipped == 1 ? "" : "s",
                     j->routines_skipped == 1 ? "" : "s", j->routines);
            table_view_set_message(app->results, TABLE_MSG_OK, title, detail);
        }
    } else if (j->label[0] && j->failed_idx == 0 && !j->cancelled) {
        snprintf(msg, sizeof(msg), tr("%s: done \xc2\xb7 %d statement%s"), j->label, j->executed, j->executed == 1 ? "" : "s");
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

// ── U9: aggiornamento di SegVault dall'ultima release su GitHub ──

typedef struct UpdJob { bool apply; atomic_int done, cancel; int rc; char tag[32], err[400]; } UpdJob;

static void upd_worker(void* arg) {
    UpdJob* u = arg;
    db_set_thread_cancel(&u->cancel);                    // run_wait ferma curl se si chiude l'app
    u->rc = devtools_update(u->apply, u->tag, sizeof(u->tag), u->err, sizeof(u->err));
    db_set_thread_cancel(NULL);
    atomic_store(&u->done, 1);
}

// apply false: solo il controllo all'avvio, che avvisa se c'è una versione nuova
void update_start(AppWindow* app, bool apply) {
    if (app->upd) { if (apply) set_status(app, STATUS_INFO, "Checking for updates\xe2\x80\xa6", ""); return; }
    UpdJob* u = calloc(1, sizeof(*u));
    if (!u) return;
    u->apply = apply;
    app->upd_thread = platform_thread_start(upd_worker, u);
    if (!app->upd_thread) { free(u); return; }
    app->upd = u;
    if (apply) set_status(app, STATUS_INFO, "Checking for updates\xe2\x80\xa6", "");
}

bool update_tick(AppWindow* app) {
    UpdJob* u = app->upd;
    if (!u || !atomic_load(&u->done)) return false;
    platform_thread_join(app->upd_thread);
    app->upd_thread = NULL;
    app->upd = NULL;
    char msg[160];
    if (u->rc == 2) {
        snprintf(msg, sizeof(msg), tr("Updated to %s: restart SegVault to use it"), u->tag);
        set_status(app, STATUS_OK, msg, "");
    } else if (u->rc == 1) {
        snprintf(msg, sizeof(msg), tr("SegVault %s is available: Help > Update SegVault"), u->tag);
        set_status(app, STATUS_INFO, msg, "");
    } else if (u->apply && u->rc == 0) set_status(app, STATUS_OK, "SegVault is up to date", SV_VERSION_STR);
    else if (u->apply) set_status(app, STATUS_ERROR, u->err, "");   // all'avvio un errore (niente rete) non disturba
    free(u);
    return true;
}

void app_window_destroy(AppWindow* app) {
    if (!app) return;
    if (app->upd) { atomic_store(&app->upd->cancel, 1); platform_thread_join(app->upd_thread); free(app->upd); app->upd = NULL; }
    if (s_ui_app == app) { s_ui_app = NULL; dbt_set_exec(NULL); }
    server_panel_destroy(app->server);      // prima del motore: le richieste in corso finiscono qui
    app->server = NULL;
    if (app->job) {   // chiusura durante un'esecuzione: annulla e attende il thread prima di chiudere il motore
        atomic_store(&app->job->cancel, 1);
        db_request_cancel();
        remote_cancel(app->job->remote);
        if (app->job_thread) platform_thread_join(app->job_thread);
        app->job_thread = NULL;
        finish_run(app);
    }
    remote_close(app->remote);
    app->remote = NULL;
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
    widget_destroy((Widget*)app->editor_scroll_h);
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
    learn_view_destroy(app->learn);
    chat_free(app);
    for (int c = 0; c < GE_MAX_COLS; c++) free(app->draft_vals[c]);
    free(app);
}


