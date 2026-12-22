/*
SCOPO: file della finestra: apertura e salvataggio degli script, finestra Sfoglia del sistema, import (CSV, script, dump) ed export dei risultati.
       Diviso da window.c (CR-M6); tipi e funzioni comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"
#include "../app/gunzip.h"

// ── file ─────────────────────────────────────────────────────────

// legge un file di testo (al più quanto ne tiene l'editor, TEXTBOX_MAX_LEN - 1 byte; *truncated se è più lungo);
// malloc'd o NULL
char* read_text_file(const char* path, bool* truncated) {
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
bool write_text_file(const char* path, const char* text) {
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
void expand_path(const char* in, char* out, size_t n) {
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

const char* base_name(const char* p) {
    const char* b = p;
    for (const char* s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

void join_path(char* out, size_t n, const char* dir, const char* name) {
    size_t l = strlen(dir);
    bool sep = l > 0 && (dir[l - 1] == '/' || dir[l - 1] == '\\');
    snprintf(out, n, "%s%s%s", dir, (sep || l == 0) ? "" : "/", name);
}

void now_str(char* buf, size_t n) {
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

bool save_to(AppWindow* app, const char* path) {
    char msg[1200];
    if (!write_text_file(path, textbox_get_text(app->editor))) {
        snprintf(msg, sizeof(msg), tr("Cannot save %s: %s"), path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    if (path != app->file_path) snprintf(app->file_path, sizeof(app->file_path), "%s", path);
    app->modified = false;
    snprintf(msg, sizeof(msg), tr("Saved %s"), path);
    set_status(app, STATUS_OK, msg, "");
    return true;
}

bool open_from(AppWindow* app, const char* path) {
    char msg[1200];
    bool trunc = false;
    char* text = read_text_file(path, &trunc);
    if (!text) {
        snprintf(msg, sizeof(msg), tr("Cannot open %s: %s"), path, strerror(errno));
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
    snprintf(msg, sizeof(msg), tr("Opened %s"), path);
    set_status(app, STATUS_OK, msg, "Ctrl+Z restores the previous text");
    return true;
}

void cmd_new(AppWindow* app) {
    cmd_new_text(app, "");
    set_status(app, STATUS_INFO, "New script", "Ctrl+Z restores the previous text");
}

void cmd_new_text(AppWindow* app, const char* text) {
    editor_load_text(app, text);
    app->file_path[0] = '\0';
    app->modified = text[0] != '\0';
    textbox_focus(app->editor, true);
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
    return m == BAR_OPEN || m == BAR_SAVE_AS || m == BAR_EXPORT || m == BAR_IMPORT_CSV || m == BAR_RUN_FILE || m == BAR_DUMP
        || m == BAR_SAVED_EXPORT || m == BAR_SAVED_IMPORT;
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
void file_pick_start(AppWindow* app) {
    if (!bar_is_file_mode(app->bar_mode) || g_no_file_dialog) return;
    FilePick* p = &g_pick;
    if (p->active) { set_status(app, STATUS_INFO, "A file dialog is already open", ""); return; }
    BarMode m = app->bar_mode;
    p->mode = m;
    p->kind = (m == BAR_SAVE_AS || m == BAR_EXPORT || m == BAR_DUMP || m == BAR_SAVED_EXPORT) ? FILE_DIALOG_SAVE : FILE_DIALOG_OPEN;
    const char* title = m == BAR_OPEN ? "Open SQL file" : m == BAR_SAVE_AS ? "Save SQL file as"
                      : m == BAR_EXPORT ? "Export results" : m == BAR_IMPORT_CSV ? "Import CSV file"
                      : m == BAR_RUN_FILE ? "Run / import SQL file (also MySQL dumps)"
                      : m == BAR_SAVED_EXPORT ? "Export saved queries" : m == BAR_SAVED_IMPORT ? "Import saved queries"
                      : "Save database dump";
    snprintf(p->title, sizeof(p->title), "%s", title);
    snprintf(p->filter, sizeof(p->filter), "%s",
             m == BAR_IMPORT_CSV ? "CSV files|*.csv;*.tsv;*.txt"
           : m == BAR_EXPORT     ? "Results|*.csv;*.tsv;*.json;*.md;*.html;*.sql;*.xlsx;*.pdf"
           : m == BAR_RUN_FILE   ? "SQL files|*.sql;*.gz;*.txt"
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
bool file_pick_tick(AppWindow* app) {
    if (!g_pick.active || !atomic_load(&g_pick.done)) return false;
    if (g_pick.th) { platform_thread_join(g_pick.th); g_pick.th = NULL; }
    file_pick_finish(app);
    return true;
}

// barra del percorso + finestra "Sfoglia"
void bar_open_file(AppWindow* app, BarMode mode) {
    bar_open(app, mode, false);
    file_pick_start(app);
}

void on_bar_input_change(LineEdit* le, void* ud) {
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
bool bar_handle_event(AppWindow* app, sEvent* evt) {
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
        text = tr(text);
        int tw = platform_measure_text_ex(win, text, -1, TH_FONT_SMALL + 1, FONT_UI_BOLD);
        platform_draw_text_ex(win, text, -1, (Point){r.x + (r.w - tw) / 2, ui_text_y(win, r, TH_FONT_SMALL + 1, FONT_UI_BOLD)},
                              active ? TH_ACCENT_TEXT : TH_TEXT_MUTED, TH_FONT_SMALL + 1, FONT_UI_BOLD);
    }
}

void draw_bar(AppWindow* app) {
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
            if (n == 0)      snprintf(info, sizeof(info), tr("No results"));
            else if (cur)    snprintf(info, sizeof(info), tr("%d of %d"), cur, n);
            else             snprintf(info, sizeof(info), tr("%d found"), n);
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


// ── import / export su file ─────────────────────────────────────

// legge un file intero (max 256 MB); malloc'd o NULL
char* read_whole_file(const char* path, size_t* out_len) {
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

bool import_csv(AppWindow* app, const char* path) {
    const char* db = db_current_database();
    if (!db || !db[0]) { set_status(app, STATUS_ERROR, "Select a database first (USE name;) to import into", ""); return true; }
    char* csv = ui_read_file(path, NULL);
    if (!csv) {
        char msg[1200];
        snprintf(msg, sizeof(msg), tr("Cannot read %s: %s"), path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char table[SV_MAX_NAME_LEN];
    csv_table_name_from_path(path, table, sizeof(table));
    bool exists = table_exists(table);
    CsvJob cj = { csv, table, !exists, NULL, {0} };
    ui_call(csv_job, &cj);                             // conversione di tutto il file fuori dal thread della UI
    CsvImportInfo info = cj.info;
    char* sql = cj.sql;
    free(csv);
    if (!sql) {
        char msg[400];
        snprintf(msg, sizeof(msg), tr("CSV import: %s"), info.error);
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char label[SV_MAX_NAME_LEN + 80];
    snprintf(label, sizeof(label), tr("Import of %d rows into %s%s"), info.rows, table, exists ? tr(" (existing table)") : "");
    run_text(app, sql, 0, false, label);
    return true;
}

bool g_next_run_import;          // il prossimo run_text viene da un file (dump / script)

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
        snprintf(msg, sizeof(msg), tr("Import of %.200s: %lld statements%s, %lld rows in %.1f s"), base_name(path), p->statements,
                 p->mysql_dump ? tr(" (MySQL dump)") : "", p->rows, p->seconds);
    else if (p->cancelled)
        snprintf(msg, sizeof(msg), tr("Import of %.200s cancelled after %lld statements (%lld MB): the rows imported so far stay"),
                 base_name(path), p->statements, p->bytes_done >> 20);
    else snprintf(msg, sizeof(msg), tr("Import of %.200s stopped: %.900s"), base_name(path), p->error);
    set_status(app, j->ok ? STATUS_OK : STATUS_ERROR, msg, "");
    bool ok = j->ok;
    free(j);
    refresh_tree(app);                                   // tabelle e database nuovi
    return ok;
}

bool run_file(AppWindow* app, const char* path) {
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
        // .sql.gz: sempre in streaming (decompresso a blocchi, riconosciuto dai primi byte)
        if (size > 0) {
            FILE* g = fopen(path, "rb");
            unsigned char mg[3] = {0};
            size_t nm = g ? fread(mg, 1, 3, g) : 0;
            if (g) fclose(g);
            if (sv_is_gzip(mg, nm)) return import_streamed(app, path, size);
        }
    }
    char* sql = ui_read_file(path, NULL);
    if (!sql) {
        char msg[1200];
        snprintf(msg, sizeof(msg), tr("Cannot read %s: %s"), path, strerror(errno));
        set_status(app, STATUS_ERROR, msg, "");
        return false;
    }
    char label[300];
    if (mysql_looks_like_dump(sql)) {           // dump di MySQL / MariaDB / phpMyAdmin: tradotto prima
        MyJob mj = { sql, {0}, NULL };
        ui_call(mysql_job, &mj);                       // traduzione del dump fuori dal thread della UI
        char* conv = mj.out;
        if (conv) {
            free(sql);
            sql = conv;
            snprintf(label, sizeof(label), tr("Import of MySQL dump %.200s"), base_name(path));
            g_next_run_import = true;
            run_text(app, sql, 0, false, label);
            return true;
        }
    }
    snprintf(label, sizeof(label), tr("Run of %s"), base_name(path));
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
bool dump_database(AppWindow* app, const char* path) {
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
    if (ok) snprintf(msg, sizeof(msg), tr("Dump of %s: %d table%s, %lld rows written to %s"), j->dbname, j->tables, j->tables == 1 ? "" : "s", j->rows, path);
    else snprintf(msg, sizeof(msg), tr("Dump not written: %.300s"), j->err);
    free(j);
    set_status(app, ok ? STATUS_OK : STATUS_ERROR, msg, "");
    return ok;
}


