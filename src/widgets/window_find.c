/*
SCOPO: barra comandi: trova, sostituisci, vai alla riga e le altre richieste di una riga (per esempio il percorso di un backup).
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"
#include "../app/table_design.h"
#include "../app/assistant.h"

// ── barra comandi: trova / sostituisci / vai alla riga ───────────


typedef struct { AssistConfig cfg; const char* db; char* schema; const char* stmt; const char* question; char* out; char* err; size_t errn; } AssistJob;

static void assist_job(void* a) {
    AssistJob* j = a;
    j->out = assistant_ask(&j->cfg, j->db, j->schema, j->stmt, j->question, j->err, j->errn);
}

bool bar_visible(const AppWindow* app) { return app->bar_mode != BAR_NONE; }

const char* bar_label(const AppWindow* app) {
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
        case BAR_SCHEMA_DIFF: return "Compare schema";
        case BAR_REMOTE: return "Connect to server";
        case BAR_ASSIST: return "Ask the assistant";
        case BAR_SETTING_TEXT: return settings_get(app->bar_setting)->label;
        case BAR_SAVE_QUERY: return "Save query as";
        case BAR_SAVED_EXPORT: return "Export saved queries";
        case BAR_SAVED_IMPORT: return "Import saved queries";
        default:       return NULL;
    }
}

void layout_bar(AppWindow* app) {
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

void bar_apply_search(AppWindow* app, bool select_first) {
    LineEdit* in = app->bar_input;
    textbox_set_search(app->editor, in->text, app->find_case, app->find_word);
    if (!in->text[0]) { in->error = false; return; }
    bool found = select_first ? textbox_find_next(app->editor, false, true) : textbox_search_count(app->editor, NULL) > 0;
    in->error = !found;
}

void bar_open(AppWindow* app, BarMode mode, bool replace) {
    bool was_find = app->bar_mode == BAR_FIND;
    app->bar_mode = mode;
    app->bar_input->secret = false;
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
        snprintf(ph, sizeof(ph), tr("Text to find in every table of %.60s (any column, any case)"), app->search_db);
        app->bar_input->placeholder = ph;
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_REMOTE) {
        line_edit_set_text(app->bar_input, "");
        app->bar_input->placeholder = tr("user:password@host:port/database (the password is not saved)");
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_ASSIST && g_settings.assist_provider == AP_NONE) {
        app->bar_mode = BAR_NONE;                        // AS1: nessun modello prestabilito, prima si collega
        settings_open_panel(app);
        app->settings_section = 6;
        set_status(app, STATUS_ERROR, "Connect a model first: Settings > Assistant", "");
        return;
    } else if (mode == BAR_SETTING_TEXT) {
        const SettingDef* d = settings_get(app->bar_setting);
        line_edit_set_text(app->bar_input, d->text);
        app->bar_input->secret = d->secret;
        app->bar_input->placeholder = tr(d->help);
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_ASSIST) {
        line_edit_set_text(app->bar_input, "");
        app->bar_input->placeholder = tr("Question in plain words: the SQL is written into the editor, never run");
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_SCHEMA_DIFF) {
        line_edit_set_text(app->bar_input, "");
        static char ph[140];
        snprintf(ph, sizeof(ph), tr("Database to migrate: it gets the tables of %.60s"), app->search_db);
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
        if (mode == BAR_RESTORE)                       // P4.4: ripristino a un istante con l'archivio del log
            set_status(app, STATUS_INFO, "To stop at a moment, add  @ YYYY-MM-DD HH:MM:SS  after the folder (WAL archive on before the backup)", "");
        textbox_set_search(app->editor, NULL, false, false);
    } else if (mode == BAR_IMPORT_CSV || mode == BAR_RUN_FILE || mode == BAR_DUMP ||
               mode == BAR_SAVED_EXPORT || mode == BAR_SAVED_IMPORT) {
        char buf[1100];
        const char* db = db_current_database();
        char name[200];
        if (mode == BAR_DUMP) snprintf(name, sizeof(name), "%.100s_dump.sql", db && db[0] ? db : "database");
        else if (mode == BAR_SAVED_EXPORT) snprintf(name, sizeof(name), "shared_queries.sql");
        else name[0] = '\0';
        join_path(buf, sizeof(buf), app->data_dir[0] ? app->data_dir : ".", name);
        line_edit_set_text(app->bar_input, buf);
        app->bar_input->placeholder = mode == BAR_IMPORT_CSV ? "Path of the .csv file (the table takes the file name)"
                                    : mode == BAR_RUN_FILE   ? "Path of the .sql file to execute"
                                    : mode == BAR_SAVED_EXPORT ? "Path of the .sql file to write (send it to whoever you want)"
                                    : mode == BAR_SAVED_IMPORT ? "Path of the saved-queries file (same names are replaced)"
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
        mode == BAR_RUN_FILE || mode == BAR_DUMP || mode == BAR_BACKUP || mode == BAR_RESTORE ||
        mode == BAR_SAVED_EXPORT || mode == BAR_SAVED_IMPORT) app->bar_input->anchor = -1; // cursore in fondo
    else line_edit_select_all(app->bar_input);
}

void bar_close(AppWindow* app) {
    if (!bar_visible(app)) return;
    app->bar_mode = BAR_NONE;
    app->tip_target = -1;
    textbox_set_search(app->editor, NULL, false, false);
    line_edit_focus(app->bar_input, false);
    line_edit_focus(app->bar_replace_input, false);
    app->bar_input->error = false;
    if (app->bar_input->secret) line_edit_set_text(app->bar_input, "");   // la chiave non resta nel campo
    app->bar_input->secret = false;
    layout_bar(app);
    textbox_focus(app->editor, true);
}

void bar_find(AppWindow* app, bool backwards) {
    if (!app->bar_input->text[0]) return;
    textbox_set_search(app->editor, app->bar_input->text, app->find_case, app->find_word);
    app->bar_input->error = !textbox_find_next(app->editor, backwards, false);
}

void bar_replace_one(AppWindow* app) {
    if (!app->bar_input->text[0]) return;
    bar_apply_search(app, false);
    textbox_replace_current(app->editor, app->bar_replace_input->text);
}

void bar_replace_all(AppWindow* app) {
    if (!app->bar_input->text[0]) return;
    bar_apply_search(app, false);
    int n = textbox_replace_all(app->editor, app->bar_replace_input->text);
    char msg[96];
    snprintf(msg, sizeof(msg), n ? tr("Replaced %d occurrence%s") : tr("No occurrences to replace"), n, n == 1 ? "" : "s");
    set_status(app, n ? STATUS_OK : STATUS_INFO, msg, "");
}

// Invio nel campo principale: dipende dalla modalità
void bar_submit(AppWindow* app, bool shift, bool ctrl) {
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
                snprintf(msg, sizeof(msg), tr("Exported %d rows as %s to %s"), table_view_row_count(app->results),
                         export_format_name(fmt), path);
                set_status(app, STATUS_OK, msg, "");
                bar_close(app);
            } else {
                snprintf(msg, sizeof(msg), tr("Cannot write %s: %s"), path, strerror(errno));
                set_status(app, STATUS_ERROR, msg, "");
                in->error = true;
            }
            break;
        }
        case BAR_SAVE_QUERY:
            if (saved_add(app, in->text)) bar_close(app); else in->error = true;
            break;
        case BAR_SAVED_EXPORT: case BAR_SAVED_IMPORT: {
            char path[1024];
            expand_path(in->text, path, sizeof(path));
            size_t pl = strlen(path);
            if (!pl || path[pl - 1] == '/' || path[pl - 1] == '\\') { in->error = true; return; }
            bool ok = app->bar_mode == BAR_SAVED_EXPORT ? saved_export(app, path) : saved_import(app, path);
            if (ok) bar_close(app); else in->error = true;
            break;
        }
        case BAR_SCHEMA_DIFF: {                          // lo script va nell'editor da rivedere: non si esegue da qui
            if (!in->text[0]) { in->error = true; return; }
            if (busy_guard(app)) return;
            char err[200];
            char* sql = design_diff_sql(app->search_db, in->text, err, sizeof(err));
            if (!sql) { set_status(app, STATUS_ERROR, err, ""); in->error = true; return; }
            size_t n = strlen(sql);
            while (n && sql[n - 1] == '\n') sql[--n] = '\0';   // editor_append aggiunge il ";" solo se manca
            editor_append(app, sql);
            free(sql);
            set_status(app, STATUS_OK, "Migration script inserted into the editor: review it, then run it", in->text);
            bar_close(app);
            break;
        }
        case BAR_ASSIST: {                               // AP4: la risposta va nell'editor da rivedere, mai eseguita
            if (!in->text[0]) { in->error = true; return; }
            if (busy_guard(app)) return;
            char err[400] = "";
            char* stmt = NULL;
            if (textbox_get_run_text(app->editor, &stmt) < 0) stmt = NULL;
            int ap = g_settings.assist_provider;        // AS1: AP_CLAUDE_LOGIN usa il token di ant auth login
            if (ap == AP_CLAUDE_KEY && !g_settings.assist_key[0]) {
                set_status(app, STATUS_ERROR, "Write the API key in Settings > Assistant", "");
                in->error = true;
                return;
            }
            AssistJob aj = { .cfg = { ap == AP_LOCAL ? ASSIST_OPENAI : ASSIST_CLAUDE, g_settings.assist_url,
                                      g_settings.assist_model, ap == AP_CLAUDE_LOGIN ? "" : g_settings.assist_key },
                             .db = app->search_db, .schema = design_schema_sql(app->search_db, 200u << 10),
                             .stmt = stmt, .question = in->text, .err = err, .errn = sizeof(err) };
            ui_call(assist_job, &aj);                    // fino a 5 minuti: fuori dal thread dell'interfaccia
            free(aj.schema);
            free(stmt);
            if (!aj.out) { set_status(app, STATUS_ERROR, err[0] ? err : "The assistant did not answer", ""); in->error = true; return; }
            editor_append(app, aj.out);
            free(aj.out);
            set_status(app, STATUS_OK, "Assistant's answer inserted into the editor: review it, then run it", "");
            bar_close(app);
            break;
        }
        case BAR_SETTING_TEXT: {                         // AS1: modello, indirizzo o chiave dell'assistente
            const SettingDef* d = settings_get(app->bar_setting);
            snprintf(d->text, (size_t)d->textn, "%s", in->text);
            settings_store(app);
            bar_close(app);
            settings_open_panel(app);
            app->settings_section = 6;
            break;
        }
        case BAR_REMOTE: {
            if (busy_guard(app)) return;
            char user[64], pw[128], host[256], db[64], err[300];
            int port;
            if (!remote_parse_url(in->text, user, sizeof(user), pw, sizeof(pw), host, sizeof(host), &port, db, sizeof(db))) {
                set_status(app, STATUS_ERROR, "Write user:password@host:port/database", "");
                in->error = true;
                return;
            }
            // shortcut: connessione nel thread della GUI (si blocca fino al timeout del server), finché serve un connect asincrono
            RemoteDb* r = remote_open(host, port, user, pw, db, err, sizeof(err));
            memset(pw, 0, sizeof(pw));
            if (!r) { set_status(app, STATUS_ERROR, err, ""); in->error = true; return; }
            remote_close(app->remote);
            app->remote = r;
            line_edit_set_text(in, "");                  // la password non resta nel campo
            bar_close(app);
            update_session(app);
            set_status(app, STATUS_OK, "Connected: the editor now runs on the server (Query > Disconnect to go back)", remote_label(r));
            break;
        }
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
            if (found) snprintf(msg, sizeof(msg), tr("'%.100s': %d value%s found in %d table%s%s"), in->text, found, found == 1 ? "" : "s",
                                tables, tables == 1 ? "" : "s", truncated ? tr(" (first 1000 shown)") : "");
            else snprintf(msg, sizeof(msg), tr("'%.100s' was not found in %.60s"), in->text, app->search_db);
            snprintf(meta, sizeof(meta), "%.1f ms", r->exec_time_ms);
            set_status(app, found ? STATUS_OK : STATUS_INFO, msg, meta);
            in->error = found == 0;
            break;
        }
        case BAR_BACKUP: case BAR_RESTORE: {
            char text[1024], path[1024], err[600], msg[1300];
            bool backup = app->bar_mode == BAR_BACKUP;
            snprintf(text, sizeof(text), "%s", in->text);
            char* until = NULL;                        // "cartella @ istante": ripristino a un istante (P4.4)
            for (char* a = backup ? NULL : strstr(text, " @ "); a; a = strstr(a + 1, " @ ")) until = a;
            if (until) { *until = '\0'; until += 3; while (*until == ' ') until++; }
            if (until && !*until) { in->error = true; return; }
            expand_path(text, path, sizeof(path));
            size_t pl = strlen(path);
            while (pl > 1 && (path[pl - 1] == ' ' || path[pl - 1] == '/' || path[pl - 1] == '\\')) path[--pl] = '\0';
            if (!pl) { in->error = true; return; }
            if (busy_guard(app)) return;
            BackupJob bj = { path, until, err, sizeof(err), backup, false };
            ui_call(backup_job, &bj);                  // fuori dal thread dell'interfaccia (CR-A3)
            bool ok = bj.ok;
            if (ok && backup) snprintf(msg, sizeof(msg), tr("Backup written to %.900s"), path);
            else if (ok && until) snprintf(msg, sizeof(msg), tr("Data restored from %.700s as it was at %.60s (previous data in before-restore)"), path, until);
            else if (ok) snprintf(msg, sizeof(msg), tr("Data restored from %.900s (previous data in before-restore)"), path);
            else snprintf(msg, sizeof(msg), tr(backup ? tr("Backup failed: %.600s") : tr("Restore failed: %.600s")), err);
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


