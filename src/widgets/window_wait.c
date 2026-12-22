/*
SCOPO: chiamate al motore dalla GUI in un thread di lavoro con riquadro di attesa (ui_exec, ui_call,
       use_database, anteprima di una tabella). Diviso da window.c (CR-M6); tipi comuni in window_int.h.
*/
#include "../app/i18n.h"
#include "window_int.h"
#include "../app/devtools.h"
#include "../app/sample_db.h"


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
void db_name_job(void* a) {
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
